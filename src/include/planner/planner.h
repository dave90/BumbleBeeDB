//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// planner.h
//
// Identification: src/include/planner/planner.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "binder/table_ref/bound_subquery_ref.h"
#include "binder/tokens.h"
#include "catalog/catalog.h"
#include "catalog/column.h"
#include "common/exception.h"
#include "common/macros.h"
#include "execution/plans/abstract_plan.h"
#include "execution/plans/aggregation_plan.h"
#include "type/value.h"

namespace bumblebee {

class BoundStatement;
class SelectStatement;
class InsertStatement;
class DeleteStatement;
class UpdateStatement;
class BoundExpression;
class BoundTableRef;
class BoundBinaryOp;
class BoundConstant;
class BoundColumnRef;
class BoundUnaryOp;
class BoundBaseTableRef;
class BoundSubqueryRef;
class BoundCrossProductRef;
class BoundJoinRef;
class BoundExpressionListRef;
class BoundAggCall;
class BoundCTERef;
class BoundCase;
class BoundFuncCall;
class BoundSubqueryExpr;
class ColumnValueExpression;

/**
 * The planner's scope. Chiefly used to plan aggregation, which is a two-pass affair.
 */
class PlannerContext {
 public:
  PlannerContext() = default;

  /**
   * @brief Record an aggregate call found while planning an expression.
   *
   * @param expr The aggregate call.
   */
  void AddAggregation(std::unique_ptr<BoundExpression> expr);

  /** True if an aggregate call is legal at this position. */
  bool allow_aggregation_{false};

  /** The index of the next aggregate call to be planned. */
  size_t next_aggregation_{0};

  /**
   * First pass: every aggregate call found in the select list and HAVING clause is
   * collected here. These expressions are evaluated against the aggregation node's
   * *input*.
   */
  std::vector<std::unique_ptr<BoundExpression>> aggregations_;

  /**
   * Second pass: `aggregations_` is planned into an AggregationPlanNode, and each
   * aggregate call is replaced by a reference to the corresponding output column of
   * that node. These expressions are evaluated against the aggregation node's *output*.
   */
  std::vector<AbstractExpressionRef> expr_in_agg_;

  /**
   * The GROUP BY keys, set while planning over the aggregation node's *output*. An expression that
   * repeats key i there reads output column i: the columns it was computed from are gone.
   */
  const std::vector<std::unique_ptr<BoundExpression>> *group_keys_{nullptr};
};

/**
 * Turns a bound statement into a plan tree.
 *
 * Each `PlanXXX` corresponds to a `BoundXXX` produced by the binder.
 */
class Planner {
 public:
  /**
   * @brief Construct a planner.
   *
   * @param catalog The catalog. It must outlive the planner.
   */
  explicit Planner(const Catalog &catalog) : catalog_(catalog) {}

  /**
   * @brief Plan a statement, leaving the result in `plan_`.
   *
   * @param statement The bound statement.
   */
  void PlanQuery(const BoundStatement &statement);

  auto PlanSelect(const SelectStatement &statement) -> AbstractPlanNodeRef;

  auto PlanTableRef(const BoundTableRef &table_ref) -> AbstractPlanNodeRef;

  auto PlanSubquery(const BoundSubqueryRef &table_ref, const std::string &alias) -> AbstractPlanNodeRef;

  /**
   * @brief Plan the SELECT of a subquery expression (scalar, IN, EXISTS) with a planner of its own.
   *
   * It shares the plans of the CTEs with this one, and nothing else of its state.
   */
  auto PlanNestedSelect(const SelectStatement &statement) -> AbstractPlanNodeRef;

  /**
   * @brief Put a projection over a planned subquery that names its columns after `alias`.
   *
   * @param table_ref The subquery, for the names of its SELECT list.
   * @param alias The name the subquery is known by in the outer scope.
   * @param select_node The plan of its SELECT.
   */
  auto PlanSubqueryNames(const BoundSubqueryRef &table_ref, const std::string &alias, AbstractPlanNodeRef select_node)
      -> AbstractPlanNodeRef;

