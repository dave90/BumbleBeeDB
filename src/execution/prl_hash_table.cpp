//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// prl_hash_table.cpp
//
// Identification: src/execution/prl_hash_table.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/prl_hash_table.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <new>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/helper.h"
#include "common/macros.h"
#include "type/bumble_string.h"

namespace bumblebee {

static auto NextPowerOfTwo(idx_t n) -> idx_t {
  idx_t p = 1;
  while (p < n) {
    p <<= 1;
  }
  return p;
}

static auto MakeLayout(const std::vector<LogicalType> &types) -> RowLayout {
  RowLayout layout;
  layout.Initialize(types);
  return layout;
}

auto PRLHashTable::NonNullKeyRows(DataChunk &key_chunk, SelectionVector &sel) -> idx_t {
  // Fast path — the overwhelmingly common one, and the one a 30M-row probe pays per chunk: no key
  // column holds a NULL at all, so every row qualifies and the per-row `RowIsValid` (an
  // out-of-line switch on the encoding, once per row per column) is skipped entirely.
  bool has_null = false;
  for (idx_t c = 0; c < key_chunk.ColumnCount() && !has_null; c++) {
    VectorData vdata;
    key_chunk.data_[c].Orrify(key_chunk.GetSize(), vdata);
    has_null = !vdata.validity_->AllValid();
  }
  if (!has_null) {
    for (idx_t i = 0; i < key_chunk.GetSize(); i++) {
      sel.SetIndex(i, i);
    }
    return key_chunk.GetSize();
  }

  idx_t n = 0;
  for (idx_t i = 0; i < key_chunk.GetSize(); i++) {
    bool valid = true;
    for (idx_t c = 0; c < key_chunk.ColumnCount(); c++) {
      if (!key_chunk.data_[c].RowIsValid(i)) {
        valid = false;
        break;
      }
    }
    if (valid) {
      sel.SetIndex(n++, i);
    }
  }
  return n;
}

PRLHashTable::PRLHashTable(std::vector<LogicalType> types, idx_t key_count, bool null_equal_keys,
                           idx_t initial_capacity)
    : types_(std::move(types)),
      key_count_(key_count),
      null_equal_keys_(null_equal_keys),
      layout_(MakeLayout(types_)),
      keys_equal_(layout_, key_count) {
  Resize(std::max<idx_t>(NextPowerOfTwo(initial_capacity), INITIAL_CAPACITY));
}

void PRLHashTable::Resize(idx_t new_capacity) {
  BUMBLEBEE_ASSERT((new_capacity & (new_capacity - 1)) == 0 && new_capacity > capacity_,
                   "PRLHashTable::Resize: the capacity must be a growing power of two");
  const idx_t old_capacity = capacity_;
  const auto old = std::move(directory_);
  AllocateDirectory(new_capacity);
  for (idx_t i = 0; i < old_capacity; i++) {
    const auto &entry = old[i];
    if (entry.row_ == nullptr) {
      continue;
    }
    auto bucket = join_mode_ ? JoinSlot(entry.hash_) : entry.hash_ & bitmask_;
    while (directory_[bucket].row_ != nullptr) {
      bucket = (bucket + 1) & bitmask_;
    }
    directory_[bucket] = entry;
  }
}

void PRLHashTable::AllocateDirectory(idx_t capacity) {
  static_assert(std::is_trivially_copyable_v<HTEntry>, "an all-zero HTEntry must be an empty slot");
  auto *entries = static_cast<HTEntry *>(std::calloc(capacity, sizeof(HTEntry)));
  if (entries == nullptr) {
    throw std::bad_alloc();
  }
  directory_.reset(entries);
  capacity_ = capacity;
  bitmask_ = capacity - 1;
  slot_shift_ = 64 - static_cast<idx_t>(std::countr_zero(capacity));
}

auto PRLHashTable::AllocateRow(idx_t size) -> data_ptr_t {
  if (blocks_.empty() || block_used_ + size > block_capacity_) {
    block_capacity_ = std::max<idx_t>(BLOCK_SIZE, size);
    // Not zero-filled: Scatter writes every column slot and the validity prefix of each row.
    blocks_.push_back(std::unique_ptr<data_t[]>(new data_t[block_capacity_]));
    block_bytes_ += block_capacity_;
    block_used_ = 0;
  }
  auto row = blocks_.back().get() + block_used_;
  block_used_ += size;
  return row;
}

auto PRLHashTable::AllocateJoinRow(idx_t size) -> data_ptr_t {
  auto row = AllocateRow(size + sizeof(data_ptr_t)) + sizeof(data_ptr_t);
  SetNextRow(row, nullptr);
  return row;
}

// Rows are packed, so the pointer in front of one need not be aligned.
auto PRLHashTable::NextRow(const_data_ptr_t row) -> data_ptr_t { return Load<data_ptr_t>(row - sizeof(data_ptr_t)); }

void PRLHashTable::SetNextRow(data_ptr_t row, data_ptr_t next) { Store<data_ptr_t>(next, row - sizeof(data_ptr_t)); }

auto PRLHashTable::LinkRow(hash_t hash, data_ptr_t row, idx_t bucket, idx_t end, bool &chained) -> bool {
  for (; bucket < end; bucket++) {
    auto &entry = directory_[bucket];
    if (entry.row_ == nullptr) {
      entry = HTEntry{hash, row};
      return true;
    }
    if (entry.hash_ == hash) {
      SetNextRow(row, entry.row_);  // to the front: the rest of the list is not touched
      entry.row_ = row;
      chained = true;
      return true;
    }
  }
  return false;
}

void PRLHashTable::LinkRowAnywhere(hash_t hash, data_ptr_t row) {
  bool chained = false;
  if (!LinkRow(hash, row, JoinSlot(hash), capacity_, chained)) {
    LinkRow(hash, row, 0, capacity_, chained);
  }
  if (chained) {
    has_chains_.store(true, std::memory_order_relaxed);
    lists_linked_ = true;
  }
}

void PRLHashTable::PartitionRows(idx_t partition_count, idx_t shift) {
  BUMBLEBEE_ASSERT(count_ == 0, "PartitionRows must be called on an empty table");
  BUMBLEBEE_ASSERT(partition_count > 0 && (partition_count & (partition_count - 1)) == 0,
                   "the partition count is a power of two");
  part_cursors_.assign(partition_count, PartitionCursor{});
  part_rows_.assign(partition_count, {});
  part_shift_ = shift;
}

void PRLHashTable::CapDirectory(idx_t max_capacity) {
  BUMBLEBEE_ASSERT(count_ == 0 && !part_cursors_.empty(), "CapDirectory needs an empty, row-partitioned table");
  dir_cap_ = std::max<idx_t>(NextPowerOfTwo(max_capacity), INITIAL_CAPACITY);
}

void PRLHashTable::GrowPartition(PartitionCursor &cursor, idx_t size) {
  // Blocks start small and double up to BLOCK_SIZE: a low-cardinality aggregate touches only a few
  // rows per partition and must not pay partition_count full-size blocks per task.
  constexpr idx_t FIRST_PARTITION_BLOCK = 512;
  const idx_t grown = cursor.capacity_ == 0 ? FIRST_PARTITION_BLOCK : std::min<idx_t>(BLOCK_SIZE, cursor.capacity_ * 2);
  cursor.capacity_ = std::max<idx_t>(grown, size);
  blocks_.push_back(std::unique_ptr<data_t[]>(new data_t[cursor.capacity_]));
  block_bytes_ += cursor.capacity_;
  cursor.block_ = blocks_.back().get();
  cursor.used_ = 0;
}

auto PRLHashTable::ComputeRowSizes(DataChunk &chunk) const -> std::vector<uint32_t> {
  const idx_t count = chunk.GetSize();
  std::vector<uint32_t> sizes(count, static_cast<uint32_t>(layout_.GetFixedRowWidth()));
  if (layout_.AllConstant()) {
    return sizes;
  }
  for (idx_t col_no = 0; col_no < types_.size(); col_no++) {
    if (types_[col_no].GetPhysicalType() != PhysicalType::STRING) {
      continue;
    }
    VectorData col;
    chunk.data_[col_no].Orrify(count, col);
    auto data = reinterpret_cast<const string_t *>(col.data_);
    for (idx_t i = 0; i < count; i++) {
      auto idx = col.sel_->GetIndex(i);
      if (col.validity_ == nullptr || col.validity_->RowIsValid(idx)) {
        sizes[i] += static_cast<uint32_t>(data[idx].Size());
      }
    }
  }
  return sizes;
}

void PRLHashTable::FindOrCreateGroups(Vector &hashes, DataChunk &groups, Vector &addresses,
                                      SelectionVector *new_group_sel, idx_t *new_group_count) {
  const idx_t count = groups.GetSize();
  idx_t created = 0;
  if (new_group_count != nullptr) {
    *new_group_count = 0;
  }
  if (count == 0) {
    return;
  }
  BUMBLEBEE_ASSERT(groups.ColumnCount() == types_.size(),
                   "PRLHashTable::FindOrCreateGroups: the chunk must carry every layout column");
  BUMBLEBEE_ASSERT(!directory_stale_, "PRLHashTable::FindOrCreateGroups: call BuildDirectory after Merge");

  // Keep the directory under the load factor even if every row creates a group. A capped directory
  // that would outgrow its cap is cleared instead: the rows stay (in their partitions, with their
  // hashes), only the lookup index starts over.
  const idx_t occupied = dir_cap_ != 0 ? dir_count_ : count_;
  auto over_load = [&](idx_t used) {
    return used + count >= capacity_ || static_cast<float>(used + count) / static_cast<float>(capacity_) > LOAD_FACTOR;
  };
  if (dir_cap_ != 0 && over_load(occupied) && capacity_ * 2 > dir_cap_) {
    std::fill_n(directory_.get(), capacity_, HTEntry{});
    if (static_cast<double>(dir_count_) >= APPEND_MIN_NEW * static_cast<double>(dir_lookups_)) {
      append_rows_ = APPEND_CAPACITIES * capacity_;
    }
    dir_count_ = 0;
    dir_lookups_ = 0;
  }
  while (over_load(dir_cap_ != 0 ? dir_count_ : count_)) {
    Resize(capacity_ * 2);
  }

  hashes.Normalify(count);
  auto hash_data = FlatVector::GetData<hash_t>(hashes);
  auto addr_data = FlatVector::GetData<data_ptr_t>(addresses);
  if (null_equal_keys_ && layout_.AllConstant() && keys_equal_.IsWordwise()) {
    FindOrCreateWordGroups(hash_data, groups, addr_data);
    if (new_group_sel != nullptr) {
      for (idx_t i = 0; i < created_.size(); i++) {
        new_group_sel->SetIndex(i, created_[i]);
      }
    }
    if (new_group_count != nullptr) {
      *new_group_count = created_.size();
    }
    return;
  }
  auto col_data = groups.Orrify();
  const auto sizes = ComputeRowSizes(groups);

  std::vector<idx_t> buckets(count);
  for (idx_t i = 0; i < count; i++) {
    buckets[i] = hash_data[i] & bitmask_;
  }

  SelectionVector sel;                    // identity on the first round
  SelectionVector empty_sel(count);       // rows that created a group this round
  SelectionVector compare_sel(count);     // rows whose bucket hash matched — verify the keys
  SelectionVector round_no_match(count);  // rows that move to the next bucket
  SelectionVector match_sel(count);
  SelectionVector kernel_no_match(count);

  idx_t remaining = count;
  while (remaining > 0) {
    idx_t n_new = 0;
    idx_t n_compare = 0;
    idx_t n_no_match = 0;

    constexpr idx_t PREFETCH_DIST = 32;
    for (idx_t i = 0; i < remaining; i++) {
      // The directory slot is a random cache miss for large tables; look a few rows ahead.
      if (i + PREFETCH_DIST < remaining) {
        __builtin_prefetch(&directory_[buckets[sel.GetIndex(i + PREFETCH_DIST)]], 1, 0);
      }
      const idx_t idx = sel.GetIndex(i);
      auto &entry = directory_[buckets[idx]];
      if (entry.row_ == nullptr) {
        const auto row = NewGroupRow(hash_data[idx], sizes[idx]);
        entry.hash_ = hash_data[idx];
        entry.row_ = row;
        addr_data[idx] = row;
        empty_sel.SetIndex(n_new++, idx);
        if (new_group_sel != nullptr) {
          new_group_sel->SetIndex(created, idx);
        }
        created++;
      } else if (entry.hash_ == hash_data[idx]) {
        addr_data[idx] = entry.row_;
        compare_sel.SetIndex(n_compare++, idx);
      } else {
        round_no_match.SetIndex(n_no_match++, idx);
      }
    }

    // One batched scatter materializes every group created this round.
    RowOperations::Scatter(groups, layout_, addresses, empty_sel, n_new);

    // Verify the hash-equal rows against their group's key prefix; failures probe the next bucket.
    idx_t kernel_failures = 0;
    RowOperations::Match(groups, col_data.get(), layout_, key_count_, addresses, compare_sel, compare_sel, n_compare,
                         match_sel, kernel_no_match, kernel_failures, null_equal_keys_);
    for (idx_t j = 0; j < kernel_failures; j++) {
      round_no_match.SetIndex(n_no_match++, compare_sel.GetIndex(kernel_no_match.GetIndex(j)));
    }

    for (idx_t j = 0; j < n_no_match; j++) {
      const idx_t idx = round_no_match.GetIndex(j);
      buckets[idx] = (buckets[idx] + 1) & bitmask_;
    }
    sel.Initialize(round_no_match);
    remaining = n_no_match;
  }

  if (new_group_count != nullptr) {
    *new_group_count = created;
  }
}

void PRLHashTable::FindOrCreateWordGroups(const hash_t *hashes, DataChunk &groups, data_ptr_t *addresses) {
  const idx_t count = groups.GetSize();
  const idx_t words = keys_equal_.KeyWords();
  key_words_.resize(std::max<idx_t>(key_words_.size(), count * words));
  keys_equal_.BuildKeyWords(groups, count, key_words_.data());
  created_.clear();

  // An aggregate starts every group with the same payload: take it from a row built once per call.
  bool same_payload = true;
  for (idx_t c = key_count_; c < types_.size(); c++) {
    same_payload = same_payload && groups.data_[c].GetVectorType() == VectorType::CONSTANT_VECTOR;
  }
  new_row_.assign(layout_.GetFixedRowWidth() / sizeof(uint64_t), 0);
  SelectionVector identity;
  if (same_payload && types_.size() > key_count_) {
    auto *row = reinterpret_cast<data_ptr_t>(new_row_.data());
    Vector rows{LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(&row)};
    RowOperations::Scatter(groups, layout_, rows, identity, 1);
    for (idx_t w = 0; w < words; w++) {
      new_row_[w] &= ~keys_equal_.KeyMask(w);
    }
  }

  const bool appending = append_rows_ > 0;
  append_rows_ -= std::min(append_rows_, count);
  if (appending && ++appended_batches_ % APPEND_SAMPLE != 0) {
    const idx_t indexed = dir_count_;
    AppendWordGroups(hashes, count, addresses);
    dir_count_ = indexed;  // these rows are not in the directory
  } else {
    dir_lookups_ += count;
    if (words == 1) {
      ProbeWordGroups<1>(hashes, count, addresses);
    } else if (words == 2) {
      ProbeWordGroups<2>(hashes, count, addresses);
    } else {
      ProbeWordGroups<0>(hashes, count, addresses);
    }
    if (appending && static_cast<double>(created_.size()) < APPEND_MIN_NEW * static_cast<double>(count)) {
      append_rows_ = 0;  // keys have started to repeat: a row that is not looked up is likely a duplicate
    }
  }

  if (!same_payload) {
    // Write all the columns, then the key again: a NULL key's slot must hold zeros.
    Vector rows{LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(addresses)};
    SelectionVector sel(created_.data());
    RowOperations::Scatter(groups, layout_, rows, sel, created_.size());
    for (const auto i : created_) {
      for (idx_t w = 0; w < words; w++) {
        auto *word = addresses[i] + w * sizeof(uint64_t);
        Store<uint64_t>((Load<uint64_t>(word) & ~keys_equal_.KeyMask(w)) | key_words_[i * words + w], word);
      }
    }
  }
}

template <idx_t WORDS>
void PRLHashTable::ProbeWordGroups(const hash_t *hashes, idx_t count, data_ptr_t *addresses) {
  // Slot and group row are random cache misses in a large table: fetch the slot well ahead, and the row it
  // names a little later, when the slot has arrived.
  static constexpr idx_t SLOT_DISTANCE = 32;
  static constexpr idx_t ROW_DISTANCE = 12;
  const idx_t words = WORDS == 0 ? keys_equal_.KeyWords() : WORDS;
  const idx_t row_words = new_row_.size();
  const hash_t mask = bitmask_;
  auto *directory = directory_.get();
  const auto *key = key_words_.data();
  for (idx_t i = 0; i < count; i++, key += words) {
    if (i + SLOT_DISTANCE < count) {
      __builtin_prefetch(directory + (hashes[i + SLOT_DISTANCE] & mask), 1);
      __builtin_prefetch(directory[hashes[i + ROW_DISTANCE] & mask].row_);
    }
    const hash_t hash = hashes[i];
    idx_t slot = hash & mask;
    while (true) {
      auto &entry = directory[slot];
      if (entry.row_ == nullptr) {
        auto *row = NewGroupRow(hash, row_words * sizeof(uint64_t));
        for (idx_t w = 0; w < row_words; w++) {
          Store<uint64_t>(w < words ? new_row_[w] | key[w] : new_row_[w], row + w * sizeof(uint64_t));
        }
        entry = HTEntry{hash, row};
        addresses[i] = row;
        created_.push_back(static_cast<sel_t>(i));
        break;
      }
      if (entry.hash_ == hash && keys_equal_.WordsEqual<WORDS>(entry.row_, reinterpret_cast<const_data_ptr_t>(key))) {
        addresses[i] = entry.row_;
        break;
      }
      slot = (slot + 1) & mask;
    }
  }
}

void PRLHashTable::AppendWordGroups(const hash_t *hashes, idx_t count, data_ptr_t *addresses) {
  const idx_t words = keys_equal_.KeyWords();
  const idx_t row_words = new_row_.size();
  const auto *key = key_words_.data();
  for (idx_t i = 0; i < count; i++, key += words) {
    auto *row = NewGroupRow(hashes[i], row_words * sizeof(uint64_t));
    for (idx_t w = 0; w < row_words; w++) {
      Store<uint64_t>(w < words ? new_row_[w] | key[w] : new_row_[w], row + w * sizeof(uint64_t));
    }
    addresses[i] = row;
    created_.push_back(static_cast<sel_t>(i));
  }
}

auto PRLHashTable::AdoptRows(const HTEntry *rows, idx_t count, data_ptr_t *duplicates, data_ptr_t *groups) -> idx_t {
  BUMBLEBEE_ASSERT(null_equal_keys_ && part_cursors_.empty(), "PRLHashTable::AdoptRows: not a merge table");
  while (count_ + count >= capacity_ ||
         static_cast<float>(count_ + count) / static_cast<float>(capacity_) > LOAD_FACTOR) {
    Resize(capacity_ * 2);
  }
  // A block at a time, in three passes, so that the cache misses of a whole block overlap: prefetch the
  // slots, find each row's slot (and prefetch the group row it names), compare the keys.
  static constexpr idx_t BLOCK = 32;
  std::array<idx_t, BLOCK> slots;
  std::array<idx_t, BLOCK> pending;
  auto *directory = directory_.get();
  idx_t found = 0;
  for (idx_t base = 0; base < count; base += BLOCK) {
    const idx_t n = std::min<idx_t>(BLOCK, count - base);
    for (idx_t i = 0; i < n; i++) {
      slots[i] = rows[base + i].hash_ & bitmask_;
      __builtin_prefetch(directory + slots[i], 1);
    }
    // Stops at a slot with the row's hash, or takes the empty one. Returns false when it took one.
    const auto probe = [&](idx_t i) -> bool {
      const hash_t hash = rows[base + i].hash_;
      idx_t slot = slots[i];
      while (directory[slot].row_ != nullptr && directory[slot].hash_ != hash) {
        slot = (slot + 1) & bitmask_;
      }
      slots[i] = slot;
      if (directory[slot].row_ != nullptr) {
        return true;
      }
      directory[slot] = rows[base + i];
      row_addrs_.push_back(rows[base + i].row_);
      count_++;
      return false;
    };
    idx_t n_pending = 0;
    for (idx_t i = 0; i < n; i++) {
      if (probe(i)) {
        __builtin_prefetch(directory[slots[i]].row_, 1);
        pending[n_pending++] = i;
      }
    }
    for (idx_t k = 0; k < n_pending; k++) {
      const idx_t i = pending[k];
      do {
        if (auto *group = directory[slots[i]].row_; keys_equal_(group, rows[base + i].row_)) {
          duplicates[found] = rows[base + i].row_;
          groups[found] = group;
          found++;
          break;
        }
        slots[i] = (slots[i] + 1) & bitmask_;  // another key with the same hash: look further
      } while (probe(i));
    }
  }
  return found;
}

void PRLHashTable::Append(Vector &hashes, DataChunk &rows, const SelectionVector &sel, idx_t count) {
  if (count == 0) {
    return;
  }
  BUMBLEBEE_ASSERT(rows.ColumnCount() == types_.size(),
                   "PRLHashTable::Append: the chunk must carry every layout column");
  BUMBLEBEE_ASSERT(!directory_stale_, "PRLHashTable::Append: call BuildDirectory after Merge/AppendUnbuilt");
  join_mode_ = true;
  while (count_ + count >= capacity_ ||
         static_cast<float>(count_ + count) / static_cast<float>(capacity_) > LOAD_FACTOR) {
    Resize(capacity_ * 2);
  }

  hashes.Normalify(rows.GetSize());
  auto hash_data = FlatVector::GetData<hash_t>(hashes);
  const auto sizes = ComputeRowSizes(rows);

  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, rows.GetSize()};
  auto addr_data = FlatVector::GetData<data_ptr_t>(addresses);

