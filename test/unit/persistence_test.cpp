//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// persistence_test.cpp
//
// Identification: test/unit/persistence_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "database.h"

#include <sys/resource.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "bumblebee_instance.h"
#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/checksum.h"
#include "common/helper.h"
#include "concurrency/transaction_manager.h"
#include "gtest/gtest.h"
#include "storage/mvcc/mvcc.h"
#include "storage/table/table_heap.h"
#include "type/value.h"
#include "type/vector/data_chunk.h"
#include "type/vector/vector.h"

namespace bumblebee {

static auto TempDbPath(const std::string &name) -> std::filesystem::path {
  return std::filesystem::temp_directory_path() / name;
}

static auto ReadFile(const std::filesystem::path &path) -> std::string {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

static void WriteFile(const std::filesystem::path &path, const std::string &bytes) {
  std::ofstream(path, std::ios::binary | std::ios::trunc)
      .write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

static auto TwoColSchema() -> Schema {
  return Schema{std::vector<Column>{
      Column("id", LogicalType(LogicalTypeId::INTEGER)),
      Column("name", LogicalType(LogicalTypeId::STRING), 128),
  }};
}

static void AppendRows(TableStorage &storage, const Schema &schema,
                       const std::vector<std::pair<int32_t, std::string>> &rows) {
  DataChunk chunk;
  chunk.Initialize(schema.GetTypes());
  for (idx_t i = 0; i < rows.size(); i++) {
    chunk.SetValue(0, i, Value(rows[i].first));
    chunk.SetValue(1, i, Value(rows[i].second));
  }
  chunk.SetCardinality(rows.size());
  Vector rids{LogicalType{LogicalTypeId::BIGINT}};
  storage.Append(chunk, rids);
}

static auto ScanAll(TableStorage &storage, const Schema &schema) -> std::vector<std::pair<int32_t, std::string>> {
  auto scan = storage.MakeScan();
  DataChunk out;
  out.Initialize(schema.GetTypes());
  std::vector<std::pair<int32_t, std::string>> rows;
  while (scan->Next(out)) {
    for (idx_t i = 0; i < out.GetSize(); i++) {
      rows.emplace_back(out.GetValue(0, i).GetAs<int32_t>(), out.GetValue(1, i).GetString());
    }
  }
  return rows;
}

// Tables, schemas, and rows written by one Database instance are recovered by a fresh instance on the
// same file — the core durability proof.
TEST(PersistenceTest, TablesAndRowsSurviveRestart) {
  auto path = TempDbPath("bbdb_persist_tables.db");
  std::filesystem::remove(path);
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().CreateTable("t", TwoColSchema());
    ASSERT_NE(ti, nullptr);
    AppendRows(*ti->storage_, ti->schema_, {{1, "alice"}, {2, "bob"}, {3, "carol"}});
    db.Close();
  }
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().GetTable("t");
    ASSERT_NE(ti, nullptr) << "the table must be recovered";
    ASSERT_EQ(ti->schema_.GetColumnCount(), 2U);
    EXPECT_EQ(ti->schema_.GetColumn(1).GetName(), "name");
    auto rows = ScanAll(*ti->storage_, ti->schema_);
    ASSERT_EQ(rows.size(), 3U);
    EXPECT_EQ(rows[0], std::make_pair(1, std::string("alice")));
    EXPECT_EQ(rows[1], std::make_pair(2, std::string("bob")));
    EXPECT_EQ(rows[2], std::make_pair(3, std::string("carol")));
  }
  std::filesystem::remove(path);
}

// After reopen, new allocation does not collide with recovered pages: a second table's rows and the
// first table's rows coexist intact.
TEST(PersistenceTest, AllocatorDoesNotCollideAfterRestart) {
  auto path = TempDbPath("bbdb_persist_alloc.db");
  std::filesystem::remove(path);
  {
    Database db(path, 32);
    auto t1 = db.GetCatalog().CreateTable("t1", TwoColSchema());
    AppendRows(*t1->storage_, t1->schema_, {{1, "one"}, {2, "two"}});
    db.Close();
  }
  {
    Database db(path, 32);
    auto t2 = db.GetCatalog().CreateTable("t2", TwoColSchema());  // fresh pages, must not overwrite t1
    ASSERT_NE(t2, nullptr);
    AppendRows(*t2->storage_, t2->schema_, {{9, "nine"}});

    auto r1 = ScanAll(*db.GetCatalog().GetTable("t1")->storage_, TwoColSchema());
    ASSERT_EQ(r1.size(), 2U);
    EXPECT_EQ(r1[0].second, "one");
    auto r2 = ScanAll(*t2->storage_, TwoColSchema());
    ASSERT_EQ(r2.size(), 1U);
    EXPECT_EQ(r2[0].second, "nine");
    db.Close();
  }
  std::filesystem::remove(path);
}

// The allocator free list is persisted: a page freed before Close is reused (not leaked) after reopen.
TEST(PersistenceTest, FreeListSurvivesRestart) {
  auto path = TempDbPath("bbdb_persist_freelist.db");
  std::filesystem::remove(path);
  page_id_t freed = INVALID_PAGE_ID;
  {
    Database db(path, 32);
    const auto other = db.GetBufferPool().NewPage();
    freed = db.GetBufferPool().NewPage();  // a scratch page
    db.GetBufferPool().DeletePage(other);  // Close takes a page for the catalog from the front of the list
    db.GetBufferPool().DeletePage(freed);  // reclaim it
    db.Close();
  }
  {
    Database db(path, 32);
    auto reused = db.GetBufferPool().NewPage();
    EXPECT_EQ(reused, freed) << "the reopened allocator reuses the persisted freed id rather than growing";
    db.Close();
  }
  std::filesystem::remove(path);
}

// A B+ tree index survives restart AND is fully functional afterwards: it finds pre-restart keys, and
// live insert / delete / scan on the reopened tree still work (proving open-existing, not just readable).
TEST(PersistenceTest, IndexSurvivesRestartAndIsFunctional) {
  auto path = TempDbPath("bbdb_persist_index.db");
  std::filesystem::remove(path);

  std::vector<int64_t> rid_by_id(20, 0);
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().CreateTable("t", TwoColSchema());
    // Insert ids 0..9 and capture their RIDs, then build an index on column 0.
    DataChunk chunk;
    chunk.Initialize(ti->schema_.GetTypes());
    for (int i = 0; i < 10; i++) {
      chunk.SetValue(0, i, Value(i));
      chunk.SetValue(1, i, Value(std::string("n") + std::to_string(i)));
    }
    chunk.SetCardinality(10);
    Vector rids{LogicalType{LogicalTypeId::BIGINT}};
    ti->storage_->Append(chunk, rids);
    auto rid_data = FlatVector::GetData<int64_t>(rids);
    for (int i = 0; i < 10; i++) {
      rid_by_id[i] = rid_data[i];
    }
    ASSERT_NE(db.GetCatalog().CreateIndex<8>("t_id_idx", "t", {0}), NULL_INDEX_INFO);
    db.Close();
  }
  {
    Database db(path, 32);
    auto info = db.GetCatalog().GetIndex("t_id_idx", "t");
    ASSERT_NE(info, NULL_INDEX_INFO) << "the index must be recovered";
    const auto &ks = info->key_schema_;
    auto make_key = [&](int32_t id) {
      std::vector<data_t> buf(8, 0);
      Store<int32_t>(id, buf.data() + ks.GetColumn(0).GetOffset());
      return buf;
    };
    auto lookup = [&](int32_t id) {
      std::vector<RID> res;
      info->index_->ScanKey(make_key(id).data(), ks.GetInlinedStorageSize(), &res);
      return res;
    };

    // Pre-restart keys resolve to their original RIDs.
    for (int i = 0; i < 10; i++) {
      auto res = lookup(i);
      ASSERT_EQ(res.size(), 1U) << "recovered key " << i;
      EXPECT_EQ(res[0].Get(), rid_by_id[i]);
    }

    // The reopened tree is live: insert a new key, delete an existing one, and both take effect.
    ASSERT_TRUE(info->index_->InsertEntry(make_key(100).data(), ks.GetInlinedStorageSize(), RID(123, 4)));
    EXPECT_EQ(lookup(100).size(), 1U) << "insert on the reopened tree works";
    info->index_->DeleteEntry(make_key(5).data(), ks.GetInlinedStorageSize(), RID(0, 0));
    EXPECT_TRUE(lookup(5).empty()) << "delete on the reopened tree works";
    EXPECT_EQ(lookup(6).size(), 1U) << "an untouched key still resolves";
    db.Close();
  }
  std::filesystem::remove(path);
}

