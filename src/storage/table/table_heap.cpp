//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// table_heap.cpp
//
// Identification: src/storage/table/table_heap.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/table/table_heap.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>  // NOLINT
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "common/exception.h"
#include "storage/mvcc/mvcc.h"
#include "storage/page/table_page.h"
#include "storage/row/row_operations.h"

namespace bumblebee {

/** @brief Build a `RowLayout` from a schema's column types. */
static auto LayoutFromSchema(const Schema &schema) -> RowLayout {
  std::vector<LogicalType> types;
  types.reserve(schema.GetColumnCount());
  for (const auto &col : schema.GetColumns()) {
    types.push_back(col.GetType());
  }
  RowLayout layout;
  layout.Initialize(std::move(types));
  return layout;
}

/** @brief A `Vector` of raw row pointers (physically `UBIGINT`), reused across a scan. */
static auto MakePointerVector(idx_t capacity = STANDARD_VECTOR_SIZE) -> Vector {
  return Vector{LogicalType{LogicalTypeId::UBIGINT}, capacity};
}

/**
 * @brief A scan over one `[begin, end)` page-index morsel of a `ParallelScanState`, a page per chunk.
 *
 * The scan addresses pages through the state's snapshotted page directory rather than by following the
 * on-disk chain, so many `HeapScan`s over disjoint morsels of the same snapshot run concurrently. The
 * current page's guard is held across the `Next` return so gathered strings can reference the pinned
 * frame zero-copy; it is dropped when the next page is pulled or the scan is destroyed.
 */
class HeapScan : public TableScan {
 public:
  HeapScan(std::shared_ptr<ParallelScanState> state, idx_t begin, idx_t end)
      : state_(std::move(state)),
        page_idx_(begin),
        page_end_(std::min<idx_t>(end, state_ ? state_->pages_.size() : 0)) {
    projection_ = state_->projection_;
    if (projection_.empty()) {
      for (idx_t i = 0; i < state_->heap_->layout_.GetColumnCount(); i++) {
        projection_.push_back(i);
      }
    }
  }

