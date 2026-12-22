//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// late_materialization.cpp
//
// Identification: src/optimizer/late_materialization.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <iterator>
#include <memory>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/plans/parquet_row_fetch_plan.h"
#include "execution/plans/projection_plan.h"
#include "execution/plans/seq_scan_plan.h"
#include "execution/plans/topn_plan.h"
#include "optimizer/optimizer.h"
#include "storage/table/table_storage.h"

namespace bumblebee {

/** The largest LIMIT worth it: every kept row may cost the fetch a row group of its own. */
static constexpr std::size_t LATE_MATERIALIZATION_MAX_ROWS = 50;

/** @brief Collect the columns `expr` reads from its only input. */
static void CollectColumns(const AbstractExpressionRef &expr, std::set<idx_t> &out) {
  if (expr == nullptr) {
    return;
  }
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(expr.get()); col != nullptr) {
    out.insert(col->GetColIdx());
  }
  for (const auto &child : expr->GetChildren()) {
    CollectColumns(child, out);
  }
}

/** @brief `expr`, written over a projection's output, rewritten over that projection's input. */
static auto InlineProjection(const AbstractExpressionRef &expr, const std::vector<AbstractExpressionRef> &projection)
    -> AbstractExpressionRef {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(expr.get()); col != nullptr) {
    return projection[col->GetColIdx()];
  }
  std::vector<AbstractExpressionRef> children;
  children.reserve(expr->GetChildren().size());
  for (const auto &child : expr->GetChildren()) {
    children.push_back(InlineProjection(child, projection));
  }
  return expr->CloneWithChildren(std::move(children));
}

