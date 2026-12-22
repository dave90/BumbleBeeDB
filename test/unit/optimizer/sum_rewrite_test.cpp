//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// sum_rewrite_test.cpp
//
// Identification: test/unit/optimizer/sum_rewrite_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <string>
#include <vector>

#include "execution/plans/aggregation_plan.h"
#include "frontend_test_util.h"
#include "gtest/gtest.h"
#include "optimizer/optimizer.h"
#include "planner/planner.h"

namespace bumblebee {

/** @brief The aggregate functions left in the optimized plan of `query`. */
static auto OptimizedAggregates(const std::string &query) -> std::vector<AggregationType> {
  auto catalog = MakeTestCatalog();
  catalog->CreateTable("w", Schema(std::vector{Column{"i", LogicalType(LogicalTypeId::INTEGER)},
                                               Column{"b", LogicalType(LogicalTypeId::BIGINT)},
                                               Column{"d", LogicalType(LogicalTypeId::DOUBLE)}}));
  auto statements = TryBind(*catalog, query);
  Planner planner(*catalog);
  planner.PlanQuery(*statements[0]);
  Optimizer optimizer(*catalog);
  auto agg = FindPlanNode(optimizer.Optimize(planner.plan_), PlanType::Aggregation);
  EXPECT_NE(agg, nullptr);
  return dynamic_cast<const AggregationPlanNode &>(*agg).GetAggregateTypes();
}

static const std::vector<AggregationType> SUM_AND_COUNT{AggregationType::SumAggregate, AggregationType::CountAggregate};

TEST(SumRewriteTest, SharesOneSumAndOneCount) {
  EXPECT_EQ(OptimizedAggregates("SELECT SUM(i), SUM(i + 1), SUM(2 + i), SUM(i - 3) FROM w"), SUM_AND_COUNT);
  EXPECT_EQ(OptimizedAggregates("SELECT d, SUM(i + 1), SUM(i + 2), SUM(i + 3) FROM w GROUP BY d"), SUM_AND_COUNT);
}

TEST(SumRewriteTest, AppliesOnlyWhenItSavesAggregates) {
  // One SUM(i) and one COUNT(i) instead of two sums: nothing gained.
  EXPECT_EQ(OptimizedAggregates("SELECT SUM(i), SUM(i + 1) FROM w").size(), 2U);
  EXPECT_EQ(OptimizedAggregates("SELECT SUM(i + 1) FROM w"),
            std::vector<AggregationType>{AggregationType::SumAggregate});
}

TEST(SumRewriteTest, LeavesOtherTypesAndShapesAlone) {
  // k * COUNT could overflow for 64-bit operands, and floating-point sums are not exact.
  EXPECT_EQ(OptimizedAggregates("SELECT SUM(b), SUM(b + 1), SUM(b + 2), SUM(b + 3) FROM w").size(), 4U);
  EXPECT_EQ(OptimizedAggregates("SELECT SUM(d), SUM(d + 1), SUM(d + 2), SUM(d + 3) FROM w").size(), 4U);
  EXPECT_EQ(OptimizedAggregates("SELECT SUM(i + 5000000000), SUM(i + 5000000001), SUM(i + 5000000002) FROM w").size(),
            3U);
  EXPECT_EQ(OptimizedAggregates("SELECT SUM(1 - i), SUM(2 - i), SUM(i * 2), SUM(i * 3) FROM w").size(), 4U);
  EXPECT_EQ(OptimizedAggregates(
                "SELECT SUM(DISTINCT i), SUM(DISTINCT i + 1), SUM(DISTINCT i + 2), SUM(DISTINCT i + 3) FROM w")
                .size(),
            4U);
  EXPECT_EQ(OptimizedAggregates("SELECT MIN(i), MIN(i + 1), MIN(i + 2), MIN(i + 3) FROM w").size(), 4U);
}

}  // namespace bumblebee