// A catalog too large for a single page spills onto an overflow chain and is recovered in full. 300
// tables (each with a schema) far exceed one 8 KiB page, forcing several chained catalog pages.
TEST(PersistenceTest, LargeCatalogSpillsToOverflowChain) {
  auto path = TempDbPath("bbdb_persist_overflow.db");
  std::filesystem::remove(path);
  constexpr int kTables = 300;
  {
    Database db(path, 64);
    for (int i = 0; i < kTables; i++) {
      auto ti = db.GetCatalog().CreateTable("table_number_" + std::to_string(i), TwoColSchema());
      ASSERT_NE(ti, nullptr);
      AppendRows(*ti->storage_, ti->schema_, {{i, "row-" + std::to_string(i)}});
    }
    db.Close();
  }
  {
    Database db(path, 64);
    // Every table (in the middle and at the ends of the chain) is recovered with its row.
    for (int i = 0; i < kTables; i++) {
      auto ti = db.GetCatalog().GetTable("table_number_" + std::to_string(i));
      ASSERT_NE(ti, nullptr) << "table " << i << " lost across the overflow chain";
      auto rows = ScanAll(*ti->storage_, ti->schema_);
      ASSERT_EQ(rows.size(), 1U);
      EXPECT_EQ(rows[0], std::make_pair(i, "row-" + std::to_string(i)));
    }
    // The catalog is still usable after reopen: adding one more table round-trips through a re-grown chain.
    ASSERT_NE(db.GetCatalog().CreateTable("one_more", TwoColSchema()), nullptr);
    db.Close();
  }
  {
    Database db(path, 64);
    EXPECT_NE(db.GetCatalog().GetTable("one_more"), nullptr);
    EXPECT_NE(db.GetCatalog().GetTable("table_number_0"), nullptr);
    EXPECT_NE(db.GetCatalog().GetTable("table_number_299"), nullptr);
  }
  std::filesystem::remove(path);
}