  for (idx_t k = 0; k < count; k++) {
    const idx_t idx = sel.GetIndex(k);
    const hash_t h = hash_data[idx];
    auto row = AllocateJoinRow(sizes[idx]);
    LinkRowAnywhere(h, row);
    addr_data[idx] = row;
    AddJoinRow(h, row);
    count_++;
  }
  RowOperations::Scatter(rows, layout_, addresses, sel, count);
}

void PRLHashTable::AppendUnbuilt(Vector &hashes, DataChunk &rows, const SelectionVector &sel, idx_t count) {
  if (count == 0) {
    return;
  }
  BUMBLEBEE_ASSERT(rows.ColumnCount() == types_.size(),
                   "PRLHashTable::AppendUnbuilt: the chunk must carry every layout column");
  hashes.Normalify(rows.GetSize());
  auto hash_data = FlatVector::GetData<hash_t>(hashes);
  const auto sizes = ComputeRowSizes(rows);

  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, rows.GetSize()};
  auto addr_data = FlatVector::GetData<data_ptr_t>(addresses);

  for (idx_t k = 0; k < count; k++) {
    const idx_t idx = sel.GetIndex(k);
    auto row = AllocateJoinRow(sizes[idx]);
    addr_data[idx] = row;
    AddJoinRow(hash_data[idx], row);
    count_++;
  }
  RowOperations::Scatter(rows, layout_, addresses, sel, count);
  directory_stale_ = true;
  join_mode_ = true;
}

