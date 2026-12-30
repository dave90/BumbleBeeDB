//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// join_order_optimizer.cpp
//
// Identification: src/optimizer/join_order/join_order_optimizer.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "catalog/schema.h"
#include "common/macros.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/in_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/plans/aggregation_plan.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/hash_join_plan.h"
#include "execution/plans/limit_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "execution/plans/projection_plan.h"
#include "execution/plans/seq_scan_plan.h"
#include "execution/plans/topn_plan.h"
#include "execution/plans/values_plan.h"
#include "optimizer/join_order/join_graph.h"
#include "optimizer/optimizer.h"

namespace bumblebee {

/** @brief Flatten an AND-tree of predicates into its conjuncts (a non-AND expr is one conjunct). */
static void FlattenConjuncts(const AbstractExpressionRef &expr, std::vector<AbstractExpressionRef> &out) {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(expr.get());
      logic != nullptr && logic->logic_type_ == LogicType::And) {
    FlattenConjuncts(logic->GetChildAt(0), out);
    FlattenConjuncts(logic->GetChildAt(1), out);
    return;
  }
  out.push_back(expr);
}

/** @brief Gather every flat column index an expression references. Returns false if any reference is
 * not tuple 0 (i.e. the expression is not in the region's flat frame — bail out of reordering). */
static auto CollectFlatColumns(const AbstractExpressionRef &expr, std::vector<uint32_t> &cols) -> bool {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(expr.get()); col != nullptr) {
    if (col->GetTupleIdx() != 0) {
      return false;
    }
    cols.push_back(col->GetColIdx());
    return true;
  }
  for (const auto &child : expr->GetChildren()) {
    if (!CollectFlatColumns(child, cols)) {
      return false;
    }
  }
  return true;
}

/** @brief Clone `expr`, rewriting each flat `#0.f` column reference via `remap(f) -> (tuple, col)`. */
static auto Reindex(const AbstractExpressionRef &expr,
                    const std::function<std::pair<uint32_t, uint32_t>(uint32_t)> &remap) -> AbstractExpressionRef {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(expr.get()); col != nullptr) {
    const auto [tuple, idx] = remap(col->GetColIdx());
    return std::make_shared<ColumnValueExpression>(tuple, idx, col->GetReturnType());
  }
  std::vector<AbstractExpressionRef> children;
  children.reserve(expr->GetChildren().size());
  for (const auto &child : expr->GetChildren()) {
    children.push_back(Reindex(child, remap));
  }
  return expr->CloneWithChildren(children);
}

/** @brief Conjoin a list of predicates with AND (empty ⇒ nullptr). */
static auto ConjoinAll(std::vector<AbstractExpressionRef> preds) -> AbstractExpressionRef {
  if (preds.empty()) {
    return nullptr;
  }
  auto result = preds[0];
  for (idx_t i = 1; i < preds.size(); i++) {
    result = std::make_shared<LogicExpression>(result, preds[i], LogicType::And);
  }
  return result;
}

/** @brief Is `pred` an equality between columns of two DIFFERENT leaves, either maybe cast (an equi edge)? */
static auto IsEquiEdge(const AbstractExpressionRef &pred, const std::vector<uint32_t> &cols) -> bool {
  const auto *cmp = dynamic_cast<const ComparisonExpression *>(pred.get());
  if (cmp == nullptr || cmp->comp_type_ != ComparisonType::Equal) {
    return false;
  }
  return cols.size() == 2 && Optimizer::KeyColumn(*cmp->GetChildAt(0)) != nullptr &&
         Optimizer::KeyColumn(*cmp->GetChildAt(1)) != nullptr;
}

/** @brief Is `pred`, a term of a join's own predicate, an equality between a column of each input? */
static auto IsKeyEquality(const AbstractExpressionRef &pred) -> bool {
  const auto *cmp = dynamic_cast<const ComparisonExpression *>(pred.get());
  if (cmp == nullptr || cmp->comp_type_ != ComparisonType::Equal) {
    return false;
  }
  const auto *l = Optimizer::KeyColumn(*cmp->GetChildAt(0));
  const auto *r = Optimizer::KeyColumn(*cmp->GetChildAt(1));
  return l != nullptr && r != nullptr && l->GetTupleIdx() != r->GetTupleIdx();
}

/** @brief The plan's cost: the sum of every internal join's estimated output cardinality (C_out). */
static auto SumInternalCardinalities(const JoinTreeNode *node) -> double {
  if (node == nullptr || node->IsLeaf()) {
    return 0;
  }
  return node->cardinality_ + SumInternalCardinalities(node->left_.get()) +
         SumInternalCardinalities(node->right_.get());
}