// A table large enough to span several pages survives restart with all rows intact and in order.
TEST(PersistenceTest, MultiPageTableSurvivesRestart) {
  auto path = TempDbPath("bbdb_persist_multipage.db");
  std::filesystem::remove(path);
  constexpr int kRows = 600;
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().CreateTable("big", TwoColSchema());
    std::vector<std::pair<int32_t, std::string>> rows;
    rows.reserve(kRows);
    for (int i = 0; i < kRows; i++) {
      rows.emplace_back(i, "r" + std::to_string(i));
    }
    AppendRows(*ti->storage_, ti->schema_, rows);
    ASSERT_NE(static_cast<TableHeap *>(ti->storage_.get())->GetFirstPageId(),
              static_cast<TableHeap *>(ti->storage_.get())->GetLastPageId())
        << "the table must span multiple pages";
    db.Close();
  }
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().GetTable("big");
    ASSERT_NE(ti, nullptr);
    auto rows = ScanAll(*ti->storage_, ti->schema_);
    ASSERT_EQ(rows.size(), static_cast<size_t>(kRows));
    for (int i = 0; i < kRows; i++) {
      EXPECT_EQ(rows[i].first, i);
      EXPECT_EQ(rows[i].second, "r" + std::to_string(i));
    }
  }
  std::filesystem::remove(path);
}

// Opening takes each table's page list and row count from the catalog: no table page is read until a
// statement needs it, however large the table is.
TEST(PersistenceTest, OpenReadsNoTablePage) {
  auto path = TempDbPath("bbdb_persist_page_list.db");
  std::filesystem::remove(path);
  constexpr int kRows = 600;
  HeapDirectory saved;
  {
    Database db(path, 32);
    auto a = db.GetCatalog().CreateTable("a", TwoColSchema());
    auto b = db.GetCatalog().CreateTable("b", TwoColSchema());
    for (int i = 0; i < kRows; i += 50) {  // alternate, so neither table's pages are contiguous
      std::vector<std::pair<int32_t, std::string>> rows;
      for (int j = i; j < i + 50; j++) {
        rows.emplace_back(j, std::string(60, 'x'));
      }
      AppendRows(*a->storage_, a->schema_, rows);
      AppendRows(*b->storage_, b->schema_, rows);
    }
    saved = static_cast<TableHeap *>(a->storage_.get())->GetDirectory();
    ASSERT_GT(saved.pages_.size(), 2U);
    ASSERT_EQ(saved.row_count_, static_cast<idx_t>(kRows));
    db.Close();
  }
  {
    Database db(path, 32);
    auto *heap = static_cast<TableHeap *>(db.GetCatalog().GetTable("a")->storage_.get());
    const auto directory = heap->GetDirectory();
    EXPECT_EQ(directory.pages_, saved.pages_);
    EXPECT_EQ(heap->EstimatedRowCount(), static_cast<idx_t>(kRows));
    for (const auto page_id : directory.pages_) {
      EXPECT_FALSE(db.GetBufferPool().GetPinCount(page_id).has_value()) << "page " << page_id << " was read at open";
    }

    // The heap keeps growing from its saved last page, and the longer list survives the next close.
    AppendRows(*heap, TwoColSchema(), std::vector<std::pair<int32_t, std::string>>(500, {7, std::string(60, 'y')}));
    EXPECT_EQ(ScanAll(*heap, TwoColSchema()).size(), static_cast<size_t>(kRows + 500));
    db.Close();
  }
  {
    Database db(path, 32);
    auto &heap = *db.GetCatalog().GetTable("a")->storage_;
    EXPECT_EQ(heap.EstimatedRowCount(), static_cast<idx_t>(kRows + 500));
    EXPECT_EQ(ScanAll(heap, TwoColSchema()).size(), static_cast<size_t>(kRows + 500));
    EXPECT_EQ(ScanAll(*db.GetCatalog().GetTable("b")->storage_, TwoColSchema()).size(), static_cast<size_t>(kRows));
  }
  std::filesystem::remove(path);
}

