//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_parquet_scan.h
//
// Identification: src/include/execution/operator/scan/physical_parquet_scan.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "execution/expressions/abstract_expression.h"
#include "execution/operator/scan/parquet_snapshot.h"
#include "execution/physical_operator.h"

namespace bumblebee {

/**
 * @brief A morsel-parallel scan of an external parquet table.
 *
 * The `GlobalSourceState` reads the newest manifest once at open (the statement-level snapshot)
 * and flattens the live files' row groups into the morsel space: one morsel = one (file, row
 * group) pair, claimed lock-free. Each worker decodes its row group chunk-by-chunk through a
 * `ParquetReader`. No MVCC is involved — manifest visibility is the snapshot.
 *
 * With `emit_rids_`, the trailing output column receives each row's synthetic identifier
 * `(file_index << 32) | row_index_in_file`, which the external write operators resolve back
 * against the same snapshot.
 *
 * Such a scan normally leaves its WHERE to the Filter the write path plans above it, so its chunks
 * stay dense. After `FilterWithRids()` it filters like any other scan and the identifiers follow the
 * surviving rows: that is the first half of late materialization, whose second half
 * (PhysicalParquetRowFetch) resolves them through `shared_snapshot_`.
 */
class TopNDynamicFilter;

class PhysicalParquetScan : public PhysicalOperator {
 public:
  PhysicalParquetScan(SchemaRef output_schema, table_oid_t table_oid, std::string table_name,
                      idx_t estimated_cardinality, bool emit_rids = false, AbstractExpressionRef predicate = nullptr,
                      std::vector<idx_t> projection = {})
      : PhysicalOperator(PhysicalOperatorType::PARQUET_SCAN, std::move(output_schema), estimated_cardinality),
        table_oid_(table_oid),
        table_name_(std::move(table_name)),
        emit_rids_(emit_rids),
        predicate_(std::move(predicate)),
        projection_(std::move(projection)),
        written_columns_(projection_) {}

  auto IsSource() const -> bool override { return true; }
  auto SourceProvidesBatchIndex() const -> bool override { return true; }
  auto SourceWrittenColumns() const -> const std::vector<idx_t> * override {
    // With pruning, only the projected columns are decoded per chunk; the rest are constant-NULL
    // references established once per task. (A write path's RID scan asks for the full reset.)
    return (!projection_.empty() && FiltersRows()) ? &written_columns_ : nullptr;
  }

  /** @brief Apply the WHERE and the TopN cutoff inside the scan although it emits row ids. */
  void FilterWithRids() {
    filter_with_rids_ = true;
    written_columns_.push_back(output_schema_->GetColumnCount() - 1);
  }

  /** @brief Nobody reads any column: only count rows, from the files' metadata. */
  void CountOnly() {
    count_only_ = true;
    written_columns_.clear();  // a column listed here is reset, and the constant NULLs set up again, for every chunk
  }

  /** @return True if this scan drops the rows failing its predicate (no Filter sits above it). */
  auto FiltersRows() const -> bool { return !emit_rids_ || filter_with_rids_; }

  void BuildPipelines(Pipeline &current, PipelineBuilder &builder) const override;

  auto GetGlobalSourceState(ClientContext &context, GlobalSinkState *own_sink_state) const
      -> std::unique_ptr<GlobalSourceState> override;
  auto GetLocalSourceState(ExecutionContext &context, GlobalSourceState &gstate) const
      -> std::unique_ptr<LocalSourceState> override;
  auto GetData(ExecutionContext &context, DataChunk &output, GlobalSourceState &gstate, LocalSourceState &lstate) const
      -> SourceResultType override;

  auto ParamsToString() const -> std::string override;

  table_oid_t table_oid_;
  std::string table_name_;
  /** When true, the scan appends each row's synthetic RID as a trailing BIGINT column. */
  bool emit_rids_;
  /** The scan's WHERE (still fully applied by the filter above); used only for row-group
   * pruning against parquet min/max statistics. */
  AbstractExpressionRef predicate_;
  /** Columns some operator above reads (empty = all): only these are decoded; the rest of the
   * full-width output surfaces as constant-NULL vectors nothing reads. */
  std::vector<idx_t> projection_;
  /** See CountOnly(). */
  bool count_only_{false};
  /** `projection_`, plus the row id column when this scan filters and emits ids. */
  std::vector<idx_t> written_columns_;
  /** See FilterWithRids(). */
  bool filter_with_rids_{false};
  /** Set when another operator resolves this scan's row ids: the snapshot they share. */
  std::shared_ptr<SharedParquetSnapshot> shared_snapshot_;
  /** Set by the plan generator when a TopN above reads its first sort key from this scan: the
   * running cutoff, checked against each row group's statistics and each row's key. */
  std::shared_ptr<TopNDynamicFilter> dynamic_filter_;
};

}  // namespace bumblebee
