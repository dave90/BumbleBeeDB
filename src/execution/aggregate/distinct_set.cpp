//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// distinct_set.cpp
//
// Identification: src/execution/aggregate/distinct_set.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/aggregate/distinct_set.h"

#include <algorithm>
#include <utility>

#include "common/exception.h"
#include "concurrency/transaction.h"
#include "execution/expressions/column_value_expression.h"
#include "storage/row/row_operations.h"

namespace bumblebee {

/** @return True when both arguments are the same input column (anything else counts as different). */
static auto SameColumn(const AbstractExpressionRef &a, const AbstractExpressionRef &b) -> bool {
  const auto *left = dynamic_cast<const ColumnValueExpression *>(a.get());
  const auto *right = dynamic_cast<const ColumnValueExpression *>(b.get());
  return left != nullptr && right != nullptr && left->GetTupleIdx() == right->GetTupleIdx() &&
         left->GetColIdx() == right->GetColIdx();
}

auto PlanDistinctSets(const std::vector<AbstractExpressionRef> &aggregates, const std::vector<bool> &distinct)
    -> std::vector<DistinctSetSpec> {
  std::vector<DistinctSetSpec> sets;
  for (idx_t a = 0; a < aggregates.size(); a++) {
    if (!distinct[a]) {
      continue;
    }
    auto it = std::find_if(sets.begin(), sets.end(), [&](const DistinctSetSpec &set) {
      return SameColumn(aggregates[set.arg_idx_], aggregates[a]);
    });
    if (it == sets.end()) {
      sets.push_back({a, {a}});
    } else {
      it->agg_idxs_.push_back(a);
    }
  }
  return sets;
}

DistinctTable::DistinctTable(const std::vector<LogicalType> &key_types, idx_t initial_capacity, QueryMemoryManager &mem)
    : ht_(key_types, key_types.size(), /*null_equal_keys=*/true, initial_capacity), mem_(mem) {}

void DistinctTable::ReserveGrowth() {
  const idx_t bytes = ht_.AllocatedBytes();
  if (bytes <= reserved_) {
    return;
  }
  if (!mem_.TryReserve(bytes - reserved_)) {
    // No culprit: there is no out-of-core aggregate to retry with, so the query fails right away.
    throw MemoryLimitException(nullptr);
  }
  reserved_ = bytes;
}

LocalDistinctSet::LocalDistinctSet(const std::vector<LogicalType> &key_types, idx_t directory_cap,
                                   QueryMemoryManager &mem)
    : table_(std::make_shared<DistinctTable>(key_types, PRLHashTable::INITIAL_CAPACITY, mem)) {
  table_->ht_.PartitionRows(kMergePartitions, kPartitionShift);
  table_->ht_.CapDirectory(directory_cap);
  keys_.InitializeEmpty(key_types);
}

void LocalDistinctSet::Insert(DataChunk *groups, Vector &arg, idx_t count) {
  const idx_t num_groups = keys_.ColumnCount() - 1;
  for (idx_t g = 0; g < num_groups; g++) {
    keys_.data_[g].Reference(groups->data_[g]);
  }
  keys_.data_[num_groups].Reference(arg);
  keys_.SetCardinality(count);

  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, count};
  keys_.Hash(hashes);
  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, count};
  table_->ht_.FindOrCreateGroups(hashes, keys_, addresses);
  table_->ReserveGrowth();
}

void DistinctSet::Publish(LocalDistinctSet &local) {
  auto table = std::move(local.table_);
  if (table == nullptr || table->ht_.Count() == 0) {
    return;
  }
  for (idx_t p = 0; p < kMergePartitions; p++) {
    auto &rows = table->ht_.PartitionRowsOf(p);
    if (rows.addrs_.empty()) {
      continue;
    }
    auto &partition = partitions_[p];
    std::lock_guard lock(partition.mu_);
    partition.slices_.push_back({table, std::move(rows)});
  }
}

auto DistinctSet::PartitionRowCount(const Partition &partition) -> idx_t {
  idx_t rows = 0;
  for (const auto &slice : partition.slices_) {
    rows += slice.rows_.addrs_.size();
  }
  return rows;
}