/** @brief The cost of the planner's FROM-order left-deep join, under the same estimator. */
static auto LeftDeepCost(const JoinGraph &graph, const CardinalityEstimator &estimator) -> double {
  const auto &relations = graph.Relations();
  if (relations.size() < 2) {
    return 0;
  }
  RelationSet acc = RelationSet::Singleton(0);
  double acc_card = relations[0].cardinality_;
  double total = 0;
  for (idx_t k = 1; k < relations.size(); k++) {
    const auto leaf = RelationSet::Singleton(k);
    const double card =
        estimator.EstimateJoin(acc_card, relations[k].cardinality_, graph.EdgesCrossing(acc, leaf), relations);
    total += card;
    acc = acc.Union(leaf);
    acc_card = card;
  }
  return total;
}

/** @brief A subtree emitted from a join-tree node, remembering its leaves' output-column order. */
struct Emitted {
  AbstractPlanNodeRef plan_;
  std::vector<idx_t> leaf_order_;  // leaf ids, in this subtree's output-column order
};

/** @brief The output position, within `emitted`, of the region-flat column `flat_col`. */
static auto LocalPosition(const Emitted &emitted, const std::vector<JoinRelation> &relations, uint32_t flat_col)
    -> uint32_t {
  uint32_t pos = 0;
  for (const auto leaf_id : emitted.leaf_order_) {
    const auto &rel = relations[leaf_id];
    if (flat_col >= rel.base_col_offset_ && flat_col < rel.base_col_offset_ + rel.col_count_) {
      return pos + (flat_col - static_cast<uint32_t>(rel.base_col_offset_));
    }
    pos += static_cast<uint32_t>(rel.col_count_);
  }
  BUMBLEBEE_ASSERT(false, "flat column not found in emitted subtree");
  return 0;
}

/** @brief The relation that owns region-flat column `flat_col`. */
static auto OwnerLeaf(const std::vector<JoinRelation> &relations, uint32_t flat_col) -> idx_t {
  for (const auto &rel : relations) {
    if (flat_col >= rel.base_col_offset_ && flat_col < rel.base_col_offset_ + rel.col_count_) {
      return rel.id_;
    }
  }
  BUMBLEBEE_ASSERT(false, "flat column has no owning relation");
  return 0;
}

/** @brief The concatenation of two schemas' columns (the output of joining them, left then right). */
static auto ConcatSchemas(const Schema &left, const Schema &right) -> SchemaRef {
  std::vector<Column> cols = left.GetColumns();
  for (const auto &c : right.GetColumns()) {
    cols.push_back(c);
  }
  return std::make_shared<Schema>(cols);
}

/** @brief A join edge waiting for its key-NDV annotation before entering the graph. */
struct PendingEdge {
  RelationSet refs_;
  AbstractExpressionRef pred_;
  bool is_equi_;
  uint32_t a_;  // the two equi-key flat columns (meaningful only when is_equi_)
  uint32_t b_;
};

/** @brief A key equality that follows from the written ones (see AddEdgesWithKeyNdv). */
struct ImpliedEdge {
  RelationSet refs_;
  AbstractExpressionRef pred_;
  double ndv_;
  int64_t key_class_;
};

/** @brief Collect a region's leaves in left-to-right (flat-schema) order, descending only through
 * inner cross-product joins. Anything else (outer join, formed join, aggregate, ...) is an opaque
 * leaf. */
static void CollectRegionLeaves(const AbstractPlanNodeRef &n, std::vector<AbstractPlanNodeRef> &leaves) {
  if (n->GetType() == PlanType::NestedLoopJoin) {
    const auto &nlj = dynamic_cast<const NestedLoopJoinPlanNode &>(*n);
    if (nlj.GetJoinType() == JoinType::INNER && Optimizer::IsPredicateTrue(nlj.Predicate())) {
      CollectRegionLeaves(nlj.GetLeftPlan(), leaves);
      CollectRegionLeaves(nlj.GetRightPlan(), leaves);
      return;
    }
  }
  leaves.push_back(n);
}

/** @brief Flatten an OR-tree into its disjuncts (a non-OR expr is one disjunct). */
static void FlattenDisjuncts(const AbstractExpressionRef &expr, std::vector<AbstractExpressionRef> &out) {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(expr.get());
      logic != nullptr && logic->logic_type_ == LogicType::Or) {
    FlattenDisjuncts(logic->GetChildAt(0), out);
    FlattenDisjuncts(logic->GetChildAt(1), out);
    return;
  }
  out.push_back(expr);
}

/** @brief The single leaf every column of `expr` belongs to, or nullopt when it spans several leaves,
 * references none, or is not in the region's flat frame. */