  auto PlanBaseTableRef(const BoundBaseTableRef &table_ref) -> AbstractPlanNodeRef;

  auto PlanCrossProductRef(const BoundCrossProductRef &table_ref) -> AbstractPlanNodeRef;

  auto PlanJoinRef(const BoundJoinRef &table_ref) -> AbstractPlanNodeRef;

  /** @brief Plan `left RIGHT JOIN right ON condition`, for which there is no operator, as a LEFT join. */
  auto PlanRightJoin(const BoundExpression &condition, AbstractPlanNodeRef left, AbstractPlanNodeRef right)
      -> AbstractPlanNodeRef;

  auto PlanCTERef(const BoundCTERef &table_ref) -> AbstractPlanNodeRef;

  auto PlanExpressionListRef(const BoundExpressionListRef &table_ref) -> AbstractPlanNodeRef;

  void AddAggCallToContext(BoundExpression &expr);

  /**
   * @brief Do two bound expressions of the same query compute the same value?
   *
   * Conservative: a node it cannot compare (a subquery) counts as different. ToString() would not do
   * here, it renders 1 and '1' the same.
   */
  static auto SameExpression(const BoundExpression &a, const BoundExpression &b) -> bool;

  auto PlanExpression(const BoundExpression &expr, const std::vector<AbstractPlanNodeRef> &children)
      -> std::tuple<std::string, AbstractExpressionRef>;

  /**
   * @brief Plan a scalar subquery expression: pre-execute it to a constant, or keep it behind a
   * placeholder on the EXPLAIN path.
   *
   * A correlated scalar that decorrelation already flattened resolves (by bound-expression
   * pointer identity, via `resolved_subqueries_`) to its join output column instead. IN/EXISTS
   * or still-correlated subqueries reaching this point are unsupported shapes and throw.
   *
   * @param subquery_expr The bound subquery expression.
   * @return AbstractExpressionRef The expression standing in for the subquery's value.
   */
  auto PlanScalarSubqueryExpression(const BoundSubqueryExpr &subquery_expr) -> AbstractExpressionRef;

  auto PlanBinaryOp(const BoundBinaryOp &expr, const std::vector<AbstractPlanNodeRef> &children)
      -> AbstractExpressionRef;

  /** @brief Plan a CASE: its conditions become BOOLEAN and its results the common type of them all. */
  auto PlanCase(const BoundCase &expr, const std::vector<AbstractPlanNodeRef> &children) -> AbstractExpressionRef;

  auto PlanFuncCall(const BoundFuncCall &expr, const std::vector<AbstractPlanNodeRef> &children)
      -> AbstractExpressionRef;

  auto PlanColumnRef(const BoundColumnRef &expr, const std::vector<AbstractPlanNodeRef> &children)
      -> std::tuple<std::string, std::shared_ptr<ColumnValueExpression>>;

  auto PlanConstant(const BoundConstant &expr, const std::vector<AbstractPlanNodeRef> &children)
      -> AbstractExpressionRef;

  /**
   * @brief Plan an aggregating SELECT up to its projection: aggregation, HAVING, SELECT list.
   *
   * @param statement The SELECT.
   * @param hidden The ORDER BY keys to carry as extra columns, see PlanSelectList.
   * @param child The plan of the FROM and WHERE clauses.
   * @return AbstractPlanNodeRef The projection over the aggregation.
   */
  auto PlanSelectAgg(const SelectStatement &statement, const std::vector<BoundExpression *> &hidden,
                     AbstractPlanNodeRef child) -> AbstractPlanNodeRef;

  /**
   * @brief Project the SELECT list, followed by the ORDER BY keys it does not provide.
   *
   * @param statement The SELECT.
   * @param hidden The ORDER BY keys to append. PlanSelect sorts on them and then drops them.
   * @param child The plan supplying the columns (an aggregation's output, for an aggregating SELECT).
   * @return AbstractPlanNodeRef The projection.
   */
  auto PlanSelectList(const SelectStatement &statement, const std::vector<BoundExpression *> &hidden,
                      AbstractPlanNodeRef child) -> AbstractPlanNodeRef;

