//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_build_left_semi_join.h
//
// Identification: src/include/execution/operator/join/physical_build_left_semi_join.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "binder/table_ref/bound_join_ref.h"
#include "execution/expressions/abstract_expression.h"
#include "execution/join/join_key_filter.h"
#include "execution/physical_operator.h"

namespace bumblebee {

/**
 * @brief An in-memory SEMI or ANTI join that hashes its LEFT input (output = the left schema).
 *
 * `PhysicalHashJoin` hashes the right input and streams the left one, which is wasteful when the left
 * one is far smaller (TPC-H q22 looks 95k customers up in 7.5M orders). This one works in three pipelines:
 *
 * 1. **Build** (parallel sink): the left rows go into a `PRLHashTable`, each with a flag, unset.
 * 2. **Mark** (parallel sink, after phase 1): every right row sets the flag of the left rows with its key.
 * 3. **Emit** (parallel source): SEMI returns the flagged left rows, ANTI the others.
 *
 * As in the grace join, both sinks share one state, whose phase says which side is sinking.
 *
 * A NULL key matches nothing: ANTI keeps such a left row (NOT EXISTS). It does not implement the NULL
 * rules of NOT IN.
 */
class PhysicalBuildLeftSemiJoin : public PhysicalOperator {
 public:
  /**
   * @param output_schema The schema of the left input.
   * @param left_keys The join keys over the left input.
   * @param right_keys The join keys over the right input, positionally matched.
   * @param join_type SEMI or ANTI.
   * @param live_columns The left columns some ancestor reads; the others come out as NULL.
   * @param left The left input, which is hashed.
   * @param right The right input, which is streamed.
   */
  PhysicalBuildLeftSemiJoin(SchemaRef output_schema, std::vector<AbstractExpressionRef> left_keys,
                            std::vector<AbstractExpressionRef> right_keys, JoinType join_type,
                            std::vector<idx_t> live_columns, std::unique_ptr<PhysicalOperator> left,
                            std::unique_ptr<PhysicalOperator> right);

  auto IsSink() const -> bool override { return true; }
  auto GetGlobalSinkState(ClientContext &context) const -> std::unique_ptr<GlobalSinkState> override;
  auto GetLocalSinkState(ExecutionContext &context) const -> std::unique_ptr<LocalSinkState> override;
  auto Sink(ExecutionContext &context, DataChunk &input, GlobalSinkState &gstate, LocalSinkState &lstate) const
      -> SinkResultType override;
  void Combine(ExecutionContext &context, GlobalSinkState &gstate, LocalSinkState &lstate) const override;
  auto FinalizeTaskCount(ClientContext &context, const GlobalSinkState &gstate) const -> idx_t override;
  auto Finalize(ClientContext &context, GlobalSinkState &gstate, idx_t stage, idx_t task_idx, idx_t task_count) const
      -> SinkFinalizeType override;

  auto IsSource() const -> bool override { return true; }
  auto GetGlobalSourceState(ClientContext &context, GlobalSinkState *own_sink_state) const
      -> std::unique_ptr<GlobalSourceState> override;
  auto GetLocalSourceState(ExecutionContext &context, GlobalSourceState &gstate) const
      -> std::unique_ptr<LocalSourceState> override;
  auto GetData(ExecutionContext &context, DataChunk &output, GlobalSourceState &gstate, LocalSourceState &lstate) const
      -> SourceResultType override;

  void BuildPipelines(Pipeline &current, PipelineBuilder &builder) const override;

  auto ParamsToString() const -> std::string override {
    return std::string("{ type=") + (join_type_ == JoinType::SEMI ? "Semi" : "Anti") +
           ", keys=" + std::to_string(left_keys_.size()) + ", build=left }";
  }

  std::vector<AbstractExpressionRef> left_keys_;
  std::vector<AbstractExpressionRef> right_keys_;
  JoinType join_type_;
  /** The left columns stored and emitted. */
  std::vector<idx_t> live_columns_;
  /** The left columns that are not. */
  std::vector<idx_t> dead_columns_;
  /** Filters made of this join's build keys, for scans that feed its right side (see JoinKeyFilter). */
  std::vector<std::shared_ptr<JoinKeyFilter>> key_filters_;
};

}  // namespace bumblebee
