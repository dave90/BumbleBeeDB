//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// secondary_index_entries.h
//
// Identification: src/include/storage/index/secondary_index_entries.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <vector>

#include "common/config.h"
#include "storage/table/rid.h"
#include "type/vector/data_chunk.h"

namespace bumblebee {

struct IndexInfo;

/** @brief The entries some rows need in a secondary index, collected chunk by chunk and inserted together. */
class SecondaryIndexEntries {
 public:
  /** @param chunk_columns Where the key columns of `index` are in the chunks to come. */
  SecondaryIndexEntries(IndexInfo &index, std::vector<uint32_t> chunk_columns);

  /**
   * @brief Add the rows of `chunk`, stored at `rids`.
   *
   * A row with a NULL in the first key column gets no entry: every lookup compares that column with `=`. In a later
   * column a NULL is stored as 0, since a lookup by the columns before it has to find the row. A lookup of 0 finds it
   * too, and the reader compares the row itself anyway.
   */
  void Add(DataChunk &chunk, const int64_t *rids);

  auto Count() const -> idx_t { return rids_.size(); }

  /** @brief Insert the entries the index does not have yet, and start over with none. */
  void Insert();

 private:
  IndexInfo &index_;
  std::vector<uint32_t> chunk_columns_;
  std::vector<idx_t> offsets_;
  std::vector<PhysicalType> types_;
  /** The key bytes of each row, `GetKeySize()` apart. */
  std::vector<data_t> keys_;
  std::vector<RID> rids_;
};

}  // namespace bumblebee
