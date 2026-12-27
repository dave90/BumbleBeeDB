//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// mvcc_write_test.cpp
//
// Identification: test/unit/concurrency/mvcc_write_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "catalog/catalog.h"
#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/exception.h"
#include "concurrency/transaction.h"
#include "concurrency/transaction_manager.h"
#include "gtest/gtest.h"
#include "storage/buffer/buffer_pool_manager.h"
#include "storage/disk/memory_disk_manager.h"
#include "storage/mvcc/mvcc.h"
#include "storage/table/table_heap.h"
#include "type/value.h"
#include "type/vector/data_chunk.h"
#include "type/vector/vector.h"

namespace bumblebee {

/** A minimal MVCC test rig: a buffer pool, a one-table catalog, and a transaction manager. */
struct MvccFixture {
  MemoryDiskManager dm{256};
  BufferPoolManager bpm{16, &dm};
  Catalog catalog{&bpm};
  TransactionManager tm{&catalog};
  std::shared_ptr<TableInfo> table;

  MvccFixture() {
    std::vector<Column> cols{
        Column("id", LogicalType(LogicalTypeId::INTEGER)),
        Column("name", LogicalType(LogicalTypeId::STRING), VARCHAR_DEFAULT_LENGTH),
    };
    table = catalog.CreateTable("t", Schema(cols));
  }

  auto Heap() -> TableHeap & { return static_cast<TableHeap &>(*table->storage_); }
  auto Oid() -> table_oid_t { return table->oid_; }

  auto OneRow(int32_t id, const std::string &name) -> DataChunk {
    DataChunk c;
    c.Initialize(table->schema_.GetTypes());
    c.SetValue(0, 0, Value(id));
    c.SetValue(1, 0, Value(name));
    c.SetCardinality(1);
    return c;
  }

  /** Insert one row under `txn`, returning its RID. */
  auto Insert(Transaction *txn, int32_t id, const std::string &name) -> RID {
    auto chunk = OneRow(id, name);
    Vector rids{LogicalType{LogicalTypeId::BIGINT}};
    MvccInsert(&tm, txn, Oid(), Heap(), chunk, rids);
    return RID(FlatVector::GetData<int64_t>(rids)[0]);
  }

  /** Build a chunk of many (id, name) rows. */
  auto ManyRows(const std::vector<std::pair<int32_t, std::string>> &rows) -> DataChunk {
    DataChunk c;
    c.Initialize(table->schema_.GetTypes());
    for (idx_t i = 0; i < rows.size(); i++) {
      c.SetValue(0, i, Value(rows[i].first));
      c.SetValue(1, i, Value(rows[i].second));
    }
    c.SetCardinality(rows.size());
    return c;
  }

  /** Insert a batch of rows under `txn` in a single MvccInsert call, returning their RIDs in order. */
  auto InsertBatch(Transaction *txn, const std::vector<std::pair<int32_t, std::string>> &rows) -> std::vector<RID> {
    auto chunk = ManyRows(rows);
    Vector rids{LogicalType{LogicalTypeId::BIGINT}};
    MvccInsert(&tm, txn, Oid(), Heap(), chunk, rids);
    auto *d = FlatVector::GetData<int64_t>(rids);
    std::vector<RID> out;
    out.reserve(rows.size());
    for (idx_t i = 0; i < rows.size(); i++) {
      out.emplace_back(d[i]);
    }
    return out;
  }

  /** Update a batch of rows under `txn` in a single MvccUpdate call. */
  void UpdateBatch(Transaction *txn, const std::vector<RID> &rids,
                   const std::vector<std::pair<int32_t, std::string>> &rows) {
    auto chunk = ManyRows(rows);
    Vector rv{LogicalType{LogicalTypeId::BIGINT}};
    auto *d = FlatVector::GetData<int64_t>(rv);
    for (idx_t i = 0; i < rids.size(); i++) {
      d[i] = rids[i].Get();
    }
    MvccUpdate(&tm, txn, Oid(), Heap(), rv, chunk);
  }

