//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// optimizer_test.cpp
//
// Identification: test/unit/optimizer/optimizer_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <functional>

#include "optimizer/optimizer.h"

#include "execution/expressions/logic_expression.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/hash_join_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "execution/plans/seq_scan_plan.h"
#include "execution/plans/topn_plan.h"
#include "frontend_test_util.h"
#include "gtest/gtest.h"
#include "planner/planner.h"

namespace bumblebee {

/** @brief Bind, plan and optimize a query. */
static auto TryOptimize(const Catalog &catalog, const std::string &query) -> AbstractPlanNodeRef {
  auto statements = TryBind(catalog, query);
  EXPECT_EQ(statements.size(), 1U);
  Planner planner(catalog);
  planner.PlanQuery(*statements[0]);
  Optimizer optimizer(catalog);
  return optimizer.Optimize(planner.plan_);
}

/** @brief Bind and plan a query, without optimizing it. */
static auto TryPlan(const Catalog &catalog, const std::string &query) -> AbstractPlanNodeRef {
  auto statements = TryBind(catalog, query);
  Planner planner(catalog);
  planner.PlanQuery(*statements[0]);
  return planner.plan_;
}

// ---------------------------------------------------------------------------
// MergeProjection
// ---------------------------------------------------------------------------

TEST(OptimizerTest, MergeProjectionRemovesIdentityProjection) {
  auto catalog = MakeTestCatalog();
  // `SELECT *` plans as a projection that re-emits every column unchanged.
  EXPECT_EQ(CountPlanNodes(TryPlan(*catalog, "SELECT * FROM y"), PlanType::Projection), 1U);

  auto plan = TryOptimize(*catalog, "SELECT * FROM y");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Projection), 0U);
  EXPECT_EQ(plan->GetType(), PlanType::SeqScan);
  // The projection is gone but its schema — which carries the column names — remains.
  EXPECT_EQ(plan->OutputSchema().GetColumnCount(), 5U);
}

TEST(OptimizerTest, MergeProjectionKeepsARealProjection) {
  auto catalog = MakeTestCatalog();
  // This one reorders columns, so it is not an identity.
  auto plan = TryOptimize(*catalog, "SELECT z, x FROM y");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Projection), 1U);
}

// ---------------------------------------------------------------------------
// EliminateTrueFilter / MergeFilterNLJ
// ---------------------------------------------------------------------------

TEST(OptimizerTest, MergeFilterNLJ) {
  auto catalog = MakeTestCatalog();
  // The planner emits a cross product plus a separate Filter.
  auto unoptimized = TryPlan(*catalog, "SELECT * FROM a, b WHERE a.x = b.y");
  EXPECT_EQ(CountPlanNodes(unoptimized, PlanType::Filter), 1U);

  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.y");
  // The filter has been folded into the join, so no Filter node survives.
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);
}

TEST(OptimizerTest, EliminateTrueFilter) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b");
  // A bare cross product: the always-true predicate must not survive as a Filter.
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 1U);
}

// ---------------------------------------------------------------------------
// NLJAsHashJoin
// ---------------------------------------------------------------------------

TEST(OptimizerTest, NLJAsHashJoin) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.y");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 1U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);

  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  const auto &hash_join = dynamic_cast<const HashJoinPlanNode &>(*join);
  ASSERT_EQ(hash_join.LeftJoinKeyExpressions().size(), 1U);
  ASSERT_EQ(hash_join.RightJoinKeyExpressions().size(), 1U);
  // The left key addresses input 0 and the right key input 1.
  EXPECT_EQ(hash_join.LeftJoinKeyExpressions()[0]->ToString(), "#0.0");
  EXPECT_EQ(hash_join.RightJoinKeyExpressions()[0]->ToString(), "#1.1");
}

TEST(OptimizerTest, NLJAsHashJoinMultipleKeys) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.x AND a.y = b.y");
  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  const auto &hash_join = dynamic_cast<const HashJoinPlanNode &>(*join);
  EXPECT_EQ(hash_join.LeftJoinKeyExpressions().size(), 2U);
  EXPECT_EQ(hash_join.RightJoinKeyExpressions().size(), 2U);
}

TEST(OptimizerTest, NLJAsHashJoinNormalizesReversedKeys) {
  auto catalog = MakeTestCatalog();
  // Written the other way round: `b.y = a.x`. The left key must still be the one
  // from the left input.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE b.y = a.x");
  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  const auto &hash_join = dynamic_cast<const HashJoinPlanNode &>(*join);
  EXPECT_EQ(hash_join.LeftJoinKeyExpressions()[0]->ToString(), "#0.0");
  EXPECT_EQ(hash_join.RightJoinKeyExpressions()[0]->ToString(), "#1.1");
}