static auto SoleLeaf(const AbstractExpressionRef &expr, const std::vector<JoinRelation> &relations)
    -> std::optional<idx_t> {
  std::vector<uint32_t> cols;
  if (!CollectFlatColumns(expr, cols) || cols.empty()) {
    return std::nullopt;
  }
  const idx_t leaf = OwnerLeaf(relations, cols.front());
  for (const auto c : cols) {
    if (OwnerLeaf(relations, c) != leaf) {
      return std::nullopt;
    }
  }
  return leaf;
}

/**
 * @brief Derive single-leaf filters implied by a cross-leaf disjunction.
 *
 * `(A1 AND B1) OR (A2 AND B2)`, where the A's read only leaf a and the B's only leaf b, implies
 * `(A1 OR A2)` on a and `(B1 OR B2)` on b: a row satisfying the OR satisfies one disjunct, hence
 * that disjunct's a-conjuncts. TPC-H Q7's nation pair is the textbook case — without the derived
 * `n_name IN ('FRANCE','GERMANY')` on each nation scan, the OR is only checkable after the big
 * joins. A leaf gets a derived filter only when EVERY disjunct constrains it. The original OR is
 * kept (the derived filters are implied, not equivalent), so this is sound for the region's
 * WHERE semantics: a row the derived filter rejects (FALSE or NULL) fails the OR too.
 *
 * @return The derived conjuncts (in the region's flat frame), possibly empty.
 */
static auto DeriveLeafFiltersFromOr(const AbstractExpressionRef &conjunct, const std::vector<JoinRelation> &relations)
    -> std::vector<AbstractExpressionRef> {
  std::vector<AbstractExpressionRef> derived;
  std::vector<AbstractExpressionRef> disjuncts;
  FlattenDisjuncts(conjunct, disjuncts);
  if (disjuncts.size() < 2) {
    return derived;
  }
  // Per disjunct, its single-leaf conjuncts grouped by leaf.
  std::vector<std::unordered_map<idx_t, std::vector<AbstractExpressionRef>>> per_disjunct(disjuncts.size());
  for (idx_t d = 0; d < disjuncts.size(); d++) {
    std::vector<AbstractExpressionRef> terms;
    FlattenConjuncts(disjuncts[d], terms);
    for (const auto &term : terms) {
      if (const auto leaf = SoleLeaf(term, relations); leaf.has_value()) {
        per_disjunct[d][*leaf].push_back(term);
      }
    }
  }
  // Leaves in id order, so the derived filters (and the plan) are deterministic.
  std::vector<idx_t> candidate_leaves;
  for (const auto &[leaf, unused] : per_disjunct[0]) {
    candidate_leaves.push_back(leaf);
  }
  std::sort(candidate_leaves.begin(), candidate_leaves.end());
  for (const auto leaf : candidate_leaves) {
    AbstractExpressionRef disjunction;
    bool every_disjunct = true;
    for (const auto &groups : per_disjunct) {
      const auto it = groups.find(leaf);
      if (it == groups.end()) {
        every_disjunct = false;
        break;
      }
      auto term = it->second[0];
      for (idx_t k = 1; k < it->second.size(); k++) {
        term = std::make_shared<LogicExpression>(term, it->second[k], LogicType::And);
      }
      disjunction = disjunction == nullptr ? term : std::make_shared<LogicExpression>(disjunction, term, LogicType::Or);
    }
    if (every_disjunct) {
      derived.push_back(std::move(disjunction));
    }
  }
  return derived;
}

/**
 * @brief A rough selectivity for one single-leaf filter conjunct, for join ordering only.
 *
 * No column statistics exist, so this is the textbook System-R guess: equality 0.1, a range 0.5
 * (so a BETWEEN-style pair reads 0.25, not 0.01), inequality 0.9; ORs add (capped at 1), ANDs
 * multiply, an IN list counts 0.1 per value, and anything else (LIKE, IS NULL, ...) reads 0.5.
 */
static auto FilterSelectivity(const AbstractExpressionRef &expr) -> double {
  constexpr double EQUALITY = 0.1;
  constexpr double RANGE = 0.5;
  constexpr double INEQUALITY = 0.9;
  constexpr double UNKNOWN = 0.5;
  if (const auto *logic = dynamic_cast<const LogicExpression *>(expr.get()); logic != nullptr) {
    const double l = FilterSelectivity(logic->GetChildAt(0));
    const double r = FilterSelectivity(logic->GetChildAt(1));
    return logic->logic_type_ == LogicType::And ? l * r : std::min(1.0, l + r);
  }
  if (const auto *cmp = dynamic_cast<const ComparisonExpression *>(expr.get()); cmp != nullptr) {
    switch (cmp->comp_type_) {
      case ComparisonType::Equal:
        return EQUALITY;
      case ComparisonType::NotEqual:
        return INEQUALITY;
      default:
        return RANGE;
    }
  }
  if (const auto *in = dynamic_cast<const InExpression *>(expr.get()); in != nullptr) {
    const double values = static_cast<double>(in->GetChildren().size() - 1);
    const double sel = std::min(1.0, EQUALITY * values);
    return in->negated_ ? 1.0 - sel : sel;
  }
  return UNKNOWN;
}