  /** Delete a batch of rows under `txn` in a single MvccDelete call. */
  void DeleteBatch(Transaction *txn, const std::vector<RID> &rids) {
    Vector rv{LogicalType{LogicalTypeId::BIGINT}};
    auto *d = FlatVector::GetData<int64_t>(rv);
    for (idx_t i = 0; i < rids.size(); i++) {
      d[i] = rids[i].Get();
    }
    MvccDelete(&tm, txn, Oid(), Heap(), rv, rids.size());
  }

  void Update(Transaction *txn, RID rid, int32_t id, const std::string &name) {
    auto chunk = OneRow(id, name);
    Vector rids{LogicalType{LogicalTypeId::BIGINT}};
    FlatVector::GetData<int64_t>(rids)[0] = rid.Get();
    MvccUpdate(&tm, txn, Oid(), Heap(), rids, chunk);
  }

  void Delete(Transaction *txn, RID rid) {
    Vector rids{LogicalType{LogicalTypeId::BIGINT}};
    FlatVector::GetData<int64_t>(rids)[0] = rid.Get();
    MvccDelete(&tm, txn, Oid(), Heap(), rids, 1);
  }

  /** Every (id, name) visible to `txn` via a visibility-filtered scan, in scan order. */
  auto ScanAll(Transaction *txn) -> std::vector<std::pair<int32_t, std::string>> {
    auto scan = Heap().MakeMvccScan(&tm, txn, Oid());
    DataChunk out;
    out.Initialize(table->schema_.GetTypes());
    std::vector<std::pair<int32_t, std::string>> rows;
    while (scan->Next(out)) {
      for (idx_t i = 0; i < out.GetSize(); i++) {
        rows.emplace_back(out.GetValue(0, i).GetAs<int32_t>(), out.GetValue(1, i).GetString());
      }
    }
    return rows;
  }

  /** The (id, name) visible to `txn` at `rid`, or nullopt if no version is visible. */
  auto Read(Transaction *txn, RID rid) -> std::optional<std::pair<int32_t, std::string>> {
    Vector rids{LogicalType{LogicalTypeId::BIGINT}};
    FlatVector::GetData<int64_t>(rids)[0] = rid.Get();
    DataChunk out;
    out.Initialize(table->schema_.GetTypes());
    auto n = MvccFetch(&tm, txn, Heap(), rids, 1, out);
    if (n == 0) {
      return std::nullopt;
    }
    return std::make_pair(out.GetValue(0, 0).GetAs<int32_t>(), out.GetValue(1, 0).GetString());
  }
};

// A txn sees its own uncommitted insert and its own subsequent update.
TEST(MvccWriteTest, OwnWritesVisibleToSelf) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rid = f.Insert(t1, 1, "alice");
  auto v = f.Read(t1, rid);
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(v->first, 1);
  EXPECT_EQ(v->second, "alice");

  f.Update(t1, rid, 1, "alICE");
  v = f.Read(t1, rid);
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(v->second, "alICE");
}

// Another concurrent txn cannot see an uncommitted insert; it becomes visible only after commit.
TEST(MvccWriteTest, UncommittedInsertInvisibleUntilCommit) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rid = f.Insert(t1, 1, "alice");

  auto *other = f.tm.Begin();
  EXPECT_FALSE(f.Read(other, rid).has_value()) << "cannot see t1's uncommitted insert";
  f.tm.Commit(other);

  ASSERT_TRUE(f.tm.Commit(t1));
  auto *later = f.tm.Begin();
  auto v = f.Read(later, rid);
  ASSERT_TRUE(v.has_value());
  EXPECT_EQ(v->second, "alice");
}

// Snapshot isolation: a reader that began before an update commits still sees the old version.
TEST(MvccWriteTest, SnapshotIsolationOldReaderSeesOldVersion) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rid = f.Insert(t1, 1, "v1");
  ASSERT_TRUE(f.tm.Commit(t1));

  auto *old_reader = f.tm.Begin();  // snapshot sees v1

  auto *t2 = f.tm.Begin();
  f.Update(t2, rid, 1, "v2");
  ASSERT_TRUE(f.tm.Commit(t2));

  auto *new_reader = f.tm.Begin();  // snapshot sees v2

  EXPECT_EQ(f.Read(old_reader, rid)->second, "v1") << "old snapshot still sees v1";
  EXPECT_EQ(f.Read(new_reader, rid)->second, "v2") << "new snapshot sees v2";
}