  /**
   * @brief Apply a bound WHERE clause to `plan`, flattening its subquery conjuncts into joins.
   *
   * Shared by SELECT, UPDATE and DELETE so all three treat a WHERE the same way: ordinary conjuncts
   * become one Filter directly over `plan`, each IN/EXISTS conjunct stacks a SEMI/ANTI join on top,
   * and (SELECT only) each correlated scalar decorrelates into a LEFT join plus its own filter.
   *
   * @param where The WHERE clause. Must not be the INVALID sentinel.
   * @param plan The plan the clause restricts.
   * @param outer_statement The enclosing SELECT, or null for an UPDATE/DELETE — which disables the
   *        correlated-scalar rewrite (it needs the statement) and leaves those conjuncts to fail
   *        with the planner's usual unsupported-correlation error.
   * @return AbstractPlanNodeRef The plan with the clause applied.
   */
  auto PlanWhere(const BoundExpression &where, AbstractPlanNodeRef plan,
                 const SelectStatement *outer_statement) -> AbstractPlanNodeRef;

  /**
   * @brief Flatten an IN/EXISTS subquery WHERE-conjunct into the plan.
   *
   * `x [NOT] IN (SELECT ...)` becomes a SEMI/ANTI hash join of `outer` against the subquery
   * (null-aware, so NOT IN's three-valued semantics hold); an uncorrelated `[NOT] EXISTS` is
   * pre-executed to a row count (or kept behind a placeholder filter on the EXPLAIN path).
   *
   * @param subquery The bound subquery conjunct (kind ANY or EXISTS).
   * @param outer The plan the conjunct filters.
   * @return AbstractPlanNodeRef The plan with the conjunct applied.
   */
  auto PlanSubqueryPredicate(const BoundSubqueryExpr &subquery, AbstractPlanNodeRef outer) -> AbstractPlanNodeRef;

  /**
   * @brief Rewrite a correlated `[NOT] EXISTS` into a SEMI/ANTI hash join on its correlation keys.
   *
   * The `inner = outer` equalities are pulled out of the subquery WHERE, the inner sides become
   * the subquery's output, and the enclosing plan SEMI/ANTI-joins against it on those keys.
   *
   * @param subquery The correlated EXISTS conjunct.
   * @param outer The plan the conjunct filters.
   * @return AbstractPlanNodeRef The SEMI (EXISTS) or ANTI (NOT EXISTS) join.
   */
  auto PlanCorrelatedExists(const BoundSubqueryExpr &subquery, AbstractPlanNodeRef outer) -> AbstractPlanNodeRef;

  /**
   * @brief Resolve an uncorrelated `[NOT] EXISTS`: one bit for the whole statement.
   *
   * Reduces `subplan` to `count(*) LIMIT 1` and pre-executes it, then either passes `outer`
   * through untouched (predicate holds) or caps it with an always-false filter. On the EXPLAIN
   * path (no eval hook) the count plan stays visible behind a placeholder filter.
   *
   * @param subquery The uncorrelated EXISTS conjunct.
   * @param outer The plan the conjunct filters.
   * @param subplan The already-planned subquery.
   * @return AbstractPlanNodeRef The resulting plan.
   */
  auto PlanUncorrelatedExists(const BoundSubqueryExpr &subquery, AbstractPlanNodeRef outer, AbstractPlanNodeRef subplan)
      -> AbstractPlanNodeRef;