TEST(OptimizerTest, DisjunctiveJoinStaysNestedLoop) {
  auto catalog = MakeTestCatalog();
  // A single hash table cannot answer an OR, so this must remain a nested loop join.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.x OR a.y = b.y");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 0U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 1U);
}

// One key is enough for a hash join: whatever else the condition says is tested on the key matches.
TEST(OptimizerTest, HashJoinKeepsTheRestOfTheConditionAsResidual) {
  auto catalog = MakeTestCatalog();
  for (const std::string rest : {"a.y < b.y", "(a.y = 1 OR b.y = 2)", "a.y <> b.y AND a.y + b.y > 3"}) {
    for (const std::string join : {"JOIN", "LEFT JOIN"}) {
      auto plan = TryOptimize(*catalog, "SELECT * FROM a " + join + " b ON a.x = b.x AND " + rest);
      EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U) << join << " " << rest;
      auto node = FindPlanNode(plan, PlanType::HashJoin);
      ASSERT_NE(node, nullptr);
      const auto &hash_join = dynamic_cast<const HashJoinPlanNode &>(*node);
      EXPECT_EQ(hash_join.LeftJoinKeyExpressions().size(), 1U);
      EXPECT_NE(hash_join.residual_, nullptr) << join << " " << rest;
    }
  }
}

// ON terms of a LEFT join: one on the right side filters the right input; one on the left side must stay
// in the join, whose rows are padded and not dropped when it fails.
TEST(OptimizerTest, LeftJoinPushesOnlyRightSideOnTerms) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM a LEFT JOIN b ON a.x = b.x AND b.y > 5 AND a.y > 7");
  auto node = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(node, nullptr);
  const auto &join = dynamic_cast<const HashJoinPlanNode &>(*node);
  ASSERT_NE(join.residual_, nullptr);
  EXPECT_EQ(join.residual_->ToString(), "(#0.1>7)");
  const auto &left = dynamic_cast<const SeqScanPlanNode &>(*join.GetLeftPlan());
  const auto &right = dynamic_cast<const SeqScanPlanNode &>(*join.GetRightPlan());
  EXPECT_EQ(left.filter_predicate_, nullptr);
  ASSERT_NE(right.filter_predicate_, nullptr);
  EXPECT_EQ(right.filter_predicate_->ToString(), "(#0.1>5)");
}

TEST(OptimizerTest, NonEquiJoinStaysNestedLoop) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x > b.x");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 0U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 1U);
}

// ---------------------------------------------------------------------------
// MergeFilterScan
// ---------------------------------------------------------------------------

TEST(OptimizerTest, MergeFilterScan) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM y WHERE x = 1");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);

  auto scan = FindPlanNode(plan, PlanType::SeqScan);
  ASSERT_NE(scan, nullptr);
  const auto &seq_scan = dynamic_cast<const SeqScanPlanNode &>(*scan);
  ASSERT_NE(seq_scan.filter_predicate_, nullptr);
  EXPECT_EQ(seq_scan.filter_predicate_->ToString(), "(#0.0=1)");
}

// ---------------------------------------------------------------------------
// SortLimitAsTopN
// ---------------------------------------------------------------------------

TEST(OptimizerTest, SortLimitAsTopN) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM y ORDER BY x LIMIT 10");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::TopN), 1U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Sort), 0U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Limit), 0U);

  auto topn = FindPlanNode(plan, PlanType::TopN);
  ASSERT_NE(topn, nullptr);
  const auto &topn_plan = dynamic_cast<const TopNPlanNode &>(*topn);
  EXPECT_EQ(topn_plan.GetN(), 10U);
  EXPECT_EQ(topn_plan.GetOrderBy().size(), 1U);
}

TEST(OptimizerTest, SortWithoutLimitStaysASort) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM y ORDER BY x");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Sort), 1U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::TopN), 0U);
}

TEST(OptimizerTest, LimitWithoutSortStaysALimit) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM y LIMIT 10");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Limit), 1U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::TopN), 0U);
}

// ---------------------------------------------------------------------------
// FilterPushDown — and the composite query it exists to make work
// ---------------------------------------------------------------------------

