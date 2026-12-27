//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// index.h
//
// Identification: src/include/storage/index/index.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "catalog/schema.h"
#include "common/macros.h"
#include "storage/table/rid.h"

namespace bumblebee {

/**
 * @brief Describes an index: its name, the schema of its key, and which table columns form the key.
 */
class IndexMetadata {
 public:
  IndexMetadata(std::string name, std::string table_name, Schema key_schema, std::vector<uint32_t> key_attrs)
      : name_(std::move(name)),
        table_name_(std::move(table_name)),
        key_schema_(std::move(key_schema)),
        key_attrs_(std::move(key_attrs)) {}

  auto GetName() const -> const std::string & { return name_; }

  auto GetKeySchema() const -> const Schema & { return key_schema_; }
  /**
   * @return The index of each key column within the base table's schema.
   *
   * A secondary index has one key column more, which is not a table column: the row's RID.
   */
  auto GetKeyAttrs() const -> const std::vector<uint32_t> & { return key_attrs_; }

 private:
  std::string name_;
  std::string table_name_;
  Schema key_schema_;
  std::vector<uint32_t> key_attrs_;
};

/** @brief `count` keys of `width` bytes each, starting `stride` bytes apart. */
struct IndexKeys {
  const_data_ptr_t data_;
  size_t stride_;
  uint32_t width_;

  auto At(idx_t row) const -> const_data_ptr_t { return data_ + row * stride_; }
};

/**
 * @brief The abstract interface every index implements.
 *
 * Keys are passed as raw bytes laid out at the key schema's column offsets (the same layout the
 * concrete comparator reads).
 */
class Index {
 public:
  explicit Index(std::unique_ptr<IndexMetadata> metadata) : metadata_(std::move(metadata)) {}
  virtual ~Index() = default;
  Index(const Index &) = delete;
  auto operator=(const Index &) -> Index & = delete;
  Index(Index &&) = delete;
  auto operator=(Index &&) -> Index & = delete;

  auto GetMetadata() const -> IndexMetadata * { return metadata_.get(); }

  /**
   * @brief Atomically insert a unique (key, rid) entry.
   * @return True when this call published the key; false when the key already exists.
   */
  [[nodiscard]] virtual auto InsertEntry(const_data_ptr_t key, uint32_t key_len, RID rid) -> bool = 0;

  /**
   * @brief Insert the entries (`keys` row `rows[i]`, `rids[i]`), in any order.
   *
   * Each entry is published atomically, as by `InsertEntry`; the batch as a whole is not. After a
   * false return any subset of the entries may be in the index.
   * @return False when one of the keys already exists, or is in the batch twice.
   */
  [[nodiscard]] virtual auto InsertEntries(const IndexKeys &keys, std::span<const idx_t> rows,
                                           std::span<const RID> rids) -> bool = 0;

  /** @brief Look up the first `rids.size()` keys; a key the index does not hold gets a default `RID`. */
  virtual void ScanKeys(const IndexKeys &keys, std::span<RID> rids) = 0;

  /** @brief Insert the entries (`keys` row `rows[i]`, `rids[i]`), in any order, except those whose key exists. */
  virtual void InsertMissingEntries(const IndexKeys &keys, std::span<const idx_t> rows, std::span<const RID> rids) = 0;

  /**
   * @brief Append the rids of every entry whose first `columns` key columns equal those of one of the first
   * `count` keys, in no particular order. A key given twice counts once.
   *
   * @param limit How many rids are wanted at most. With thousands of keys, up to a quarter more may come.
   * @return False if there are, or seem to be, more than `limit`; `rids` is then incomplete.
   */
  [[nodiscard]] virtual auto ScanPrefixes(const IndexKeys &keys, idx_t count, uint32_t columns, idx_t limit,
                                          std::vector<RID> *rids) -> bool = 0;

  /** @brief A rid that `ScanFirstOfPrefixes` found, and the position in `keys` of the key it is for. */
  struct FoundRow {
    RID rid_;
    idx_t key_;
  };

  /**
   * @brief Append the first `per_key` entries, or all if there are fewer, for the first columns of each wanted key.
   *
   * @param wanted The positions of the keys in `keys`, in any order. Of keys that are equal, only one gets entries.
   * @param columns How many of the first key columns have to be equal.
   * @param limit How many entries are wanted at most.
   * @param found Gets the entries of one key after the other.
   * @return False if there are more than `limit`; `found` is then incomplete.
   */
  [[nodiscard]] virtual auto ScanFirstOfPrefixes(const IndexKeys &keys, std::span<const idx_t> wanted, uint32_t columns,
                                                 idx_t per_key, idx_t limit, std::vector<FoundRow> *found) -> bool = 0;

  /** @brief Delete the entry for `key`. */
  virtual void DeleteEntry(const_data_ptr_t key, uint32_t key_len, RID rid) = 0;

  /** @brief Append the rids matching `key` to `result`. */
  virtual void ScanKey(const_data_ptr_t key, uint32_t key_len, std::vector<RID> *result) = 0;

  /** @return The on-disk page that anchors this index (e.g. a B+ tree header page), for persistence. */
  virtual auto GetHeaderPageId() const -> page_id_t { return INVALID_PAGE_ID; }

  /** @return The byte width of this index's key slot (the concrete `KeySize`), for persistence. */
  virtual auto GetKeySize() const -> size_t { return 0; }

  /**
   * @brief Return every page this index owns to the buffer pool's free list (DROP TABLE / DROP INDEX).
   *
   * After this call the index must not be used again. The default is a no-op for index kinds that own
   * no pages of their own.
   */
  virtual void FreeAllPages() {}

 protected:
  std::unique_ptr<IndexMetadata> metadata_;
};

}  // namespace bumblebee