// A page list naming a page that was never allocated is refused rather than read.
TEST(PersistenceTest, RejectsCorruptPageList) {
  auto path = TempDbPath("bbdb_persist_bad_list.db");
  std::filesystem::remove(path);
  page_id_t page = INVALID_PAGE_ID;
  {
    Database db(path, 32);
    auto t = db.GetCatalog().CreateTable("t", TwoColSchema());
    AppendRows(*t->storage_, t->schema_, std::vector<std::pair<int32_t, std::string>>(100, {1, "x"}));
    page = static_cast<TableHeap *>(t->storage_.get())->GetFirstPageId();
    ASSERT_LT(page, 63);
    db.Close();
  }
  // Empty location (length 0), 100 rows, 1 page, then the page's id in zigzag form.
  const std::string list{'\0', '\0', '\0', '\0', 100, 1, static_cast<char>(page * 2)};
  auto bytes = ReadFile(path);
  const auto length = Load<uint32_t>(reinterpret_cast<const_data_ptr_t>(bytes.data() + 4));  // the record's length
  const auto record = Load<page_id_t>(reinterpret_cast<const_data_ptr_t>(bytes.data() + 8)) * PAGE_SIZE + 4;
  const auto at = bytes.find(list, record);
  ASSERT_LT(at, record + length);
  bytes[at + list.size() - 1] = static_cast<char>(63 * 2);
  WriteFile(path, bytes);
  EXPECT_THROW(Database(path, 32), Exception) << "the checksum of the record no longer fits";

  // With checksums that fit, the page list itself has to be refused.
  Store<uint64_t>(Checksum(bytes.data() + record, length), reinterpret_cast<data_ptr_t>(bytes.data() + 16));
  Store<uint64_t>(Checksum(bytes.data(), 32), reinterpret_cast<data_ptr_t>(bytes.data() + 32));
  WriteFile(path, bytes);
  EXPECT_THROW(Database(path, 32), Exception);
  std::filesystem::remove(path);
}

// The new catalog is written next to the saved one and the root page switches between them last. So a crash
// anywhere before that leaves the saved catalog whole: put the old root page back, and the file opens as it was.
TEST(PersistenceTest, SavedCatalogSurvivesUntilTheRootSwitches) {
  auto path = TempDbPath("bbdb_persist_switch.db");
  std::filesystem::remove(path);
  {
    Database db(path, 64);
    for (int i = 0; i < 200; i++) {  // a chain of several pages
      ASSERT_NE(db.GetCatalog().CreateTable("t" + std::to_string(i), TwoColSchema()), nullptr);
    }
    db.Close();
  }
  for (int round = 0; round < 4; round++) {
    const auto before = ReadFile(path);
    {
      Database db(path, 64);
      ASSERT_NE(db.GetCatalog().CreateTable("new" + std::to_string(round), TwoColSchema()), nullptr);
      db.Close();
    }
    const auto after = ReadFile(path);
    ASSERT_NE(after.substr(0, PAGE_SIZE), before.substr(0, PAGE_SIZE));
    const auto crashed = TempDbPath("bbdb_persist_switch_crashed.db");
    WriteFile(crashed, before.substr(0, PAGE_SIZE) + after.substr(PAGE_SIZE));
    {
      Database db(crashed, 64);
      EXPECT_NE(db.GetCatalog().GetTable("t0"), nullptr);
      EXPECT_NE(db.GetCatalog().GetTable("t199"), nullptr);
      EXPECT_EQ(db.GetCatalog().GetTable("new" + std::to_string(round)), nullptr);
    }
    std::filesystem::remove(crashed);
  }
  std::filesystem::remove(path);
}