TEST(OptimizerTest, FilterPushDownSplitsAMixedJoinPredicate) {
  auto catalog = MakeTestCatalog();
  // The crux: `a.x = b.x` is a join key but `a.y > 10` is a single-table filter.
  // Without pushdown, NLJAsHashJoin sees a predicate it cannot fully turn into keys
  // and gives up, leaving a quadratic nested loop join.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.x AND a.y > 10");

  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 1U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  // The single-table conjunct ends up in the scan of `a`, not on the join.
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);

  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  const auto &left_scan = dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(0));
  ASSERT_NE(left_scan.filter_predicate_, nullptr);
  // Re-based: inside the join it was `#0.1`, below the join it addresses `a` directly.
  EXPECT_EQ(left_scan.filter_predicate_->ToString(), "(#0.1>10)");

  // The right side has no predicate of its own.
  const auto &right_scan = dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(1));
  EXPECT_EQ(right_scan.filter_predicate_, nullptr);
}

TEST(OptimizerTest, FilterPushDownPushesToBothSides) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.x AND a.y > 10 AND b.y < 5");
  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  EXPECT_NE(dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(0)).filter_predicate_, nullptr);
  EXPECT_NE(dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(1)).filter_predicate_, nullptr);
}

TEST(OptimizerTest, FilterPushDownWorksThroughExplicitInnerJoinOn) {
  auto catalog = MakeTestCatalog();
  // Same intent as the comma-join case, but written as `INNER JOIN ... ON`. The ON
  // clause leaves the join with a live predicate, so MergeFilterNLJ must conjoin the
  // WHERE filter into it (rather than bailing) for pushdown to then split it out.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a JOIN b ON a.x = b.x WHERE a.y > 10");

  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 1U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  // The filter reaches the scan of `a` — no stray Filter node is left above the join.
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);

  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  const auto &left_scan = dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(0));
  ASSERT_NE(left_scan.filter_predicate_, nullptr);
  EXPECT_EQ(left_scan.filter_predicate_->ToString(), "(#0.1>10)");
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(1)).filter_predicate_, nullptr);
}

TEST(OptimizerTest, FilterPushDownPushesBothSidesThroughInnerJoinOn) {
  auto catalog = MakeTestCatalog();
  // Two single-table conjuncts in the WHERE, one per side, on top of an explicit ON key.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a JOIN b ON a.x = b.x WHERE a.y > 10 AND b.y < 5");

  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 1U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);

  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  const auto &left_scan = dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(0));
  const auto &right_scan = dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(1));
  ASSERT_NE(left_scan.filter_predicate_, nullptr);
  ASSERT_NE(right_scan.filter_predicate_, nullptr);
  EXPECT_EQ(left_scan.filter_predicate_->ToString(), "(#0.1>10)");
  EXPECT_EQ(right_scan.filter_predicate_->ToString(), "(#0.1<5)");
}

TEST(OptimizerTest, RightJoinIsASwappedLeftHashJoin) {
  auto catalog = MakeTestCatalog();
  // The preserved side becomes the left one, and a projection restores the column order. The WHERE filter
  // runs after null-padding, so it must survive above the join, as for a LEFT join.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a RIGHT JOIN b ON a.x = b.x WHERE b.y > 10");

  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 1U);
  auto node = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(node, nullptr);
  const auto &join = dynamic_cast<const HashJoinPlanNode &>(*node);
  EXPECT_EQ(join.GetJoinType(), JoinType::LEFT);
  const auto &preserved = dynamic_cast<const SeqScanPlanNode &>(*join.GetLeftPlan());
  EXPECT_EQ(preserved.table_name_, "b");
  EXPECT_EQ(preserved.filter_predicate_, nullptr);
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join.GetRightPlan()).filter_predicate_, nullptr);
  EXPECT_EQ(plan->OutputSchema().GetColumn(0).GetName(), "a.x");
}

TEST(OptimizerTest, FilterPushDownLeavesOuterJoinWhereFilterAlone) {
  auto catalog = MakeTestCatalog();
  // A WHERE filter on a LEFT join runs after null-padding, so it is NOT equivalent to
  // an ON predicate and must not be folded into (nor pushed below) the join.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a LEFT JOIN b ON a.x = b.x WHERE a.y > 10");

  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 1U);
  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  // Neither scan absorbs the filter — it stays above the join.
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(0)).filter_predicate_, nullptr);
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(1)).filter_predicate_, nullptr);
}

