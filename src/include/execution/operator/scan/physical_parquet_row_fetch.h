//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_parquet_row_fetch.h
//
// Identification: src/include/execution/operator/scan/physical_parquet_row_fetch.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "execution/operator/scan/parquet_snapshot.h"
#include "execution/physical_operator.h"

namespace bumblebee {

/**
 * @brief Late materialization's second half: read the rows of an external table named by row id.
 *
 * Sink + source. The sink collects the row ids its child emits (the child's LAST column); the source
 * then opens only the row groups holding one of them — one morsel per row group — and decodes the
 * wanted columns of just those rows. Everything else of the full-width output surfaces as
 * constant-NULL vectors, exactly like a pruned PhysicalParquetScan.
 *
 * The rows come out in no particular order: whoever needs the child's order sorts again above.
 */
class PhysicalParquetRowFetch : public PhysicalOperator {
 public:
  /**
   * @param output_schema The table's full-width scan schema.
   * @param table_oid     The external table.
   * @param table_name    Its name, for messages and EXPLAIN.
   * @param columns       The columns to read (never empty).
   * @param snapshot      The snapshot shared with the scan that produced the row ids.
   * @param child         The producer of the row ids.
   */
  PhysicalParquetRowFetch(SchemaRef output_schema, table_oid_t table_oid, std::string table_name,
                          std::vector<idx_t> columns, std::shared_ptr<SharedParquetSnapshot> snapshot,
                          std::unique_ptr<PhysicalOperator> child)
      : PhysicalOperator(PhysicalOperatorType::PARQUET_ROW_FETCH, std::move(output_schema),
                         child->estimated_cardinality_),
        table_oid_(table_oid),
        table_name_(std::move(table_name)),
        columns_(std::move(columns)),
        snapshot_(std::move(snapshot)) {
    children_.push_back(std::move(child));
  }

  auto IsSink() const -> bool override { return true; }
  auto GetGlobalSinkState(ClientContext &context) const -> std::unique_ptr<GlobalSinkState> override;
  auto GetLocalSinkState(ExecutionContext &context) const -> std::unique_ptr<LocalSinkState> override;
  auto Sink(ExecutionContext &context, DataChunk &input, GlobalSinkState &gstate, LocalSinkState &lstate) const
      -> SinkResultType override;
  void Combine(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate) const override;
  auto Finalize(ClientContext &context, GlobalSinkState &gstate, idx_t stage, idx_t task_idx, idx_t task_count) const
      -> SinkFinalizeType override;

  auto IsSource() const -> bool override { return true; }
  auto SourceWrittenColumns() const -> const std::vector<idx_t> * override { return &columns_; }
  auto GetGlobalSourceState(ClientContext &context, GlobalSinkState *own_sink_state) const
      -> std::unique_ptr<GlobalSourceState> override;
  auto GetLocalSourceState(ExecutionContext &context, GlobalSourceState &gstate) const
      -> std::unique_ptr<LocalSourceState> override;
  auto GetData(ExecutionContext &context, DataChunk &output, GlobalSourceState &gstate, LocalSourceState &lstate) const
      -> SourceResultType override;

  void BuildPipelines(Pipeline &current, PipelineBuilder &builder) const override;
  auto ParamsToString() const -> std::string override;

  table_oid_t table_oid_;
  std::string table_name_;
  std::vector<idx_t> columns_;
  std::shared_ptr<SharedParquetSnapshot> snapshot_;
};

}  // namespace bumblebee
