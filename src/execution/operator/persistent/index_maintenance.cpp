//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// index_maintenance.cpp
//
// Identification: src/execution/operator/persistent/index_maintenance.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/persistent/index_maintenance.h"

#include <cstring>
#include <numeric>
#include <optional>
#include <span>
#include <vector>

#include "common/exception.h"
#include "concurrency/transaction.h"
#include "fmt/format.h"
#include "storage/index/index.h"
#include "storage/index/secondary_index_entries.h"
#include "storage/mvcc/mvcc.h"
#include "storage/row/row_operations.h"
#include "storage/table/table_heap.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

/** A chunk's packed key bytes plus the stride and inlined width the index reads them at. */
struct GatheredKeys {
  std::vector<data_t> bytes;  // count * stride, zero-padded
  size_t stride;
  uint32_t width;

  auto KeyAt(idx_t row) -> data_ptr_t { return bytes.data() + row * stride; }
};

/** @brief Gather every row's key bytes with the same `ScatterKeys` recipe `CreateIndex` uses. */
static auto GatherKeys(IndexInfo &idx_info, DataChunk &chunk) -> GatheredKeys {
  auto *index = idx_info.index_.get();
  const auto &key_schema = idx_info.key_schema_;
  const auto &key_attrs = index->GetMetadata()->GetKeyAttrs();

  std::vector<idx_t> dst_offsets;
  std::vector<PhysicalType> key_types;
  dst_offsets.reserve(key_attrs.size());
  key_types.reserve(key_attrs.size());
  for (uint32_t k = 0; k < key_attrs.size(); k++) {
    dst_offsets.push_back(key_schema.GetColumn(k).GetOffset());
    key_types.push_back(key_schema.GetColumn(k).GetType().GetPhysicalType());
  }

  GatheredKeys out;
  out.stride = index->GetKeySize();
  out.width = key_schema.GetInlinedStorageSize();
  const idx_t count = chunk.GetSize();
  out.bytes.assign(count * out.stride, 0);
  RowOperations::ScatterKeys(chunk, key_attrs, dst_offsets, key_types, out.bytes.data(), out.stride, count);
  return out;
}

auto FindPrimaryKeyIndex(Catalog &catalog, const TableInfo &info) -> std::shared_ptr<IndexInfo> {
  for (auto &idx : catalog.GetTableIndexes(info.name_)) {
    if (!idx->IsSecondary() && idx->index_->GetMetadata()->GetKeyAttrs() == info.pk_attrs_) {
      return idx;
    }
  }
  return NULL_INDEX_INFO;
}

auto InsertTableChunk(Catalog &catalog, TransactionManager *txn_mgr, Transaction *txn, TableInfo &table,
                      DataChunk &chunk) -> idx_t {
  const idx_t count = chunk.GetSize();
  if (count == 0) {
    return 0;
  }
  if (table.storage_ == nullptr || table.storage_->GetFormat() != StorageFormat::ROW) {
    throw ExecutionException(fmt::format("Insert: table '{}' is not a row-format heap", table.name_));
  }
  auto &heap = static_cast<TableHeap &>(*table.storage_);

  DataChunk widened;
  DataChunk *to_insert = &chunk;
  if (table.auto_id_) {
    const int64_t start = table.next_id_.fetch_add(static_cast<int64_t>(count));
    std::vector<LogicalType> types;
    types.reserve(table.schema_.GetColumnCount());
    for (const auto &column : table.schema_.GetColumns()) {
      types.push_back(column.GetType());
    }
    // Only the ids need memory of their own; the other columns reference the caller's.
    widened.InitializeEmpty(types);
    Vector ids(types[0], count);
    VectorOperations::GenerateSequence(ids, count, start, /*increment=*/1);
    widened.data_[0].Reference(ids);
    for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
      widened.data_[column + 1].Reference(chunk.data_[column]);
    }
    widened.SetCardinality(count);
    to_insert = &widened;
  }

  Vector rids{LogicalType{LogicalTypeId::BIGINT}};
  auto primary_key = FindPrimaryKeyIndex(catalog, table);
  if (primary_key != nullptr) {
    InsertOrRevive(txn_mgr, txn, table.oid_, heap, *primary_key, *to_insert, rids,
                   /*keys_are_fresh=*/table.auto_id_);
  } else {
    MvccInsert(txn_mgr, txn, table.oid_, heap, *to_insert, rids);
  }
  InsertSecondaryEntries(catalog, table, *to_insert, rids);
  return count;
}