// First-committer-wins: two concurrent updaters of the same row — the second aborts on conflict.
TEST(MvccWriteTest, WriteWriteConflictSecondAborts) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rid = f.Insert(t1, 1, "v1");
  ASSERT_TRUE(f.tm.Commit(t1));

  auto *t2 = f.tm.Begin();
  auto *t3 = f.tm.Begin();
  f.Update(t2, rid, 1, "t2");  // t2 grabs the row (temp-stamps the base); same-length name

  EXPECT_THROW(f.Update(t3, rid, 1, "t3"), ConflictException);
  EXPECT_EQ(t3->GetTransactionState(), TransactionState::TAINTED) << "conflicting writer is tainted";

  ASSERT_TRUE(f.tm.Commit(t2));
  f.tm.Abort(t3);

  auto *reader = f.tm.Begin();
  EXPECT_EQ(f.Read(reader, rid)->second, "t2") << "the winner's write is durable";
}

// Abort restores the committed pre-image (and the aborting txn saw its own change before aborting).
TEST(MvccWriteTest, AbortRestoresPreImage) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rid = f.Insert(t1, 1, "keep");
  ASSERT_TRUE(f.tm.Commit(t1));

  auto *t2 = f.tm.Begin();
  f.Update(t2, rid, 1, "drty");  // same-length name as "keep"
  EXPECT_EQ(f.Read(t2, rid)->second, "drty") << "t2 sees its own change";
  f.tm.Abort(t2);

  auto *reader = f.tm.Begin();
  EXPECT_EQ(f.Read(reader, rid)->second, "keep") << "abort rolled back to the pre-image";
}

// A fresh insert that aborts is invisible to everyone (tombstoned).
TEST(MvccWriteTest, AbortedInsertIsInvisible) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rid = f.Insert(t1, 9, "ghost");
  f.tm.Abort(t1);

  auto *reader = f.tm.Begin();
  EXPECT_FALSE(f.Read(reader, rid).has_value()) << "an aborted insert never becomes visible";
}

// A committed delete hides the row from later snapshots, but an older snapshot still sees it.
TEST(MvccWriteTest, DeleteHidesRowRespectingSnapshots) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rid = f.Insert(t1, 1, "doomed");
  ASSERT_TRUE(f.tm.Commit(t1));

  auto *old_reader = f.tm.Begin();  // sees the row

  auto *t2 = f.tm.Begin();
  f.Delete(t2, rid);
  ASSERT_TRUE(f.tm.Commit(t2));

  auto *new_reader = f.tm.Begin();
  EXPECT_FALSE(f.Read(new_reader, rid).has_value()) << "deleted for later snapshots";
  ASSERT_TRUE(f.Read(old_reader, rid).has_value()) << "still visible to the older snapshot";
  EXPECT_EQ(f.Read(old_reader, rid)->second, "doomed");
}