TEST(OptimizerTest, FilterPushDownTurnsEveryLevelOfAMultiTableJoinIntoAHashJoin) {
  auto catalog = MakeTestCatalog();
  // The regression this rule exists to prevent: the planner nests the three tables as
  // (a JOIN b) JOIN d cross products, and MergeFilterNLJ folds the WHERE only into the
  // outermost one — so without recursive pushdown the inner (a, b) join stays a full
  // cross product with a Filter on top. Every level must become a hash join instead.
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b, d WHERE a.x = b.x AND b.y = d.y AND a.y > 10");

  // Every level is a hash join and no cross product survives — the invariant this guards. (The
  // cost-based join-order pass now picks the bushy shape and tops the region with a projection that
  // restores column order, so we assert the invariant rather than a fixed left-deep shape.)
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 2U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);

  // The single-table `a.y > 10` still reaches a scan, wherever `a` ends up in the reordered tree.
  std::function<const SeqScanPlanNode *(const AbstractPlanNodeRef &)> find_filtered_scan =
      [&](const AbstractPlanNodeRef &n) -> const SeqScanPlanNode * {
    if (n->GetType() == PlanType::SeqScan) {
      const auto &scan = dynamic_cast<const SeqScanPlanNode &>(*n);
      if (scan.filter_predicate_ != nullptr && scan.filter_predicate_->ToString() == "(#0.1>10)") {
        return &scan;
      }
    }
    for (const auto &child : n->GetChildren()) {
      if (const auto *found = find_filtered_scan(child); found != nullptr) {
        return found;
      }
    }
    return nullptr;
  };
  EXPECT_NE(find_filtered_scan(plan), nullptr) << "the a.y > 10 predicate did not reach a scan";
}

/** @brief The scan filter predicate on table `table` anywhere in `plan`, as a string ("" if unfiltered/absent). */
static auto ScanFilterOf(const AbstractPlanNodeRef &plan, const std::string &table) -> std::string {
  if (plan->GetType() == PlanType::SeqScan) {
    const auto &scan = dynamic_cast<const SeqScanPlanNode &>(*plan);
    if (scan.table_name_ == table) {
      return scan.filter_predicate_ != nullptr ? scan.filter_predicate_->ToString() : "";
    }
  }
  for (const auto &child : plan->GetChildren()) {
    if (auto found = ScanFilterOf(child, table); !found.empty()) {
      return found;
    }
  }
  return "";
}

TEST(OptimizerTest, JoinOrderDerivesLeafFiltersFromACrossTableOr) {
  auto catalog = MakeTestCatalog();
  // TPC-H Q7's shape: an OR of per-pair conjunctions across two tables. Each table is constrained by
  // every disjunct, so `(a.y = 1 OR a.y = 3)` and `(d.y = 2 OR d.y = 4)` are implied and must reach
  // the scans — without them the OR is only checkable after the joins it could have shrunk.
  auto plan = TryOptimize(*catalog,
                          "SELECT * FROM a, b, d WHERE a.x = b.x AND b.y = d.x AND "
                          "((a.y = 1 AND d.y = 2) OR (a.y = 3 AND d.y = 4))");
  EXPECT_EQ(ScanFilterOf(plan, "a"), "((#0.1=1)or(#0.1=3))");
  EXPECT_EQ(ScanFilterOf(plan, "d"), "((#0.1=2)or(#0.1=4))");
  EXPECT_EQ(ScanFilterOf(plan, "b"), "") << "b appears in no disjunct";
  // The original OR is kept (the derived filters are implied, not equivalent): the join of the second of
  // the two tables tests it on its key matches.
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 2U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  const auto top_join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(top_join, nullptr);
  const auto &residual = dynamic_cast<const HashJoinPlanNode &>(*top_join).residual_;
  ASSERT_NE(residual, nullptr) << plan->ToString();
  EXPECT_TRUE(LogicExpression::HasOrPredicate(residual));

  // A table that some disjunct leaves unconstrained gets no derived filter: `a.y = 3` alone says
  // nothing about d, so only a is filtered.
  auto partial = TryOptimize(*catalog,
                             "SELECT * FROM a, b, d WHERE a.x = b.x AND b.y = d.x AND "
                             "((a.y = 1 AND d.y = 2) OR a.y = 3)");
  EXPECT_EQ(ScanFilterOf(partial, "a"), "((#0.1=1)or(#0.1=3))");
  EXPECT_EQ(ScanFilterOf(partial, "d"), "");
}

