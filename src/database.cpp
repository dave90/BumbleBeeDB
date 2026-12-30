//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// database.cpp
//
// Identification: src/database.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "database.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "catalog/schema_codec.h"
#include "common/checksum.h"
#include "common/exception.h"
#include "common/helper.h"
#include "storage/table/parquet_table.h"
#include "storage/table/table_heap.h"

namespace bumblebee {

/**
 * @brief Save a heap's page list as the distance from each page to the one before.
 *
 * Pages of a table are mostly allocated in ascending runs, so a page costs about one byte.
 */
static void SerializeHeapDirectory(ByteWriter &w, const HeapDirectory &directory) {
  w.PutVarU64(directory.row_count_);
  w.PutVarU64(directory.pages_.size());
  int64_t previous = 0;
  for (const auto page_id : directory.pages_) {
    w.PutVarI64(page_id - previous);
    previous = page_id;
  }
}

/** @brief Decode a page list, rejecting ids the allocator (`next_page_id`) never handed out. */
static auto DeserializeHeapDirectory(ByteReader &r, page_id_t next_page_id) -> HeapDirectory {
  HeapDirectory directory;
  directory.row_count_ = r.GetVarU64();
  const auto count = r.GetVarU64();
  if (count > r.Remaining()) {  // a page takes at least a byte
    throw Exception("corrupt catalog: a table's page list is longer than the record");
  }
  directory.pages_.reserve(count);
  int64_t page_id = 0;
  for (uint64_t i = 0; i < count; i++) {
    page_id += r.GetVarI64();
    if (page_id <= 0 || page_id >= next_page_id) {
      throw Exception("corrupt catalog: a table's page list names a page that was never allocated");
    }
    directory.pages_.push_back(static_cast<page_id_t>(page_id));
  }
  return directory;
}

Database::Database(const std::filesystem::path &db_file, size_t num_frames, duration_t txn_timeout)
    : num_frames_(num_frames) {
  dm_ = std::make_unique<SingleFileDiskManager>(db_file);

  std::vector<char> record;
  if (ReadCatalogChain(record)) {
    // Existing database: reconstruct the allocator + catalog from the assembled record.
    ByteReader r(record.data(), record.size());
    LoadCatalog(r);
  } else {
    // Fresh database: seed a zero-based allocator, reserve page 0 for the catalog, empty catalog.
    bpm_ = std::make_unique<BufferPoolManager>(num_frames_, dm_.get());
    auto root = bpm_->NewPage();
    BUMBLEBEE_ASSERT(root == kCatalogRootPage, "the catalog root must be the first allocated page (0)");
    (void)root;
    catalog_ = std::make_unique<Catalog>(bpm_.get());
  }

  // The transaction manager is per-database and resolves oids through this catalog. Its timeout
  // (default 2 hours) is enforced whenever GarbageCollection() is driven.
  txn_manager_ = std::make_unique<TransactionManager>(catalog_.get(), txn_timeout);
  // Restore the commit-ts high-water mark so readers see rows committed in earlier sessions. Without
  // this, the counter restarts at 0 and every persisted row (ts >= 1) is invisible to a fresh snapshot.
  txn_manager_->SetLastCommitTs(recovered_commit_ts_);
}

Database::~Database() {
  try {
    Close();
  } catch (const std::exception &e) {
    // A destructor cannot throw. A caller that wants to handle the error calls Close() itself.
    std::fprintf(stderr, "the database was not saved: %s\n", e.what());
  }
}

auto Database::ReadCatalogChain(std::vector<char> &record) -> bool {
  std::array<data_t, PAGE_SIZE> page{};
  const auto *bytes = reinterpret_cast<const char *>(page.data());
  const auto read = [&](page_id_t page_id) {
    if (!dm_->ReadPage(page_id, page.data())) {
      throw Exception("cannot read the catalog of the database file");
    }
  };
  read(kCatalogRootPage);
  ByteReader head(bytes, PAGE_SIZE);
  if (head.GetU32() != kMagic) {
    if (std::any_of(page.begin(), page.end(), [](data_t byte) { return byte != 0; })) {
      throw Exception("the file is not a database, or its root page is damaged");
    }
    return false;  // fresh (zero-filled) file — no catalog yet
  }
  const auto total_len = head.GetU32();
  auto next = head.GetI32();
  const auto version = head.GetU32();
  if (version > kVersion) {
    throw Exception("unsupported catalog format version");  // its root page may have another layout
  }

  record.clear();
  catalog_pages_.clear();
  if (version < kRootPointerVersion) {
    // The root page holds the start of the record itself, so its version is already part of it. Follow the
    // chain to its end: it may have spare pages after the record.
    const auto take = std::min<size_t>(kOldRootPayload, total_len);
    record.assign(bytes + PAGE_SIZE - kOldRootPayload, bytes + PAGE_SIZE - kOldRootPayload + take);
  } else {
    const auto record_checksum = head.GetU64();
    recovered_commit_ts_ = head.GetI64();
    if (head.GetU64() != Checksum(bytes, kRootChecksumOffset)) {
      throw Exception("the root page of the database file is damaged");
    }
    saved_checksum_ = record_checksum;
  }
  const auto page_limit = dm_->GetDbFileSize() / PAGE_SIZE;
  while (next != INVALID_PAGE_ID) {
    if (catalog_pages_.size() >= page_limit) {
      throw Exception("the catalog of the database file is damaged: its page chain does not fit the file");
    }
    catalog_pages_.push_back(next);
    read(next);
    next = ByteReader(bytes, PAGE_SIZE).GetI32();
    const auto chunk = std::min<size_t>(kChainPayload, total_len - record.size());
    record.insert(record.end(), bytes + PAGE_SIZE - kChainPayload, bytes + PAGE_SIZE - kChainPayload + chunk);
  }
  if (saved_checksum_.has_value() &&
      (record.size() != total_len || Checksum(record.data(), total_len) != *saved_checksum_)) {
    throw Exception("the catalog of the database file is damaged");
  }
  return true;
}

void Database::WriteCatalogChain(const std::vector<char> &record, const std::vector<page_id_t> &pages) {
  size_t offset = 0;
  for (size_t i = 0; i < pages.size(); i++) {
    std::array<data_t, PAGE_SIZE> page{};
    Store<page_id_t>(i + 1 < pages.size() ? pages[i + 1] : INVALID_PAGE_ID, page.data());
    const auto chunk = std::min(kChainPayload, record.size() - offset);
    std::memcpy(page.data() + PAGE_SIZE - kChainPayload, record.data() + offset, chunk);
    offset += chunk;
    if (!dm_->WritePage(pages[i], page.data())) {
      throw Exception("cannot write the catalog to the database file");
    }
  }
  BUMBLEBEE_ASSERT(offset == record.size(), "the chain must have room for the whole record");
}

void Database::WriteCatalogRoot(uint32_t record_size, uint64_t record_checksum, page_id_t first_page,
                                timestamp_t last_commit_ts) {
  // Only the first bytes change, and they lie in one disk sector, which a drive writes whole or not at all.
  // The rest is written as it was: a root page of an older format, cut off half way, is then still readable.
  std::array<data_t, PAGE_SIZE> page{};
  if (!dm_->ReadPage(kCatalogRootPage, page.data())) {
    throw Exception("cannot read the root page of the database file");
  }
  ByteWriter root;
  root.PutU32(kMagic);
  root.PutU32(record_size);
  root.PutI32(first_page);
  root.PutU32(kVersion);  // where an older build finds its record's version, and so refuses the file
  root.PutU64(record_checksum);
  root.PutI64(last_commit_ts);
  BUMBLEBEE_ASSERT(root.Size() == kRootChecksumOffset, "the root's checksum covers all that is before it");
  root.PutU64(Checksum(root.Data().data(), root.Size()));
  std::memcpy(page.data(), root.Data().data(), root.Size());
  if (!dm_->WritePage(kCatalogRootPage, page.data())) {
    throw Exception("cannot write the root page of the database file");
  }
}

void Database::SaveInPlace() {
  std::array<data_t, PAGE_SIZE> page{};
  if (catalog_pages_.empty() && commit_ts_offset_ == 0) {
    return;  // a new file: nothing was saved in it
  }
  if (!dm_->ReadPage(kCatalogRootPage, page.data())) {
    return;
  }
  ByteReader root(reinterpret_cast<const char *>(page.data()), PAGE_SIZE);
  root.GetU32();
  const auto record_size = root.GetU32();
  const auto first_page = root.GetI32();
  const auto version = root.GetU32();
  const auto last_commit_ts = txn_manager_->GetLastCommitTs();
  if (version >= kRootPointerVersion) {
    WriteCatalogRoot(record_size, root.GetU64(), first_page, last_commit_ts);
  } else {
    // The timestamp is in the record alone, after a list that can be long. It may even lie across two pages.
    for (size_t i = 0; i < sizeof(last_commit_ts); i++) {
      auto offset = commit_ts_offset_ + i;
      auto page_id = kCatalogRootPage;
      auto payload = kOldRootPayload;
      if (offset >= kOldRootPayload) {
        page_id = catalog_pages_.at((offset - kOldRootPayload) / kChainPayload);
        offset = (offset - kOldRootPayload) % kChainPayload;
        payload = kChainPayload;
      }
      if (!dm_->ReadPage(page_id, page.data())) {
        return;
      }
      page[PAGE_SIZE - payload + offset] = reinterpret_cast<const data_t *>(&last_commit_ts)[i];
      if (!dm_->WritePage(page_id, page.data())) {
        return;
      }
    }
  }
  if (dm_->SyncBarrier()) {
    bpm_->FlushAllPages();  // new pages that do not fit fail here again, and the saved catalog knows none of them
    dm_->Sync();
  }
}

void Database::LoadCatalog(ByteReader &r) {
  auto version = r.GetU32();
  if (version < kMinVersion || version > kVersion) {
    throw Exception("unsupported catalog format version");
  }
  auto next_page_id = r.GetI32();

  auto free_count = r.GetU32();
  std::vector<page_id_t> free_pages;
  free_pages.reserve(free_count);
  for (uint32_t i = 0; i < free_count; i++) {
    free_pages.push_back(r.GetI32());
  }
  auto next_table_oid = r.GetU32();
  auto next_index_oid = r.GetU32();
  // The commit-ts high-water mark (v2), applied to the txn manager in the ctor. The root page's is the later one if
  // `SaveInPlace` had to raise it.
  commit_ts_offset_ = (5 + static_cast<size_t>(free_count)) * sizeof(uint32_t);  // all before it has 4 bytes
  recovered_commit_ts_ = std::max(recovered_commit_ts_, r.GetI64());

  // Rebuild the buffer pool seeded with the persisted allocator state, then the catalog over it.
  bpm_ = std::make_unique<BufferPoolManager>(num_frames_, dm_.get(), next_page_id);
  bpm_->SetFreePages(std::move(free_pages));
  catalog_ = std::make_unique<Catalog>(bpm_.get());

  auto table_count = r.GetU32();
  for (uint32_t t = 0; t < table_count; t++) {
    auto oid = r.GetU32();
    auto name = r.GetString();
    auto schema = DeserializeSchema(r);
    auto first_page_id = r.GetI32();
    auto last_page_id = r.GetI32();
    auto format = static_cast<StorageFormat>(r.GetU8());
    // v3: primary-key column indices, the auto-_id flag, and the _id auto-increment high-water mark.
    auto pk_count = r.GetU32();
    std::vector<uint32_t> pk_attrs;
    pk_attrs.reserve(pk_count);
    for (uint32_t k = 0; k < pk_count; k++) {
      pk_attrs.push_back(r.GetU32());
    }
    auto auto_id = r.GetU8() != 0;
    auto next_id = r.GetI64();
    // v4: the external table's folder (empty for row-format tables).
    auto location = r.GetString();
    // v5: a row-format table's page list. Without it the heap walks its page chain.
    HeapDirectory directory;
    if (version >= 5 && format == StorageFormat::ROW) {
      directory = DeserializeHeapDirectory(r, next_page_id);
    }
    catalog_->LoadTable(oid, name, schema, first_page_id, last_page_id, format, pk_attrs, auto_id, next_id, location,
                        std::move(directory));
  }

  auto index_count = r.GetU32();
  for (uint32_t i = 0; i < index_count; i++) {
    auto oid = r.GetU32();
    auto name = r.GetString();
    auto table_name = r.GetString();
    auto attr_count = r.GetU32();
    std::vector<uint32_t> key_attrs;
    key_attrs.reserve(attr_count);
    for (uint32_t a = 0; a < attr_count; a++) {
      key_attrs.push_back(r.GetU32());
    }
    auto key_size = r.GetU32();
    auto header_page_id = r.GetI32();
    auto key_schema = DeserializeSchema(r);
    LoadIndexDispatch(key_size, oid, name, table_name, key_attrs, key_schema, header_page_id);
  }

  catalog_->SetNextOids(next_table_oid, next_index_oid);
}

void Database::LoadIndexDispatch(size_t key_size, index_oid_t oid, const std::string &name,
                                 const std::string &table_name, const std::vector<uint32_t> &key_attrs,
                                 const Schema &key_schema, page_id_t header_page_id) {
  switch (key_size) {
    case 8:
      catalog_->LoadIndex<8>(oid, name, table_name, key_attrs, key_schema, header_page_id);
      break;
    case 16:
      catalog_->LoadIndex<16>(oid, name, table_name, key_attrs, key_schema, header_page_id);
      break;
    case 32:
      catalog_->LoadIndex<32>(oid, name, table_name, key_attrs, key_schema, header_page_id);
      break;
    case 64:
      catalog_->LoadIndex<64>(oid, name, table_name, key_attrs, key_schema, header_page_id);
      break;
    default:
      throw Exception("cannot reopen index '" + name + "': unsupported key size " + std::to_string(key_size));
  }
}

void Database::SerializeCatalog(ByteWriter &w, const std::vector<page_id_t> &free_pages, timestamp_t last_commit_ts) {
  w.PutU32(kVersion);
  w.PutI32(bpm_->GetNextPageId());

  w.PutU32(static_cast<uint32_t>(free_pages.size()));
  for (auto id : free_pages) {
    w.PutI32(id);
  }
  w.PutU32(catalog_->GetNextTableOid());
  w.PutU32(catalog_->GetNextIndexOid());
  // Persist the commit-ts high-water mark so a reopened database keeps handing out timestamps above every
  // row already on disk; restored via TransactionManager::SetLastCommitTs on reopen.
  w.PutI64(last_commit_ts);

  // In a fixed order: the catalog's is that of a hash map, which differs after every open. The same catalog has
  // to give the same bytes, or `Close` would take it for a changed one.
  const auto by_oid = [](const auto &a, const auto &b) { return a->oid_ < b->oid_; };
  auto tables = catalog_->GetTables();
  std::sort(tables.begin(), tables.end(), by_oid);
  w.PutU32(static_cast<uint32_t>(tables.size()));
  for (const auto &t : tables) {
    w.PutU32(t->oid_);
    w.PutString(t->name_);
    SerializeSchema(w, t->schema_);
    // Only row-format tables carry page ids; an external parquet table has none (its data lives
    // in files at its location, persisted below).
    const auto format = t->storage_->GetFormat();
    if (format == StorageFormat::ROW) {
      auto *heap = static_cast<TableHeap *>(t->storage_.get());
      w.PutI32(heap->GetFirstPageId());
      w.PutI32(heap->GetLastPageId());
    } else {
      w.PutI32(INVALID_PAGE_ID);
      w.PutI32(INVALID_PAGE_ID);
    }
    w.PutU8(static_cast<uint8_t>(format));
    // v3: primary-key column indices, the auto-_id flag, and the _id auto-increment high-water mark.
    w.PutU32(static_cast<uint32_t>(t->pk_attrs_.size()));
    for (auto a : t->pk_attrs_) {
      w.PutU32(a);
    }
    w.PutU8(t->auto_id_ ? 1 : 0);
    w.PutI64(t->next_id_.load());
    // v4: the external table's folder (empty for row-format tables).
    const auto *parquet = format == StorageFormat::PARQUET ? static_cast<ParquetTable *>(t->storage_.get()) : nullptr;
    w.PutString(parquet != nullptr ? parquet->GetPath() : "");
    // v5: the page list, so the next open does not read the table to rebuild it.
    if (format == StorageFormat::ROW) {
      SerializeHeapDirectory(w, static_cast<TableHeap *>(t->storage_.get())->GetDirectory());
    }
  }

  auto indexes = catalog_->GetIndexes();
  std::sort(indexes.begin(), indexes.end(), by_oid);
  w.PutU32(static_cast<uint32_t>(indexes.size()));
  for (const auto &idx : indexes) {
    w.PutU32(idx->oid_);
    w.PutString(idx->name_);
    w.PutString(idx->table_name_);
    const auto &key_attrs = idx->index_->GetMetadata()->GetKeyAttrs();
    w.PutU32(static_cast<uint32_t>(key_attrs.size()));
    for (auto a : key_attrs) {
      w.PutU32(a);
    }
    w.PutU32(static_cast<uint32_t>(idx->index_->GetKeySize()));
    w.PutI32(idx->index_->GetHeaderPageId());
    SerializeSchema(w, idx->key_schema_);
  }
}

void Database::Close() {
  if (closed_) {
    return;
  }
  // TODO(WAL): there is no write-ahead log, so this is clean-shutdown durability only. Pages are updated in
  // place, here and by evictions before, so a crash can leave a mix of old and new ones. Crash recovery (WAL
  // redo/undo replay) is a future milestone. Until then the order of the writes limits the damage:
  // 1. what the saved catalog does not use: the pages allocated since the file was opened, and the new catalog.
  //    Only this can need more room, so a full disk is found while the file still is as it was;
  // 2. the root page, which switches to the new catalog;
  // 3. the pages both catalogs use. Their rows carry commit timestamps, and one above the catalog's latest is
  //    invisible, in its old version too. So the new catalog has to be there first. A crash in between leaves
  //    pages as they were saved before, which the new catalog can read.

  // Set first: a failed close is not retried. After an error the kernel may have dropped the pages it could
  // not write, and a second attempt would succeed without them.
  closed_ = true;

  // Abort every still-open transaction BEFORE flushing, so no uncommitted, temp-stamped row (whose
  // in-memory undo chain is about to vanish) reaches disk — a reopened database must see only
  // committed state. Rolled-back pages are dirtied here and picked up by the flushes below.
  txn_manager_->AbortAllRunning();

  auto free_pages = bpm_->GetFreePages();
  ByteWriter unchanged;
  // Reading transactions advance the commit timestamp too. Without a page written there is no row that needs
  // the new one, so the comparison is made with the one the file has.
  SerializeCatalog(unchanged, free_pages, recovered_commit_ts_);
  if (dm_->GetNumWrites() == 0 && !bpm_->HasDirtyPages() &&
      saved_checksum_ == Checksum(unchanged.Data().data(), unchanged.Size())) {
    dm_->ShutDown();  // nothing changed since the file was opened, so spare a reader the syncs
    return;
  }

  // The new catalog goes to pages the saved one does not use, so that the file has a whole catalog at every
  // moment. The pages of the saved one are free as soon as the root page points to the new one. They go to
  // the front of the free list, which is also where the next close takes its pages from.
  const auto size_bound = unchanged.Size() + catalog_pages_.size() * sizeof(page_id_t);
  const auto page_count = (size_bound + kChainPayload - 1) / kChainPayload;
  const auto reused = std::min(page_count, free_pages.size());
  std::vector<page_id_t> pages(free_pages.begin(), free_pages.begin() + static_cast<int64_t>(reused));
  while (pages.size() < page_count) {
    pages.push_back(bpm_->AllocateRawPageId());
  }
  free_pages.erase(free_pages.begin(), free_pages.begin() + static_cast<int64_t>(reused));
  free_pages.insert(free_pages.begin(), catalog_pages_.begin(), catalog_pages_.end());

  ByteWriter record;
  SerializeCatalog(record, free_pages, txn_manager_->GetLastCommitTs());
  try {
    if (!bpm_->FlushNewPages()) {
      throw Exception("cannot write the database file: changes since it was opened are lost");
    }
    WriteCatalogChain(record.Data(), pages);
  } catch (const Exception &) {
    if (bpm_->HasOverwrittenPages()) {
      SaveInPlace();
    }
    throw;
  }
  if (!dm_->SyncBarrier()) {
    throw Exception("cannot sync the database file: changes since it was opened are lost");
  }
  WriteCatalogRoot(static_cast<uint32_t>(record.Size()), Checksum(record.Data().data(), record.Size()), pages.front(),
                   txn_manager_->GetLastCommitTs());
  if (!dm_->SyncBarrier()) {
    throw Exception("cannot sync the database file: changes since it was opened may be lost");
  }
  if (!bpm_->FlushAllPages()) {
    throw Exception("cannot write the database file: some changes since it was opened are lost");
  }
  if (!dm_->Sync()) {
    throw Exception("cannot sync the database file: changes since it was opened may be lost");
  }
  dm_->ShutDown();
}

}  // namespace bumblebee
