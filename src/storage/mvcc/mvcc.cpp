//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// mvcc.cpp
//
// Identification: src/storage/mvcc/mvcc.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/mvcc/mvcc.h"

#include <algorithm>
#include <mutex>  // NOLINT
#include <numeric>
#include <optional>
#include <shared_mutex>  // NOLINT
#include <span>
#include <utility>
#include <vector>

#include "common/exception.h"
#include "storage/page/table_page.h"
#include "storage/row/row_operations.h"
#include "storage/table/table_heap.h"
#include "type/vector/vector.h"

namespace bumblebee {

/** @brief Taint the txn and raise a write-write conflict. */
[[noreturn]] static void ThrowWriteWriteConflict(Transaction *txn) {
  txn->SetTainted();
  throw ConflictException("write-write conflict: a concurrent transaction modified this row");
}

/**
 * @brief Call `fn(rids_on_page)` for each page `rids` touch, with the positions of its rows in `rids`.
 *
 * Positions keep their order within a page. Rows from a scan arrive page by page already; a join may
 * scatter them.
 */
template <class Fn>
static void ForEachPage(std::span<const RID> rids, Fn &&fn) {
  std::vector<idx_t> order(rids.size());
  std::iota(order.begin(), order.end(), 0);
  const auto by_page = [&](idx_t a, idx_t b) { return rids[a].GetPageId() < rids[b].GetPageId(); };
  if (!std::is_sorted(order.begin(), order.end(), by_page)) {
    std::stable_sort(order.begin(), order.end(), by_page);
  }
  for (size_t begin = 0; begin < order.size();) {
    const auto page_id = rids[order[begin]].GetPageId();
    size_t end = begin + 1;
    while (end < order.size() && rids[order[end]].GetPageId() == page_id) {
      end++;
    }
    fn(std::span<const idx_t>(order).subspan(begin, end - begin));
    begin = end;
  }
}

/**
 * @brief Apply the writes `positions` name, all to the same page. Appends to `written` each row that got
 * its first write by `txn`.
 *
 * Everything — reading `(meta, row)`, deciding the branch, appending the undo log, applying the base
 * change, installing the head undo-link — happens under one page write latch, so no writer to these
 * RIDs can interleave and the earlier-read timestamp cannot go stale.
 */
static void ModifyPage(TransactionManager *txn_mgr, Transaction *txn, TableHeap &heap, std::span<const RID> rids,
                       const TableHeap::ScatteredRows *new_rows, std::span<const idx_t> picked,
                       std::span<const idx_t> positions, std::vector<RID> &written) {
  const auto first = rids[positions.front()];
  auto guard = heap.AcquireTablePageWriteLock(first);
  auto *page = guard.AsMut<TablePage>();
  auto versions = txn_mgr->GetPageVersions(first.GetPageId(), /*create=*/true);
  std::unique_lock versions_lock(versions->mutex_);

  const auto read_ts = txn->GetReadTs();
  const auto temp_ts = txn->GetTransactionTempTs();
  const bool is_delete = new_rows == nullptr;

  // The pre-images of the rows this txn writes for the first time, in one buffer and published together:
  // an allocation per row, and a turn per row at the latch the tasks of a statement share, both cost
  // more than the write itself.
  size_t old_bytes = 0;
  for (const auto position : positions) {
    old_bytes += std::get<2>(page->GetRow(static_cast<uint16_t>(rids[position].GetSlotNum())));
  }
  std::vector<char> old_rows;
  old_rows.reserve(old_bytes);  // never grows, so the records can point into it
  std::vector<UndoRecord> records;
  records.reserve(positions.size());
  const auto first_written = written.size();
  const auto publish = [&] {
    if (records.empty()) {
      return;
    }
    auto link = txn->AppendUndoLogs(records, std::move(old_rows));
    for (size_t i = first_written; i < written.size(); i++) {
      versions->Set(written[i].GetSlotNum(), link);
      link.prev_log_idx_++;
    }
  };

  const auto modify = [&](idx_t position) {
    const auto slot = static_cast<uint16_t>(rids[position].GetSlotNum());
    auto [meta, old_ptr, old_size] = page->GetRow(slot);
    if (meta.ts_ != temp_ts && meta.ts_ > read_ts) {
      // Another txn holds this row uncommitted (temp ts) or committed it after my snapshot.
      // First-committer-wins: abort.
      ThrowWriteWriteConflict(txn);
    }

    // The base is a committed version at/before my snapshot: capture it before overwriting it. When it is
    // my own uncommitted version instead, the existing undo log (if any) already holds the committed
    // pre-image older snapshots need — do not add one.
    const bool first_write = meta.ts_ != temp_ts;
    UndoRecord record;
    if (first_write) {
      record.is_deleted_ = meta.is_deleted_;
      record.ts_ = meta.ts_;
      record.prev_version_ = versions->Get(slot);  // an invalid link when the row had no older version
      if (!meta.is_deleted_) {
        record.row_ = old_rows.data() + old_rows.size();
        record.size_ = old_size;
        old_rows.insert(old_rows.end(), old_ptr, old_ptr + old_size);
      }
    }

    const TupleMeta new_meta{temp_ts, is_delete};
    const auto row = picked.empty() ? position : picked[position];
    if (is_delete) {
      // A delete keeps the row bytes and only flips the tombstone flag.
      page->UpdateTupleMeta(new_meta, slot);
    } else if (!page->UpdateRow(new_meta, new_rows->RowAt(row), static_cast<uint16_t>(new_rows->sizes[row]), slot)) {
      // A longer row takes free space of its page; only one too large for the page is rejected.
      throw ExecutionException("updated row is too large to fit in its page");
    }

    if (first_write) {
      records.push_back(record);
      written.push_back(rids[position]);
    }
  };

  try {
    for (const auto position : positions) {
      modify(position);
    }
  } catch (...) {
    publish();  // the rows written before the failure are rolled back from their undo logs
    throw;
  }
  publish();
}

void MvccModify(TransactionManager *txn_mgr, Transaction *txn, table_oid_t oid, TableHeap &heap,
                std::span<const RID> rids, const TableHeap::ScatteredRows *new_rows, std::span<const idx_t> picked) {
  std::vector<RID> written;
  written.reserve(rids.size());
  try {
    ForEachPage(rids, [&](std::span<const idx_t> positions) {
      ModifyPage(txn_mgr, txn, heap, rids, new_rows, picked, positions, written);
    });
  } catch (...) {
    txn->AppendWriteSet(oid, written);
    throw;
  }
  txn->AppendWriteSet(oid, written);
}

/** @brief The first `count` RIDs of a flat BIGINT vector. */
static auto ToRids(Vector &rids, idx_t count) -> std::vector<RID> {
  const auto *data = FlatVector::GetData<int64_t>(rids);
  std::vector<RID> out;
  out.reserve(count);
  for (idx_t i = 0; i < count; i++) {
    out.emplace_back(data[i]);
  }
  return out;
}

/** @brief A flat Vector of `data_ptr_t` pointing at each row buffer, for the row→column decode. */
static auto MakePointerVector() -> Vector { return Vector{LogicalType{LogicalTypeId::UBIGINT}}; }

auto MvccAppendRows(Transaction *txn, table_oid_t oid, TableHeap &heap, const TableHeap::ScatteredRows &rows,
                    std::span<const idx_t> picked) -> std::vector<RID> {
  // A fresh insert has no prior version, so no undo log and no head undo-link.
  std::vector<RID> rids;
  try {
    heap.AppendRows(TupleMeta{txn->GetTransactionTempTs(), false}, rows, picked, rids);
  } catch (...) {
    txn->AppendWriteSet(oid, rids);
    throw;
  }
  txn->AppendWriteSet(oid, rids);
  return rids;
}

void MvccInsert(TransactionManager *txn_mgr, Transaction *txn, table_oid_t oid, TableHeap &heap, DataChunk &chunk,
                Vector &out_rids) {
  (void)txn_mgr;
  auto count = chunk.GetSize();
  if (count == 0) {
    return;
  }
  auto scattered = heap.ScatterChunk(chunk);
  std::vector<idx_t> picked(count);
  std::iota(picked.begin(), picked.end(), 0);
  const auto rids = MvccAppendRows(txn, oid, heap, scattered, picked);
  auto rid_out = FlatVector::GetData<int64_t>(out_rids);
  for (idx_t i = 0; i < count; i++) {
    rid_out[i] = rids[i].Get();
  }
}

void MvccUpdate(TransactionManager *txn_mgr, Transaction *txn, table_oid_t oid, TableHeap &heap, Vector &rids,
                DataChunk &chunk) {
  auto count = chunk.GetSize();
  if (count == 0) {
    return;
  }
  auto scattered = heap.ScatterChunk(chunk);
  MvccModify(txn_mgr, txn, oid, heap, ToRids(rids, count), &scattered);
}

void MvccDelete(TransactionManager *txn_mgr, Transaction *txn, table_oid_t oid, TableHeap &heap, Vector &rids,
                idx_t count) {
  MvccModify(txn_mgr, txn, oid, heap, ToRids(rids, count), /*new_rows=*/nullptr);
}

auto ReconstructVisible(TransactionManager *txn_mgr, Transaction *txn, const TupleMeta &meta, const_data_ptr_t base_row,
                        uint16_t base_size, std::optional<UndoLink> head_link) -> std::optional<std::vector<char>> {
  auto read_ts = txn->GetReadTs();

  if (IsBaseVisible(txn, meta)) {
    if (meta.is_deleted_) {
      return std::nullopt;
    }
    return std::vector<char>(base_row, base_row + base_size);
  }

  // Otherwise reconstruct: walk older versions until one committed at/before my snapshot.
  auto link = head_link;
  while (link.has_value() && link->IsValid()) {
    auto undo = txn_mgr->GetUndoLogOptional(*link);
    if (!undo.has_value()) {
      break;  // the owning txn was already collected — that version predates every live snapshot.
    }
    if (undo->ts_ <= read_ts) {
      if (undo->is_deleted_) {
        return std::nullopt;
      }
      return undo->row_;
    }
    link = undo->prev_version_;
  }
  return std::nullopt;  // no version existed at the read timestamp.
}

auto CollectVisibleVersion(TransactionManager *txn_mgr, Transaction *txn, TableHeap &heap, RID rid)
    -> std::optional<std::vector<char>> {
  // Snapshot the base tuple and the head undo-link under one read latch (the atomicity anchor), then
  // reconstruct latch-free.
  auto guard = heap.AcquireTablePageReadLock(rid);
  const auto *page = guard.As<TablePage>();
  auto [meta, ptr, size] = page->GetRow(rid.GetSlotNum());
  auto head_link = txn_mgr->GetUndoLink(rid);
  return ReconstructVisible(txn_mgr, txn, meta, ptr, size, head_link);
}

auto MvccFetch(TransactionManager *txn_mgr, Transaction *txn, TableHeap &heap, Vector &rids, idx_t count,
               DataChunk &out) -> idx_t {
  auto rid_data = FlatVector::GetData<int64_t>(rids);

  // Own each visible row's bytes so `out` never references a released page frame.
  std::vector<std::vector<char>> visible;
  visible.reserve(count);
  for (idx_t i = 0; i < count; i++) {
    auto bytes = CollectVisibleVersion(txn_mgr, txn, heap, RID(rid_data[i]));
    if (bytes.has_value()) {
      visible.push_back(std::move(*bytes));
    }
  }

  auto vcount = static_cast<idx_t>(visible.size());
  Vector rows = MakePointerVector();
  auto ptrs = FlatVector::GetData<data_ptr_t>(rows);
  for (idx_t i = 0; i < vcount; i++) {
    ptrs[i] = reinterpret_cast<data_ptr_t>(visible[i].data());
  }
  const auto &layout = heap.GetLayout();
  for (idx_t col_no = 0; col_no < layout.GetColumnCount(); col_no++) {
    RowOperations::FullScanColumn(layout, rows, out.data_[col_no], vcount, col_no, /*copy_strings=*/true);
  }
  out.SetCardinality(vcount);
  return vcount;
}

void MvccStampCommit(TableHeap &heap, std::span<const RID> rids, timestamp_t commit_ts) {
  ForEachPage(rids, [&](std::span<const idx_t> positions) {
    auto guard = heap.AcquireTablePageWriteLock(rids[positions.front()]);
    auto *page = guard.AsMut<TablePage>();
    for (const auto position : positions) {
      const auto slot = static_cast<uint16_t>(rids[position].GetSlotNum());
      auto meta = page->GetTupleMeta(slot);
      meta.ts_ = commit_ts;
      page->UpdateTupleMeta(meta, slot);
    }
  });
}

/**
 * @brief Roll back the rows `positions` name, all of the same page.
 *
 * `page` and `versions` (its version table, may be null) are latched by the caller.
 *
 * Together the rows have the room their old versions need, but one may have lent its room to another. So
 * the rows that fit where they are go first, and what they no longer need is there for the rest.
 */
static void RollbackPage(Transaction *txn, TablePage *page, PageVersionInfo *versions, std::span<const RID> rids,
                         std::span<const idx_t> positions) {
  struct LongerRow {
    uint16_t slot_;
    UndoLog log_;
  };
  std::vector<LongerRow> longer;
  std::vector<uint16_t> deleted;
  const auto restore = [&](uint16_t slot, const UndoLog &log) {
    return page->UpdateRow({log.ts_, false}, reinterpret_cast<const_data_ptr_t>(log.row_.data()),
                           static_cast<uint16_t>(log.row_.size()), slot);
  };

  for (const auto position : positions) {
    const auto slot = static_cast<uint16_t>(rids[position].GetSlotNum());
    const auto head = versions == nullptr ? UndoLink{} : versions->Get(slot);
    if (!head.IsValid() || head.prev_txn_ != txn->GetTransactionId()) {
      // A fresh insert by this txn: tombstone it so no snapshot ever sees it.
      page->UpdateTupleMeta({0, true}, slot);
      deleted.push_back(slot);
      continue;
    }
    // This txn versioned a committed pre-image: restore it and re-point the head at the older version.
    auto log = txn->GetUndoLog(head.prev_log_idx_);
    versions->Set(slot, log.prev_version_);
    if (log.is_deleted_) {
      page->UpdateTupleMeta({log.ts_, true}, slot);
      deleted.push_back(slot);
    } else if (log.row_.size() <= page->GetRoom(slot)) {
      restore(slot, log);
    } else {
      longer.push_back({slot, std::move(log)});
    }
  }

  for (const auto &[slot, log] : longer) {
    if (restore(slot, log)) {
      continue;
    }
    // A row this txn inserted or revived holds the room. It is deleted again, so nobody reads its bytes. They
    // are kept until now because a later insert of the same key reuses the slot, and needs about as many.
    for (const auto deleted_slot : deleted) {
      page->DropDeletedRow(deleted_slot);
    }
    if (!restore(slot, log)) {
      throw ExecutionException("failed to restore pre-image row on rollback");
    }
  }
}

void MvccRollback(TransactionManager *txn_mgr, Transaction *txn, TableHeap &heap, std::span<const RID> rids) {
  ForEachPage(rids, [&](std::span<const idx_t> positions) {
    const auto first = rids[positions.front()];
    auto guard = heap.AcquireTablePageWriteLock(first);
    auto versions = txn_mgr->GetPageVersions(first.GetPageId(), /*create=*/false);
    std::unique_lock<std::shared_mutex> versions_lock;
    if (versions != nullptr) {
      versions_lock = std::unique_lock(versions->mutex_);
    }
    RollbackPage(txn, guard.AsMut<TablePage>(), versions.get(), rids, positions);
  });
}

}  // namespace bumblebee