TEST(OptimizerTest, TwoTableJoinBuildsOnTheSmallerSide) {
  auto catalog = MakeTestCatalog();
  // The physical INNER hash join always builds child 0, and the planner emits FROM order — so
  // `FROM t2_10k, t1_1k` would build a 10k-row hash table to probe 1k rows. The join-order pass
  // must swap the smaller estimated side into the build slot (and restore the column order with a
  // projection on top).
  auto plan = TryOptimize(*catalog, "SELECT * FROM t2_10k, t1_1k WHERE v3 = v1");

  const auto join_node = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join_node, nullptr);
  const auto &join = dynamic_cast<const HashJoinPlanNode &>(*join_node);
  ASSERT_EQ(join.GetLeftPlan()->GetType(), PlanType::SeqScan);
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join.GetLeftPlan()).table_name_, "t1_1k")
      << "the smaller side must be child 0, the build side";

  // The FROM order that already builds on the smaller side is left exactly as it was.
  auto untouched = TryOptimize(*catalog, "SELECT * FROM t1_1k, t2_10k WHERE v1 = v3");
  const auto j2 = FindPlanNode(untouched, PlanType::HashJoin);
  ASSERT_NE(j2, nullptr);
  const auto &join2 = dynamic_cast<const HashJoinPlanNode &>(*j2);
  ASSERT_EQ(join2.GetLeftPlan()->GetType(), PlanType::SeqScan);
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join2.GetLeftPlan()).table_name_, "t1_1k");
}

TEST(OptimizerTest, ColumnPruningAnnotatesTheJoinBuildSide) {
  auto catalog = MakeTestCatalog();
  // Only b.y is read from the build side above the join (v3=b.x is a key, stored in its own layout
  // slot), so the annotation must carry exactly that column — the physical join then stores and
  // gathers one column instead of the build child's full width.
  auto plan = TryOptimize(*catalog, "SELECT a.x, b.y FROM a, b WHERE a.x = b.x");
  const auto join_node = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join_node, nullptr);
  const auto &join = dynamic_cast<const HashJoinPlanNode &>(*join_node);
  ASSERT_TRUE(join.build_live_annotated_);
  // The build side is whichever child the physical convention hashes (left for INNER); its live
  // set holds exactly the one payload column the SELECT reads from that side.
  EXPECT_EQ(join.build_live_columns_.size(), 1U);
  // The same for the probe side, which the out-of-core join spills as well.
  EXPECT_EQ(join.probe_live_columns_.size(), 1U);
}

TEST(OptimizerTest, FilterPushDownDoesNotCrossAnOuterJoin) {
  auto catalog = MakeTestCatalog();
  // The inner join to `d` must become a hash join, but the WHERE predicate on the
  // LEFT join's output must NOT be pushed into the LEFT join — it runs after
  // null-padding. It settles as a Filter directly above the preserved LEFT join.
  auto plan = TryOptimize(*catalog, "SELECT * FROM (a LEFT JOIN b ON a.x = b.x), d WHERE a.x = d.x AND a.y > 10");

  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 2U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  // Exactly one Filter survives — the `a.y > 10` sitting above the LEFT join.
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 1U);

  auto left_join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(left_join, nullptr);
  // Neither scan under the LEFT join absorbed the WHERE predicate.
  const auto &filter = dynamic_cast<const FilterPlanNode &>(*FindPlanNode(plan, PlanType::Filter));
  EXPECT_EQ(filter.GetChildAt(0)->GetType(), PlanType::HashJoin);
  const auto &left = dynamic_cast<const HashJoinPlanNode &>(*filter.GetChildAt(0));
  EXPECT_EQ(left.GetJoinType(), JoinType::LEFT);
}

TEST(OptimizerTest, FilterPushDownLeavesAPureJoinPredicateAlone) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.x");
  auto join = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(join, nullptr);
  // Nothing to push: both scans stay bare.
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(0)).filter_predicate_, nullptr);
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*join->GetChildAt(1)).filter_predicate_, nullptr);
}

// ---------------------------------------------------------------------------
// ColumnPruning is a stub. This test documents that, and will fail loudly when
// someone implements it — which is the point.
// ---------------------------------------------------------------------------

TEST(OptimizerTest, ColumnPruningIsStillAStub) {
  auto catalog = MakeTestCatalog();
  // The scan reads all five columns of `y` even though only `x` is ever used.
  auto plan = TryOptimize(*catalog, "SELECT x FROM y");
  auto scan = FindPlanNode(plan, PlanType::SeqScan);
  ASSERT_NE(scan, nullptr);
  EXPECT_EQ(scan->OutputSchema().GetColumnCount(), 5U) << "column pruning appears to be implemented; update this test";
}

