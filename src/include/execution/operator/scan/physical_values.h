//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_values.h
//
// Identification: src/include/execution/operator/scan/physical_values.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <utility>
#include <vector>

#include "execution/expression_executor.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/physical_operator.h"
#include "parallel/pipeline.h"
#include "parallel/pipeline_builder.h"

namespace bumblebee {

/**
 * @brief A source that emits a literal `VALUES (...), (...)` table by evaluating its constant cells.
 *
 * Single-threaded: one worker walks the rows in `STANDARD_VECTOR_SIZE` batches. A literal cell is written
 * as it is; any other cell is a constant expression, evaluated over a one-row dummy input.
 */
class PhysicalValues : public PhysicalOperator {
 public:
  PhysicalValues(SchemaRef output_schema, std::vector<std::vector<AbstractExpressionRef>> values)
      : PhysicalOperator(PhysicalOperatorType::VALUES, std::move(output_schema), values.size()),
        values_(std::move(values)) {}

  auto IsSource() const -> bool override { return true; }

  void BuildPipelines(Pipeline &current, PipelineBuilder & /*builder*/) const override { current.source_ = this; }

  class LocalState : public LocalSourceState {
   public:
    idx_t row_cursor_{0};
  };
  auto GetLocalSourceState(ExecutionContext & /*ctx*/, GlobalSourceState & /*g*/) const
      -> std::unique_ptr<LocalSourceState> override {
    return std::make_unique<LocalState>();
  }

  auto GetData(ExecutionContext & /*ctx*/, DataChunk &output, GlobalSourceState & /*g*/,
               LocalSourceState &lstate) const -> SourceResultType override {
    auto &ls = static_cast<LocalState &>(lstate);
    if (ls.row_cursor_ >= values_.size()) {
      return SourceResultType::FINISHED;
    }
    const idx_t n = std::min<idx_t>(STANDARD_VECTOR_SIZE, values_.size() - ls.row_cursor_);

    for (idx_t r = 0; r < n; r++) {
      const auto &row = values_[ls.row_cursor_ + r];
      for (idx_t c = 0; c < row.size(); c++) {
        const auto &target_type = output_schema_->GetColumn(c).GetType();
        const auto *literal = dynamic_cast<const ConstantValueExpression *>(row[c].get());
        auto v = literal != nullptr ? literal->val_ : EvaluateCell(*row[c], target_type);
        // The column type is the common supertype across ALL rows, so this row's cell may be
        // narrower (an INT literal in a BIGINT-inferred column) or an untyped NULL — cast the
        // value up to the column type before writing it. A NULL needs no cast: SetValue only
        // clears the validity bit.
        output.SetValue(c, r, v.IsNull() || v.GetType() == target_type ? v : v.CastAs(target_type));
      }
    }
    output.SetCardinality(n);
    ls.row_cursor_ += n;
    return ls.row_cursor_ >= values_.size() ? SourceResultType::FINISHED : SourceResultType::HAVE_MORE_OUTPUT;
  }

  std::vector<std::vector<AbstractExpressionRef>> values_;

 private:
  /** @brief Evaluate a cell that is not a plain literal, such as `1 + 2` or a cast. */
  static auto EvaluateCell(const AbstractExpression &expression, const LogicalType &type) -> Value {
    DataChunk dummy;  // one-row input so the expression evaluates to a single value
    dummy.Initialize(std::vector<LogicalType>{LogicalType(LogicalTypeId::BOOLEAN)});
    dummy.SetCardinality(1);
    ExpressionExecutor exec(expression);
    Vector cell(type);
    exec.ExecuteExpression(dummy, cell);
    return cell.GetValue(0);
  }
};

}  // namespace bumblebee