// A size-changing update (var-length column) is versioned correctly: the writer and later snapshots
// see the resized value, an older snapshot still reconstructs the original size, and a neighbouring
// row on the same page is preserved through the compaction. Also covers grow-then-shrink and abort.
TEST(MvccWriteTest, SizeChangingUpdateIsVersioned) {
  MvccFixture f;
  auto *seed = f.tm.Begin();
  auto a = f.Insert(seed, 1, "ab");  // short
  auto neighbour = f.Insert(seed, 2, "keepme");
  ASSERT_TRUE(f.tm.Commit(seed));

  auto *old_reader = f.tm.Begin();  // sees a = "ab"

  auto *t2 = f.tm.Begin();
  f.Update(t2, a, 1, "a-much-longer-value");  // grow
  ASSERT_TRUE(f.tm.Commit(t2));

  auto *new_reader = f.tm.Begin();
  EXPECT_EQ(f.Read(old_reader, a)->second, "ab") << "old snapshot reconstructs the original size";
  EXPECT_EQ(f.Read(new_reader, a)->second, "a-much-longer-value") << "new snapshot sees the grown value";
  EXPECT_EQ(f.Read(new_reader, neighbour)->second, "keepme") << "neighbour survived the compaction";

  // Shrink it back, then abort a further grow — the committed shrunk value must remain.
  auto *t3 = f.tm.Begin();
  f.Update(t3, a, 1, "z");  // shrink
  ASSERT_TRUE(f.tm.Commit(t3));

  auto *t4 = f.tm.Begin();
  f.Update(t4, a, 1, "grown-then-rolled-back");
  f.tm.Abort(t4);

  auto *final_reader = f.tm.Begin();
  EXPECT_EQ(f.Read(final_reader, a)->second, "z") << "aborted resize rolled back to the shrunk value";
  EXPECT_EQ(f.Read(final_reader, neighbour)->second, "keepme");
}

// A visibility-filtered scan returns each row's snapshot version: an older reader sees the pre-update
// values and the not-yet-deleted row and none of the later insert; a newer reader sees all the changes.
TEST(MvccWriteTest, ScanReflectsEachSnapshot) {
  MvccFixture f;
  auto *seed = f.tm.Begin();
  auto r1 = f.Insert(seed, 1, "aaaa");
  auto r2 = f.Insert(seed, 2, "bbbb");
  f.Insert(seed, 3, "cccc");
  ASSERT_TRUE(f.tm.Commit(seed));

  auto *old_reader = f.tm.Begin();  // snapshot: {1:aaaa, 2:bbbb, 3:cccc}

  auto *w = f.tm.Begin();
  f.Update(w, r1, 1, "AAAA");  // same length
  f.Delete(w, r2);
  f.Insert(w, 4, "dddd");
  ASSERT_TRUE(f.tm.Commit(w));

  auto *new_reader = f.tm.Begin();  // snapshot: {1:AAAA, 3:cccc, 4:dddd}

  auto old_rows = f.ScanAll(old_reader);
  ASSERT_EQ(old_rows.size(), 3U);
  EXPECT_EQ(old_rows[0], std::make_pair(1, std::string("aaaa")));
  EXPECT_EQ(old_rows[1], std::make_pair(2, std::string("bbbb")));
  EXPECT_EQ(old_rows[2], std::make_pair(3, std::string("cccc")));

  auto new_rows = f.ScanAll(new_reader);
  ASSERT_EQ(new_rows.size(), 3U);
  EXPECT_EQ(new_rows[0], std::make_pair(1, std::string("AAAA")));  // updated in place, same RID
  EXPECT_EQ(new_rows[1], std::make_pair(3, std::string("cccc")));  // row 2 deleted
  EXPECT_EQ(new_rows[2], std::make_pair(4, std::string("dddd")));  // later insert now visible
}

// A scan under a snapshot never surfaces another txn's uncommitted insert.
TEST(MvccWriteTest, ScanSkipsUncommittedRows) {
  MvccFixture f;
  auto *seed = f.tm.Begin();
  f.Insert(seed, 1, "real");
  ASSERT_TRUE(f.tm.Commit(seed));

  auto *writer = f.tm.Begin();
  f.Insert(writer, 2, "wip");  // uncommitted

  auto *reader = f.tm.Begin();
  auto rows = f.ScanAll(reader);
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0].second, "real") << "the uncommitted row is not scanned";

  ASSERT_TRUE(f.tm.Commit(writer));
  auto *later = f.tm.Begin();
  EXPECT_EQ(f.ScanAll(later).size(), 2U) << "visible after commit";
}