// ---------------------------------------------------------------------------
// Pass skipping: a rewrite whose trigger node is absent walks AND rebuilds the tree for nothing,
// which is real time on the small statements a DML workload is made of. Skipping it must not
// change any plan — these pin the shapes that DO need each group of passes.
// ---------------------------------------------------------------------------

TEST(OptimizerTest, SkippingInapplicablePassesLeavesPlansUnchanged) {
  auto catalog = MakeTestCatalog();
  // A join query still gets the whole join/filter group: cross product -> hash join, filter merged.
  auto join_plan = TryOptimize(*catalog, "SELECT * FROM a, b WHERE a.x = b.y");
  EXPECT_EQ(CountPlanNodes(join_plan, PlanType::HashJoin), 1U);
  EXPECT_EQ(CountPlanNodes(join_plan, PlanType::NestedLoopJoin), 0U);

  // A filter with no join still reaches the scan.
  auto filter_plan = TryOptimize(*catalog, "SELECT x FROM y WHERE z = 1");
  auto scan = FindPlanNode(filter_plan, PlanType::SeqScan);
  ASSERT_NE(scan, nullptr);
  EXPECT_NE(dynamic_cast<const SeqScanPlanNode &>(*scan).filter_predicate_, nullptr);

  // ORDER BY + LIMIT still collapses to TopN.
  auto topn_plan = TryOptimize(*catalog, "SELECT x FROM y ORDER BY x LIMIT 3");
  EXPECT_EQ(CountPlanNodes(topn_plan, PlanType::TopN), 1U);
  EXPECT_EQ(CountPlanNodes(topn_plan, PlanType::Sort), 0U);

  // An OFFSET travels into the TopN; without a LIMIT nothing bounds the heap, so the Sort stays.
  auto offset_plan = TryOptimize(*catalog, "SELECT x FROM y ORDER BY x LIMIT 3 OFFSET 7");
  auto offset_topn = FindPlanNode(offset_plan, PlanType::TopN);
  ASSERT_NE(offset_topn, nullptr);
  EXPECT_EQ(dynamic_cast<const TopNPlanNode &>(*offset_topn).GetN(), 3U);
  EXPECT_EQ(dynamic_cast<const TopNPlanNode &>(*offset_topn).GetOffset(), 7U);
  auto offset_only_plan = TryOptimize(*catalog, "SELECT x FROM y ORDER BY x OFFSET 7");
  EXPECT_EQ(CountPlanNodes(offset_only_plan, PlanType::TopN), 0U);
  EXPECT_EQ(CountPlanNodes(offset_only_plan, PlanType::Sort), 1U);

  // And a plan with none of those trigger nodes (INSERT ... VALUES) survives with its shape intact.
  auto insert_plan = TryOptimize(*catalog, "INSERT INTO a VALUES (1, 2)");
  EXPECT_EQ(CountPlanNodes(insert_plan, PlanType::Insert), 1U);
  EXPECT_EQ(CountPlanNodes(insert_plan, PlanType::Values), 1U);
}

// ---------------------------------------------------------------------------
// Join ordering
// ---------------------------------------------------------------------------

