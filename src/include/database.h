//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// database.h
//
// Identification: src/include/database.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "common/byte_buffer.h"
#include "common/config.h"
#include "common/macros.h"
#include "concurrency/transaction_manager.h"
#include "storage/buffer/buffer_pool_manager.h"
#include "storage/disk/single_file_disk_manager.h"

namespace bumblebee {

/**
 * @brief A durable database: owns the disk manager, buffer pool, and catalog over a single file.
 *
 * Opening reconstructs the in-memory catalog (tables, indexes) and the page allocator from a catalog
 * record that page 0 points to; closing writes a new record, switches page 0 to it and flushes the changed
 * pages, so the file never holds half a catalog. A never-before-seen file is
 * initialized fresh (page 0 reserved for the catalog). There is NO write-ahead log yet, so durability
 * holds only across a clean `Close()` — crash recovery is a future milestone.
 */
class Database {
 public:
  explicit Database(const std::filesystem::path &db_file, size_t num_frames = BUFFER_POOL_SIZE,
                    duration_t txn_timeout = DEFAULT_TXN_TIMEOUT);
  ~Database();

  Database(const Database &) = delete;
  auto operator=(const Database &) -> Database & = delete;
  Database(Database &&) = delete;
  auto operator=(Database &&) -> Database & = delete;

  auto GetCatalog() -> Catalog & { return *catalog_; }
  auto GetBufferPool() -> BufferPoolManager & { return *bpm_; }
  auto GetTransactionManager() -> TransactionManager & { return *txn_manager_; }

  /**
   * @brief Persist the catalog and allocator state, write every page and force it all to stable storage.
   *
   * Calling it again does nothing, also after a failure. A database nobody changed is not written.
   * @throws Exception if the file could not be written, so changes since it was opened are lost.
   */
  void Close();

 private:
  /**
   * @brief Serialize the current catalog + allocator state into a byte record.
   * @param w Where to write it.
   * @param free_pages The page ids to record as free.
   * @param last_commit_ts The commit timestamp to record as the latest.
   */
  void SerializeCatalog(ByteWriter &w, const std::vector<page_id_t> &free_pages, timestamp_t last_commit_ts);

  /** @brief Reconstruct catalog + allocator from a record; constructs `bpm_` and `catalog_`. */
  void LoadCatalog(ByteReader &r);

  /**
   * @brief Read the catalog record from the page chain the root page points to.
   *
   * Sets `catalog_pages_` and `saved_checksum_`.
   * @param[out] record The record.
   * @return False for a fresh file, which has no catalog yet.
   * @throws Exception if the file is not a database, or its catalog cannot be read or is damaged.
   */
  auto ReadCatalogChain(std::vector<char> &record) -> bool;

  /** @brief Write `record` across `pages`, which must have room for it. The root page is not touched. */
  void WriteCatalogChain(const std::vector<char> &record, const std::vector<page_id_t> &pages);

  /**
   * @brief Make the root page point to a catalog record.
   * @param record_size The length of the record in bytes.
   * @param record_checksum The checksum of the record.
   * @param first_page The first page of the chain that holds it.
   * @param last_commit_ts The latest commit timestamp a row in the file can have.
   */
  void WriteCatalogRoot(uint32_t record_size, uint64_t record_checksum, page_id_t first_page,
                        timestamp_t last_commit_ts);

  /**
   * @brief Save what can be saved in place after the new catalog could not be written.
   *
   * Evictions may already have changed saved pages, and some of their rows then have a commit timestamp above the
   * saved catalog's, or that of a transaction, which makes them invisible. So give the saved catalog, which stays,
   * the latest timestamp, and write the saved pages that are in memory. Neither needs more room.
   */
  void SaveInPlace();

  /** @brief Reopen one index at its persisted `KeySize` (a runtime dispatch over supported sizes). */
  void LoadIndexDispatch(size_t key_size, index_oid_t oid, const std::string &name, const std::string &table_name,
                         const std::vector<uint32_t> &key_attrs, const Schema &key_schema, page_id_t header_page_id);

  static constexpr uint32_t kMagic = 0xB0BDB001;  // identifies a catalog root page
  // Catalog record format (v2: +last_commit_ts; v3: +PK/_id; v4: +external location; v5: +heap page lists;
  // v6: same bytes, but indexes may be secondary, which an older build would not maintain; v7: same bytes, but
  // all of them in the chain, with the root page only pointing to it).
  static constexpr uint32_t kVersion = 7;
  static constexpr uint32_t kRootPointerVersion = 7;  // the first format whose root page holds no part of the record
  static constexpr uint32_t kMinVersion = 4;          // the oldest format this build still opens
  static constexpr page_id_t kCatalogRootPage = 0;    // page 0 is reserved for the catalog chain head
  // The root page is magic(4), record length(4), first chain page(4), version(4), checksum of the record(8), latest
  // commit timestamp(8), checksum of the bytes so far(8). The timestamp is also in the record: see `SaveInPlace`. A
  // chain page is the next page(4) and a slice of the record.
  static constexpr size_t kRootChecksumOffset = 32;
  static constexpr size_t kChainPayload = PAGE_SIZE - 4;
  // Before v7 the record itself followed the first chain page, which made its version land in the same place.
  static constexpr size_t kOldRootPayload = PAGE_SIZE - 12;

  std::unique_ptr<SingleFileDiskManager> dm_;
  std::unique_ptr<BufferPoolManager> bpm_;
  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<TransactionManager> txn_manager_;
  /** The page chain that holds the catalog record in the file, without the root page. */
  std::vector<page_id_t> catalog_pages_;
  /** The checksum of that record; none for a fresh file or one of an older format. */
  std::optional<uint64_t> saved_checksum_;
  /** Where the commit timestamp lies in the record the file was opened with. */
  size_t commit_ts_offset_{0};
  size_t num_frames_;
  /** Commit-ts high-water mark read from the catalog record; seeded into `txn_manager_` after recovery. */
  timestamp_t recovered_commit_ts_{0};
  bool closed_{false};
};

}  // namespace bumblebee