  /**
   * @brief Decorrelate a correlated scalar-aggregate subquery into a LEFT join on `outer`.
   *
   * `(SELECT agg(...) FROM ... WHERE inner_col = outer_col AND rest)` becomes
   * `outer LEFT JOIN (SELECT inner_col, agg(...) FROM ... WHERE rest GROUP BY inner_col)` on the
   * correlation keys; the subquery expression then resolves (via `resolved_subqueries_`) to the
   * aggregate column of the join output. LEFT so an outer row with no group sees NULL, matching
   * scalar-subquery semantics.
   *
   * @param subquery The correlated scalar subquery (kind SCALAR, correlated).
   * @param outer The enclosing plan.
   * @param outer_statement The enclosing SELECT, source of the correlation-key restriction.
   * @return AbstractPlanNodeRef The join.
   */
  auto PlanCorrelatedScalarSubquery(const BoundSubqueryExpr &subquery, AbstractPlanNodeRef outer,
                                    const SelectStatement &outer_statement) -> AbstractPlanNodeRef;

  /**
   * @brief Build the plan producing a superset of the correlation-key values the outer query
   * will probe with, or null when no useful restriction exists.
   *
   * Decorrelation groups the WHOLE correlated table by the correlation key, even though the outer
   * query only ever probes the few keys its own filters leave alive (TPC-H q17: 1k parts out of
   * 1M, yet the subquery aggregates 30M lineitems into 1M groups). This is the source side of the
   * fix: `<key column> FROM <the base table it comes from> WHERE <the outer conjuncts that mention
   * only that table>` — a superset of the probed keys, because the outer plan can only ever apply
   * MORE restrictions (further conjuncts, joins) on top.
   *
   * @param outer_statement The enclosing SELECT.
   * @param outer_col The outer side of the correlation equality.
   * @param inner_rows Estimated rows of the correlated table, for the cost guard (0 = unknown).
   * @param[out] key_col_idx The key's column index in the returned plan's schema.
   * @return AbstractPlanNodeRef The key source, or null when the restriction is not worth it.
   */
  auto BuildCorrelationKeySource(const SelectStatement &outer_statement, const BoundColumnRef &outer_col,
                                 idx_t inner_rows, uint32_t *key_col_idx) -> AbstractPlanNodeRef;

  /** @return The table's estimated row count, or 0 when the catalog has no figure for it. */
  auto EstimatedTableRows(const std::string &table_name) const -> idx_t;

  auto PlanAggCall(const BoundAggCall &agg_call, const std::vector<AbstractPlanNodeRef> &children)
      -> std::tuple<AggregationType, std::vector<AbstractExpressionRef>>;

  auto GetAggCallFromFactory(const std::string &func_name, std::vector<AbstractExpressionRef> args)
      -> std::tuple<AggregationType, std::vector<AbstractExpressionRef>>;

  auto GetBinaryExpressionFromFactory(const std::string &op_name, AbstractExpressionRef left,
                                      AbstractExpressionRef right) -> AbstractExpressionRef;

  /**
   * @brief Make `expr` a condition: cast it to BOOLEAN unless it is one.
   *
   * Everything that selects rows by an expression (WHERE, HAVING, ON, an operand of AND/OR) must pass through
   * here, because the executor reads a condition's result as one byte per row. A constant is cast right away, so
   * that the optimizer recognizes a condition that is always true. One that cannot be cast fails when a row
   * reaches it.
   */
  static auto PlanCondition(AbstractExpressionRef expr) -> AbstractExpressionRef;

  /**
   * @brief Prepare the operands of one comparison or IN list: if one is a number or a BOOLEAN, cast the strings.
   *
   * With a number among them a string is compared as the number it spells, else as a BOOLEAN. A string that spells
   * none is an error. The comparison itself would compare a number as a string, and '10' is not '10.00'.
   */
  static void CastComparedStrings(std::vector<AbstractExpressionRef> &operands);

  /**
   * @brief `CastComparedStrings` for a join key a subquery is matched on.
   *
   * @param left_key The key of the enclosing query.
   * @param subplan The subquery's plan, put under a projection if its column is the one to cast.
   * @param column The index of the key in the subquery's output.
   * @param null_aware Whether a NULL key changes the result, as it does for NOT IN. If not, a string that is no number
   *                   becomes one: it matches nothing, and another condition may drop its row anyway.
   */
  static void CastSubqueryKey(AbstractExpressionRef &left_key, AbstractPlanNodeRef &subplan, uint32_t column,
                              bool null_aware);