/** @brief The hash join whose two inputs are the scans of `left` and `right`, in either order, or nullptr. */
static auto FindJoinOfScans(const AbstractPlanNodeRef &plan, const std::string &left, const std::string &right)
    -> AbstractPlanNodeRef {
  if (plan->GetType() == PlanType::HashJoin) {
    const auto *l = dynamic_cast<const SeqScanPlanNode *>(plan->GetChildAt(0).get());
    const auto *r = dynamic_cast<const SeqScanPlanNode *>(plan->GetChildAt(1).get());
    if (l != nullptr && r != nullptr &&
        ((l->table_name_ == left && r->table_name_ == right) || (l->table_name_ == right && r->table_name_ == left))) {
      return plan;
    }
  }
  for (const auto &child : plan->GetChildren()) {
    if (auto found = FindJoinOfScans(child, left, right); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

// The shape of TPC-H q09. The two big tables share a two-column key: taking its columns for independent
// makes their join look tiny and puts it first. The filtered part must come first, joined to partsupp by
// the equality the query only implies.
TEST(OptimizerTest, JoinOrderDoesNotStartFromTheTwoColumnKey) {
  Catalog catalog;
  const auto kInt = LogicalType(LogicalTypeId::INTEGER);
  catalog.CreateTable("part_10k", Schema(std::vector{Column{"p_pk", kInt}, Column{"p_size", kInt}}));
  catalog.CreateTable("supplier_1k", Schema(std::vector{Column{"s_sk", kInt}, Column{"s_name", kInt}}));
  catalog.CreateTable("lineitem_1m", Schema(std::vector{Column{"l_pk", kInt}, Column{"l_sk", kInt}}));
  catalog.CreateTable("partsupp_50k", Schema(std::vector{Column{"ps_pk", kInt}, Column{"ps_sk", kInt}}));
  auto plan = TryOptimize(catalog,
                          "SELECT count(*) FROM part_10k, supplier_1k, lineitem_1m, partsupp_50k WHERE s_sk = l_sk AND "
                          "ps_sk = l_sk AND ps_pk = l_pk AND p_pk = l_pk AND p_size > 5");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 3U);
  EXPECT_EQ(FindJoinOfScans(plan, "partsupp_50k", "lineitem_1m"), nullptr) << plan->ToString();
  EXPECT_NE(FindJoinOfScans(plan, "part_10k", "partsupp_50k"), nullptr) << plan->ToString();
  // Every key is joined on once: the implied and the written equality are the same condition.
  const std::function<void(const AbstractPlanNodeRef &)> check = [&](const AbstractPlanNodeRef &node) {
    if (node->GetType() == PlanType::HashJoin) {
      EXPECT_LE(dynamic_cast<const HashJoinPlanNode &>(*node).LeftJoinKeyExpressions().size(), 2U);
    }
    for (const auto &child : node->GetChildren()) {
      check(child);
    }
  };
  check(plan);
}

// Two columns of one table equal to the same column: joining on one of them does not check the other.
TEST(OptimizerTest, JoinOrderKeepsBothKeysOfOneTable) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT count(*) FROM t2_10k, t1_1k, a WHERE v3 = v1 AND v4 = v1 AND v1 = a.x");
  idx_t keys = 0;
  const std::function<void(const AbstractPlanNodeRef &)> count = [&](const AbstractPlanNodeRef &node) {
    if (node->GetType() == PlanType::HashJoin) {
      keys += dynamic_cast<const HashJoinPlanNode &>(*node).LeftJoinKeyExpressions().size();
    }
    for (const auto &child : node->GetChildren()) {
      count(child);
    }
  };
  count(plan);
  EXPECT_EQ(keys, 3U) << plan->ToString();
}

// A subquery in FROM is sized from its own plan: the join builds on the smaller side (child 0).
TEST(OptimizerTest, JoinOrderSizesASubqueryFromItsPlan) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(*catalog, "SELECT count(*) FROM (SELECT v3 + 1 AS k FROM t2_10k) s, t1_1k WHERE s.k = v1");
  auto node = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(node, nullptr);
  EXPECT_EQ(node->GetChildAt(0)->GetType(), PlanType::SeqScan) << plan->ToString();

  // One row, however big the table under it.
  plan = TryOptimize(*catalog, "SELECT count(*) FROM t1_1k, (SELECT max(v3) AS k FROM t2_10k) s WHERE s.k = v1");
  node = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(node, nullptr);
  EXPECT_NE(node->GetChildAt(0)->GetType(), PlanType::SeqScan) << plan->ToString();
}

// ---------------------------------------------------------------------------
// SEMI joins, shared OR conditions
// ---------------------------------------------------------------------------

