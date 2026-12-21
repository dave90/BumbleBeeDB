//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// parquet_snapshot.h
//
// Identification: src/include/execution/operator/scan/parquet_snapshot.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common/config.h"
#include "storage/parquet/parquet_reader.h"

namespace bumblebee {

class ClientContext;

/**
 * @brief One statement-level view of an external table: its live files, footers parsed once.
 *
 * A row's synthetic identifier `(file_index << 32) | row_index_in_file` means something only
 * relative to the file list it was produced from. An operator that hands identifiers to another one
 * must therefore share this object with it instead of letting the other re-read the manifest, which
 * a concurrent writer may have replaced in between.
 */
struct ParquetSnapshot {
  std::vector<std::unique_ptr<ParquetReader>> readers_;  // one per live file, in manifest order

  /** @brief Read the newest manifest and open every live file, checking it against the catalog schema. */
  static auto Open(ClientContext &context, table_oid_t table_oid, const std::string &table_name)
      -> std::shared_ptr<ParquetSnapshot>;
};

/**
 * @brief The slot through which operators of ONE plan share a snapshot: whichever opens first fills it.
 *
 * Needs no lock: the executor creates every global source state on one thread before any task runs.
 */
struct SharedParquetSnapshot {
  std::shared_ptr<ParquetSnapshot> snapshot_;

  auto GetOrOpen(ClientContext &context, table_oid_t table_oid, const std::string &table_name)
      -> std::shared_ptr<ParquetSnapshot> {
    if (snapshot_ == nullptr) {
      snapshot_ = ParquetSnapshot::Open(context, table_oid, table_name);
    }
    return snapshot_;
  }
};

/** @brief A row's synthetic identifier within a snapshot. */
inline auto MakeParquetRid(idx_t file_idx, idx_t row_in_file) -> int64_t {
  return static_cast<int64_t>((static_cast<uint64_t>(file_idx) << 32U) | row_in_file);
}

}  // namespace bumblebee
