//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_plan_generator.cpp
//
// Identification: src/execution/physical_plan_generator.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/physical_plan_generator.h"

#include <algorithm>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/exception.h"
#include "execution/operator/aggregate/physical_hash_aggregate.h"
#include "execution/operator/aggregate/physical_ungrouped_aggregate.h"
#include "execution/expressions/cast_expression.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/operator/filter/physical_filter.h"
#include "execution/operator/helper/physical_result_collector.h"
#include "execution/operator/join/physical_build_left_semi_join.h"
#include "execution/operator/join/physical_grace_hash_join.h"
#include "execution/operator/join/physical_hash_join.h"
#include "execution/operator/join/physical_nested_loop_join.h"
#include "execution/operator/persistent/physical_delete.h"
#include "execution/operator/persistent/physical_insert.h"
#include "execution/operator/persistent/physical_parquet_write.h"
#include "execution/operator/order/physical_external_merge_sort.h"
#include "execution/operator/order/physical_limit.h"
#include "execution/operator/order/physical_sort.h"
#include "execution/operator/order/physical_top_n.h"
#include "execution/operator/persistent/physical_update.h"
#include "execution/operator/projection/physical_projection.h"
#include "execution/operator/scan/physical_parquet_row_fetch.h"
#include "execution/operator/scan/physical_parquet_scan.h"
#include "execution/operator/scan/physical_table_scan.h"
#include "execution/operator/scan/physical_values.h"
#include "execution/plans/aggregation_plan.h"
#include "execution/plans/delete_plan.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/hash_join_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "execution/plans/insert_plan.h"
#include "execution/plans/parquet_row_fetch_plan.h"
#include "execution/plans/projection_plan.h"
#include "execution/plans/seq_scan_plan.h"
#include "execution/plans/limit_plan.h"
#include "execution/plans/sort_plan.h"
#include "execution/plans/topn_plan.h"
#include "execution/plans/update_plan.h"
#include "execution/plans/values_plan.h"
#include "execution/sort/top_n_dynamic_filter.h"