static auto FindJoinOfType(const AbstractPlanNodeRef &plan, JoinType type) -> const HashJoinPlanNode * {
  if (const auto *join = dynamic_cast<const HashJoinPlanNode *>(plan.get());
      join != nullptr && join->GetJoinType() == type) {
    return join;
  }
  for (const auto &child : plan->GetChildren()) {
    if (const auto *found = FindJoinOfType(child, type); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

// `IN` on one table of a join is applied to that table, filters included, not to the joined rows.
TEST(OptimizerTest, SemiJoinMovesBelowTheJoinsItSitsOn) {
  auto catalog = MakeTestCatalog();
  auto plan = TryOptimize(
      *catalog, "SELECT a.y FROM a, b, d WHERE a.x = b.x AND b.y = d.x AND b.y > 3 AND b.y IN (SELECT x FROM y)");
  const auto *semi = FindJoinOfType(plan, JoinType::SEMI);
  ASSERT_NE(semi, nullptr);
  ASSERT_EQ(semi->GetLeftPlan()->GetType(), PlanType::SeqScan) << plan->ToString();
  const auto &scan = dynamic_cast<const SeqScanPlanNode &>(*semi->GetLeftPlan());
  EXPECT_EQ(scan.table_name_, "b");
  ASSERT_NE(scan.filter_predicate_, nullptr) << "the filter belongs in the scan, below the SEMI join";
  EXPECT_EQ(semi->LeftJoinKeyExpressions()[0]->ToString(), "#0.1");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);

  // The null-extended side of a LEFT join is not a place for it, and an ANTI join is left alone.
  plan = TryOptimize(*catalog, "SELECT a.y FROM a LEFT JOIN b ON a.x = b.x WHERE b.y IN (SELECT x FROM y)");
  semi = FindJoinOfType(plan, JoinType::SEMI);
  ASSERT_NE(semi, nullptr);
  EXPECT_EQ(semi->GetLeftPlan()->GetType(), PlanType::HashJoin) << plan->ToString();
  plan = TryOptimize(*catalog, "SELECT a.y FROM a, b WHERE a.x = b.x AND b.y NOT IN (SELECT x FROM y)");
  const auto *anti = FindJoinOfType(plan, JoinType::ANTI);
  ASSERT_NE(anti, nullptr);
  EXPECT_NE(anti->GetLeftPlan()->GetType(), PlanType::SeqScan) << plan->ToString();
}

TEST(OptimizerTest, SemiAndAntiJoinsBuildOnAMuchSmallerLeftSide) {
  auto catalog = MakeTestCatalog();
  const auto builds_left = [&](const std::string &query, JoinType type) {
    const auto plan = TryOptimize(*catalog, query);
    const auto *join = FindJoinOfType(plan, type);
    EXPECT_NE(join, nullptr) << query;
    return join != nullptr && join->build_left_;
  };
  EXPECT_TRUE(builds_left("SELECT * FROM t1_1k WHERE v1 IN (SELECT v3 FROM t2_10k)", JoinType::SEMI));
  EXPECT_TRUE(builds_left("SELECT * FROM t1_1k WHERE NOT EXISTS (SELECT * FROM t2_10k WHERE v3 = v1)", JoinType::ANTI));
  EXPECT_FALSE(builds_left("SELECT * FROM t2_10k WHERE v3 IN (SELECT v1 FROM t1_1k)", JoinType::SEMI));
  // NOT IN must know whether the right side holds a NULL before it returns anything.
  EXPECT_FALSE(builds_left("SELECT * FROM t1_1k WHERE v1 NOT IN (SELECT v3 FROM t2_10k)", JoinType::ANTI));
}

TEST(OptimizerTest, SharedOrConditionsArePulledOut) {
  auto catalog = MakeTestCatalog();
  const auto filter = [&](const std::string &where) {
    return ScanFilterOf(TryOptimize(*catalog, "SELECT * FROM a WHERE " + where), "a");
  };
  EXPECT_EQ(filter("(x = 1 AND y = 2) OR (y = 3 AND x = 1)"), "((#0.0=1)and((#0.1=2)or(#0.1=3)))");
  EXPECT_EQ(filter("x = 1 OR (x = 1 AND y = 3)"), "(#0.0=1)");
  EXPECT_EQ(filter("(x = 1 AND y = 2) OR (x = 2 AND y = 3)"), "(((#0.0=1)and(#0.1=2))or((#0.0=2)and(#0.1=3)))");

  // A join key repeated in each branch is a join key.
  const auto plan =
      TryOptimize(*catalog, "SELECT * FROM a, b WHERE (a.x = b.x AND a.y = 1) OR (a.x = b.x AND b.y = 2)");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 1U);
}

// A month of lineitems is few rows: the two-table build-side choice must not take a range for a wide filter.
TEST(OptimizerTest, TwoTableJoinBuildsOnARangeOfTheBiggerTable) {
  auto catalog = MakeTestCatalog();
  const auto plan = TryOptimize(*catalog, "SELECT * FROM t1_1k, t2_10k WHERE v1 = v3 AND v4 >= 10 AND v4 < 20");
  const auto node = FindPlanNode(plan, PlanType::HashJoin);
  ASSERT_NE(node, nullptr);
  EXPECT_EQ(dynamic_cast<const SeqScanPlanNode &>(*node->GetChildAt(0)).table_name_, "t2_10k") << plan->ToString();
}

}  // namespace bumblebee
