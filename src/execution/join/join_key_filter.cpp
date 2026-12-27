//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// join_key_filter.cpp
//
// Identification: src/execution/join/join_key_filter.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/join/join_key_filter.h"

#include <algorithm>
#include <vector>

#include "storage/index/index.h"
#include "storage/row/row_operations.h"
#include "type/vector/data_chunk.h"
#include "type/vector/selection_vector.h"
#include "type/vector/vector.h"

namespace bumblebee {

void JoinKeyFilter::Publish(const PRLHashTable &table) {
  if (table.Count() > max_keys_) {
    return;
  }
  std::vector<data_ptr_t> rows;
  rows.reserve(table.Count());
  for (const auto *list : table.JoinRows()) {
    for (const auto &entry : *list) {
      rows.push_back(entry.row_);
    }
  }

  const auto &key_schema = index_->key_schema_;
  const size_t stride = index_->index_->GetKeySize();
  std::vector<LogicalType> types;
  std::vector<uint32_t> columns;
  std::vector<idx_t> offsets;
  std::vector<PhysicalType> physical_types;
  for (uint32_t c = 0; c < join_keys_.size(); c++) {
    const auto &column = key_schema.GetColumn(c);
    types.push_back(column.GetType());
    columns.push_back(c);
    offsets.push_back(column.GetOffset());
    physical_types.push_back(column.GetType().GetPhysicalType());
  }

  keys_.assign(rows.size() * stride, 0);
  const SelectionVector identity;
  for (idx_t start = 0; start < rows.size(); start += STANDARD_VECTOR_SIZE) {
    const idx_t count = std::min<idx_t>(STANDARD_VECTOR_SIZE, rows.size() - start);
    DataChunk chunk;
    chunk.Initialize(types);
    Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(rows.data() + start)};
    for (idx_t c = 0; c < join_keys_.size(); c++) {
      RowOperations::Gather(table.GetLayout(), addresses, identity, chunk.data_[c], identity, count, join_keys_[c]);
    }
    chunk.SetCardinality(count);
    RowOperations::ScatterKeys(chunk, columns, offsets, physical_types, keys_.data() + start * stride, stride, count);
  }
  key_count_ = rows.size();
  published_ = true;
}

auto JoinKeyFilter::FirstRows(idx_t pages) const -> std::unique_ptr<FirstRowLookup> {
  if (!published_ || key_count_ > MaxRows(pages)) {
    return nullptr;
  }
  auto lookup = std::make_unique<FirstRowLookup>();
  lookup->index_ = index_->index_.get();
  lookup->keys_ = {keys_.data(), index_->index_->GetKeySize(), index_->key_schema_.GetInlinedStorageSize()};
  lookup->key_count_ = key_count_;
  lookup->columns_ = static_cast<uint32_t>(join_keys_.size());
  lookup->max_rows_ = MaxRows(pages);
  lookup->FindFirstEntries();
  return lookup;
}

auto JoinKeyFilter::FindRows(idx_t limit, std::vector<RID> *rids) const -> bool {
  if (!published_) {
    return false;
  }
  const IndexKeys keys{keys_.data(), index_->index_->GetKeySize(), index_->key_schema_.GetInlinedStorageSize()};
  return index_->index_->ScanPrefixes(keys, key_count_, static_cast<uint32_t>(join_keys_.size()), limit, rids);
}

}  // namespace bumblebee
