//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// join_key_filter_test.cpp
//
// Identification: test/unit/execution/join_key_filter_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/join/join_key_filter.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "bumblebee_instance.h"
#include "execution/prl_hash_table.h"
#include "gtest/gtest.h"
#include "main/result_writer.h"
#include "type/value.h"
#include "type/vector/data_chunk.h"

namespace bumblebee {

/** @brief A finished join table over one BIGINT key column. */
static auto BuildTable(const std::vector<std::optional<int64_t>> &keys) -> std::unique_ptr<PRLHashTable> {
  const std::vector<LogicalType> types{LogicalTypeId::BIGINT};
  auto table = std::make_unique<PRLHashTable>(types, 1, /*null_equal_keys=*/false);
  for (const auto &key : keys) {
    DataChunk chunk;
    chunk.Initialize(types);
    chunk.SetValue(0, 0, key.has_value() ? Value(*key) : Value::Null(types[0]));
    chunk.SetCardinality(1);
    Vector hashes{LogicalType{LogicalTypeId::UBIGINT}};
    chunk.Hash(hashes);
    SelectionVector sel(1);
    table->AppendUnbuilt(hashes, chunk, sel, PRLHashTable::NonNullKeyRows(chunk, sel));
  }
  table->BuildDirectory();
  return table;
}

/** A table `t(id, g)` of 1,000 rows, ten for each `g`, with an index on `g`. */
class JoinKeyFilterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    instance_.ExecuteSql("CREATE TABLE t (id BIGINT PRIMARY KEY, g BIGINT)", writer_);
    std::string rows;
    for (int i = 0; i < 1000; i++) {
      rows += (i == 0 ? "(" : ", (") + std::to_string(i) + ", " + std::to_string(i % 100) + ")";
    }
    instance_.ExecuteSql("INSERT INTO t VALUES " + rows, writer_);
    instance_.ExecuteSql("CREATE INDEX t_g ON t (g)", writer_);
  }

  BumbleBeeInstance instance_;
  NoopWriter writer_;
};

TEST_F(JoinKeyFilterTest, FindsTheRowsOfThePublishedKeys) {
  JoinKeyFilter filter(instance_.GetCatalog().GetIndex("t_g", "t"), {0}, 1000);
  std::vector<RID> rids;
  EXPECT_FALSE(filter.FindRows(1000, &rids)) << "nothing was published yet";

  filter.Publish(*BuildTable({7, 42, 7, std::nullopt, 5000}));
  ASSERT_TRUE(filter.FindRows(20, &rids));
  EXPECT_EQ(rids.size(), 20U);
  rids.clear();
  EXPECT_FALSE(filter.FindRows(19, &rids));
}

TEST_F(JoinKeyFilterTest, IgnoresABuildSideThatIsTooBig) {
  JoinKeyFilter filter(instance_.GetCatalog().GetIndex("t_g", "t"), {0}, 1000);
  std::vector<std::optional<int64_t>> keys(1000 / JoinKeyFilter::MIN_KEY_SELECTIVITY + 1, 7);
  filter.Publish(*BuildTable(keys));
  std::vector<RID> rids;
  EXPECT_FALSE(filter.FindRows(1000, &rids));
}

/** @brief The rows `lookup` finds, as (id, g), sorted. */
static auto ReadAll(BumbleBeeInstance &instance, FirstRowLookup &lookup) -> std::vector<std::pair<int64_t, int64_t>> {
  auto &heap = dynamic_cast<TableHeap &>(*instance.GetCatalog().GetTable("t")->storage_);
  auto state = heap.BeginParallelScan(nullptr, nullptr, 0);
  std::vector<std::pair<int64_t, int64_t>> rows;
  idx_t begin;
  idx_t end;
  while (lookup.NextMorsel(begin, end)) {
    auto scan = heap.MakeFirstRowScan(state, lookup, begin, end);
    while (true) {
      DataChunk chunk;
      chunk.Initialize({LogicalTypeId::BIGINT, LogicalTypeId::BIGINT});
      if (!scan->Next(chunk, nullptr)) {
        break;
      }
      for (idx_t i = 0; i < chunk.GetSize(); i++) {
        rows.emplace_back(chunk.GetValue(0, i).GetAs<int64_t>(), chunk.GetValue(1, i).GetAs<int64_t>());
      }
    }
  }
  std::sort(rows.begin(), rows.end());
  return rows;
}