  auto Next(DataChunk &out, Vector *row_ids) -> bool override {
    auto &heap = *state_->heap_;
    auto *txn_mgr = state_->txn_mgr_;
    auto *txn = state_->txn_;
    const bool mvcc = txn != nullptr;
    const auto &predicate = state_->predicate_;
    const idx_t last_page_idx = state_->pages_.empty() ? 0 : state_->pages_.size() - 1;

    while (true) {
      // Retire a fully-drained page. The guard was held across the previous return so that page's
      // zero-copy strings stayed valid until the consumer processed the chunk; it is safe to drop now.
      if (guard_.has_value() && slot_cursor_ >= cur_num_slots_) {
        guard_.reset();
        page_idx_++;
      }
      // Pin the next page. A page holds many rows — potentially more than STANDARD_VECTOR_SIZE — so a
      // single page is drained across several `Next` calls, a vector's worth of rows at a time.
      if (!guard_.has_value()) {
        if (page_idx_ >= page_end_) {
          return false;
        }
        guard_ = heap.bpm_->ReadPage(state_->pages_[page_idx_]);
        slot_cursor_ = 0;
        // Only the last page of the snapshot carries the Halloween slot cap; earlier pages are frozen
        // (a page stops growing the moment a fresh page is linked after it), so all their slots count.
        cur_num_slots_ = page_idx_ == last_page_idx ? state_->stop_slot_ : guard_->As<TablePage>()->GetNumTuples();
      }

      const page_id_t current_page = state_->pages_[page_idx_];
      const auto *page = guard_->As<TablePage>();
      auto ptrs = FlatVector::GetData<data_ptr_t>(row_ptrs_);
      recon_buffers_.clear();
      idx_t count = 0;
      int64_t rids[STANDARD_VECTOR_SIZE];
      // Gather up to a full vector of visible rows, resuming where the previous chunk left off.
      for (; slot_cursor_ < cur_num_slots_ && count < STANDARD_VECTOR_SIZE; slot_cursor_++) {
        const uint16_t slot = slot_cursor_;
        auto [meta, row_ptr, size] = page->GetRow(slot);
        if (mvcc) {
          const_data_ptr_t visible_row = nullptr;
          const bool base_visible = IsBaseVisible(txn, meta);
          if (base_visible) {
            // Nearly every row: the base is the visible version. Read it in place, latched and pinned by
            // `guard_`. Its undo link is not needed, and looking it up takes a latch all scans share.
            if (meta.is_deleted_) {
              continue;
            }
            visible_row = reinterpret_cast<const_data_ptr_t>(row_ptr);
          } else {
            // Reconstruct the version visible to the snapshot from the base tuple we hold latched.
            // Not-visible rows (deleted-in-snapshot, created-after, or a still-uncommitted other txn)
            // are dropped. We must NOT re-latch this page, so reconstruct in place from the base.
            auto head_link = txn_mgr->GetUndoLink(RID(current_page, slot));
            auto visible = ReconstructVisible(txn_mgr, txn, meta, row_ptr, size, head_link);
            if (!visible.has_value()) {
              continue;
            }
            recon_buffers_.push_back(std::move(*visible));
            visible_row = reinterpret_cast<const_data_ptr_t>(recon_buffers_.back().data());
          }
          if (predicate && !predicate(heap.layout_, visible_row)) {
            if (!base_visible) {
              recon_buffers_.pop_back();  // filtered out — reclaim the buffer we just staged
            }
            continue;
          }
          ptrs[count] = const_cast<data_ptr_t>(visible_row);
        } else {
          if (meta.is_deleted_) {
            continue;  // scans skip logically deleted rows
          }
          if (predicate && !predicate(heap.layout_, row_ptr)) {
            continue;  // filtered out by the scan predicate
          }
          ptrs[count] = const_cast<data_ptr_t>(reinterpret_cast<const_data_ptr_t>(row_ptr));
        }
        rids[count] = RID(current_page, slot).Get();
        count++;
      }

      if (count == 0) {
        // Every remaining slot on this page was filtered / not visible; move to the next page.
        guard_.reset();
        page_idx_++;
        continue;
      }

      // Older MVCC versions live in `recon_buffers_` (freed next call), so copy their strings into `out`.
      for (idx_t k = 0; k < projection_.size(); k++) {
        RowOperations::FullScanColumn(heap.layout_, row_ptrs_, out.data_[k], count, projection_[k],
                                      /*copy_strings=*/mvcc);
      }
      out.SetCardinality(count);
      if (row_ids != nullptr) {
        auto rid_out = FlatVector::GetData<int64_t>(*row_ids);
        for (idx_t i = 0; i < count; i++) {
          rid_out[i] = rids[i];
        }
      }

      // Keep `guard_` pinned across the return so a non-MVCC chunk's zero-copy strings stay valid; the
      // page is retired at the top of the next call once `slot_cursor_` has reached `cur_num_slots_`.
      return true;
    }
  }

 private:
  std::shared_ptr<ParallelScanState> state_;
  idx_t page_idx_;
  idx_t page_end_;
  std::vector<idx_t> projection_;
  std::optional<ReadPageGuard> guard_;
  /** The next slot to read on the currently pinned page — a page is drained a vector at a time. */
  uint16_t slot_cursor_{0};
  /** The live-slot count of the currently pinned page (cached so the page is not re-read to retire it). */
  idx_t cur_num_slots_{0};
  Vector row_ptrs_{MakePointerVector()};
  // Owns reconstructed older-version bytes for the current chunk (MVCC scans only).
  std::vector<std::vector<char>> recon_buffers_;
};

/**
 * @brief The base of the scans that pick single rows instead of reading whole pages.
 *
 * Their rows are spread over many pages, a few on each, so a chunk collects them from as many as it takes.
 * They are copied, because those pages cannot all stay latched.
 */
class PickedRowScan : public TableScan {
 protected:
  explicit PickedRowScan(std::shared_ptr<ParallelScanState> state)
      : state_(std::move(state)), projection_(state_->projection_) {
    if (projection_.empty()) {
      projection_.resize(state_->heap_->GetLayout().GetColumnCount());
      std::iota(projection_.begin(), projection_.end(), 0);
    }
  }