/**
 * @brief Split the region's WHERE conjuncts into per-leaf local filters and cross-leaf join edges.
 *
 * @return False when a conjunct is not the clean flat-frame shape the rewrite expects — the
 *         caller must then leave the whole region untouched.
 */
static auto ClassifyRegionConjuncts(const std::vector<AbstractExpressionRef> &conjuncts,
                                    const std::vector<JoinRelation> &relations,
                                    std::vector<std::vector<AbstractExpressionRef>> &single_filters,
                                    std::vector<PendingEdge> &pending,
                                    std::vector<AbstractExpressionRef> &derived_filters) -> bool {
  for (const auto &conjunct : conjuncts) {
    std::vector<uint32_t> cols;
    if (!CollectFlatColumns(conjunct, cols)) {
      return false;
    }
    RelationSet refs;
    for (const auto c : cols) {
      refs = refs.Union(RelationSet::Singleton(OwnerLeaf(relations, c)));
    }
    // A cross-leaf OR may imply filters on its leaves: add them as extra local filters (the OR
    // itself still becomes an edge below). A single-leaf OR is already a local filter as it is.
    if (const auto *logic = dynamic_cast<const LogicExpression *>(conjunct.get());
        refs.Count() > 1 && logic != nullptr && logic->logic_type_ == LogicType::Or) {
      for (auto &derived : DeriveLeafFiltersFromOr(conjunct, relations)) {
        if (const auto leaf = SoleLeaf(derived, relations); leaf.has_value()) {
          derived_filters.push_back(derived);
          single_filters[*leaf].push_back(std::move(derived));
        }
      }
    }
    if (refs.Count() <= 1) {
      // A single-table (or constant) predicate: attach it to its leaf (or the first leaf if constant).
      const idx_t leaf = cols.empty() ? 0 : OwnerLeaf(relations, cols.front());
      single_filters[leaf].push_back(conjunct);
      continue;
    }
    PendingEdge edge{refs, conjunct, IsEquiEdge(conjunct, cols), 0, 0};
    if (edge.is_equi_) {  // record the two key columns for the NDV equivalence classes
      const auto &cmp = dynamic_cast<const ComparisonExpression &>(*conjunct);
      edge.a_ = Optimizer::KeyColumn(*cmp.GetChildAt(0))->GetColIdx();
      edge.b_ = Optimizer::KeyColumn(*cmp.GetChildAt(1))->GetColIdx();
    }
    pending.push_back(std::move(edge));
  }
  return true;
}

/**
 * @brief Enter the pending edges into the graph, annotating each equi edge with its key NDV.
 *
 * Join-key NDV from row counts alone: union the flat columns joined by equality, then each
 * class's distinct count ≈ the smallest table row count in it (the PK/dimension side bounds the
 * key). This is what makes a low-cardinality key (nationkey ≈ 25) read as near-cartesian without
 * any scan.
 *
 * @param implied Gets the equalities the query implies without writing them. `p = l AND ps = l` implies
 *        `p = ps`, without which the search cannot join p with ps before it joins l. They are left out of
 *        the graph because the FROM order cannot use them.
 */