// A single MvccInsert/MvccUpdate/MvccDelete call operating on a multi-row DataChunk versions every
// row in the batch, not just the first.
TEST(MvccWriteTest, BatchInsertUpdateDelete) {
  MvccFixture f;
  auto *t1 = f.tm.Begin();
  auto rids = f.InsertBatch(t1, {{1, "a"}, {2, "b"}, {3, "c"}});
  ASSERT_EQ(rids.size(), 3U);
  ASSERT_TRUE(f.tm.Commit(t1));

  auto *r1 = f.tm.Begin();
  EXPECT_EQ(f.ScanAll(r1).size(), 3U);

  // Batch update all three, then commit.
  auto *t2 = f.tm.Begin();
  f.UpdateBatch(t2, rids, {{1, "AA"}, {2, "BB"}, {3, "CC"}});
  ASSERT_TRUE(f.tm.Commit(t2));
  auto *r2 = f.tm.Begin();
  auto rows = f.ScanAll(r2);
  ASSERT_EQ(rows.size(), 3U);
  for (auto &row : rows) {
    EXPECT_EQ(row.second.size(), 2U) << "every row in the batch was updated";
  }

  // Batch delete the first two; the third survives.
  auto *t3 = f.tm.Begin();
  f.DeleteBatch(t3, {rids[0], rids[1]});
  ASSERT_TRUE(f.tm.Commit(t3));
  auto *r3 = f.tm.Begin();
  auto after = f.ScanAll(r3);
  ASSERT_EQ(after.size(), 1U);
  EXPECT_EQ(after[0].first, 3);

  // The original snapshot still sees all three unmodified.
  EXPECT_EQ(f.ScanAll(r1).size(), 3U);
}

/** The rows of `txn`'s snapshot, sorted by id. */
static auto SortedRows(MvccFixture &f, Transaction *txn) -> std::vector<std::pair<int32_t, std::string>> {
  std::vector<std::pair<int32_t, std::string>> rows;
  for (auto &row : f.ScanAll(txn)) {
    rows.emplace_back(row.first, row.second);
  }
  std::sort(rows.begin(), rows.end());
  return rows;
}

// Batches are applied a page at a time whatever order their rows come in, and a row written several
// times by one transaction is recorded once: a second rollback of it would delete the restored row.
TEST(MvccWriteTest, ScatteredAndRepeatedRowsCommitAndRollBack) {
  MvccFixture f;
  constexpr int kRows = 600;
  std::vector<std::pair<int32_t, std::string>> original;
  for (int i = 0; i < kRows; i++) {
    original.emplace_back(i, std::string(40, static_cast<char>('a' + i % 26)));
  }
  auto *t0 = f.tm.Begin();
  const auto rids = f.InsertBatch(t0, original);
  ASSERT_TRUE(f.tm.Commit(t0));
  ASSERT_GT(rids.back().GetPageId(), rids.front().GetPageId()) << "the rows must span pages";

  // Rows 0, 7, 14, ... mod 600, so nearly every row is on another page than the one before it; then
  // row 0 twice more in the same batch.
  std::vector<RID> picked;
  std::vector<std::pair<int32_t, std::string>> values;
  auto expected = original;
  for (int i = 0; i < 300; i++) {
    const int row = (i * 157) % kRows;
    picked.push_back(rids[row]);
    values.emplace_back(row, "first " + std::to_string(row));
    expected[row] = values.back();
  }
  for (const auto *value : {"second", "third"}) {
    picked.push_back(rids[0]);
    values.emplace_back(0, value);
  }
  expected[0] = {0, "third"};

  for (const bool commit : {false, true}) {
    auto *reader = f.tm.Begin();
    auto *writer = f.tm.Begin();
    f.UpdateBatch(writer, picked, values);
    f.UpdateBatch(writer, {rids[1], rids[599]}, {{1, "x"}, {599, "y"}});
    f.UpdateBatch(writer, {rids[1], rids[599]}, {original[1], original[599]});
    f.DeleteBatch(writer, {rids[599], rids[2], rids[599]});
    EXPECT_EQ(writer->GetWriteSets().at(f.Oid()).size(),
              300U + (expected[1] == original[1]) + (expected[2] == original[2]) + (expected[599] == original[599]));

    auto after = expected;
    after[1] = original[1];
    after.erase(after.begin() + 599);
    after.erase(after.begin() + 2);
    EXPECT_EQ(SortedRows(f, writer), after);
    EXPECT_EQ(SortedRows(f, reader), original);
    if (commit) {
      ASSERT_TRUE(f.tm.Commit(writer));
    } else {
      f.tm.Abort(writer);
    }
    EXPECT_EQ(SortedRows(f, f.tm.Begin()), commit ? after : original);
    EXPECT_EQ(SortedRows(f, reader), original) << "the older snapshot is unaffected";
    f.tm.Abort(reader);
  }
}