TEST_F(JoinKeyFilterTest, FirstRowsReadsOneLiveRowPerKey) {
  using Rows = std::vector<std::pair<int64_t, int64_t>>;
  constexpr idx_t PAGES = 1000;
  JoinKeyFilter filter(instance_.GetCatalog().GetIndex("t_g", "t"), {0}, 1000);
  EXPECT_EQ(filter.FirstRows(PAGES), nullptr) << "nothing was published yet";
  filter.Publish(*BuildTable({7, 42, 7, std::nullopt, 5000}));

  auto lookup = filter.FirstRows(PAGES);
  ASSERT_NE(lookup, nullptr);
  EXPECT_EQ(ReadAll(instance_, *lookup), (Rows{{7, 7}, {42, 42}}));
  EXPECT_EQ(lookup->entries_seen_, 2U);

  // The entries of a deleted and of a changed row come first now.
  instance_.ExecuteSql("DELETE FROM t WHERE id = 7", writer_);
  instance_.ExecuteSql("UPDATE t SET g = 8 WHERE id = 107", writer_);
  lookup = filter.FirstRows(PAGES);
  EXPECT_EQ(ReadAll(instance_, *lookup), (Rows{{42, 42}, {207, 7}}));
  EXPECT_FALSE(lookup->GaveUp());

  instance_.ExecuteSql("DELETE FROM t WHERE g = 7", writer_);
  lookup = filter.FirstRows(PAGES);
  EXPECT_EQ(ReadAll(instance_, *lookup), (Rows{{42, 42}}));
  EXPECT_FALSE(lookup->GaveUp());
}

TEST_F(JoinKeyFilterTest, FirstRowsGivesUp) {
  JoinKeyFilter filter(instance_.GetCatalog().GetIndex("t_g", "t"), {0}, 1000);
  filter.Publish(*BuildTable({7, 42}));
  EXPECT_EQ(filter.FirstRows(0), nullptr) << "more keys than the table is worth";

  instance_.ExecuteSql("DELETE FROM t WHERE g = 7", writer_);
  auto lookup = filter.FirstRows(2);  // of 8 rows; but 10 entries of the key 7 are dead
  ASSERT_NE(lookup, nullptr);
  ReadAll(instance_, *lookup);
  EXPECT_TRUE(lookup->GaveUp());
  idx_t begin;
  idx_t end;
  EXPECT_FALSE(lookup->NextMorsel(begin, end));
}

// With thousands of keys, a sample of them decides first whether the lookup is worth it.
TEST_F(JoinKeyFilterTest, SamplesManyKeys) {
  constexpr idx_t KEYS = 6000;
  const auto find = [&](int64_t different, idx_t limit) -> std::optional<size_t> {
    std::vector<std::optional<int64_t>> keys(KEYS);
    for (idx_t i = 0; i < KEYS; i++) {
      keys[i] = static_cast<int64_t>(i) % different;
    }
    JoinKeyFilter filter(instance_.GetCatalog().GetIndex("t_g", "t"), {0}, KEYS * JoinKeyFilter::MIN_KEY_SELECTIVITY);
    filter.Publish(*BuildTable(keys));
    std::vector<RID> rids;
    return filter.FindRows(limit, &rids) ? std::optional(rids.size()) : std::nullopt;
  };
  EXPECT_EQ(find(KEYS, 3000), 1000U);
  EXPECT_EQ(find(KEYS, 100), std::nullopt);
  // Repeated keys must not count as more rows than they find.
  EXPECT_EQ(find(1, 10), 10U);
  EXPECT_EQ(find(100, 1000), 1000U);
  EXPECT_EQ(find(KEYS / 2, 1500), 1000U);
}

}  // namespace bumblebee