static void AddEdgesWithKeyNdv(JoinGraph &graph, const std::vector<PendingEdge> &pending,
                               const std::vector<JoinRelation> &relations, idx_t flat_width,
                               std::vector<ImpliedEdge> &implied) {
  std::vector<uint32_t> uf(flat_width);
  std::iota(uf.begin(), uf.end(), 0U);
  std::function<uint32_t(uint32_t)> find = [&](uint32_t x) {
    while (uf[x] != x) {
      uf[x] = uf[uf[x]];
      x = uf[x];
    }
    return x;
  };
  for (const auto &e : pending) {
    if (e.is_equi_) {
      uf[find(e.a_)] = find(e.b_);
    }
  }
  std::unordered_map<uint32_t, double> class_ndv;
  auto note_ndv = [&](uint32_t flat) {
    const auto root = find(flat);
    const double card = relations[OwnerLeaf(relations, flat)].unfiltered_rows_;
    const auto it = class_ndv.find(root);
    class_ndv[root] = it == class_ndv.end() ? card : std::min(it->second, card);
  };
  for (const auto &e : pending) {
    if (e.is_equi_) {
      note_ndv(e.a_);
      note_ndv(e.b_);
    }
  }

  // The columns of each class, in flat order (a std::map, so the edges come out in a fixed order).
  std::map<uint32_t, std::map<uint32_t, AbstractExpressionRef>> members;
  std::set<std::pair<uint32_t, uint32_t>> written;
  std::set<uint32_t> cast;  // the classes with a column that is cast in some equality
  for (const auto &e : pending) {
    if (e.is_equi_) {
      const auto &cmp = dynamic_cast<const ComparisonExpression &>(*e.pred_);
      auto &columns = members[find(e.a_)];
      for (const auto &[flat, side] : {std::pair{e.a_, cmp.GetChildAt(0)}, std::pair{e.b_, cmp.GetChildAt(1)}}) {
        columns[flat] = side;
        if (dynamic_cast<const ColumnValueExpression *>(side.get()) == nullptr) {
          cast.insert(find(flat));
        }
      }
      written.insert(std::minmax(e.a_, e.b_));
    }
  }
  // A class can be closed only if its columns have one type and none is cast (equality across types is not
  // transitive: '1' = 1 and 1 = '01', but '1' <> '01') and come from different relations (joining on one of a
  // relation's two columns would not check the other).
  std::set<uint32_t> closed;
  for (const auto &[root, columns] : members) {
    std::set<idx_t> owners;
    bool same_type = true;
    for (const auto &[flat, expr] : columns) {
      owners.insert(OwnerLeaf(relations, flat));
      same_type &= expr->GetReturnType().GetType() == columns.begin()->second->GetReturnType().GetType();
    }
    if (same_type && !cast.contains(root) && owners.size() == columns.size()) {
      closed.insert(root);
    }
  }
  for (const auto &e : pending) {
    if (!e.is_equi_) {
      graph.AddEdge(e.refs_, e.pred_, false);
      continue;
    }
    const auto root = find(e.a_);
    graph.AddEdge(e.refs_, e.pred_, true, class_ndv[root], root, closed.contains(root));
  }
  for (const auto root : closed) {
    const auto &columns = members[root];
    for (auto a = columns.begin(); a != columns.end(); ++a) {
      for (auto b = std::next(a); b != columns.end(); ++b) {
        if (!written.contains({a->first, b->first})) {
          const auto refs = RelationSet::Singleton(OwnerLeaf(relations, a->first))
                                .Union(RelationSet::Singleton(OwnerLeaf(relations, b->first)));
          implied.push_back({refs, std::make_shared<ComparisonExpression>(a->second, b->second, ComparisonType::Equal),
                             class_ndv[root], root});
        }
      }
    }
  }
}

/**
 * @brief Materialize the chosen join tree back into plan nodes.
 *
 * Leaves get their local filters re-indexed onto themselves; every internal node builds the
 * smaller side (child 0 — the INNER hash-join build side by convention) and re-indexes each
 * crossing predicate from the flat frame into its own #0/#1 spaces.
 */
static auto EmitJoinTree(const JoinTreeNode *tree_node, const JoinGraph &graph,
                         const std::vector<JoinRelation> &relations,
                         const std::vector<std::vector<AbstractExpressionRef>> &single_filters) -> Emitted {
  if (tree_node->IsLeaf()) {
    const auto leaf_id = tree_node->leaf_id_;
    auto leaf_plan = relations[leaf_id].plan_;
    if (!single_filters[leaf_id].empty()) {
      const auto base = relations[leaf_id].base_col_offset_;
      auto pred = Reindex(ConjoinAll(single_filters[leaf_id]),
                          [base](uint32_t f) { return std::make_pair<uint32_t, uint32_t>(0, f - base); });
      leaf_plan = std::make_shared<FilterPlanNode>(leaf_plan->output_schema_, std::move(pred), leaf_plan);
    }
    return Emitted{leaf_plan, {leaf_id}};
  }

  Emitted left = EmitJoinTree(tree_node->left_.get(), graph, relations, single_filters);
  Emitted right = EmitJoinTree(tree_node->right_.get(), graph, relations, single_filters);
  // Build the smaller side (child 0 — the INNER hash-join build side by convention).
  if (tree_node->left_->cardinality_ > tree_node->right_->cardinality_) {
    std::swap(left, right);
  }

  RelationSet left_set;
  for (const auto id : left.leaf_order_) {
    left_set = left_set.Union(RelationSet::Singleton(id));
  }
  RelationSet right_set;
  for (const auto id : right.leaf_order_) {
    right_set = right_set.Union(RelationSet::Singleton(id));
  }

  // Re-index each crossing predicate from the flat frame into this join's #0 (left) / #1 (right).
  std::vector<AbstractExpressionRef> preds;
  std::set<int64_t> joined_classes;
  for (const auto *edge : graph.EdgesCrossing(left_set, right_set)) {
    if (edge->closed_ && !joined_classes.insert(edge->key_class_).second) {
      continue;  // implied by the class's edge already on this join
    }
    preds.push_back(Reindex(edge->predicate_, [&](uint32_t f) -> std::pair<uint32_t, uint32_t> {
      const auto owner = OwnerLeaf(relations, f);
      if (left_set.Contains(owner)) {
        return {0, LocalPosition(left, relations, f)};
      }
      return {1, LocalPosition(right, relations, f)};
    }));
  }
  auto predicate = ConjoinAll(std::move(preds));
  if (predicate == nullptr) {
    predicate = std::make_shared<ConstantValueExpression>(Value(true));  // disconnected: cross product
  }

  auto out_schema = ConcatSchemas(left.plan_->OutputSchema(), right.plan_->OutputSchema());
  auto join = std::make_shared<NestedLoopJoinPlanNode>(out_schema, left.plan_, right.plan_, std::move(predicate),
                                                       JoinType::INNER);
  std::vector<idx_t> order = left.leaf_order_;
  order.insert(order.end(), right.leaf_order_.begin(), right.leaf_order_.end());
  return Emitted{join, std::move(order)};
}