// The pages of the catalog a close replaces are used again, so closing over and over does not grow the file.
TEST(PersistenceTest, RepeatedClosesReuseCatalogPages) {
  auto path = TempDbPath("bbdb_persist_reuse.db");
  std::filesystem::remove(path);
  page_id_t high_water = INVALID_PAGE_ID;
  for (int round = 0; round < 12; round++) {
    Database db(path, 64);
    if (round == 0) {
      for (int i = 0; i < 200; i++) {
        ASSERT_NE(db.GetCatalog().CreateTable("t" + std::to_string(i), TwoColSchema()), nullptr);
      }
    }
    AppendRows(*db.GetCatalog().GetTable("t0")->storage_, TwoColSchema(), {{round, "x"}});
    if (round == 3) {
      high_water = db.GetBufferPool().GetNextPageId();
    }
    if (round > 3) {
      EXPECT_EQ(db.GetBufferPool().GetNextPageId(), high_water) << "in round " << round;
    }
    db.Close();
  }
  std::filesystem::remove(path);
}

// Closing a database nobody changed leaves the file alone, and so does not pay for the syncs.
TEST(PersistenceTest, UnchangedDatabaseIsNotWritten) {
  auto path = TempDbPath("bbdb_persist_unchanged.db");
  std::filesystem::remove(path);
  {
    Database db(path, 32);
    auto t = db.GetCatalog().CreateTable("t", TwoColSchema());
    AppendRows(*t->storage_, t->schema_, {{1, "one"}});
    for (int i = 0; i < 20; i++) {  // enough tables and indexes for the catalog's hash maps to reorder them
      const auto name = "t" + std::to_string(i);
      ASSERT_NE(db.GetCatalog().CreateTable(name, TwoColSchema()), nullptr);
      ASSERT_NE(db.GetCatalog().CreateIndex<8>(name + "_idx", name, {0}), NULL_INDEX_INFO);
    }
  }
  const auto before = ReadFile(path);
  {
    Database db(path, 32);
    EXPECT_EQ(ScanAll(*db.GetCatalog().GetTable("t")->storage_, TwoColSchema()).size(), 1U);
    auto *txn = db.GetTransactionManager().Begin();  // a commit that only read advances the commit timestamp
    ASSERT_TRUE(db.GetTransactionManager().Commit(txn));
  }
  EXPECT_EQ(ReadFile(path), before);
  {
    BumbleBeeInstance instance(path);
    EXPECT_EQ(instance.ExecuteSqlResults("SELECT id FROM t").size(), 1U);
  }
  EXPECT_EQ(ReadFile(path), before);
  {
    Database db(path, 32);
    AppendRows(*db.GetCatalog().GetTable("t")->storage_, TwoColSchema(), {{2, "two"}});
  }
  EXPECT_NE(ReadFile(path), before);
  std::filesystem::remove(path);
}

/** @brief Run `sql` in a new instance on `path` and close it, letting no file grow past `max_size`. */
static auto RunAndClose(const std::filesystem::path &path, const std::string &sql, rlim_t max_size,
                        size_t frames = BUFFER_POOL_SIZE) -> bool {
  BumbleBeeInstance instance(path, frames);
  instance.ExecuteSqlResults(sql);
  rlimit old_limit{};
  EXPECT_EQ(getrlimit(RLIMIT_FSIZE, &old_limit), 0);
  auto *old_handler = std::signal(SIGXFSZ, SIG_IGN);
  rlimit limit = old_limit;
  limit.rlim_cur = max_size;
  EXPECT_EQ(setrlimit(RLIMIT_FSIZE, &limit), 0);
  bool closed = true;
  try {
    instance.Close();
  } catch (const Exception &) {
    closed = false;
  }
  EXPECT_EQ(setrlimit(RLIMIT_FSIZE, &old_limit), 0);
  std::signal(SIGXFSZ, old_handler);
  return closed;
}

/** @return How many rows of table `t` a new reader of `path` sees, and how many of them have a negative `k`. */
static auto CountRows(const std::filesystem::path &path) -> std::pair<idx_t, idx_t> {
  BumbleBeeInstance instance(path);
  return {instance.ExecuteSqlResults("SELECT k FROM t").at(0).RowCount(),
          instance.ExecuteSqlResults("SELECT k FROM t WHERE k < 0").at(0).RowCount()};
}

