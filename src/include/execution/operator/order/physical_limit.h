//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_limit.h
//
// Identification: src/include/execution/operator/order/physical_limit.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "execution/physical_operator.h"

namespace bumblebee {

/**
 * @brief A streaming LIMIT / OFFSET: number the arriving rows with a shared counter, pass the ones
 * numbered [offset, offset + limit) through, then FINISH.
 *
 * Zero-copy — the passed-through rows reference the input; only the batches straddling either end of
 * the range are narrowed (a slice at the front, a smaller cardinality at the back).
 */
class PhysicalLimit : public PhysicalOperator {
 public:
  /** @param limit The maximum number of rows to pass; nullopt for no maximum (an OFFSET alone). */
  PhysicalLimit(SchemaRef output_schema, std::optional<std::size_t> limit, std::size_t offset,
                std::unique_ptr<PhysicalOperator> child)
      : PhysicalOperator(PhysicalOperatorType::LIMIT, std::move(output_schema), child->estimated_cardinality_),
        limit_(limit),
        offset_(offset) {
    children_.push_back(std::move(child));
  }

  auto IsOperator() const -> bool override { return true; }
  // Which rows the shared counter admits depends on task interleaving: an order-dependent sink
  // below a parallel limit could not reconstruct the serial result, so it stays serial.
  auto OperatorOrderDependent() const -> bool override { return true; }

  class GlobalState : public GlobalOperatorState {
   public:
    /** Rows numbered so far, skipped ones included. */
    std::atomic<idx_t> count{0};
  };

  auto GetGlobalOperatorState(ClientContext & /*context*/, GlobalSinkState * /*own*/) const
      -> std::unique_ptr<GlobalOperatorState> override {
    return std::make_unique<GlobalState>();
  }

  auto Execute(ExecutionContext & /*context*/, DataChunk &input, DataChunk &output, GlobalOperatorState &gstate,
               LocalOperatorState & /*lstate*/) const -> OperatorResultType override {
    auto &gs = static_cast<GlobalState &>(gstate);
    const idx_t end = limit_.has_value() ? offset_ + *limit_ : std::numeric_limits<idx_t>::max();
    // Reserve `take` rows atomically so two parallel tasks can never over-produce past the limit.
    idx_t already = gs.count.load(std::memory_order_relaxed);
    idx_t take;
    do {
      if (already >= end) {
        return OperatorResultType::FINISHED;
      }
      take = std::min<idx_t>(input.GetSize(), end - already);
    } while (!gs.count.compare_exchange_weak(already, already + take, std::memory_order_relaxed));
    if (already + take <= offset_) {
      return OperatorResultType::NEED_MORE_INPUT;  // the whole batch is skipped
    }
    output.Reference(input);
    if (already >= offset_) {
      output.SetCardinality(take);  // rows are in order; the first `take` are the ones we keep
    } else {
      const idx_t skip = offset_ - already;
      output.Slice(SelectionVector(skip, take - skip), take - skip);
    }
    // Produce this (possibly final) batch with NEED_MORE_INPUT so it is sinked; the next call, once the
    // count has reached the limit, returns FINISHED with no output. (Matches the push-loop convention.)
    return OperatorResultType::NEED_MORE_INPUT;
  }

  auto ParamsToString() const -> std::string override {
    std::string out = "{";
    if (limit_.has_value()) {
      out += " n=" + std::to_string(*limit_);
    }
    if (offset_ > 0 || !limit_.has_value()) {
      out += std::string(limit_.has_value() ? "," : "") + " offset=" + std::to_string(offset_);
    }
    return out + " }";
  }

  std::optional<std::size_t> limit_;
  std::size_t offset_;
};

}  // namespace bumblebee