/** @brief The size of an inner join of two subplans on `keys` equalities and `residuals` other conditions. */
static auto InnerJoinSize(const PlanSize &left, const PlanSize &right, idx_t keys, idx_t residuals) -> PlanSize {
  // Without a key it is a cross product. With one, the FK→PK guess of CardinalityEstimator: every row of
  // the bigger side finds its one match, unless the smaller side lost it to a filter.
  auto join = [&](double l, double r, double l_all, double r_all) {
    return keys == 0 ? l * r : l * r / std::max(1.0, std::min(l_all, r_all));
  };
  PlanSize size{join(left.rows_, right.rows_, left.unfiltered_rows_, right.unfiltered_rows_),
                join(left.unfiltered_rows_, right.unfiltered_rows_, left.unfiltered_rows_, right.unfiltered_rows_)};
  for (idx_t i = 0; i < residuals; i++) {
    size.rows_ *= CardinalityEstimator::RESIDUAL_SELECTIVITY;
  }
  return size;
}

auto Optimizer::EstimatePlanSize(const AbstractPlanNode &plan) -> PlanSize {
  constexpr double UNKNOWN_ROWS = 1000;
  constexpr double GROUPS_PER_ROW = 0.1;
  constexpr double SEMI_SELECTIVITY = 0.2;
  const auto child = [&](idx_t i) { return EstimatePlanSize(*plan.GetChildAt(i)); };
  // A row count of 0 would make every join above look free.
  const auto at_least_one = [](PlanSize size) {
    return PlanSize{std::max(1.0, size.rows_), std::max(1.0, size.unfiltered_rows_)};
  };
  const auto capped = [&](PlanSize size, double limit) {
    const double rows = std::min(size.rows_, limit);
    return at_least_one({rows, rows});
  };

  switch (plan.GetType()) {
    case PlanType::SeqScan: {
      const auto &scan = dynamic_cast<const SeqScanPlanNode &>(plan);
      const auto rows = static_cast<double>(EstimatedCardinality(scan.table_name_).value_or(UNKNOWN_ROWS));
      const double selectivity = scan.filter_predicate_ != nullptr ? FilterSelectivity(scan.filter_predicate_) : 1.0;
      return at_least_one({rows * selectivity, rows});
    }
    case PlanType::Filter: {
      auto size = child(0);
      size.rows_ *= FilterSelectivity(dynamic_cast<const FilterPlanNode &>(plan).GetPredicate());
      return at_least_one(size);
    }
    case PlanType::Projection:
    case PlanType::Sort:
      return child(0);
    case PlanType::Limit: {
      const auto limit = dynamic_cast<const LimitPlanNode &>(plan).GetLimit();
      return limit.has_value() ? capped(child(0), static_cast<double>(*limit)) : child(0);
    }
    case PlanType::TopN:
      return capped(child(0), static_cast<double>(dynamic_cast<const TopNPlanNode &>(plan).GetN()));
    case PlanType::Values:
      return at_least_one({static_cast<double>(dynamic_cast<const ValuesPlanNode &>(plan).GetValues().size()),
                           static_cast<double>(dynamic_cast<const ValuesPlanNode &>(plan).GetValues().size())});
    case PlanType::Aggregation: {
      if (dynamic_cast<const AggregationPlanNode &>(plan).GetGroupBys().empty()) {
        return {1, 1};
      }
      const double groups = child(0).rows_ * GROUPS_PER_ROW;
      return at_least_one({groups, groups});
    }
    case PlanType::NestedLoopJoin: {
      const auto &join = dynamic_cast<const NestedLoopJoinPlanNode &>(plan);
      const auto left = child(0);
      std::vector<AbstractExpressionRef> conjuncts;
      if (!IsPredicateTrue(join.Predicate())) {
        FlattenConjuncts(join.Predicate(), conjuncts);
      }
      const auto keys = static_cast<idx_t>(std::count_if(conjuncts.begin(), conjuncts.end(), IsKeyEquality));
      auto size = InnerJoinSize(left, child(1), keys, conjuncts.size() - keys);
      if (join.GetJoinType() == JoinType::LEFT) {
        size.rows_ = std::max(size.rows_, left.rows_);
        size.unfiltered_rows_ = std::max(size.unfiltered_rows_, left.unfiltered_rows_);
      }
      return at_least_one(size);
    }
    case PlanType::HashJoin: {
      const auto &join = dynamic_cast<const HashJoinPlanNode &>(plan);
      auto left = child(0);
      switch (join.GetJoinType()) {
        case JoinType::SEMI:
          left.rows_ *= SEMI_SELECTIVITY;
          return at_least_one(left);
        case JoinType::ANTI:
          left.rows_ *= 1 - SEMI_SELECTIVITY;
          return at_least_one(left);
        default:
          break;
      }
      auto size =
          InnerJoinSize(left, child(1), join.LeftJoinKeyExpressions().size(), join.residual_ != nullptr ? 1 : 0);
      if (join.GetJoinType() == JoinType::LEFT) {
        size.rows_ = std::max(size.rows_, left.rows_);
        size.unfiltered_rows_ = std::max(size.unfiltered_rows_, left.unfiltered_rows_);
      }
      return at_least_one(size);
    }
    default:
      return {UNKNOWN_ROWS, UNKNOWN_ROWS};
  }
}