auto DistinctSet::RowCount() const -> idx_t {
  idx_t rows = 0;
  for (const auto &partition : partitions_) {
    rows += PartitionRowCount(partition);
  }
  return rows;
}

void DistinctSet::Deduplicate(ClientContext &context, const std::vector<Partition *> &partitions, idx_t row_count,
                              const std::function<void(DataChunk &)> &fold) const {
  // Sized once: the published rows bound the distinct ones.
  idx_t capacity = PRLHashTable::INITIAL_CAPACITY;
  while (static_cast<double>(capacity) * PRLHashTable::LOAD_FACTOR <= static_cast<double>(row_count)) {
    capacity <<= 1;
  }
  DistinctTable table(key_types_, capacity, context.mem_);
  table.ReserveGrowth();

  DataChunk keys;
  keys.Initialize(key_types_);
  DataChunk distinct;
  distinct.InitializeEmpty(key_types_);
  Vector rows{LogicalType{LogicalTypeId::UBIGINT}, STANDARD_VECTOR_SIZE};
  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, STANDARD_VECTOR_SIZE};
  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, STANDARD_VECTOR_SIZE};
  auto *row_buf = FlatVector::GetData<data_ptr_t>(rows);
  auto *hash_buf = FlatVector::GetData<hash_t>(hashes);
  SelectionVector new_sel(STANDARD_VECTOR_SIZE);

  idx_t fill = 0;
  const auto flush = [&]() {
    if (fill == 0) {
      return;
    }
    keys.Reset();
    for (idx_t c = 0; c < key_types_.size(); c++) {
      RowOperations::FullScanColumn(table.ht_.GetLayout(), rows, keys.data_[c], fill, c, /*copy_strings=*/false);
    }
    keys.SetCardinality(fill);
    idx_t new_count = 0;
    table.ht_.FindOrCreateGroups(hashes, keys, addresses, &new_sel, &new_count);
    table.ReserveGrowth();
    fill = 0;
    if (new_count > 0) {
      distinct.Slice(keys, new_sel, new_count);
      distinct.SetCardinality(new_count);
      fold(distinct);
    }
  };

  // Batches are filled across slices: every sink table has the same row layout, and a slice is often
  // much smaller than a vector. The slices stay alive until the last batch that reads them is done.
  for (auto *partition : partitions) {
    for (const auto &slice : partition->slices_) {
      const auto &addrs = slice.rows_.addrs_;
      for (idx_t start = 0; start < addrs.size();) {
        const idx_t take = std::min<idx_t>(STANDARD_VECTOR_SIZE - fill, addrs.size() - start);
        std::copy_n(addrs.data() + start, take, row_buf + fill);
        std::copy_n(slice.rows_.hashes_.data() + start, take, hash_buf + fill);
        fill += take;
        start += take;
        if (fill == STANDARD_VECTOR_SIZE) {
          flush();
        }
      }
    }
  }
  flush();
}

void DistinctSet::ForEachDistinct(ClientContext &context, const std::function<void(DataChunk &)> &fold) {
  while (true) {
    if (context.txn_ != nullptr) {
      context.txn_->ThrowIfCancellationRequested();
    }
    std::vector<Partition *> claimed;
    idx_t claimed_rows = 0;
    while (claimed_rows < kMinMergeRowsPerTask) {
      const idx_t p = next_partition_.fetch_add(1, std::memory_order_relaxed);
      if (p >= kMergePartitions) {
        break;
      }
      if (!partitions_[p].slices_.empty()) {
        claimed.push_back(&partitions_[p]);
        claimed_rows += PartitionRowCount(partitions_[p]);
      }
    }
    if (claimed.empty()) {
      return;
    }
    Deduplicate(context, claimed, claimed_rows, fold);
    for (auto *partition : claimed) {
      partition->slices_ = {};
    }
  }
}

auto DistinctFinalizeTasks(const std::vector<std::unique_ptr<DistinctSet>> &sets) -> idx_t {
  idx_t rows = 0;
  for (const auto &set : sets) {
    rows += set->RowCount();
  }
  return 1 + rows / kMinMergeRowsPerTask;
}

}  // namespace bumblebee