  /** @brief Start a new chunk. */
  void Clear() {
    rows_.clear();
    count_ = 0;
  }

  /**
   * @brief Add the version of `rid` the transaction sees to the chunk, unless it has none or `accept` refuses it.
   *
   * Leaves the page latched in `guard`, for the next row. The rows should come in page order.
   */
  template <class Accept>
  auto Pick(RID rid, std::optional<ReadPageGuard> &guard, const Accept &accept) -> bool {
    if (!guard.has_value() || guard->GetPageId() != rid.GetPageId()) {
      guard.reset();  // never hold one page while waiting for another
      guard = state_->heap_->AcquireTablePageReadLock(rid);
    }
    auto *txn = state_->txn_;
    const auto [meta, base, size] = guard->As<TablePage>()->GetRow(static_cast<uint16_t>(rid.GetSlotNum()));
    const auto append = [&](const char *row, size_t bytes) {
      const auto *data = reinterpret_cast<const_data_ptr_t>(row);
      if (!accept(data) || (state_->predicate_ && !state_->predicate_(state_->heap_->GetLayout(), data))) {
        return false;
      }
      offsets_[count_] = rows_.size();
      rids_[count_] = rid.Get();
      count_++;
      rows_.insert(rows_.end(), row, row + bytes);
      return true;
    };
    if (txn == nullptr || IsBaseVisible(txn, meta)) {
      return !meta.is_deleted_ && append(reinterpret_cast<const char *>(base), size);
    }
    const auto older = ReconstructVisible(state_->txn_mgr_, txn, meta, base, size, state_->txn_mgr_->GetUndoLink(rid));
    return older.has_value() && append(older->data(), older->size());
  }

  /** @brief Write the chunk's rows to `out`. No page may be latched. */
  void Emit(DataChunk &out, Vector *row_ids) {
    auto ptrs = FlatVector::GetData<data_ptr_t>(row_ptrs_);
    for (idx_t i = 0; i < count_; i++) {
      ptrs[i] = reinterpret_cast<data_ptr_t>(rows_.data() + offsets_[i]);
    }
    for (idx_t k = 0; k < projection_.size(); k++) {
      RowOperations::FullScanColumn(state_->heap_->GetLayout(), row_ptrs_, out.data_[k], count_, projection_[k],
                                    /*copy_strings=*/true);
    }
    out.SetCardinality(count_);
    if (row_ids != nullptr) {
      std::copy_n(rids_, count_, FlatVector::GetData<int64_t>(*row_ids));
    }
  }

  std::shared_ptr<ParallelScanState> state_;
  /** How many rows the current chunk has. */
  idx_t count_{0};

 private:
  std::vector<idx_t> projection_;
  /** The rows of the current chunk, one after the other. */
  std::vector<char> rows_;
  size_t offsets_[STANDARD_VECTOR_SIZE];
  int64_t rids_[STANDARD_VECTOR_SIZE];
  Vector row_ptrs_{MakePointerVector()};
};

/** @brief A scan over one `[begin, end)` morsel of a `ParallelScanState` restricted to a list of rows. */
class RidScan : public PickedRowScan {
 public:
  RidScan(std::shared_ptr<ParallelScanState> state, idx_t begin, idx_t end)
      : PickedRowScan(std::move(state)), cursor_(begin), end_(std::min<idx_t>(end, state_->rids_.size())) {}