namespace bumblebee {

auto PhysicalPlanGenerator::CreatePlan(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  switch (plan->GetType()) {
    case PlanType::SeqScan:
      return CreateSeqScan(plan);
    case PlanType::Filter:
      return CreateFilter(plan);
    case PlanType::Projection:
      return CreateProjection(plan);
    case PlanType::Values:
      return CreateValues(plan);
    case PlanType::Insert:
      return CreateInsert(plan);
    case PlanType::Delete:
      return CreateDelete(plan);
    case PlanType::Update:
      return CreateUpdate(plan);
    case PlanType::Sort:
      return CreateSort(plan);
    case PlanType::Limit:
      return CreateLimit(plan);
    case PlanType::TopN:
      return CreateTopN(plan);
    case PlanType::ParquetRowFetch:
      return CreateParquetRowFetch(plan);
    case PlanType::Aggregation:
      return CreateAggregation(plan);
    case PlanType::HashJoin:
      return CreateHashJoin(plan);
    case PlanType::NestedLoopJoin:
      return CreateNestedLoopJoin(plan);
    default:
      throw NotImplementedException("physical lowering not implemented for this plan node yet");
  }
}

/** @brief Coerce each equi-key pair to one common type. Defined further down, next to the ordinary
 * hash-join lowering that shares it; declared here for the DML lowering above it. */
static void CoerceJoinKeys(std::vector<AbstractExpressionRef> &left_keys,
                           std::vector<AbstractExpressionRef> &right_keys, bool null_aware);

/** @brief `base` with a trailing BIGINT RID column appended (the scan-emitted row identifier). */
static auto AppendRidColumn(const SchemaRef &base) -> SchemaRef {
  std::vector<Column> cols = base->GetColumns();
  cols.emplace_back("__rid", LogicalType(LogicalTypeId::BIGINT));
  return std::make_shared<const Schema>(cols);
}

auto PhysicalPlanGenerator::LowerDmlChild(const AbstractPlanNodeRef &child, idx_t &rid_column)
    -> std::unique_ptr<PhysicalOperator> {
  // The rows to update/delete come from a scan (WHERE folded in) or a filter over one. The scan emits a
  // trailing RID column so the write sink knows which rows to modify; a filter above it slices it through.
  if (child->GetType() == PlanType::SeqScan) {
    const auto &scan = dynamic_cast<const SeqScanPlanNode &>(*child);
    auto rid_schema = AppendRidColumn(child->output_schema_);
    rid_column = rid_schema->GetColumnCount() - 1;
    std::unique_ptr<PhysicalOperator> op;
    if (TableStorageFormat(scan.GetTableOid()) == StorageFormat::PARQUET) {
      op = std::make_unique<PhysicalParquetScan>(rid_schema, scan.GetTableOid(), scan.table_name_,
                                                 rid_schema->GetColumnCount(), /*emit_rids=*/true,
                                                 scan.filter_predicate_);
    } else {
      op = std::make_unique<PhysicalTableScan>(rid_schema, scan.GetTableOid(), scan.table_name_,
                                               rid_schema->GetColumnCount(), ScanPredicate{}, std::vector<idx_t>{},
                                               /*emit_rids=*/true);
    }
    if (scan.filter_predicate_ != nullptr) {
      op = std::make_unique<PhysicalFilter>(rid_schema, scan.filter_predicate_, std::move(op));
    }
    return op;
  }
  if (child->GetType() == PlanType::Filter) {
    const auto &filter = dynamic_cast<const FilterPlanNode &>(*child);
    auto scan_op = LowerDmlChild(filter.GetChildPlan(), rid_column);
    auto rid_schema = scan_op->output_schema_;  // carries the RID column
    return std::make_unique<PhysicalFilter>(rid_schema, filter.GetPredicate(), std::move(scan_op));
  }
  if (child->GetType() == PlanType::HashJoin) {
    // `WHERE k [NOT] IN (SELECT ...)` / `[NOT] EXISTS`: the planner flattened it to a SEMI/ANTI join
    // over the scan. Only those two join types can sit under a write: they emit each qualifying LEFT
    // row exactly once (so no row is written twice) and their output schema IS the left child's, so
    // the trailing __rid column rides through and the left key indexes stay valid — RID is appended
    // last. An INNER or LEFT join would multiply or NULL-extend the rows to be written.
    const auto &hj = dynamic_cast<const HashJoinPlanNode &>(*child);
    if (hj.GetJoinType() != JoinType::SEMI && hj.GetJoinType() != JoinType::ANTI) {
      throw NotImplementedException("UPDATE/DELETE source must be a table scan (optionally filtered)");
    }
    auto left = LowerDmlChild(hj.GetLeftPlan(), rid_column);  // the rid-emitting side
    auto right = CreatePlan(hj.GetRightPlan());
    auto rid_schema = left->output_schema_;
    auto left_keys = hj.LeftJoinKeyExpressions();
    auto right_keys = hj.RightJoinKeyExpressions();
    CoerceJoinKeys(left_keys, right_keys, hj.null_aware_);
    auto hash_join =
        std::make_unique<PhysicalHashJoin>(rid_schema, left_keys, right_keys, hj.GetJoinType(),
                                           rid_schema->GetColumnCount(), std::move(left), std::move(right));
    hash_join->null_aware_ = hj.null_aware_;
    if (hj.build_live_annotated_) {
      hash_join->SetLiveBuildColumns(hj.build_live_columns_);
    }
    return hash_join;
  }
  throw NotImplementedException("UPDATE/DELETE source must be a table scan (optionally filtered)");
}

auto PhysicalPlanGenerator::TableStorageFormat(table_oid_t oid) const -> StorageFormat {
  auto info = context_.catalog_.GetTable(oid);
  if (info == NULL_TABLE_INFO || info->storage_ == nullptr) {
    return StorageFormat::ROW;  // metadata-only catalogs default to the heap lowering
  }
  return info->storage_->GetFormat();
}

auto PhysicalPlanGenerator::PlanRoot(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  auto child = CreatePlan(plan);
  if (child->type_ == PhysicalOperatorType::RESULT_COLLECTOR) {
    return child;
  }
  // Everything else — SELECT trees and the sink+source DML operators — streams its output rows (or its
  // affected-row count) through a result collector.
  return std::make_unique<PhysicalResultCollector>(std::move(child));
}

auto PhysicalPlanGenerator::CreateSeqScan(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &scan = dynamic_cast<const SeqScanPlanNode &>(*plan);
  std::unique_ptr<PhysicalOperator> op;
  if (TableStorageFormat(scan.GetTableOid()) == StorageFormat::PARQUET) {
    // The parquet scan applies the folded WHERE itself: row groups are pruned against their
    // min/max statistics, and the surviving rows are filtered during the decode (filter columns
    // are read first; the other columns skip the rows the predicate rejected). No Filter operator
    // is planned above it.
    auto parquet_scan = std::make_unique<PhysicalParquetScan>(
        plan->output_schema_, scan.GetTableOid(), scan.table_name_, plan->output_schema_->GetColumnCount(),
        scan.emit_rids_, scan.filter_predicate_, scan.pruned_columns_);
    if (scan.count_only_) {
      parquet_scan->CountOnly();
    }
    if (scan.emit_rids_) {
      parquet_scan->FilterWithRids();
    }
    return parquet_scan;
  }
  op = std::make_unique<PhysicalTableScan>(plan->output_schema_, scan.GetTableOid(), scan.table_name_,
                                           plan->output_schema_->GetColumnCount(), ScanPredicate{},
                                           scan.pruned_columns_);
  // The optimizer folds a WHERE into the scan node. Until the row-at-a-time ScanPredicate compiler
  // lands, realize it as a streaming filter above the scan (correct, just not pushed into the gather).
  if (scan.filter_predicate_ != nullptr) {
    op = std::make_unique<PhysicalFilter>(plan->output_schema_, scan.filter_predicate_, std::move(op));
  }
  return op;
}

auto PhysicalPlanGenerator::CreateFilter(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &filter = dynamic_cast<const FilterPlanNode &>(*plan);
  auto child = CreatePlan(filter.GetChildPlan());
  return std::make_unique<PhysicalFilter>(plan->output_schema_, filter.GetPredicate(), std::move(child));
}

auto PhysicalPlanGenerator::CreateProjection(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &proj = dynamic_cast<const ProjectionPlanNode &>(*plan);
  auto child = CreatePlan(proj.GetChildPlan());
  return std::make_unique<PhysicalProjection>(plan->output_schema_, proj.GetExpressions(), std::move(child));
}

auto PhysicalPlanGenerator::CreateValues(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &values = dynamic_cast<const ValuesPlanNode &>(*plan);
  return std::make_unique<PhysicalValues>(plan->output_schema_, values.GetValues());
}

auto PhysicalPlanGenerator::CreateInsert(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &insert = dynamic_cast<const InsertPlanNode &>(*plan);
  auto child = CreatePlan(insert.GetChildPlan());
  if (TableStorageFormat(insert.GetTableOid()) == StorageFormat::PARQUET) {
    return std::make_unique<PhysicalParquetInsert>(plan->output_schema_, insert.GetTableOid(), std::move(child));
  }
  return std::make_unique<PhysicalInsert>(plan->output_schema_, insert.GetTableOid(), std::move(child));
}

auto PhysicalPlanGenerator::CreateDelete(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &del = dynamic_cast<const DeletePlanNode &>(*plan);
  idx_t rid_column = 0;
  auto child = LowerDmlChild(del.GetChildPlan(), rid_column);
  if (TableStorageFormat(del.GetTableOid()) == StorageFormat::PARQUET) {
    return std::make_unique<PhysicalParquetDelete>(plan->output_schema_, del.GetTableOid(), std::move(child),
                                                   rid_column);
  }
  return std::make_unique<PhysicalDelete>(plan->output_schema_, del.GetTableOid(), std::move(child), rid_column);
}

/** @brief Numeric widening rank; -1 for non-numeric physical types. */
static auto NumericJoinKeyRank(PhysicalType t) -> int {
  switch (t) {
    case PhysicalType::TINYINT:
    case PhysicalType::UTINYINT:
      return 1;
    case PhysicalType::SMALLINT:
    case PhysicalType::USMALLINT:
      return 2;
    case PhysicalType::INTEGER:
    case PhysicalType::UINTEGER:
      return 3;
    case PhysicalType::BIGINT:
    case PhysicalType::UBIGINT:
      return 4;
    case PhysicalType::FLOAT:
      return 5;
    case PhysicalType::DOUBLE:
      return 6;
    default:
      return -1;
  }
}

/**
 * @brief Coerce each equi-key pair to one common type by wrapping the narrower side in a cast.
 *
 * The hash table compares build and probe keys byte-for-byte at the BUILD key's physical type, so
 * a key pair like `INTEGER = BIGINT` (e.g. an external parquet table's INT32 column joined to a
 * heap BIGINT) would silently mis-probe unless both sides are materialized at one width. The bytes of a DECIMAL also
 * depend on its scale: 1.00 and the INTEGER 100 have the same ones.
 *
 * @param null_aware Whether a NULL key changes the result of the join, as it does for NOT IN. If not, a number that
 *                   does not fit the common type becomes a NULL: it equals no key of the other side anyway.
 */
static void CoerceJoinKeys(std::vector<AbstractExpressionRef> &left_keys,
                           std::vector<AbstractExpressionRef> &right_keys, bool null_aware) {
  for (idx_t i = 0; i < left_keys.size(); i++) {
    auto lt = left_keys[i]->GetReturnType().GetType();
    auto rt = right_keys[i]->GetReturnType().GetType();
    const bool has_decimal = lt.GetTypeId() == LogicalTypeId::DECIMAL || rt.GetTypeId() == LogicalTypeId::DECIMAL;
    if (has_decimal && lt != rt && lt.IsNumeric() && rt.IsNumeric()) {
      const auto common = LogicalType::CommonType(lt, rt);
      for (auto *key : {&left_keys[i], &right_keys[i]}) {
        if ((*key)->GetReturnType().GetType() != common) {
          *key = std::make_shared<CastExpression>(*key, common, /*strict=*/null_aware);
        }
      }
      continue;
    }
    if (lt.GetPhysicalType() == rt.GetPhysicalType()) {
      continue;
    }
    const int lr = NumericJoinKeyRank(lt.GetPhysicalType());
    const int rr = NumericJoinKeyRank(rt.GetPhysicalType());
    if (lr < 0 || rr < 0) {
      continue;  // non-numeric mismatch: leave for the comparison kernels to reject
    }
    if (lr < rr) {
      left_keys[i] = std::make_shared<CastExpression>(left_keys[i], rt);
    } else {
      right_keys[i] = std::make_shared<CastExpression>(right_keys[i], lt);
    }
  }
}

/**
 * @brief The heap scan that `op`'s output column `column` is read from, and that column's index in it.
 *
 * Only looks through operators where leaving out scan rows with some value of the column does no more than
 * leave out the output rows with that value. That holds for a GROUP BY key, but not below a LIMIT, or on
 * the padded side of a LEFT join.
 */
static auto FindSourceScan(PhysicalOperator *op, idx_t column) -> std::pair<PhysicalTableScan *, idx_t> {
  constexpr std::pair<PhysicalTableScan *, idx_t> NONE{nullptr, 0};
  const auto through = [&](const std::vector<AbstractExpressionRef> &expressions) {
    const auto *ref =
        column < expressions.size() ? dynamic_cast<const ColumnValueExpression *>(expressions[column].get()) : nullptr;
    return ref != nullptr && ref->GetTupleIdx() == 0 ? FindSourceScan(op->children_[0].get(), ref->GetColIdx()) : NONE;
  };
  const auto through_join = [&](JoinType type, idx_t left_columns) {
    if (column < left_columns) {
      return FindSourceScan(op->children_[0].get(), column);
    }
    return type == JoinType::INNER ? FindSourceScan(op->children_[1].get(), column - left_columns) : NONE;
  };

  if (auto *scan = dynamic_cast<PhysicalTableScan *>(op); scan != nullptr) {
    return {scan, column};
  }
  if (dynamic_cast<PhysicalFilter *>(op) != nullptr || dynamic_cast<PhysicalBuildLeftSemiJoin *>(op) != nullptr) {
    return FindSourceScan(op->children_[0].get(), column);
  }
  if (const auto *projection = dynamic_cast<PhysicalProjection *>(op); projection != nullptr) {
    return through(projection->expressions_);
  }
  if (const auto *aggregate = dynamic_cast<PhysicalHashAggregate *>(op); aggregate != nullptr) {
    return through(aggregate->group_bys_);
  }
  if (const auto *join = dynamic_cast<PhysicalHashJoin *>(op); join != nullptr) {
    return through_join(join->join_type_, join->left_column_count_);
  }
  if (const auto *join = dynamic_cast<PhysicalGraceHashJoin *>(op); join != nullptr) {
    return through_join(join->join_type_, join->left_column_count_);
  }
  return NONE;
}

/** @return True if equal values of `type` are equal bytes, so that an index finds what a join would match. */
static auto IsIndexLookupType(const LogicalType &type) -> bool {
  switch (type.GetPhysicalType()) {
    case PhysicalType::TINYINT:
    case PhysicalType::SMALLINT:
    case PhysicalType::INTEGER:
    case PhysicalType::BIGINT:
    case PhysicalType::UTINYINT:
    case PhysicalType::USMALLINT:
    case PhysicalType::UINTEGER:
    case PhysicalType::UBIGINT:
      return true;
    default:
      return false;
  }
}

auto PhysicalPlanGenerator::CreateKeyFilters(PhysicalOperator &probe,
                                             const std::vector<AbstractExpressionRef> &probe_keys,
                                             const std::vector<AbstractExpressionRef> &build_keys)
    -> std::vector<std::shared_ptr<JoinKeyFilter>> {
  // For each scan the probe keys come from: which of its columns are join keys.
  std::vector<std::pair<PhysicalTableScan *, std::vector<std::pair<uint32_t, idx_t>>>> sources;
  for (idx_t k = 0; k < probe_keys.size(); k++) {
    const auto *key = dynamic_cast<const ColumnValueExpression *>(probe_keys[k].get());
    if (key == nullptr) {
      continue;
    }
    const auto [scan, column] = FindSourceScan(&probe, key->GetColIdx());
    if (scan == nullptr) {
      continue;
    }
    const auto &type = scan->output_schema_->GetColumn(column).GetType();
    if (!IsIndexLookupType(type) || type != build_keys[k]->GetReturnType().GetType()) {
      continue;
    }
    auto source = std::find_if(sources.begin(), sources.end(), [&](const auto &s) { return s.first == scan; });
    if (source == sources.end()) {
      source = sources.insert(sources.end(), {scan, {}});
    }
    source->second.emplace_back(static_cast<uint32_t>(column), k);
  }

  std::vector<std::shared_ptr<JoinKeyFilter>> filters;
  for (auto &[scan, columns] : sources) {
    const auto table = context_.catalog_.GetTable(scan->table_oid_);
    if (table == NULL_TABLE_INFO || table->storage_ == nullptr) {
      continue;
    }
    // The index with the most leading columns among the join keys; the oldest one of several.
    std::shared_ptr<IndexInfo> best;
    std::vector<idx_t> best_keys;
    for (auto &index : context_.catalog_.GetTableIndexes(table->name_)) {
      std::vector<idx_t> keys;
      for (const auto attr : index->index_->GetMetadata()->GetKeyAttrs()) {
        const auto column =
            std::find_if(columns.begin(), columns.end(), [&](const auto &c) { return c.first == attr; });
        if (column == columns.end()) {
          break;
        }
        keys.push_back(column->second);
      }
      if (keys.size() > best_keys.size() ||
          (!keys.empty() && keys.size() == best_keys.size() && index->oid_ < best->oid_)) {
        best = std::move(index);
        best_keys = std::move(keys);
      }
    }
    if (best == nullptr) {
      continue;
    }
    auto filter =
        std::make_shared<JoinKeyFilter>(std::move(best), std::move(best_keys), table->storage_->EstimatedRowCount());
    filter->scan_ = scan;
    scan->key_filters_.push_back(filter);
    filters.push_back(std::move(filter));
  }
  return filters;
}

auto PhysicalPlanGenerator::CreateHashJoin(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &hj = dynamic_cast<const HashJoinPlanNode &>(*plan);
  auto left = CreatePlan(hj.GetLeftPlan());    // child 0 = left input
  auto right = CreatePlan(hj.GetRightPlan());  // child 1 = right input
  const idx_t left_cols = hj.GetLeftPlan()->output_schema_->GetColumnCount();
  auto left_keys = hj.LeftJoinKeyExpressions();
  auto right_keys = hj.RightJoinKeyExpressions();
  CoerceJoinKeys(left_keys, right_keys, hj.null_aware_);
  BUMBLEBEE_ENSURE(hj.residual_ == nullptr || hj.GetJoinType() == JoinType::INNER || hj.GetJoinType() == JoinType::LEFT,
                   "only INNER and LEFT hash joins take a residual condition");
  std::unique_ptr<PhysicalOperator> op;
  // Both variants pick their build/probe side from the join type internally (the preserved side of a
  // LEFT join always streams as the probe), so INNER and LEFT may both lower — or be re-lowered on a
  // build overflow — to the external variant. SEMI/ANTI have no external variant yet: they always
  // lower in-memory, so a build overflow there surfaces the MemoryLimitException instead of retrying.
  const bool semi_or_anti = hj.GetJoinType() == JoinType::SEMI || hj.GetJoinType() == JoinType::ANTI;
  if (UseExternal(plan) && !semi_or_anti) {
    auto grace_join = std::make_unique<PhysicalGraceHashJoin>(
        plan->output_schema_, left_keys, right_keys, hj.GetJoinType(), left_cols, std::move(left), std::move(right));
    if (hj.build_live_annotated_) {
      grace_join->SetLiveColumns(hj.build_live_columns_, hj.probe_live_columns_);
    }
    grace_join->residual_ = hj.residual_;
    op = std::move(grace_join);
  } else if (hj.build_left_ && !UseExternal(plan)) {
    // Forced external, it is lowered below instead: hashing the right side is its second chance.
    std::vector<idx_t> live = hj.probe_live_columns_;
    if (!hj.build_live_annotated_) {
      live.resize(left_cols);
      std::iota(live.begin(), live.end(), idx_t{0});
    }
    auto filters = CreateKeyFilters(*right, right_keys, left_keys);
    // A right row only marks the left rows with its key, so a second one with the same key does nothing.
    const PhysicalOperator *source = right.get();
    while (dynamic_cast<const PhysicalProjection *>(source) != nullptr) {
      source = source->children_[0].get();
    }
    for (const auto &filter : filters) {
      filter->first_row_only_ = filter->scan_ == source && filter->KeyColumns() == right_keys.size();
    }
    auto semi_join =
        std::make_unique<PhysicalBuildLeftSemiJoin>(plan->output_schema_, left_keys, right_keys, hj.GetJoinType(),
                                                    std::move(live), std::move(left), std::move(right));
    semi_join->key_filters_ = std::move(filters);
    op = std::move(semi_join);
  } else {
    auto hash_join = std::make_unique<PhysicalHashJoin>(plan->output_schema_, left_keys, right_keys, hj.GetJoinType(),
                                                        left_cols, std::move(left), std::move(right));
    hash_join->null_aware_ = hj.null_aware_;
    if (hj.build_live_annotated_) {
      hash_join->SetLiveBuildColumns(hj.build_live_columns_);
    }
    hash_join->residual_ = hj.residual_;
    // LEFT and ANTI joins emit the probe rows that match nothing, so those need all of them.
    if (hj.GetJoinType() == JoinType::INNER || hj.GetJoinType() == JoinType::SEMI) {
      hash_join->key_filters_ = CreateKeyFilters(*hash_join->children_[hash_join->ProbeChildIdx()],
                                                 hash_join->ProbeKeys(), hash_join->BuildKeys());
    }
    op = std::move(hash_join);
  }
  op->logical_source_ = plan.get();  // so a build overflow can name this node for the retry
  return op;
}

auto PhysicalPlanGenerator::CreateNestedLoopJoin(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &nlj = dynamic_cast<const NestedLoopJoinPlanNode &>(*plan);
  auto outer = CreatePlan(nlj.GetLeftPlan());
  auto inner = CreatePlan(nlj.GetRightPlan());
  const idx_t left_cols = nlj.GetLeftPlan()->output_schema_->GetColumnCount();
  return std::make_unique<PhysicalNestedLoopJoin>(plan->output_schema_, nlj.Predicate(), nlj.GetJoinType(), left_cols,
                                                  std::move(outer), std::move(inner));
}

auto PhysicalPlanGenerator::CreateAggregation(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &agg = dynamic_cast<const AggregationPlanNode &>(*plan);
  auto child = CreatePlan(agg.GetChildPlan());
  if (agg.GetGroupBys().empty()) {
    return std::make_unique<PhysicalUngroupedAggregate>(plan->output_schema_, agg.GetAggregates(),
                                                        agg.GetAggregateTypes(), std::move(child), agg.GetDistinct());
  }
  return std::make_unique<PhysicalHashAggregate>(plan->output_schema_, agg.GetGroupBys(), agg.GetAggregates(),
                                                 agg.GetAggregateTypes(), std::move(child), agg.GetDistinct());
}

auto PhysicalPlanGenerator::CreateSort(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &sort = dynamic_cast<const SortPlanNode &>(*plan);
  auto child = CreatePlan(sort.GetChildPlan());
  std::unique_ptr<PhysicalOperator> op;
  if (UseExternal(plan)) {
    op = std::make_unique<PhysicalExternalMergeSort>(plan->output_schema_, sort.GetOrderBy(), std::move(child));
  } else {
    op = std::make_unique<PhysicalSort>(plan->output_schema_, sort.GetOrderBy(), std::move(child));
  }
  op->logical_source_ = plan.get();  // so an overflow can name this node for the retry
  return op;
}

auto PhysicalPlanGenerator::CreateLimit(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &limit = dynamic_cast<const LimitPlanNode &>(*plan);
  auto child = CreatePlan(limit.GetChildPlan());
  return std::make_unique<PhysicalLimit>(plan->output_schema_, limit.GetLimit(), limit.GetOffset(), std::move(child));
}

/**
 * @brief The parquet scan feeding `op` through streaming operators that pass `column` through
 * unchanged (projections of a plain column ref, filters), and that column's index in the scan's
 * output; nullptr when there is no such scan. Every row reaching the TopN then carries exactly the
 * scan's value of that column, so a cutoff on the TopN's first key is a cutoff on the scan column.
 */
static auto FindDynamicFilterScan(PhysicalOperator *op, idx_t column, idx_t &scan_column) -> PhysicalParquetScan * {
  while (op != nullptr) {
    if (auto *scan = dynamic_cast<PhysicalParquetScan *>(op); scan != nullptr) {
      if (!scan->FiltersRows()) {
        return nullptr;
      }
      scan_column = column;
      return scan;
    }
    if (auto *proj = dynamic_cast<PhysicalProjection *>(op); proj != nullptr) {
      const auto *ref = column < proj->expressions_.size()
                            ? dynamic_cast<const ColumnValueExpression *>(proj->expressions_[column].get())
                            : nullptr;
      if (ref == nullptr || ref->GetTupleIdx() != 0) {
        return nullptr;
      }
      column = ref->GetColIdx();
    } else if (dynamic_cast<PhysicalFilter *>(op) == nullptr) {
      return nullptr;  // anything else may reorder, combine or synthesize the column
    }
    if (op->children_.size() != 1) {
      return nullptr;
    }
    op = op->children_[0].get();
  }
  return nullptr;
}

auto PhysicalPlanGenerator::CreateTopN(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &topn = dynamic_cast<const TopNPlanNode &>(*plan);
  auto child = CreatePlan(topn.GetChildPlan());
  auto *child_op = child.get();
  auto op = std::make_unique<PhysicalTopN>(plan->output_schema_, topn.GetOrderBy(), topn.GetN(), topn.GetOffset(),
                                           std::move(child));

  // Dynamic filter: when the first sort key is an integer column read straight from a parquet
  // scan in the same pipeline, the TopN shares its running cutoff with that scan, which then
  // skips row groups and rows that can no longer make the result.
  if (!op->order_bys_.empty() && op->n_ > 0) {
    const auto *key = dynamic_cast<const ColumnValueExpression *>(std::get<2>(op->order_bys_[0]).get());
    idx_t scan_column = 0;
    PhysicalParquetScan *scan = nullptr;
    if (key != nullptr && key->GetTupleIdx() == 0) {
      scan = FindDynamicFilterScan(child_op, key->GetColIdx(), scan_column);
    }
    if (scan != nullptr && scan->dynamic_filter_ == nullptr) {
      const auto &type = scan->output_schema_->GetColumn(scan_column).GetType();
      if (TopNDynamicFilter::Supports(type) && type == key->GetReturnType().GetType()) {
        auto filter = std::make_shared<TopNDynamicFilter>(
            scan_column, type, std::get<0>(op->order_bys_[0]) == OrderByType::DESC);
        scan->dynamic_filter_ = filter;
        op->dynamic_filter_ = std::move(filter);
      }
    }
  }
  return op;
}

auto PhysicalPlanGenerator::CreateParquetRowFetch(const AbstractPlanNodeRef &plan)
    -> std::unique_ptr<PhysicalOperator> {
  const auto &fetch = dynamic_cast<const ParquetRowFetchPlanNode &>(*plan);
  auto child = CreatePlan(fetch.GetChildAt(0));
  // The row ids index into the file list of the scan that produced them: share its snapshot.
  auto *source = child.get();
  while (source->children_.size() == 1) {
    source = source->children_[0].get();
  }
  auto *scan = dynamic_cast<PhysicalParquetScan *>(source);
  BUMBLEBEE_ENSURE(scan != nullptr && scan->emit_rids_ && scan->table_oid_ == fetch.table_oid_,
                   "row fetch: no scan of the same table produces the row ids");
  scan->shared_snapshot_ = std::make_shared<SharedParquetSnapshot>();
  return std::make_unique<PhysicalParquetRowFetch>(plan->output_schema_, fetch.table_oid_, fetch.table_name_,
                                                   fetch.columns_, scan->shared_snapshot_, std::move(child));
}

auto PhysicalPlanGenerator::CreateUpdate(const AbstractPlanNodeRef &plan) -> std::unique_ptr<PhysicalOperator> {
  const auto &update = dynamic_cast<const UpdatePlanNode &>(*plan);
  idx_t rid_column = 0;
  auto child = LowerDmlChild(update.GetChildPlan(), rid_column);
  if (TableStorageFormat(update.GetTableOid()) == StorageFormat::PARQUET) {
    return std::make_unique<PhysicalParquetUpdate>(plan->output_schema_, update.GetTableOid(), std::move(child),
                                                   rid_column, update.target_expressions_);
  }
  return std::make_unique<PhysicalUpdate>(plan->output_schema_, update.GetTableOid(), std::move(child), rid_column,
                                          update.target_expressions_);
}

}  // namespace bumblebee