void PRLHashTable::Merge(PRLHashTable &other) {
  BUMBLEBEE_ASSERT(types_ == other.types_ && key_count_ == other.key_count_,
                   "PRLHashTable::Merge: the tables must share one layout");
  BUMBLEBEE_ASSERT(row_addrs_.empty() && other.row_addrs_.empty(), "PRLHashTable::Merge: a join-mode operation");
  if (other.count_ == 0) {
    return;
  }
  // Steal the blocks and the (address, hash) pairs: rows never move, so the addresses stay valid.
  for (auto &block : other.blocks_) {
    blocks_.push_back(std::move(block));
  }
  for (idx_t p = 0; p < JOIN_PARTITIONS; p++) {
    auto &into = merged_rows_[p];
    if (!other.join_rows_[p].empty()) {
      into.push_back(std::move(other.join_rows_[p]));
    }
    std::move(other.merged_rows_[p].begin(), other.merged_rows_[p].end(), std::back_inserter(into));
    other.join_rows_[p].clear();
    other.merged_rows_[p].clear();
  }
  count_ += other.count_;
  block_bytes_ += other.block_bytes_;
  directory_stale_ = true;
  join_mode_ = true;
  lists_linked_ |= other.lists_linked_;
  // The bump cursor described OUR old last block, but the last block is now one of `other`'s (with
  // its own fill level) — force the next AllocateRow to open a fresh block instead of clobbering it.
  block_used_ = 0;
  block_capacity_ = 0;

  other.blocks_.clear();
  other.count_ = 0;
  other.lists_linked_ = false;
  other.block_bytes_ = 0;
  other.block_used_ = 0;
  other.block_capacity_ = 0;
}