void InsertSecondaryEntries(Catalog &catalog, const TableInfo &table, DataChunk &chunk, Vector &rids) {
  for (auto &index : catalog.GetTableIndexes(table.name_)) {
    if (index->IsSecondary()) {
      SecondaryIndexEntries entries(*index, index->index_->GetMetadata()->GetKeyAttrs());
      entries.Add(chunk, FlatVector::GetData<int64_t>(rids));
      entries.Insert();
    }
  }
}

void InsertOrRevive(TransactionManager *txn_mgr, Transaction *txn, table_oid_t oid, TableHeap &heap, IndexInfo &pk,
                    DataChunk &chunk, Vector &out_rids, bool keys_are_fresh) {
  const idx_t count = chunk.GetSize();
  if (count == 0) {
    return;
  }
  auto keys = GatherKeys(pk, chunk);
  auto scattered = heap.ScatterChunk(chunk);
  auto *index = pk.index_.get();
  auto *rid_out = FlatVector::GetData<int64_t>(out_rids);
  const IndexKeys index_keys{keys.bytes.data(), keys.stride, keys.width};

  // Rows whose key the directory has never seen are collected in `fresh` and written together below.
  std::vector<idx_t> fresh;
  fresh.reserve(count);
  if (keys_are_fresh) {
    fresh.resize(count);
    std::iota(fresh.begin(), fresh.end(), 0);
  } else {
    std::vector<RID> found(count);
    index->ScanKeys(index_keys, found);
    for (idx_t i = 0; i < count; i++) {
      const RID rid = found[i];
      if (rid == RID{}) {
        fresh.push_back(i);
        continue;
      }
      // The directory already points somewhere for this key; the tuple decides whether it is a duplicate.
      if (CollectVisibleVersion(txn_mgr, txn, heap, rid).has_value()) {
        throw ConflictException(fmt::format("duplicate key violates primary key '{}'", pk.name_));
      }
      // Deleted / not-visible-to-me: revive the slot in place (MvccModify handles write-write conflicts
      // and versions the deleted pre-image, so an abort tombstones it again). One row at a time, so that
      // the visibility check above sees the same key revived earlier in this chunk.
      MvccModify(txn_mgr, txn, oid, heap, std::span(&rid, 1), &scattered, std::span(&i, 1));
      rid_out[i] = rid.Get();
    }
  }

  const auto rids = MvccAppendRows(txn, oid, heap, scattered, fresh);
  for (idx_t i = 0; i < fresh.size(); i++) {
    rid_out[fresh[i]] = rids[i].Get();
  }
  // The B+ tree checks and publishes each key under its leaf write latch. A concurrent winner, or the same
  // key twice in this chunk, makes this return false; the caller aborts the transaction and MVCC
  // tombstones these provisional rows. No heap page is latched here.
  if (!index->InsertEntries(index_keys, fresh, rids)) {
    throw ConflictException(fmt::format("duplicate key violates primary key '{}'", pk.name_));
  }
}

auto PrimaryKeyChanged(IndexInfo &pk, DataChunk &old_chunk, DataChunk &new_chunk) -> std::vector<bool> {
  auto old_keys = GatherKeys(pk, old_chunk);
  auto new_keys = GatherKeys(pk, new_chunk);
  const idx_t count = new_chunk.GetSize();
  std::vector<bool> changed(count);
  for (idx_t i = 0; i < count; i++) {
    changed[i] = std::memcmp(old_keys.KeyAt(i), new_keys.KeyAt(i), new_keys.width) != 0;
  }
  return changed;
}

}  // namespace bumblebee