// A conflict part-way through a batch: the rows and pages written before it are rolled back, and the
// other transaction's row is left alone.
TEST(MvccWriteTest, ConflictInTheMiddleOfABatchRollsBack) {
  MvccFixture f;
  std::vector<std::pair<int32_t, std::string>> original;
  for (int i = 0; i < 600; i++) {
    original.emplace_back(i, std::string(40, 'o'));
  }
  auto *t0 = f.tm.Begin();
  const auto rids = f.InsertBatch(t0, original);
  ASSERT_TRUE(f.tm.Commit(t0));

  auto *loser = f.tm.Begin();
  auto *winner = f.tm.Begin();
  f.Update(winner, rids[450], 450, "winner");
  auto values = original;
  for (auto &value : values) {
    value.second = "loser";
  }
  EXPECT_THROW(f.UpdateBatch(loser, rids, values), ConflictException);
  EXPECT_THROW(f.DeleteBatch(loser, {rids[450]}), Exception);
  f.tm.Abort(loser);
  ASSERT_TRUE(f.tm.Commit(winner));

  original[450].second = "winner";
  EXPECT_EQ(SortedRows(f, f.tm.Begin()), original);
}

// A version chain several updates deep: a reader pinned at each historical snapshot must reconstruct
// exactly the version that was current then, walking as many undo logs as needed.
TEST(MvccWriteTest, DeepVersionChain) {
  MvccFixture f;
  auto *t0 = f.tm.Begin();
  auto rid = f.Insert(t0, 1, "v0");
  ASSERT_TRUE(f.tm.Commit(t0));

  std::vector<Transaction *> readers;
  std::vector<std::string> expected;
  readers.push_back(f.tm.Begin());  // snapshot after v0
  expected.emplace_back("v0");

  // Apply four more committed versions, capturing a snapshot after each. Sizes differ deliberately.
  const std::vector<std::string> values{"version-1", "v2", "the-third-value", "4444"};
  for (const auto &v : values) {
    auto *w = f.tm.Begin();
    f.Update(w, rid, 1, v);
    ASSERT_TRUE(f.tm.Commit(w));
    readers.push_back(f.tm.Begin());
    expected.push_back(v);
  }

  // Each reader reconstructs its own snapshot's version out of the 5-deep chain.
  for (size_t i = 0; i < readers.size(); i++) {
    auto got = f.Read(readers[i], rid);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->second, expected[i]) << "reader " << i << " must see its snapshot version";
  }
}