  auto Next(DataChunk &out, Vector *row_ids) -> bool override {
    Clear();
    std::optional<ReadPageGuard> guard;
    for (; cursor_ < end_ && count_ < STANDARD_VECTOR_SIZE; cursor_++) {
      Pick(state_->rids_[cursor_], guard, [](const_data_ptr_t /*row*/) { return true; });
    }
    guard.reset();
    if (count_ == 0) {
      return false;
    }
    Emit(out, row_ids);
    return true;
  }

 private:
  idx_t cursor_;
  idx_t end_;
};

/** @brief A scan over the entries `[begin, end)` of a `FirstRowLookup`. */
class FirstRowScan : public PickedRowScan {
 public:
  FirstRowScan(std::shared_ptr<ParallelScanState> state, FirstRowLookup &lookup, idx_t begin, idx_t end)
      : PickedRowScan(std::move(state)), lookup_(lookup), cursor_(begin), end_(end) {
    const auto &metadata = *lookup_.index_->GetMetadata();
    for (uint32_t c = 0; c < lookup_.columns_; c++) {
      const auto &column = metadata.GetKeySchema().GetColumn(c);
      const auto attr = metadata.GetKeyAttrs()[c];
      columns_.push_back(
          {attr, state_->heap_->GetLayout().GetOffsets()[attr], column.GetOffset(), column.GetStorageSize()});
    }
  }

  auto Next(DataChunk &out, Vector *row_ids) -> bool override {
    Clear();
    while (count_ == 0 && cursor_ < end_ && !lookup_.GaveUp()) {
      const idx_t begin = cursor_;
      cursor_ = std::min<idx_t>(begin + STANDARD_VECTOR_SIZE, end_);
      FindRows(std::span(lookup_.first_).subspan(begin, cursor_ - begin));
    }
    if (count_ == 0) {
      return false;
    }
    Emit(out, row_ids);
    return true;
  }

 private:
  struct KeyColumn {
    idx_t row_column_;
    size_t row_offset_;
    size_t key_offset_;
    size_t size_;
  };

  /** @brief Pick a row for the key of each of the entries `first`, no more than a chunk holds. */
  void FindRows(std::span<const Index::FoundRow> first) {
    std::vector<idx_t> open;
    {
      std::optional<ReadPageGuard> guard;
      for (const auto &found : first) {
        if (!PickIfKey(found, guard)) {
          open.push_back(found.key_);
        }
      }
    }
    // Rare: the first entry of a key led to no row. Try more of them, from the start: entries are added meanwhile, so
    // there is no position to go on from.
    std::vector<Index::FoundRow> entries;
    for (idx_t per_key = FirstRowLookup::GROWTH; !open.empty(); per_key *= FirstRowLookup::GROWTH) {
      entries.clear();
      if (!lookup_.FindEntries(open, per_key, &entries)) {
        return;
      }
      open.clear();
      for (size_t begin = 0, end = 0; begin < entries.size(); begin = end) {
        const idx_t key = entries[begin].key_;
        bool picked = false;
        std::optional<ReadPageGuard> guard;
        for (; end < entries.size() && entries[end].key_ == key; end++) {
          picked = picked || PickIfKey(entries[end], guard);
        }
        if (!picked && end - begin == per_key) {
          open.push_back(key);  // it may have more entries
        }
      }
    }
  }

  /** @brief `Pick` the row unless it has another key by now: an UPDATE leaves the old entry in the index. */
  auto PickIfKey(const Index::FoundRow &found, std::optional<ReadPageGuard> &guard) -> bool {
    const auto *key = lookup_.keys_.At(found.key_);
    return Pick(found.rid_, guard, [&](const_data_ptr_t row) {
      return std::all_of(columns_.begin(), columns_.end(), [&](const KeyColumn &c) {
        return RowIsValid(row, c.row_column_) && std::memcmp(row + c.row_offset_, key + c.key_offset_, c.size_) == 0;
      });
    });
  }