// Rows of earlier sessions survive a close that ends half way after they were updated, for a file of an older
// format (the fixture has 300 rows in table t) and for one of the current format. The updated rows carry a new
// commit timestamp: in the file with the old catalog, neither version of them would be visible.
TEST(PersistenceTest, InterruptedCloseKeepsSavedRows) {
  const auto path = TempDbPath("bbdb_persist_interrupted.db");
  const auto old_file = ReadFile(std::filesystem::path(__FILE__).parent_path() / "data" / "catalog_v4.bin");
  WriteFile(path, old_file);
  Database(path, 64).Close();
  const auto new_file = ReadFile(path);
  const std::string update = "UPDATE t SET k = 0 - 1 WHERE k < 200";

  for (const auto &before : {old_file, new_file}) {
    WriteFile(path, before);
    size_t used = 0;  // the bytes that have ever been allocated
    {
      Database db(path, 64);
      ASSERT_TRUE(db.GetBufferPool().GetFreePages().empty()) << "the new catalog has to need room";
      used = static_cast<size_t>(db.GetBufferPool().GetNextPageId()) * PAGE_SIZE;
    }

    // No room for the new catalog.
    WriteFile(path, before);
    EXPECT_FALSE(RunAndClose(path, update, used));
    EXPECT_EQ(CountRows(path), std::make_pair(idx_t{300}, idx_t{0}));

    // A crash after the root page was switched, before any of the changed pages was written.
    WriteFile(path, before);
    EXPECT_TRUE(RunAndClose(path, update, RLIM_INFINITY));
    const auto after = ReadFile(path);
    EXPECT_EQ(CountRows(path), std::make_pair(idx_t{300}, idx_t{200}));
    WriteFile(path, after.substr(0, PAGE_SIZE) + before.substr(PAGE_SIZE, used - PAGE_SIZE) + after.substr(used));
    EXPECT_EQ(CountRows(path), std::make_pair(idx_t{300}, idx_t{0}));
  }
  std::filesystem::remove(path);
}

// As above, but the session touches more pages than the buffer pool holds, so evictions have changed saved pages
// before the close finds no room for the new catalog. The file keeps the old one, and all rows must be visible in it.
TEST(PersistenceTest, FailedCloseKeepsEvictedRows) {
  const auto path = TempDbPath("bbdb_persist_evicted.db");
  std::filesystem::remove(path);
  const auto old_file = ReadFile(std::filesystem::path(__FILE__).parent_path() / "data" / "catalog_v4.bin");
  WriteFile(path, old_file);
  Database(path, 64).Close();
  const auto new_file = ReadFile(path);
  for (const auto &before : {old_file, new_file}) {
    WriteFile(path, before);
    size_t used = 0;
    {
      Database db(path, 64);
      ASSERT_TRUE(db.GetBufferPool().GetFreePages().empty()) << "the new catalog has to need room";
      used = static_cast<size_t>(db.GetBufferPool().GetNextPageId()) * PAGE_SIZE;
    }
    WriteFile(path, before);
    EXPECT_FALSE(RunAndClose(path,
                             "UPDATE t SET k = 0 - 1 WHERE k < 200; CREATE TABLE big (a INT);"
                             "INSERT INTO big SELECT x.k FROM t AS x, t AS y WHERE y.k > 250",
                             used, 32));
    EXPECT_NE(ReadFile(path).substr(0, used), before.substr(0, used)) << "no saved page was evicted";
    EXPECT_EQ(CountRows(path), std::make_pair(idx_t{300}, idx_t{200}));
    // The next close saves it as usual.
    EXPECT_TRUE(RunAndClose(path, "UPDATE t SET k = 0 - 2 WHERE k < 250", RLIM_INFINITY));
    EXPECT_EQ(CountRows(path), std::make_pair(idx_t{300}, idx_t{250}));
  }
  std::filesystem::remove(path);
}

// A page that cannot be written is reported by Close, which must not switch to the new catalog then.
TEST(PersistenceTest, CloseReportsFailedWrites) {
  auto path = TempDbPath("bbdb_persist_failed.db");
  std::filesystem::remove(path);
  {
    Database db(path, 32);
    ASSERT_NE(db.GetCatalog().CreateTable("t", TwoColSchema()), nullptr);
    db.Close();
  }
  const auto before = ReadFile(path);
  Database db(path, 32);
  ASSERT_NE(db.GetCatalog().CreateTable("u", TwoColSchema()), nullptr);

  // Make every write to the file fail, as on a full disk: no file may grow past, or be written after, byte 1.
  rlimit old_limit{};
  ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &old_limit), 0);
  auto *old_handler = std::signal(SIGXFSZ, SIG_IGN);
  rlimit limit = old_limit;
  limit.rlim_cur = 1;
  ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &limit), 0);
  bool threw = false;
  try {
    db.Close();
  } catch (const Exception &) {
    threw = true;
  }
  ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &old_limit), 0);
  std::signal(SIGXFSZ, old_handler);

  EXPECT_TRUE(threw);
  EXPECT_EQ(ReadFile(path), before);
  EXPECT_NO_THROW(db.Close()) << "a failed close is not tried again";
  EXPECT_EQ(ReadFile(path), before);
  std::filesystem::remove(path);
}

