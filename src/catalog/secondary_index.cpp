//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// secondary_index.cpp
//
// Identification: src/catalog/secondary_index.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <memory>
#include <mutex>  // NOLINT
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "common/exception.h"
#include "storage/index/secondary_index_entries.h"
#include "type/vector/data_chunk.h"

namespace bumblebee {

/** @brief An empty B+ tree index with the smallest instantiated key size that fits `key_schema`. */
static auto MakeIndex(const std::string &index_name, const std::string &table_name, const Schema &key_schema,
                      const std::vector<uint32_t> &key_attrs, BufferPoolManager *bpm) -> std::unique_ptr<Index> {
  auto metadata = std::make_unique<IndexMetadata>(index_name, table_name, key_schema, key_attrs);
  const auto width = key_schema.GetInlinedStorageSize();
  if (width <= 16) {
    return std::make_unique<BPlusTreeIndex<16>>(std::move(metadata), bpm);
  }
  if (width <= 32) {
    return std::make_unique<BPlusTreeIndex<32>>(std::move(metadata), bpm);
  }
  if (width <= 64) {
    return std::make_unique<BPlusTreeIndex<64>>(std::move(metadata), bpm);
  }
  throw NotImplementedException("cannot create index '" + index_name + "': its key is wider than 56 bytes");
}

auto Catalog::CreateSecondaryIndex(const std::string &index_name, const std::string &table_name,
                                   const std::vector<uint32_t> &key_attrs) -> std::shared_ptr<IndexInfo> {
  // Sorting before inserting fills the tree front to back. This bounds the keys sorted at a time; growing vectors can
  // take twice as much for a moment. None of it is reserved against the query's memory budget.
  constexpr idx_t BATCH_BYTES = 192 * 1024 * 1024;

  std::lock_guard lk(latch_);
  auto table = GetTable(table_name);
  if (table == NULL_TABLE_INFO || table->storage_ == nullptr) {
    return NULL_INDEX_INFO;
  }
  auto key_columns = Schema::CopySchema(&table->schema_, key_attrs).GetColumns();
  key_columns.push_back(Column::Make("rid", LogicalType(LogicalTypeId::BIGINT)));
  const Schema key_schema(key_columns);
  auto index = MakeIndex(index_name, table_name, key_schema, key_attrs, bpm_);
  auto info = std::make_shared<IndexInfo>(key_schema, index_name, std::move(index), next_index_oid_++, table_name);

  try {
    const std::vector<idx_t> projection(key_attrs.begin(), key_attrs.end());
    std::vector<uint32_t> chunk_columns(key_attrs.size());
    std::iota(chunk_columns.begin(), chunk_columns.end(), 0);
    auto scan = table->storage_->MakeScan(projection);
    DataChunk chunk;
    chunk.Initialize(TableColumnTypes(Schema::CopySchema(&table->schema_, key_attrs)));
    Vector row_ids{LogicalType{LogicalTypeId::BIGINT}};
    SecondaryIndexEntries batch(*info, chunk_columns);
    // Each row is held as a key and its RID, and once more while it is sorted.
    const idx_t rows_per_batch = BATCH_BYTES / (2 * (info->index_->GetKeySize() + sizeof(RID)));
    bool more = true;
    while (more) {
      chunk.Reset();
      more = scan->Next(chunk, &row_ids);
      if (more) {
        batch.Add(chunk, FlatVector::GetData<int64_t>(row_ids));
      }
      if (!more || batch.Count() >= rows_per_batch) {
        batch.Insert();
      }
    }
  } catch (...) {
    info->index_->FreeAllPages();
    throw;
  }

  indexes_.emplace(info->oid_, info);
  index_names_[table_name].emplace(index_name, info->oid_);
  return info;
}

auto Catalog::FindIndex(const std::string &index_name) const -> std::shared_ptr<IndexInfo> {
  std::lock_guard lk(latch_);
  for (const auto &[oid, info] : indexes_) {
    if (info->name_ == index_name) {
      return info;
    }
  }
  return NULL_INDEX_INFO;
}

auto Catalog::DropIndex(const std::string &index_name, const std::string &table_name) -> bool {
  std::lock_guard lk(latch_);
  const auto table = index_names_.find(table_name);
  if (table == index_names_.end()) {
    return false;
  }
  const auto name = table->second.find(index_name);
  if (name == table->second.end()) {
    return false;
  }
  const auto info = indexes_.find(name->second);
  info->second->index_->FreeAllPages();
  indexes_.erase(info);
  table->second.erase(name);
  return true;
}

}  // namespace bumblebee