// MVCC across a table that spans several pages: an older snapshot sees the whole original table while
// updates and deletes committed on later pages are invisible to it and visible to a newer snapshot.
TEST(MvccWriteTest, MultiPageVisibility) {
  MvccFixture f;
  constexpr int kRows = 600;
  std::vector<std::pair<int32_t, std::string>> seed_rows;
  seed_rows.reserve(kRows);
  for (int i = 0; i < kRows; i++) {
    seed_rows.emplace_back(i, "r" + std::to_string(i));
  }
  auto *t0 = f.tm.Begin();
  auto rids = f.InsertBatch(t0, seed_rows);
  ASSERT_TRUE(f.tm.Commit(t0));
  ASSERT_NE(f.Heap().GetFirstPageId(), f.Heap().GetLastPageId()) << "the table must span multiple pages";

  auto *old_reader = f.tm.Begin();  // sees all 600 originals

  // Update every 50th row and delete every 70th (spread across pages), then commit.
  auto *t1 = f.tm.Begin();
  int updated = 0;
  int deleted = 0;
  for (int i = 0; i < kRows; i++) {
    if (i % 50 == 0) {
      f.Update(t1, rids[i], i, "U");  // shrink to a short marker (always fits a packed page)
      updated++;
    } else if (i % 70 == 0) {
      f.Delete(t1, rids[i]);
      deleted++;
    }
  }
  ASSERT_TRUE(f.tm.Commit(t1));

  auto *new_reader = f.tm.Begin();
  auto new_rows = f.ScanAll(new_reader);
  EXPECT_EQ(new_rows.size(), static_cast<size_t>(kRows - deleted)) << "deletes removed rows for the new snapshot";
  int updated_seen = 0;
  for (auto &row : new_rows) {
    if (row.second == "U") {
      updated_seen++;
    }
  }
  EXPECT_EQ(updated_seen, updated) << "all updates visible to the new snapshot";

  // The older snapshot is unaffected: it still sees all 600 originals, none updated or deleted.
  auto old_rows = f.ScanAll(old_reader);
  EXPECT_EQ(old_rows.size(), static_cast<size_t>(kRows));
  for (auto &row : old_rows) {
    EXPECT_NE(row.second, "U") << "the old snapshot sees no later update";
  }
}

// Many threads, each in its own txn begun from the same snapshot, race to update the same row. The
// first to temp-stamp the base wins; every other sees the temp stamp and conflicts. Exactly one
// commits — and the whole thing is data-race free under ThreadSanitizer.
TEST(MvccWriteTest, ConcurrentWriteWriteExactlyOneWins) {
  MvccFixture f;
  auto *seed = f.tm.Begin();
  auto rid = f.Insert(seed, 1, "seed");
  ASSERT_TRUE(f.tm.Commit(seed));

  constexpr int kThreads = 8;
  // Begin all txns up front so they share one snapshot (all conflict against the first writer).
  std::vector<Transaction *> txns;
  txns.reserve(kThreads);
  for (int i = 0; i < kThreads; i++) {
    txns.push_back(f.tm.Begin());
  }

  std::atomic<int> committed{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int i = 0; i < kThreads; i++) {
    threads.emplace_back([&f, &committed, rid, txn = txns[i]]() {
      try {
        f.Update(txn, rid, 1, "wonn");  // 4 chars, same size as "seed"
        if (f.tm.Commit(txn)) {
          committed.fetch_add(1);
        }
      } catch (const ConflictException &) {
        f.tm.Abort(txn);  // write-write conflict — this loser rolls back
      }
    });
  }
  for (auto &t : threads) {
    t.join();
  }
  EXPECT_EQ(committed.load(), 1) << "exactly one concurrent writer commits";

  auto *reader = f.tm.Begin();
  EXPECT_EQ(f.Read(reader, rid)->second, "wonn") << "the winner's value is durable";
}

// The room a transaction frees by shortening rows is still there when it rolls back, whoever else is
// short of space in the page: other transactions, or its own longer rows and inserts.
TEST(MvccWriteTest, AbortRestoresRowsThatWereShortened) {
  const std::string old_name(PAGE_SIZE / 3 - 150, 'o');
  MvccFixture f;
  auto *seed = f.tm.Begin();
  const auto rids = f.InsertBatch(seed, {{0, old_name}, {1, old_name}, {2, old_name}});
  ASSERT_EQ(rids[0].GetPageId(), rids[2].GetPageId());
  ASSERT_TRUE(f.tm.Commit(seed));

  auto *t = f.tm.Begin();
  f.Update(t, rids[0], 0, "a");
  auto *other = f.tm.Begin();
  const auto elsewhere = f.Insert(other, 9, std::string(1000, 'n'));
  EXPECT_NE(elsewhere.GetPageId(), rids[0].GetPageId());
  EXPECT_THROW(f.Update(other, rids[1], 1, old_name + std::string(1000, 'n')), ExecutionException);
  f.tm.Abort(other);
  f.Update(t, rids[1], 1, old_name + std::string(1000, 'n'));  // into the room of its own row
  f.tm.Abort(t);

  const std::vector<std::pair<int32_t, std::string>> expected{{0, old_name}, {1, old_name}, {2, old_name}};
  EXPECT_EQ(f.ScanAll(f.tm.Begin()), expected);

  // The row that took the room is one the transaction inserted itself.
  auto *t2 = f.tm.Begin();
  f.Update(t2, rids[0], 0, "a");
  f.Delete(t2, rids[1]);
  f.Update(t2, rids[1], 1, "b");
  f.Update(t2, rids[1], 1, old_name + std::string(1500, 'n'));
  f.tm.Abort(t2);
  EXPECT_EQ(f.ScanAll(f.tm.Begin()), expected);
}

