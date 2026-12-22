//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_ungrouped_aggregate.h
//
// Identification: src/include/execution/operator/aggregate/physical_ungrouped_aggregate.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "execution/aggregate/distinct_set.h"
#include "execution/expressions/abstract_expression.h"
#include "execution/plans/aggregation_plan.h"
#include "execution/physical_operator.h"

namespace bumblebee {

/**
 * @brief An aggregate with no GROUP BY (`SELECT COUNT(*), SUM(x) FROM t`) — always exactly one output row.
 *
 * Sink + source: the sink folds every input row into one accumulator per aggregate; the source emits the
 * single finalized row. Emits its row even on empty input (COUNT(*) = 0), which is why an empty-source
 * pipeline still gets a task.
 *
 * DISTINCT aggregates are left out of the sink's accumulators: the sink collects their arguments in
 * `DistinctSet`s, and Finalize, split over several tasks, folds each distinct value once.
 */
class PhysicalUngroupedAggregate : public PhysicalOperator {
 public:
  PhysicalUngroupedAggregate(SchemaRef output_schema, std::vector<AbstractExpressionRef> aggregates,
                             std::vector<AggregationType> agg_types, std::unique_ptr<PhysicalOperator> child,
                             std::vector<bool> distinct = {})
      : PhysicalOperator(PhysicalOperatorType::UNGROUPED_AGGREGATE, std::move(output_schema), 1),
        aggregates_(std::move(aggregates)),
        agg_types_(std::move(agg_types)),
        distinct_(std::move(distinct)) {
    distinct_.resize(agg_types_.size(), false);
    distinct_sets_ = PlanDistinctSets(aggregates_, distinct_);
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
  auto FinalizeTaskCount(ClientContext &context, const GlobalSinkState &gstate) const -> idx_t override;

  auto IsSource() const -> bool override { return true; }
  auto GetGlobalSourceState(ClientContext &context, GlobalSinkState *own_sink_state) const
      -> std::unique_ptr<GlobalSourceState> override;
  auto GetData(ExecutionContext &context, DataChunk &output, GlobalSourceState &gstate, LocalSourceState &lstate) const
      -> SourceResultType override;

  void BuildPipelines(Pipeline &current, PipelineBuilder &builder) const override;

  auto ParamsToString() const -> std::string override {
    return distinct_sets_.empty() ? "" : "{ distinct_sets=" + std::to_string(distinct_sets_.size()) + " }";
  }

  std::vector<AbstractExpressionRef> aggregates_;
  std::vector<AggregationType> agg_types_;
  /** Which aggregates are DISTINCT, parallel to `agg_types_`. */
  std::vector<bool> distinct_;
  /** The sets those aggregates are computed from, in Finalize. */
  std::vector<DistinctSetSpec> distinct_sets_;
};

}  // namespace bumblebee