auto PRLHashTable::JoinRows() const -> std::vector<const std::vector<HTEntry> *> {
  std::vector<const std::vector<HTEntry> *> lists;
  for (idx_t p = 0; p < JOIN_PARTITIONS; p++) {
    for (const auto &rows : merged_rows_[p]) {
      lists.push_back(&rows);
    }
    if (!join_rows_[p].empty()) {
      lists.push_back(&join_rows_[p]);
    }
  }
  return lists;
}

void PRLHashTable::BuildDirectory() {
  BeginDirectoryBuild();
  BuildDirectoryPartitions();
}

void PRLHashTable::BeginDirectoryBuild() {
  // Sized once from the final count: at most half of the slots are used.
  directory_.reset();
  AllocateDirectory(std::max<idx_t>(INITIAL_CAPACITY, NextPowerOfTwo(count_ * 2)));
  if (lists_linked_) {
    for (const auto *rows : JoinRows()) {
      for (const auto &entry : *rows) {
        SetNextRow(entry.row_, nullptr);
      }
    }
  }
  has_chains_.store(false, std::memory_order_relaxed);
  lists_linked_ = true;
  join_mode_ = true;
  next_partition_.store(0, std::memory_order_relaxed);
  partitions_done_.store(0, std::memory_order_relaxed);
  overflow_rows_.clear();
  building_directory_ = true;
}