// Random inserts, updates of any size and deletes by several open transactions, in a few nearly full pages.
// Whatever aborts, a new snapshot always sees exactly the committed rows, and an open one its own version.
TEST(MvccWriteTest, RandomResizesCommitAndAbort) {
  using Rows = std::map<int64_t, std::pair<int32_t, std::string>>;  // by RID
  struct Open {
    Transaction *txn_{nullptr};
    Rows sees_;
    std::map<int64_t, bool> wrote_;
  };
  idx_t aborted_by_user = 0;
  for (uint32_t seed = 0; seed < 60; seed++) {
    std::mt19937 rng(seed);
    const auto pick = [&](size_t n) { return static_cast<size_t>(rng() % n); };
    MvccFixture f;
    Rows committed;
    std::vector<Open> open(3);
    int32_t next_id = 0;
    const auto name = [&] {
      return std::string(pick(4) == 0 ? pick(2000) : pick(300), static_cast<char>('a' + pick(26)));
    };
    const auto contents = [](const Rows &rows) {
      std::vector<std::pair<int32_t, std::string>> out;
      for (const auto &[rid, row] : rows) {
        out.push_back(row);
      }
      return out;
    };

    for (int step = 0; step < 400; step++) {
      auto &t = open[pick(open.size())];
      if (t.txn_ == nullptr) {
        t = Open{f.tm.Begin(), committed, {}};
      }
      const auto action = pick(20);
      if (action < 2) {
        const bool commit = action == 0;
        if (commit) {
          ASSERT_TRUE(f.tm.Commit(t.txn_));
          for (const auto &[rid, unused] : t.wrote_) {
            committed.erase(rid);
            if (const auto row = t.sees_.find(rid); row != t.sees_.end()) {
              committed.insert(*row);
            }
          }
        } else {
          ASSERT_NO_THROW(f.tm.Abort(t.txn_)) << "seed " << seed << " step " << step;
          aborted_by_user++;
        }
        t.txn_ = nullptr;
        auto *reader = f.tm.Begin();
        ASSERT_EQ(f.ScanAll(reader), contents(committed)) << "seed " << seed << " step " << step;
        ASSERT_TRUE(f.tm.Commit(reader));
        continue;
      }
      if (action < 6 || t.sees_.empty()) {
        const auto row = std::pair(next_id++, name());
        const auto rid = f.Insert(t.txn_, row.first, row.second).Get();
        t.sees_[rid] = row;
        t.wrote_[rid] = true;
        continue;
      }
      const auto target = std::next(t.sees_.begin(), static_cast<int64_t>(pick(t.sees_.size())));
      const auto rid = target->first;
      try {
        if (action < 9) {
          f.Delete(t.txn_, RID(rid));
          t.sees_.erase(target);
        } else {
          const auto row = std::pair(target->second.first, name());
          f.Update(t.txn_, RID(rid), row.first, row.second);
          target->second = row;
        }
        t.wrote_[rid] = true;
      } catch (const Exception &) {  // a conflict, or no space left in the page
        ASSERT_NO_THROW(f.tm.Abort(t.txn_)) << "seed " << seed << " step " << step;
        t.txn_ = nullptr;
        continue;
      }
      ASSERT_EQ(f.ScanAll(t.txn_), contents(t.sees_)) << "seed " << seed << " step " << step;
    }
  }
  EXPECT_GT(aborted_by_user, 100u);
}

}  // namespace bumblebee
