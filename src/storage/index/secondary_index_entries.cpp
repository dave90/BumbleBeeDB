//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// secondary_index_entries.cpp
//
// Identification: src/storage/index/secondary_index_entries.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/index/secondary_index_entries.h"

#include <cstring>
#include <numeric>
#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "storage/index/index.h"
#include "storage/row/row_operations.h"

namespace bumblebee {

SecondaryIndexEntries::SecondaryIndexEntries(IndexInfo &index, std::vector<uint32_t> chunk_columns)
    : index_(index), chunk_columns_(std::move(chunk_columns)) {
  for (uint32_t k = 0; k < chunk_columns_.size(); k++) {
    const auto &column = index_.key_schema_.GetColumn(k);
    offsets_.push_back(column.GetOffset());
    types_.push_back(column.GetType().GetPhysicalType());
  }
}

void SecondaryIndexEntries::Add(DataChunk &chunk, const int64_t *rids) {
  const idx_t count = chunk.GetSize();
  const size_t stride = index_.index_->GetKeySize();
  const auto rid_offset = index_.key_schema_.GetColumns().back().GetOffset();

  const idx_t start = rids_.size();
  keys_.resize((start + count) * stride, 0);
  RowOperations::ScatterKeys(chunk, chunk_columns_, offsets_, types_, keys_.data() + start * stride, stride, count);

  auto columns = chunk.Orrify();
  idx_t kept = start;
  for (idx_t i = 0; i < count; i++) {
    const auto is_null = [&](size_t k) {
      const auto &column = columns[chunk_columns_[k]];
      return column.validity_ != nullptr && !column.validity_->RowIsValid(column.sel_->GetIndex(i));
    };
    if (is_null(0)) {
      continue;
    }
    auto *key = keys_.data() + kept * stride;
    if (kept != start + i) {
      std::memcpy(key, keys_.data() + (start + i) * stride, stride);
    }
    for (size_t k = 1; k < chunk_columns_.size(); k++) {
      if (is_null(k)) {
        std::memset(key + offsets_[k], 0, index_.key_schema_.GetColumn(k).GetStorageSize());
      }
    }
    std::memcpy(key + rid_offset, &rids[i], sizeof(int64_t));
    rids_.emplace_back(rids[i]);
    kept++;
  }
  keys_.resize(kept * stride);
}

void SecondaryIndexEntries::Insert() {
  std::vector<idx_t> rows(rids_.size());
  std::iota(rows.begin(), rows.end(), 0);
  index_.index_->InsertMissingEntries(
      {keys_.data(), index_.index_->GetKeySize(), index_.key_schema_.GetInlinedStorageSize()}, rows, rids_);
  keys_.clear();
  rids_.clear();
}

}  // namespace bumblebee