// A file that is not a database is refused and left as it was, also when it is shorter than a page.
TEST(PersistenceTest, RefusesOtherFiles) {
  auto path = TempDbPath("bbdb_persist_other.db");
  for (const auto &text : {std::string("not a database"), std::string(3 * PAGE_SIZE + 5, 'x')}) {
    WriteFile(path, text);
    EXPECT_THROW(Database(path, 32), Exception);
    EXPECT_EQ(ReadFile(path), text);
  }
  std::filesystem::remove(path);
}

// A flipped bit anywhere in the catalog is found when the file is opened.
TEST(PersistenceTest, RejectsDamagedCatalog) {
  auto path = TempDbPath("bbdb_persist_damaged.db");
  std::filesystem::remove(path);
  {
    Database db(path, 32);
    ASSERT_NE(db.GetCatalog().CreateTable("t", TwoColSchema()), nullptr);
    db.Close();
  }
  const auto good = ReadFile(path);
  const auto chain = static_cast<size_t>(Load<page_id_t>(reinterpret_cast<const_data_ptr_t>(good.data() + 8)));
  for (const size_t at : {size_t{0}, size_t{4}, size_t{8}, size_t{16}, size_t{24}, size_t{32}, chain * PAGE_SIZE,
                          chain * PAGE_SIZE + 20}) {
    auto bad = good;
    bad[at] = static_cast<char>(bad[at] ^ 1);
    WriteFile(path, bad);
    EXPECT_THROW(Database(path, 32), Exception) << "at byte " << at;
  }
  WriteFile(path, good);
  EXPECT_NO_THROW(Database(path, 32));
  std::filesystem::remove(path);
}

// A file from before page lists were saved (catalog v4) still opens, by walking the page chain, and
// has its lists after the next close. The fixture holds t(k INT, s VARCHAR) with rows (0..299, 'row<k>').
TEST(PersistenceTest, OpensFileWithoutPageLists) {
  auto path = TempDbPath("bbdb_persist_v4.db");
  std::filesystem::copy_file(std::filesystem::path(__FILE__).parent_path() / "data" / "catalog_v4.bin", path,
                             std::filesystem::copy_options::overwrite_existing);
  std::vector<page_id_t> walked;
  for (int open = 0; open < 2; open++) {
    Database db(path, 32);
    auto info = db.GetCatalog().GetTable("t");
    ASSERT_NE(info, nullptr);
    auto &heap = static_cast<TableHeap &>(*info->storage_);
    const auto directory = heap.GetDirectory();
    ASSERT_GT(directory.pages_.size(), 1U);
    EXPECT_EQ(directory.row_count_, 300U);
    if (open == 0) {
      walked = directory.pages_;
    }
    EXPECT_EQ(directory.pages_, walked);
    EXPECT_EQ(db.GetBufferPool().GetPinCount(directory.pages_[0]).has_value(), open == 0);

    auto scan = heap.MakeScan({1});
    DataChunk out;
    out.Initialize({info->schema_.GetColumn(1).GetType()});
    int64_t sum = 0;
    while (scan->Next(out)) {
      for (idx_t i = 0; i < out.GetSize(); i++) {
        sum += out.GetValue(0, i).GetAs<int32_t>();
      }
    }
    EXPECT_EQ(sum, 299 * 300 / 2);
    db.Close();
  }
  std::filesystem::remove(path);
}