void PRLHashTable::BuildDirectoryPartitions() {
  constexpr idx_t PREFETCH_DIST = 16;
  const idx_t range = capacity_ >> JOIN_PARTITION_BITS;
  std::vector<HTEntry> overflow;
  while (true) {
    const idx_t p = next_partition_.fetch_add(1, std::memory_order_relaxed);
    if (p >= JOIN_PARTITIONS) {
      return;
    }
    const idx_t end = (p + 1) * range;
    bool chained = false;
    const auto link = [&](const std::vector<HTEntry> &rows) {
      for (idx_t i = 0; i < rows.size(); i++) {
        if (i + PREFETCH_DIST < rows.size()) {
          __builtin_prefetch(&directory_[JoinSlot(rows[i + PREFETCH_DIST].hash_)], 1);
        }
        if (!LinkRow(rows[i].hash_, rows[i].row_, JoinSlot(rows[i].hash_), end, chained)) {
          overflow.push_back(rows[i]);
        }
      }
    };
    for (const auto &rows : merged_rows_[p]) {
      link(rows);
    }
    link(join_rows_[p]);
    if (chained) {
      has_chains_.store(true, std::memory_order_relaxed);
    }
    if (!overflow.empty()) {
      std::lock_guard lock(overflow_mutex_);
      overflow_rows_.insert(overflow_rows_.end(), overflow.begin(), overflow.end());
      overflow.clear();
    }
    if (partitions_done_.fetch_add(1, std::memory_order_acq_rel) + 1 == JOIN_PARTITIONS) {
      break;
    }
  }
  // The last one done. An overflowing row found every slot from its own to the end of its range taken, and
  // a slot is never freed: placing it further on now is what linear probing would have done.
  for (const auto &entry : overflow_rows_) {
    LinkRowAnywhere(entry.hash_, entry.row_);
  }
  building_directory_ = false;
  directory_stale_ = false;
}