  auto GetFuncCallFromFactory(const std::string &func_name, std::vector<AbstractExpressionRef> args)
      -> AbstractExpressionRef;

  auto PlanInsert(const InsertStatement &statement) -> AbstractPlanNodeRef;

  /**
   * @brief Check that rows with columns of the types `from` can be inserted by `statement`.
   *
   * @param statement The bound INSERT.
   * @param from The type of each supplied column. An auto-generated `_id` is not supplied.
   * @return The type each supplied column has in the table, to which its values are cast.
   * @throws PlannerException if the number of columns or a type does not fit.
   */
  static auto InsertTargetTypes(const InsertStatement &statement, const std::vector<LogicalType> &from)
      -> std::vector<LogicalType>;

  /** The name of the count column in the result of an INSERT. */
  static constexpr const char *INSERT_COUNT_COLUMN = "__bumblebee_internal.insert_rows";

  /** @brief The schema of a DML statement's result: how many rows it touched. */
  static auto MakeDmlResultSchema(const char *column_name) -> SchemaRef;

  auto PlanDelete(const DeleteStatement &statement) -> AbstractPlanNodeRef;

  auto PlanUpdate(const UpdateStatement &statement) -> AbstractPlanNodeRef;

  /** The root of the plan tree produced by PlanQuery(). */
  AbstractPlanNodeRef plan_;

  /**
   * Evaluates a planned uncorrelated scalar subquery to its single value (executing it in the
   * caller's transaction context). Set by the driver before PlanQuery on the execution path;
   * left empty on the EXPLAIN path, where the planner emits a SubqueryExpression placeholder
   * instead so nothing runs.
   */
  std::function<Value(const AbstractPlanNodeRef &)> subquery_eval_;

  /**
   * Correlated scalar subqueries that decorrelation has already turned into a join: keyed by the
   * bound subquery node, valued by the expression (a column of the join output) that stands in for
   * its value. Consulted by PlanExpression's SUBQUERY case.
   */
  std::unordered_map<const BoundExpression *, AbstractExpressionRef> resolved_subqueries_;

 private:
  PlannerContext ctx_;

  /** The plan of every CTE referenced so far, shared by all its references. */
  std::unordered_map<const BoundSubqueryRef *, AbstractPlanNodeRef> cte_plans_;

  /** Saves and restores the planner scope across a nested plan. */
  class ContextGuard {
   public:
    explicit ContextGuard(PlannerContext *ctx) : old_ctx_(std::move(*ctx)), ctx_ptr_(ctx) { *ctx = PlannerContext(); }
    ~ContextGuard() { *ctx_ptr_ = std::move(old_ctx_); }

    ContextGuard(const ContextGuard &) = delete;
    auto operator=(const ContextGuard &) -> ContextGuard & = delete;
    ContextGuard(ContextGuard &&) = delete;
    auto operator=(ContextGuard &&) -> ContextGuard & = delete;

   private:
    PlannerContext old_ctx_;
    PlannerContext *ctx_ptr_;
  };

  /**
   * Any function that changes the scope MUST hold this guard, so that the scope is
   * restored when it returns.
   */
  auto NewContext() -> ContextGuard { return ContextGuard(&ctx_); }

  /**
   * @brief Build an output schema from (name, type) pairs.
   *
   * @param exprs The output columns.
   * @return SchemaRef The schema.
   */
  auto MakeOutputSchema(const std::vector<std::pair<std::string, LogicalType>> &exprs) -> SchemaRef;

  /** The catalog. It must outlive the planner. */
  const Catalog &catalog_;

  /** Supplies a unique id to everything that needs a name and hasn't got one. */
  size_t universal_id_{0};
};

/** The name given to a select-list item that has no name of its own. */
static constexpr const char *const UNNAMED_COLUMN = "<unnamed>";

}  // namespace bumblebee