auto Optimizer::OptimizeJoinOrder(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  // Bottom-up: optimize children first so nested regions (and barrier subtrees) are already done.
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.push_back(OptimizeJoinOrder(child));
  }
  AbstractPlanNodeRef node = plan->CloneWithChildren(std::move(children));

  // A reorderable region is a Filter over a chain of INNER cross-product NestedLoopJoins.
  if (node->GetType() != PlanType::Filter) {
    return node;
  }
  const auto &filter = dynamic_cast<const FilterPlanNode &>(*node);
  BUMBLEBEE_ENSURE(node->children_.size() == 1, "Filter has exactly one child");

  std::vector<AbstractPlanNodeRef> leaves;
  CollectRegionLeaves(node->children_[0], leaves);

  // A 2-leaf region has exactly one join order but still one real decision — which side BUILDS
  // (the physical INNER hash join always builds child 0, and the planner emits FROM order, so
  // `FROM big, small` would build the big side). 3+ leaves get the full reordering search. Cap the
  // region so enumeration and the 64-bit RelationSet stay in range.
  if (leaves.size() < 2 || leaves.size() > MAX_REORDER_RELATIONS) {
    return node;
  }

  // Build the join graph. Each leaf becomes a relation with its column range in the flat schema.
  JoinGraph graph;
  idx_t offset = 0;
  for (const auto &leaf : leaves) {
    JoinRelation rel;
    rel.plan_ = leaf;
    rel.base_col_offset_ = offset;
    rel.col_count_ = leaf->OutputSchema().GetColumnCount();
    const auto size = EstimatePlanSize(*leaf);
    rel.cardinality_ = size.rows_;
    rel.unfiltered_rows_ = size.unfiltered_rows_;
    graph.AddRelation(rel);
    offset += rel.col_count_;
  }
  BUMBLEBEE_ENSURE(offset == filter.OutputSchema().GetColumnCount(),
                   "region leaf widths must sum to the filter's output width");
  const auto &relations = graph.Relations();

  // Split the WHERE predicate into conjuncts; collect join edges (with equi key endpoints) and
  // single-table filters, then enter the edges annotated with their key NDV.
  std::vector<AbstractExpressionRef> conjuncts;
  FlattenConjuncts(filter.GetPredicate(), conjuncts);
  std::vector<std::vector<AbstractExpressionRef>> single_filters(leaves.size());  // per-leaf local filters
  std::vector<PendingEdge> pending;
  std::vector<AbstractExpressionRef> derived_filters;  // implied by cross-leaf ORs (also in single_filters)
  if (!ClassifyRegionConjuncts(conjuncts, relations, single_filters, pending, derived_filters)) {
    return node;  // not the clean flat-frame shape we expect — leave the region untouched
  }
  // Keeping the FROM order must not drop the OR-derived filters: add them to the region's filter
  // (in the same flat frame) and let FilterPushDown carry them to their scans.
  auto keep_from_order = [&]() -> AbstractPlanNodeRef {
    if (derived_filters.empty()) {
      return node;
    }
    std::vector<AbstractExpressionRef> all = conjuncts;
    all.insert(all.end(), derived_filters.begin(), derived_filters.end());
    return std::make_shared<FilterPlanNode>(filter.output_schema_, ConjoinAll(std::move(all)), node->children_[0]);
  };
  std::vector<ImpliedEdge> implied;
  AddEdgesWithKeyNdv(graph, pending, relations, offset, implied);

  const CardinalityEstimator estimator;
  std::unique_ptr<JoinTreeNode> tree;
  if (leaves.size() == 2) {
    // Build-side placement only: proceed just when the FROM order would build on the bigger side
    // (strictly bigger, so equal-size and unknown-size regions keep their current plan). A filter counts
    // as very selective here: a range is usually a narrow one (a month of `l_shipdate`), and FilterSelectivity's
    // 0.5 a side would then build on the other table. An OR or an IN says itself how much it lets through.
    const auto selectivity = [](const AbstractExpressionRef &filter) {
      constexpr double NARROW = 0.1;
      const auto *logic = dynamic_cast<const LogicExpression *>(filter.get());
      const bool wide = (logic != nullptr && logic->logic_type_ == LogicType::Or) ||
                        dynamic_cast<const InExpression *>(filter.get()) != nullptr;
      return wide ? FilterSelectivity(filter) : NARROW;
    };
    double cards[2];
    for (idx_t i = 0; i < 2; i++) {
      cards[i] = relations[i].cardinality_;
      for (const auto &f : single_filters[i]) {
        cards[i] *= selectivity(f);
      }
    }
    if (cards[0] <= cards[1]) {
      return keep_from_order();
    }
    auto make_leaf = [&](idx_t id) {
      auto leaf = std::make_unique<JoinTreeNode>();
      leaf->relations_ = RelationSet::Singleton(id);
      leaf->cardinality_ = cards[id];
      leaf->leaf_id_ = id;
      return leaf;
    };
    tree = std::make_unique<JoinTreeNode>();
    tree->relations_ = RelationSet::Singleton(0).Union(RelationSet::Singleton(1));
    tree->left_ = make_leaf(0);
    tree->right_ = make_leaf(1);  // the emitter swaps the smaller side into the build slot
  } else {
    // Reorder only if the search finds a plan estimated strictly cheaper than the planner's FROM order.
    // With accurate key NDV this both fixes cross-product regions (q02) and refuses to regress
    // well-shaped ones (q05 — a low-cardinality-key reorder now costs more, so the FROM order wins).
    // Discount each leaf by its local filters. Done only now, AFTER the key NDVs were taken from
    // the unfiltered sizes: a filter shrinks a relation, not the distinct count of the key on the
    // other side of its joins (|S| ⋈ σ(N) ≈ |S|·|σN| / NDV(N.key), with NDV from |N|).
    for (idx_t i = 0; i < relations.size(); i++) {
      double card = relations[i].cardinality_;
      for (const auto &f : single_filters[i]) {
        card *= FilterSelectivity(f);
      }
      graph.SetCardinality(i, std::max(1.0, card));
    }
    const double from_order_cost = LeftDeepCost(graph, estimator);
    for (const auto &edge : implied) {
      graph.AddEdge(edge.refs_, edge.pred_, /*is_equi=*/true, edge.ndv_, edge.key_class_, /*closed=*/true);
    }
    tree = join_order_->Order(graph, estimator);
    if (tree == nullptr || SumInternalCardinalities(tree.get()) >= from_order_cost) {
      return keep_from_order();
    }
  }

  Emitted root = EmitJoinTree(tree.get(), graph, relations, single_filters);

  // The region reordered its columns; restore the original flat order the region's parent expects,
  // with a projection selecting each original column from its new position in the emitted output.
  const auto &orig_schema = filter.OutputSchema();
  std::vector<AbstractExpressionRef> projections;
  projections.reserve(orig_schema.GetColumnCount());
  for (uint32_t p = 0; p < orig_schema.GetColumnCount(); p++) {
    const auto new_pos = LocalPosition(root, relations, p);
    projections.push_back(std::make_shared<ColumnValueExpression>(0U, new_pos, orig_schema.GetColumn(p)));
  }
  return std::make_shared<ProjectionPlanNode>(filter.output_schema_, std::move(projections), root.plan_);
}

}  // namespace bumblebee