PRLHashTable::ProbeState::ProbeState()
    : cand_addr_(STANDARD_VECTOR_SIZE),
      cand_row_(STANDARD_VECTOR_SIZE),
      cand_rows_vec_(LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(cand_addr_.data())),
      cand_col_sel_(cand_row_.data()),
      match_sel_(STANDARD_VECTOR_SIZE),
      no_match_sel_(STANDARD_VECTOR_SIZE),
      active_row_(STANDARD_VECTOR_SIZE),
      active_addr_(STANDARD_VECTOR_SIZE),
      first_addr_(STANDARD_VECTOR_SIZE),
      first_row_(STANDARD_VECTOR_SIZE) {}

void PRLHashTable::Probe(Vector &hashes, DataChunk &keys, const SelectionVector &sel, idx_t count,
                         std::vector<data_ptr_t> &out_addrs, std::vector<sel_t> &out_rows,
                         std::vector<uint8_t> *matched) {
  ProbeState state;
  std::vector<data_ptr_t> addrs(STANDARD_VECTOR_SIZE);
  std::vector<sel_t> rows(STANDARD_VECTOR_SIZE);
  BeginProbe(state, hashes, keys, sel, count);
  while (const idx_t n = NextMatches(state, keys, addrs.data(), rows.data())) {
    out_addrs.insert(out_addrs.end(), addrs.begin(), addrs.begin() + static_cast<std::ptrdiff_t>(n));
    out_rows.insert(out_rows.end(), rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(n));
    if (matched != nullptr) {
      for (idx_t i = 0; i < n; i++) {
        (*matched)[rows[i]] = 1;
      }
    }
  }
}

