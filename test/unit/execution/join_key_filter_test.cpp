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
