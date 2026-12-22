//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// spill_collection_test.cpp
//
// Identification: test/unit/execution/spill/spill_collection_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/spill/spill_collection.h"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "operator_test_util.h"
#include "storage/page/table_page.h"

namespace bumblebee {

/** Rows `(id BIGINT, s VARCHAR, t VARCHAR)` through a spill and back, over a pool of few frames. */
class SpillCollectionTest : public ::testing::Test {
 protected:
  void Append(SpillCollection &spill, const std::vector<TestRow> &rows) {
    DataChunk chunk;
    chunk.Initialize(schema_->GetTypes());
    for (idx_t i = 0; i < rows.size(); i++) {
      for (idx_t c = 0; c < rows[i].size(); c++) {
        chunk.SetValue(c, i, rows[i][c]);
      }
    }
    chunk.SetCardinality(rows.size());
    spill.Append(chunk);
  }

  auto Scan(SpillCollection &spill) -> std::vector<TestRow> {
    std::vector<TestRow> rows;
    auto scan = spill.MakeScan();
    DataChunk chunk;
    chunk.Initialize(schema_->GetTypes());
    while (scan->Next(chunk)) {
      for (idx_t i = 0; i < chunk.GetSize(); i++) {
        rows.push_back({chunk.GetValue(0, i), chunk.GetValue(1, i), chunk.GetValue(2, i)});
      }
    }
    return rows;
  }

  static auto Id(idx_t id) -> Value { return Value(static_cast<int64_t>(id)); }

  static void ExpectRows(const std::vector<TestRow> &actual, const std::vector<TestRow> &expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (idx_t i = 0; i < actual.size(); i++) {
      for (idx_t c = 0; c < actual[i].size(); c++) {
        EXPECT_EQ(actual[i][c].IsNull(), expected[i][c].IsNull()) << "row " << i << " column " << c;
        // EXPECT_TRUE rather than EXPECT_EQ: a failure must not print the long strings.
        EXPECT_TRUE(actual[i][c].ToString() == expected[i][c].ToString()) << "row " << i << " column " << c;
      }
    }
  }

  MemoryDiskManager disk_{4096};
  std::unique_ptr<BufferPoolManager> bpm_ = std::make_unique<BufferPoolManager>(32, &disk_);
  SchemaRef schema_ = MakeSchemaOf({{"id", LogicalType(LogicalTypeId::BIGINT)},
                                    {"s", LogicalType(LogicalTypeId::STRING)},
                                    {"t", LogicalType(LogicalTypeId::STRING)}});
};

// Rows around and far beyond the size of a page come back in order, next to rows that fit (issue #29).
TEST_F(SpillCollectionTest, RowsWiderThanAPage) {
  SpillCollection spill(bpm_.get(), schema_);
  std::vector<TestRow> rows;
  idx_t id = 0;
  for (const size_t size : std::vector<size_t>{0, 11, 12, TablePage::MAX_ROW_SIZE - 64, TablePage::MAX_ROW_SIZE,
                                               TablePage::MAX_ROW_SIZE + 1, PAGE_SIZE, 65536, 200000}) {
    rows.push_back({Id(id++), Value(std::string(size, 'a')), Value("t" + std::to_string(size))});
    rows.push_back({Id(id++), Value::Null(), Value(std::string(size, 'b'))});
    rows.push_back({Id(id++), Value(std::string(size, 'c')), Value(std::string(size / 2, 'd'))});
    rows.push_back({Value::Null(), Value("short"), Value::Null()});
  }
  Append(spill, rows);
  Append(spill, {{Id(1), Value("after"), Value("them")}});
  rows.push_back({Id(1), Value("after"), Value("them")});

  EXPECT_EQ(spill.Count(), rows.size());
  ExpectRows(Scan(spill), rows);
  ExpectRows(Scan(spill), rows);  // a second scan sees the same
}

// Every size at which the row switches from one page to two.
TEST_F(SpillCollectionTest, RowSizeBoundary) {
  SpillCollection spill(bpm_.get(), schema_);
  std::vector<TestRow> rows;
  for (idx_t size = TablePage::MAX_ROW_SIZE - 60; size <= TablePage::MAX_ROW_SIZE + 4; size++) {
    rows.push_back({Id(size), Value(std::string(size, 'x')), Value("t")});
  }
  Append(spill, rows);
  ExpectRows(Scan(spill), rows);
}

TEST_F(SpillCollectionTest, FreeReturnsTheOverflowPages) {
  SpillCollection spill(bpm_.get(), schema_);
  const auto free_before = bpm_->GetFreePages().size();
  Append(spill, {{Id(1), Value(std::string(10 * PAGE_SIZE, 'x')), Value("t")}});
  spill.Free();
  EXPECT_GE(bpm_->GetFreePages().size(), free_before + 10);
}

// The grace join's partitioning tasks append to a partition concurrently.
TEST_F(SpillCollectionTest, ConcurrentAppends) {
  SpillCollection spill(bpm_.get(), schema_);
  const idx_t tasks = 4;
  const idx_t per_task = 40;
  const auto text = [](idx_t id) {
    return std::string(id % 3 == 0 ? 9000 + id : id, static_cast<char>('a' + id % 26));
  };
  std::vector<std::thread> threads;
  for (idx_t t = 0; t < tasks; t++) {
    threads.emplace_back([&, t] {
      for (idx_t i = 0; i < per_task; i += 2) {
        const idx_t id = t * per_task + i;
        Append(spill, {{Id(id), Value(text(id)), Value("t")}, {Id(id + 1), Value(text(id + 1)), Value("t")}});
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  std::map<int64_t, std::string> seen;
  for (const auto &row : Scan(spill)) {
    seen[row[0].GetAs<int64_t>()] = row[1].ToString();
  }
  ASSERT_EQ(seen.size(), tasks * per_task);
  for (const auto &[id, value] : seen) {
    EXPECT_TRUE(value == "'" + text(id) + "'") << "row " << id;
  }
}

}  // namespace bumblebee