void PRLHashTable::BeginProbe(ProbeState &state, Vector &hashes, DataChunk &keys, const SelectionVector &sel,
                              idx_t count) const {
  BUMBLEBEE_ASSERT(!directory_stale_, "PRLHashTable::BeginProbe: call BuildDirectory after Merge/AppendUnbuilt");
  BUMBLEBEE_ASSERT(count <= STANDARD_VECTOR_SIZE, "PRLHashTable::BeginProbe: at most a vector of probe rows");
  state.active_count_ = 0;
  state.position_ = 0;
  state.kept_ = 0;
  if (count == 0 || count_ == 0) {
    return;
  }
  hashes.Normalify(keys.GetSize());
  const auto *hash_data = FlatVector::GetData<hash_t>(hashes);
  state.key_data_ = keys.Orrify();

  // Two passes over a small block of probe rows: the first computes each row's bucket and issues a
  // prefetch, the second looks for the hash. Bucket addresses are essentially random, so a directory
  // that outgrows the cache would otherwise stall on every single row; splitting the passes lets the
  // loads of a whole block be in flight at once. The build row found is prefetched too: the caller's
  // next step is to compare its key.
  static constexpr idx_t PREFETCH_BLOCK = 32;
  const auto *dir = directory_.get();
  const hash_t mask = bitmask_;
  const sel_t *sel_data = sel.GetData();
  auto *active_addr = state.active_addr_.data();
  auto *active_row = state.active_row_.data();
  std::array<hash_t, PREFETCH_BLOCK> block_hash{};
  std::array<idx_t, PREFETCH_BLOCK> block_slot{};
  std::array<sel_t, PREFETCH_BLOCK> block_row{};
  idx_t active = 0;

  for (idx_t base = 0; base < count; base += PREFETCH_BLOCK) {
    const idx_t n_block = std::min<idx_t>(PREFETCH_BLOCK, count - base);
    for (idx_t j = 0; j < n_block; j++) {
      const idx_t idx = sel_data != nullptr ? sel_data[base + j] : base + j;
      block_row[j] = static_cast<sel_t>(idx);
      block_hash[j] = hash_data[idx];
      block_slot[j] = JoinSlot(block_hash[j]);
      __builtin_prefetch(dir + block_slot[j]);
    }
    for (idx_t j = 0; j < n_block; j++) {
      const hash_t h = block_hash[j];
      idx_t bucket = block_slot[j];
      while (dir[bucket].row_ != nullptr && dir[bucket].hash_ != h) {
        bucket = (bucket + 1) & mask;
      }
      if (dir[bucket].row_ != nullptr) {
        __builtin_prefetch(dir[bucket].row_ - sizeof(data_ptr_t));
        active_addr[active] = dir[bucket].row_;
        active_row[active] = block_row[j];
        active++;
      }
    }
  }
  state.active_count_ = active;
}

