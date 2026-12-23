//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_build_left_semi_join_test.cpp
//
// Identification: test/unit/execution/operator/join/physical_build_left_semi_join_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/join/physical_build_left_semi_join.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "binder/table_ref/bound_join_ref.h"
#include "execution/operator/join/physical_hash_join.h"
#include "gtest/gtest.h"
#include "operator_test_util.h"

namespace bumblebee {

namespace {

const LogicalType kInt(LogicalTypeId::INTEGER);

auto LeftSchema() -> SchemaRef { return MakeSchemaOf({{"k", kInt}, {"l", kInt}}); }
auto RightSchema() -> SchemaRef { return MakeSchemaOf({{"k", kInt}}); }
auto Row(int32_t a, int32_t b) -> TestRow { return {Value(a), Value(b)}; }
auto Key(int32_t a) -> TestRow { return {Value(a)}; }

auto Rendered(std::vector<TestRow> rows) -> std::vector<std::string> {
  SortRows(rows);
  std::vector<std::string> out;
  for (const auto &row : rows) {
    std::string text;
    for (const auto &value : row) {
      text += (value.IsNull() ? "-" : value.ToString()) + "|";
    }
    out.push_back(text);
  }
  return out;
}

/** @brief Join on column 0, with the operator under test or with the one that hashes the right side. */
auto RunJoin(const std::vector<TestRow> &left, const std::vector<TestRow> &right, JoinType type, bool build_left,
             idx_t chunk_size = 16, std::vector<idx_t> live = {0, 1}) -> std::vector<std::string> {
  OperatorHarness h;
  const auto ls = LeftSchema();
  const auto rs = RightSchema();
  auto l = std::make_unique<RowScan>(ls, left, chunk_size);
  auto r = std::make_unique<RowScan>(rs, right, chunk_size);
  const std::vector<AbstractExpressionRef> lk{ColRef(ls, 0, 0)};
  const std::vector<AbstractExpressionRef> rk{ColRef(rs, 0, 1)};
  std::unique_ptr<PhysicalOperator> join;
  if (build_left) {
    join = std::make_unique<PhysicalBuildLeftSemiJoin>(ls, lk, rk, type, std::move(live), std::move(l), std::move(r));
  } else {
    join = std::make_unique<PhysicalHashJoin>(ls, lk, rk, type, 2, std::move(l), std::move(r));
  }
  RowCollector collector(std::move(join));
  return Rendered(h.Run(collector));
}

}  // namespace

TEST(PhysicalBuildLeftSemiJoinTest, SemiAndAntiWithDuplicatesAndNulls) {
  const std::vector<TestRow> left{Row(1, 10), Row(1, 11), Row(2, 20), Row(9, 90), {Value::Null(kInt), Value(5)}};
  const std::vector<TestRow> right{Key(1), Key(1), Key(2), Key(3), {Value::Null(kInt)}};
  EXPECT_EQ(RunJoin(left, right, JoinType::SEMI, true), (std::vector<std::string>{"1|10|", "1|11|", "2|20|"}));
  auto anti = RunJoin(left, right, JoinType::ANTI, true);
  std::sort(anti.begin(), anti.end());
  EXPECT_EQ(anti, (std::vector<std::string>{"-|5|", "9|90|"})) << "a NULL key matches nothing, so NOT EXISTS keeps it";
}

TEST(PhysicalBuildLeftSemiJoinTest, EmptySides) {
  const std::vector<TestRow> rows{Row(1, 10), Row(2, 20)};
  EXPECT_TRUE(RunJoin({}, {Key(1)}, JoinType::SEMI, true).empty());
  EXPECT_TRUE(RunJoin({}, {Key(1)}, JoinType::ANTI, true).empty());
  EXPECT_TRUE(RunJoin(rows, {}, JoinType::SEMI, true).empty());
  EXPECT_EQ(RunJoin(rows, {}, JoinType::ANTI, true).size(), 2U);
}

// Same rows as the join that hashes the right side, on more than a vector of rows and lists longer than one.
TEST(PhysicalBuildLeftSemiJoinTest, MatchesTheRightBuildingJoin) {
  std::vector<TestRow> left;
  std::vector<TestRow> right;
  for (int i = 0; i < 5000; i++) {
    left.push_back(Row(i % 3 == 0 ? 7 : i, i));
    right.push_back(Key(i % 2 == 0 ? 7 : i * 2));
  }
  for (const auto type : {JoinType::SEMI, JoinType::ANTI}) {
    const auto expected = RunJoin(left, right, type, false, 1000);
    EXPECT_FALSE(expected.empty());
    EXPECT_EQ(RunJoin(left, right, type, true, 1000), expected);
    EXPECT_EQ(RunJoin(left, right, type, true, 7), expected);
  }
}

TEST(PhysicalBuildLeftSemiJoinTest, DeadColumnsComeOutNull) {
  EXPECT_EQ(RunJoin({Row(1, 10), Row(2, 20)}, {Key(2)}, JoinType::SEMI, true, 16, {1}),
            (std::vector<std::string>{"-|20|"}));
  EXPECT_EQ(RunJoin({Row(1, 10), Row(2, 20)}, {Key(2)}, JoinType::ANTI, true, 16, {}),
            (std::vector<std::string>{"-|-|"}));
}

}  // namespace bumblebee