// Rows committed in one session are VISIBLE through an MVCC snapshot in the next — the timestamp
// high-water mark is persisted and restored, so a fresh reader's read_ts is not below the committed
// rows' commit ts. Regression for: after reopen the commit counter restarted at 0, leaving every
// persisted row (ts >= 1) invisible to SELECT even though its bytes were on disk. (ScanAll uses a raw,
// visibility-free scan, so it cannot catch this — this test reads through MakeMvccScan on purpose.)
TEST(PersistenceTest, CommittedRowsVisibleThroughMvccScanAfterRestart) {
  auto path = TempDbPath("bbdb_persist_mvcc_visibility.db");
  std::filesystem::remove(path);

  auto one_row = [](const Schema &schema, int32_t id, const std::string &name) {
    DataChunk chunk;
    chunk.Initialize(schema.GetTypes());
    chunk.SetValue(0, 0, Value(id));
    chunk.SetValue(1, 0, Value(name));
    chunk.SetCardinality(1);
    return chunk;
  };

  table_oid_t oid{};
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().CreateTable("t", TwoColSchema());
    oid = ti->oid_;
    auto &tm = db.GetTransactionManager();
    auto &heap = static_cast<TableHeap &>(*ti->storage_);
    for (const auto &[id, name] : {std::pair<int32_t, std::string>{1, "alice"}, {2, "bob"}, {3, "carol"}}) {
      auto *txn = tm.Begin();
      auto chunk = one_row(ti->schema_, id, name);
      Vector rids{LogicalType{LogicalTypeId::BIGINT}};
      MvccInsert(&tm, txn, oid, heap, chunk, rids);
      ASSERT_TRUE(tm.Commit(txn));
    }
    db.Close();
  }
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().GetTable("t");
    ASSERT_NE(ti, nullptr);
    auto &tm = db.GetTransactionManager();
    auto &heap = static_cast<TableHeap &>(*ti->storage_);

    auto *reader = tm.Begin();  // read_ts must be restored to >= the persisted rows' commit ts
    auto scan = heap.MakeMvccScan(&tm, reader, ti->oid_, {});
    DataChunk out;
    out.Initialize(ti->schema_.GetTypes());
    std::vector<std::pair<int32_t, std::string>> rows;
    while (scan->Next(out)) {
      for (idx_t i = 0; i < out.GetSize(); i++) {
        rows.emplace_back(out.GetValue(0, i).GetAs<int32_t>(), out.GetValue(1, i).GetString());
      }
    }
    ASSERT_TRUE(tm.Commit(reader));

    ASSERT_EQ(rows.size(), 3U) << "committed rows must be visible to a fresh MVCC snapshot after reopen";
    std::sort(rows.begin(), rows.end());
    EXPECT_EQ(rows[0], std::make_pair(1, std::string("alice")));
    EXPECT_EQ(rows[1], std::make_pair(2, std::string("bob")));
    EXPECT_EQ(rows[2], std::make_pair(3, std::string("carol")));
  }
  std::filesystem::remove(path);
}

// A transaction left open at Close() is aborted before the flush, so its uncommitted rows never reach
// disk: reopening sees only the committed baseline. Without the abort-on-close, the uncommitted row —
// stamped with a temp ts whose in-memory undo chain is gone — would be flushed and corrupt the reopen.
TEST(PersistenceTest, OpenTransactionAbortedOnClose) {
  auto path = TempDbPath("bbdb_persist_open_txn.db");
  std::filesystem::remove(path);

  auto one_row = [](const Schema &schema, int32_t id, const std::string &name) {
    DataChunk chunk;
    chunk.Initialize(schema.GetTypes());
    chunk.SetValue(0, 0, Value(id));
    chunk.SetValue(1, 0, Value(name));
    chunk.SetCardinality(1);
    return chunk;
  };

  {
    Database db(path, 32);
    auto ti = db.GetCatalog().CreateTable("t", TwoColSchema());
    auto &tm = db.GetTransactionManager();
    auto &heap = static_cast<TableHeap &>(*ti->storage_);

    // A committed baseline row.
    auto *seed = tm.Begin();
    auto committed = one_row(ti->schema_, 1, "committed");
    Vector seed_rids{LogicalType{LogicalTypeId::BIGINT}};
    MvccInsert(&tm, seed, ti->oid_, heap, committed, seed_rids);
    ASSERT_TRUE(tm.Commit(seed));

    // An uncommitted insert by a txn we deliberately never commit.
    auto *open = tm.Begin();
    auto pending = one_row(ti->schema_, 2, "uncommitted");
    Vector open_rids{LogicalType{LogicalTypeId::BIGINT}};
    MvccInsert(&tm, open, ti->oid_, heap, pending, open_rids);

    db.Close();  // must abort `open`, tombstoning its row before the flush
  }
  {
    Database db(path, 32);
    auto ti = db.GetCatalog().GetTable("t");
    ASSERT_NE(ti, nullptr);
    auto rows = ScanAll(*ti->storage_, ti->schema_);
    ASSERT_EQ(rows.size(), 1U) << "only the committed row survived; the open txn was rolled back";
    EXPECT_EQ(rows[0], std::make_pair(1, std::string("committed")));
  }
  std::filesystem::remove(path);
}

}  // namespace bumblebee