  FirstRowLookup &lookup_;
  idx_t cursor_;
  idx_t end_;
  std::vector<KeyColumn> columns_;
};

auto FirstRowLookup::FindEntries(std::span<const idx_t> wanted, idx_t per_key,
                                 std::vector<Index::FoundRow> *found) -> bool {
  const idx_t limit = max_rows_ - std::min(max_rows_, entries_seen_.load());
  const bool complete = index_->ScanFirstOfPrefixes(keys_, wanted, columns_, per_key, limit, found);
  entries_seen_ += found->size() + static_cast<idx_t>(!complete);  // with one too many, this gives up
  return complete;
}

void FirstRowLookup::FindFirstEntries() {
  std::vector<idx_t> all(key_count_);
  std::iota(all.begin(), all.end(), 0);
  if (!FindEntries(all, /*per_key=*/1, &first_)) {
    first_.clear();
    return;
  }
  std::sort(first_.begin(), first_.end(), [](const auto &a, const auto &b) { return a.rid_.Get() < b.rid_.Get(); });
}

auto FirstRowLookup::NextMorsel(idx_t &begin, idx_t &end) -> bool {
  if (GaveUp()) {
    return false;
  }
  begin = next_.fetch_add(MORSEL_ENTRIES, std::memory_order_relaxed);
  end = std::min(begin + MORSEL_ENTRIES, first_.size());
  return begin < first_.size();
}

void ParallelScanState::RestrictTo(std::vector<RID> rids) {
  // In page order, each page is latched once and a table larger than the buffer pool is read forwards.
  std::sort(rids.begin(), rids.end(), [](const RID &a, const RID &b) { return a.Get() < b.Get(); });
  rids.erase(std::unique(rids.begin(), rids.end()), rids.end());
  rids_ = std::move(rids);
  by_rid_ = true;
}

auto ParallelScanState::NextMorsel(idx_t &begin, idx_t &end) -> bool {
  constexpr idx_t RIDS_PER_PAGE = 64;  // a row read alone costs more than one of a whole page
  const idx_t size = by_rid_ ? rids_.size() : pages_.size();
  const idx_t step = by_rid_ ? morsel_pages_ * RIDS_PER_PAGE : morsel_pages_;
  const idx_t start = next_page_idx_.fetch_add(step, std::memory_order_relaxed);
  if (start >= size) {
    return false;
  }
  begin = start;
  end = std::min<idx_t>(start + step, size);
  return true;
}

TableHeap::TableHeap(BufferPoolManager *bpm, SchemaRef schema)
    : bpm_(bpm), schema_(std::move(schema)), layout_(LayoutFromSchema(*schema_)) {
  first_page_id_ = bpm_->NewPage();
  last_page_id_ = first_page_id_;
  auto guard = bpm_->WritePage(first_page_id_);
  guard.AsMut<TablePage>()->Init();
  page_directory_.push_back(first_page_id_);
}

TableHeap::TableHeap(BufferPoolManager *bpm, SchemaRef schema, page_id_t first_page_id, page_id_t last_page_id,
                     HeapDirectory directory)
    : bpm_(bpm),
      schema_(std::move(schema)),
      layout_(LayoutFromSchema(*schema_)),
      first_page_id_(first_page_id),
      last_page_id_(last_page_id) {
  // Recovery path: the pages already exist on disk with their contents and next-page chain intact —
  // do NOT NewPage()/Init(), which would allocate a fresh page and wipe the table.
  if (!directory.pages_.empty() && directory.pages_.front() == first_page_id_ &&
      directory.pages_.back() == last_page_id_) {
    page_directory_ = std::move(directory.pages_);
    row_count_ = directory.row_count_;
    return;
  }
  // No usable saved list: rebuild it by walking the on-disk chain once.
  for (page_id_t pid = first_page_id_; pid != INVALID_PAGE_ID;) {
    page_directory_.push_back(pid);
    auto guard = bpm_->ReadPage(pid);
    const auto *page = guard.As<TablePage>();
    row_count_ += page->GetNumTuples();
    pid = page->GetNextPageId();
  }
}

auto TableHeap::BeginParallelScan(TransactionManager *txn_mgr, Transaction *txn, table_oid_t oid,
                                  ScanPredicate predicate, const std::vector<idx_t> &projection)
    -> std::shared_ptr<ParallelScanState> {
  // Under MVCC an empty predicate means "match every row" — normalize it to an explicit always-true so
  // the read set recorded below is the honest whole-table predicate and the scan filter matches it.
  if (txn != nullptr && !predicate) {
    predicate = [](const RowLayout & /*layout*/, const_data_ptr_t /*row*/) { return true; };
  }
  auto state = std::make_shared<ParallelScanState>();
  state->heap_ = this;
  state->txn_mgr_ = txn_mgr;
  state->txn_ = txn;
  state->projection_ = projection;
  state->predicate_ = predicate;
  {
    // Snapshot the page directory + the tail page's live-slot count atomically: rows appended after
    // this point (the Halloween problem) are not part of the scan. Same lock order as AppendRows
    // (latch_ then a page guard), so the two never deadlock.
    std::lock_guard lock(latch_);
    state->pages_ = page_directory_;
    auto guard = bpm_->ReadPage(last_page_id_);
    state->stop_slot_ = guard.As<TablePage>()->GetNumTuples();
  }
  if (txn != nullptr && txn->GetIsolationLevel() == IsolationLevel::SERIALIZABLE) {
    // The scan returns exactly the rows matching `predicate`, so that predicate *is* the read set:
    // record it once for commit-time phantom validation (once per scan, not once per morsel).
    txn->AppendScanPredicate(oid, predicate);
  }
  return state;
}

auto TableHeap::MakeMorselScan(const std::shared_ptr<ParallelScanState> &state, idx_t begin, idx_t end)
    -> std::unique_ptr<TableScan> {
  if (state->by_rid_) {
    return std::make_unique<RidScan>(state, begin, end);
  }
  return std::make_unique<HeapScan>(state, begin, end);
}

auto TableHeap::MakeFirstRowScan(const std::shared_ptr<ParallelScanState> &state, FirstRowLookup &lookup, idx_t begin,
                                 idx_t end) -> std::unique_ptr<TableScan> {
  return std::make_unique<FirstRowScan>(state, lookup, begin, end);
}

auto TableHeap::MakeScan(const std::vector<idx_t> &projection) -> std::unique_ptr<TableScan> {
  auto state = BeginParallelScan(nullptr, nullptr, 0, {}, projection);
  return MakeMorselScan(state, 0, state->NumPages());
}

auto TableHeap::EstimatedRowCount() const -> idx_t {
  // Over-counts logically-deleted rows; an estimate is all the planner needs.
  std::lock_guard lock(latch_);
  return row_count_;
}

auto TableHeap::GetDirectory() const -> HeapDirectory {
  std::lock_guard lock(latch_);
  return HeapDirectory{page_directory_, row_count_};
}

auto TableHeap::MakeMvccScan(TransactionManager *txn_mgr, Transaction *txn, table_oid_t oid, ScanPredicate predicate,
                             const std::vector<idx_t> &projection) -> std::unique_ptr<TableScan> {
  auto state = BeginParallelScan(txn_mgr, txn, oid, std::move(predicate), projection);
  return MakeMorselScan(state, 0, state->NumPages());
}

auto TableHeap::ComputeRowSizes(DataChunk &chunk) const -> std::vector<uint32_t> {
  auto count = chunk.GetSize();
  std::vector<uint32_t> sizes(count, static_cast<uint32_t>(layout_.GetFixedRowWidth()));
  if (!layout_.AllConstant()) {
    auto col_data = chunk.Orrify();
    const auto &types = layout_.GetTypes();
    for (idx_t col_no = 0; col_no < types.size(); col_no++) {
      if (types[col_no].GetPhysicalType() != PhysicalType::STRING) {
        continue;
      }
      auto &col = col_data[col_no];
      auto data = reinterpret_cast<const string_t *>(col.data_);
      for (idx_t i = 0; i < count; i++) {
        auto idx = col.sel_->GetIndex(i);
        if (col.validity_ == nullptr || col.validity_->RowIsValid(idx)) {
          sizes[i] += static_cast<uint32_t>(data[idx].Size());
        }
      }
    }
  }
  return sizes;
}

void TableHeap::AppendRows(const TupleMeta &meta, const ScatteredRows &rows, std::span<const idx_t> picked,
                           std::vector<RID> &out_rids) {
  out_rids.reserve(out_rids.size() + picked.size());
  if (picked.empty()) {
    return;
  }
  std::lock_guard lock(latch_);
  auto guard = bpm_->WritePage(last_page_id_);
  for (const auto row : picked) {
    out_rids.push_back(AppendRowLocked(guard, meta, rows.RowAt(row), static_cast<uint16_t>(rows.sizes[row])));
  }
}

auto TableHeap::AppendRowLocked(WritePageGuard &guard, const TupleMeta &meta, const_data_ptr_t row_data,
                                uint16_t row_size) -> RID {
  while (true) {
    auto *page = guard.AsMut<TablePage>();
    auto slot = page->InsertRow(meta, row_data, row_size);
    if (slot.has_value()) {
      row_count_++;
      return RID(last_page_id_, *slot);
    }
    // The row did not fit. If the page is empty it never will — the row is larger than a page.
    if (page->GetNumTuples() == 0) {
      throw ExecutionException("row is too large to fit in a page");
    }
    // Otherwise link a fresh page and retry there.
    auto new_page_id = bpm_->NewPage();
    page->SetNextPageId(new_page_id);
    // Keep heap growth to one page latch at a time. The heap latch still serializes appenders and
    // protects the page chain while the old page is released before the new page is fetched.
    guard.Drop();
    guard = bpm_->WritePage(new_page_id);
    guard.AsMut<TablePage>()->Init();
    last_page_id_ = new_page_id;
    page_directory_.push_back(new_page_id);  // extend the parallel-scan substrate under latch_
  }
}

auto TableHeap::ScatterChunk(DataChunk &chunk) -> ScatteredRows {
  auto count = chunk.GetSize();
  ScatteredRows out;
  out.sizes = ComputeRowSizes(chunk);
  out.offsets.resize(count);

  // One contiguous buffer for the whole chunk; scatter all rows in a single SIMD pass.
  size_t total = 0;
  for (idx_t i = 0; i < count; i++) {
    if (out.sizes[i] > TablePage::MAX_ROW_SIZE) {
      // Checked here for every writer: pages keep a row's size in 16 bits, which a larger one would wrap.
      throw ExecutionException("row is too large to fit in a page");
    }
    out.offsets[i] = total;
    total += out.sizes[i];
  }
  out.buffer.assign(total, 0);

  Vector rows = MakePointerVector(count);
  auto ptrs = FlatVector::GetData<data_ptr_t>(rows);
  for (idx_t i = 0; i < count; i++) {
    ptrs[i] = reinterpret_cast<data_ptr_t>(out.buffer.data() + out.offsets[i]);
  }
  SelectionVector identity;
  RowOperations::Scatter(chunk, layout_, rows, identity, count);
  return out;
}

void TableHeap::Append(DataChunk &chunk, Vector &out_rids) {
  auto count = chunk.GetSize();
  if (count == 0) {
    return;
  }
  auto scattered = ScatterChunk(chunk);
  std::vector<idx_t> picked(count);
  std::iota(picked.begin(), picked.end(), 0);
  std::vector<RID> rids;
  AppendRows(TupleMeta{0, false}, scattered, picked, rids);
  auto rid_out = FlatVector::GetData<int64_t>(out_rids);
  for (idx_t i = 0; i < count; i++) {
    rid_out[i] = rids[i].Get();
  }
}

void TableHeap::Delete(Vector &row_ids, idx_t count) {
  auto rid_data = FlatVector::GetData<int64_t>(row_ids);
  for (idx_t i = 0; i < count; i++) {
    RID rid(rid_data[i]);
    auto guard = bpm_->WritePage(rid.GetPageId());
    auto *page = guard.AsMut<TablePage>();
    auto meta = page->GetTupleMeta(rid.GetSlotNum());
    meta.is_deleted_ = true;
    page->UpdateTupleMeta(meta, rid.GetSlotNum());
  }
}

void TableHeap::Update(Vector &row_ids, DataChunk &chunk) {
  // Same-RID update: the row keeps its slot (and RID) so index entries and MVCC version chains stay
  // valid. A size-changing row is absorbed by compacting the page in place; only a row too large for
  // the page's free space is rejected (a cross-page move would break the stable RID — out of scope).
  auto count = chunk.GetSize();
  auto scattered = ScatterChunk(chunk);
  auto rid_data = FlatVector::GetData<int64_t>(row_ids);
  for (idx_t i = 0; i < count; i++) {
    RID rid(rid_data[i]);
    auto guard = bpm_->WritePage(rid.GetPageId());
    auto *page = guard.AsMut<TablePage>();
    auto [meta, old_ptr, old_size] = page->GetRow(rid.GetSlotNum());
    if (!page->UpdateRow(meta, scattered.RowAt(i), static_cast<uint16_t>(scattered.sizes[i]), rid.GetSlotNum())) {
      throw ExecutionException("updated row is too large to fit in its page");
    }
  }
}

void TableHeap::Fetch(Vector &row_ids, idx_t count, DataChunk &out) {
  auto rid_data = FlatVector::GetData<int64_t>(row_ids);

  // Copy each addressed row's bytes into a scratch buffer so `out` never references a page frame
  // (the RIDs may span many pages, which cannot all stay pinned). Strings are copied into out's heap.
  std::vector<char> scratch;
  std::vector<size_t> row_offsets(count);
  for (idx_t i = 0; i < count; i++) {
    RID rid(rid_data[i]);
    auto guard = bpm_->ReadPage(rid.GetPageId());
    const auto *page = guard.As<TablePage>();
    auto [meta, row_ptr, size] = page->GetRow(rid.GetSlotNum());
    row_offsets[i] = scratch.size();
    scratch.insert(scratch.end(), row_ptr, row_ptr + size);
  }

  Vector rows = MakePointerVector();
  auto ptrs = FlatVector::GetData<data_ptr_t>(rows);
  for (idx_t i = 0; i < count; i++) {
    ptrs[i] = reinterpret_cast<data_ptr_t>(scratch.data() + row_offsets[i]);
  }

  for (idx_t col_no = 0; col_no < layout_.GetColumnCount(); col_no++) {
    RowOperations::FullScanColumn(layout_, rows, out.data_[col_no], count, col_no, /*copy_strings=*/true);
  }
  out.SetCardinality(count);
}

void TableHeap::FreeAllPages() {
  std::lock_guard lk(latch_);
  // `page_directory_` is the complete list of pages this heap ever linked, so it is enough to walk it
  // rather than re-traverse the on-disk chain. DeletePage returns each id to the persistent free list.
  for (page_id_t pid : page_directory_) {
    bpm_->DeletePage(pid);
  }
  page_directory_.clear();
  row_count_ = 0;
  first_page_id_ = INVALID_PAGE_ID;
  last_page_id_ = INVALID_PAGE_ID;
}

}  // namespace bumblebee