/** @brief The rewrite of `topn`, or nullptr when it does not apply. See OptimizeLateMaterialization. */
static auto LateMaterialize(const TopNPlanNode &topn, const Catalog &catalog) -> AbstractPlanNodeRef {
  if (topn.GetN() == 0 || topn.GetN() > LATE_MATERIALIZATION_MAX_ROWS) {
    return nullptr;
  }
  const auto child = topn.GetChildPlan();
  const auto *projection = dynamic_cast<const ProjectionPlanNode *>(child.get());
  const auto scan_ref = projection != nullptr ? projection->GetChildPlan() : child;
  const auto *scan = dynamic_cast<const SeqScanPlanNode *>(scan_ref.get());
  if (scan == nullptr) {
    return nullptr;
  }
  const auto info = catalog.GetTable(scan->GetTableOid());
  if (info == NULL_TABLE_INFO || info->storage_ == nullptr || info->storage_->GetFormat() != StorageFormat::PARQUET) {
    return nullptr;
  }

  // The sort keys, written over the scan's columns.
  std::vector<AbstractExpressionRef> keys;
  std::set<idx_t> early;  // the columns that decide WHICH rows are kept
  for (const auto &order_by : topn.GetOrderBy()) {
    const auto &key = std::get<2>(order_by);
    keys.push_back(projection != nullptr ? InlineProjection(key, projection->GetExpressions()) : key);
    CollectColumns(keys.back(), early);
  }
  const std::set<idx_t> key_columns = early;
  CollectColumns(scan->filter_predicate_, early);

  // The columns read above the scan, now needed for the kept rows only. Without a projection the
  // pruned list is the best answer available; it may include filter-only columns.
  std::set<idx_t> fetched(scan->pruned_columns_.begin(), scan->pruned_columns_.end());
  if (fetched.empty()) {
    for (idx_t i = 0; i < scan->OutputSchema().GetColumnCount(); i++) {
      fetched.insert(i);
    }
  }
  if (projection != nullptr) {
    std::set<idx_t> read;
    for (const auto &expr : projection->GetExpressions()) {
      CollectColumns(expr, read);
    }
    std::set<idx_t> both;
    std::set_intersection(fetched.begin(), fetched.end(), read.begin(), read.end(), std::inserter(both, both.end()));
    fetched = std::move(both);
  }
  fetched.insert(key_columns.begin(), key_columns.end());

  // Worth it only when more columns are spared in the wide scan than are decoded a second time.
  const auto spared = static_cast<std::size_t>(
      std::count_if(fetched.begin(), fetched.end(), [&](idx_t c) { return !early.contains(c); }));
  if (early.empty() || spared <= fetched.size() - spared) {
    return nullptr;
  }

  // Phase one: the same TopN (OFFSET included, so skipped rows are never fetched) over a scan of just the deciding
  // columns, carrying the row id along.
  std::vector<Column> scan_columns = scan->OutputSchema().GetColumns();
  const auto rid_idx = static_cast<uint32_t>(scan_columns.size());
  const Column rid_column("__rid", LogicalType(LogicalTypeId::BIGINT));
  scan_columns.push_back(rid_column);
  auto narrow_scan = std::make_shared<SeqScanPlanNode>(std::make_shared<const Schema>(scan_columns),
                                                       scan->GetTableOid(), scan->table_name_, scan->filter_predicate_);
  narrow_scan->pruned_columns_.assign(early.begin(), early.end());
  narrow_scan->emit_rids_ = true;

  std::vector<OrderBy> narrow_order;
  std::vector<Column> narrow_columns;
  for (uint32_t i = 0; i < keys.size(); i++) {
    const auto &order_by = topn.GetOrderBy()[i];
    narrow_columns.push_back(keys[i]->GetReturnType());
    narrow_order.emplace_back(std::get<0>(order_by), std::get<1>(order_by),
                              std::make_shared<ColumnValueExpression>(0, i, keys[i]->GetReturnType()));
  }
  narrow_columns.push_back(rid_column);
  auto narrow_exprs = keys;
  narrow_exprs.push_back(std::make_shared<ColumnValueExpression>(0, rid_idx, rid_column));
  const auto narrow_schema = std::make_shared<const Schema>(narrow_columns);
  auto narrow_projection =
      std::make_shared<ProjectionPlanNode>(narrow_schema, std::move(narrow_exprs), std::move(narrow_scan));
  auto narrow_topn = std::make_shared<TopNPlanNode>(narrow_schema, std::move(narrow_projection),
                                                    std::move(narrow_order), topn.GetN(), topn.GetOffset());

  // Phase two: fetch those rows, then run the original projection and TopN over them. The latter
  // keeps every row, the OFFSET being already applied; it is there because the fetch does not
  // preserve order.
  AbstractPlanNodeRef fetch = std::make_shared<ParquetRowFetchPlanNode>(
      scan->output_schema_, scan->GetTableOid(), scan->table_name_, std::vector<idx_t>(fetched.begin(), fetched.end()),
      std::move(narrow_topn));
  if (projection != nullptr) {
    fetch = projection->CloneWithChildren({std::move(fetch)});
  }
  return std::make_shared<TopNPlanNode>(topn.output_schema_, std::move(fetch), topn.GetOrderBy(), topn.GetN());
}

/**
 * @brief Late materialization: a small TopN over an external table first finds WHICH rows it keeps,
 * reading only the filter and sort columns, and then reads the other columns of those rows alone.
 *
 * `SELECT * FROM hits WHERE URL LIKE '%google%' ORDER BY EventTime LIMIT 10` otherwise decompresses
 * all 105 columns of every row group the running cutoff cannot exclude, to return ten rows.
 *
 * Runs after column pruning, whose per-scan column lists it splits in two.
 */
auto Optimizer::OptimizeLateMaterialization(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeLateMaterialization(child));
  }
  AbstractPlanNodeRef optimized_plan = plan->CloneWithChildren(std::move(children));
  if (optimized_plan->GetType() != PlanType::TopN) {
    return optimized_plan;
  }
  auto rewritten = LateMaterialize(dynamic_cast<const TopNPlanNode &>(*optimized_plan), catalog_);
  return rewritten != nullptr ? rewritten : optimized_plan;
}

}  // namespace bumblebee