auto PRLHashTable::NextMatches(ProbeState &state, DataChunk &keys, data_ptr_t *out_addrs, sel_t *out_rows) const
    -> idx_t {
  const bool has_chains = has_chains_.load(std::memory_order_relaxed);
  auto *active_addr = state.active_addr_.data();
  auto *active_row = state.active_row_.data();
  auto *cand_addr = state.cand_addr_.data();
  auto *cand_row = state.cand_row_.data();
  while (true) {
    // Take the build row every active probe row looks at, and move those rows on to the next one. When
    // few are left (one probe row with a long list, say) several rounds fill the batch.
    idx_t n_cand = 0;
    while (n_cand < STANDARD_VECTOR_SIZE && state.active_count_ > 0) {
      const idx_t n = std::min<idx_t>(STANDARD_VECTOR_SIZE - n_cand, state.active_count_ - state.position_);
      for (idx_t i = 0; i < n; i++) {
        const auto addr = active_addr[state.position_];
        const auto row = active_row[state.position_];
        state.position_++;
        cand_addr[n_cand] = addr;
        cand_row[n_cand] = row;
        n_cand++;
        if (!has_chains) {
          continue;
        }
        if (const auto next = NextRow(addr); next != nullptr) {
          __builtin_prefetch(next - sizeof(data_ptr_t));
          active_addr[state.kept_] = next;  // kept_ <= position_: never overwrites an unread one
          active_row[state.kept_] = row;
          state.kept_++;
        }
      }
      if (state.position_ == state.active_count_) {
        state.active_count_ = state.kept_;
        state.position_ = 0;
        state.kept_ = 0;
      }
    }
    if (n_cand == 0) {
      return 0;
    }
    idx_t failures = 0;
    const idx_t n = RowOperations::Match(keys, state.key_data_.get(), layout_, key_count_, state.cand_rows_vec_,
                                         state.identity_, state.cand_col_sel_, n_cand, state.match_sel_,
                                         state.no_match_sel_, failures, null_equal_keys_);
    for (idx_t j = 0; j < n; j++) {
      const idx_t pos = state.match_sel_.GetIndex(j);
      out_addrs[j] = cand_addr[pos];
      out_rows[j] = cand_row[pos];
    }
    if (n > 0) {
      return n;
    }
  }
}

auto PRLHashTable::FirstMatches(ProbeState &state, DataChunk &keys, data_ptr_t *out_addrs, sel_t *out_rows) const
    -> idx_t {
  const bool has_chains = has_chains_.load(std::memory_order_relaxed);
  auto *cand_addr = state.cand_addr_.data();
  auto *cand_row = state.cand_row_.data();
  idx_t found = 0;
  while (state.active_count_ > 0) {
    const idx_t n_cand = state.active_count_;
    std::copy_n(state.active_addr_.data(), n_cand, cand_addr);
    std::copy_n(state.active_row_.data(), n_cand, cand_row);
    state.active_count_ = 0;
    idx_t failures = 0;
    const idx_t n = RowOperations::Match(keys, state.key_data_.get(), layout_, key_count_, state.cand_rows_vec_,
                                         state.identity_, state.cand_col_sel_, n_cand, state.match_sel_,
                                         state.no_match_sel_, failures, null_equal_keys_);
    for (idx_t j = 0; j < n; j++) {
      const idx_t pos = state.match_sel_.GetIndex(j);
      out_addrs[found] = cand_addr[pos];
      out_rows[found] = cand_row[pos];
      found++;
    }
    if (!has_chains) {
      break;
    }
    // Same hash, other key: only these rows look further.
    for (idx_t j = 0; j < failures; j++) {
      const idx_t pos = state.no_match_sel_.GetIndex(j);
      if (const auto next = NextRow(cand_addr[pos]); next != nullptr) {
        state.active_addr_[state.active_count_] = next;
        state.active_row_[state.active_count_] = cand_row[pos];
        state.active_count_++;
      }
    }
  }
  return found;
}

void PRLHashTable::ResumeProbe(ProbeState &state, DataChunk &keys, sel_t row, data_ptr_t addr) const {
  state.key_data_ = keys.Orrify();
  state.active_addr_[0] = addr;
  state.active_row_[0] = row;
  state.active_count_ = 1;
  state.position_ = 0;
  state.kept_ = 0;
}

void PRLHashTable::MarkMatched(ProbeState &state, DataChunk &keys, std::vector<uint8_t> &matched) const {
  const idx_t n = FirstMatches(state, keys, state.first_addr_.data(), state.first_row_.data());
  for (idx_t i = 0; i < n; i++) {
    matched[state.first_row_[i]] = 1;
  }
}

auto PRLHashTable::Scan(idx_t offset, DataChunk &result, bool copy_strings) -> idx_t {
  if (offset >= count_) {
    result.SetCardinality(0);
    return 0;
  }
  const idx_t n = std::min<idx_t>(STANDARD_VECTOR_SIZE, count_ - offset);
  BUMBLEBEE_ENSURE(part_cursors_.empty(), "PRLHashTable::Scan: a row-partitioned table is read per partition");
  // row_addrs_ is contiguous, so the scan window doubles as the gather's pointer vector.
  Vector rows{LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(row_addrs_.data() + offset)};
  for (idx_t c = 0; c < result.ColumnCount(); c++) {
    RowOperations::FullScanColumn(layout_, rows, result.data_[c], n, c, copy_strings);
  }
  result.SetCardinality(n);
  return n;
}

}  // namespace bumblebee
