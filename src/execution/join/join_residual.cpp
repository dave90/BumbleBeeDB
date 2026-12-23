//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// join_residual.cpp
//
// Identification: src/execution/join/join_residual.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/join/join_residual.h"

#include <algorithm>
#include <utility>

#include "common/exception.h"
#include "execution/expressions/column_value_expression.h"
#include "storage/row/row_operations.h"

namespace bumblebee {

JoinResidual::JoinResidual(const AbstractExpression &residual, bool build_is_left, const ColumnSlot &build_slot,
                           const ColumnSlot &probe_slot) {
  CollectInputs(residual, build_is_left, build_slot, probe_slot);
  bound_ = Bind(residual, build_is_left);
  exec_ = std::make_unique<ExpressionExecutor>(*bound_);
  std::vector<LogicalType> types;
  for (const auto *inputs : {&build_inputs_, &probe_inputs_}) {
    for (const auto &input : *inputs) {
      types.push_back(input.type_);
    }
  }
  chunk_.Initialize(types);
}

void JoinResidual::CollectInputs(const AbstractExpression &expr, bool build_is_left, const ColumnSlot &build_slot,
                                 const ColumnSlot &probe_slot) {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(&expr); col != nullptr) {
    const bool is_build = (col->GetTupleIdx() == 0) == build_is_left;
    auto &inputs = is_build ? build_inputs_ : probe_inputs_;
    const idx_t idx = col->GetColIdx();
    if (std::none_of(inputs.begin(), inputs.end(), [idx](const Input &in) { return in.source_col_ == idx; })) {
      inputs.push_back({idx, (is_build ? build_slot : probe_slot)(idx), col->GetReturnType().GetType()});
    }
    return;
  }
  for (const auto &child : expr.GetChildren()) {
    CollectInputs(*child, build_is_left, build_slot, probe_slot);
  }
}

auto JoinResidual::Bind(const AbstractExpression &expr, bool build_is_left) const -> AbstractExpressionRef {
  if (const auto *col = dynamic_cast<const ColumnValueExpression *>(&expr); col != nullptr) {
    const bool is_build = (col->GetTupleIdx() == 0) == build_is_left;
    const auto &inputs = is_build ? build_inputs_ : probe_inputs_;
    const auto it = std::find_if(inputs.begin(), inputs.end(),
                                 [col](const Input &in) { return in.source_col_ == col->GetColIdx(); });
    const auto position =
        static_cast<uint32_t>(it - inputs.begin()) + (is_build ? 0U : static_cast<uint32_t>(build_inputs_.size()));
    return std::make_shared<ColumnValueExpression>(0, position, col->GetReturnType());
  }
  std::vector<AbstractExpressionRef> children;
  children.reserve(expr.GetChildren().size());
  for (const auto &child : expr.GetChildren()) {
    children.push_back(Bind(*child, build_is_left));
  }
  return expr.CloneWithChildren(std::move(children));
}

void JoinResidual::ReferenceColumns(DataChunk &from, const std::vector<Input> &inputs, idx_t first,
                                    const SelectionVector &sel, idx_t n) {
  SelCache cache;  // columns under one dictionary share the composed selection
  for (idx_t c = 0; c < inputs.size(); c++) {
    chunk_.data_[first + c].Reference(from.data_[inputs[c].slot_]);
    chunk_.data_[first + c].Slice(sel, n, cache);
  }
}

auto JoinResidual::FilterPairs(const RowLayout &layout, DataChunk &probe, data_ptr_t *addrs, sel_t *rows, idx_t n)
    -> idx_t {
  SelectionVector identity;
  chunk_.Reset();
  Vector addr_vec{LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(addrs)};
  for (idx_t c = 0; c < build_inputs_.size(); c++) {
    RowOperations::Gather(layout, addr_vec, identity, chunk_.data_[c], identity, n, build_inputs_[c].slot_);
  }
  ReferenceColumns(probe, probe_inputs_, build_inputs_.size(), SelectionVector(rows), n);
  chunk_.SetCardinality(n);
  const idx_t passed = exec_->Select(chunk_, passed_);
  // Compacting in place is safe: a pair only ever moves towards the front.
  for (idx_t i = 0; i < passed; i++) {
    addrs[i] = addrs[passed_.GetIndex(i)];
    rows[i] = rows[passed_.GetIndex(i)];
  }
  return passed;
}

auto JoinResidual::FilterPairs(DataChunk &build, DataChunk &probe, sel_t *build_rows, sel_t *probe_rows, idx_t n)
    -> idx_t {
  chunk_.Reset();
  ReferenceColumns(build, build_inputs_, 0, SelectionVector(build_rows), n);
  ReferenceColumns(probe, probe_inputs_, build_inputs_.size(), SelectionVector(probe_rows), n);
  chunk_.SetCardinality(n);
  const idx_t passed = exec_->Select(chunk_, passed_);
  for (idx_t i = 0; i < passed; i++) {
    build_rows[i] = build_rows[passed_.GetIndex(i)];
    probe_rows[i] = probe_rows[passed_.GetIndex(i)];
  }
  return passed;
}

}  // namespace bumblebee
