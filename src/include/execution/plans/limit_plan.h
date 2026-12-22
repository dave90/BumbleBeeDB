//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// limit_plan.h
//
// Identification: src/include/execution/plans/limit_plan.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/macros.h"
#include "execution/plans/abstract_plan.h"

namespace bumblebee {

/**
 * Skips the first `offset_` tuples of its child, then emits at most `limit_` of the rest.
 */
class LimitPlanNode : public AbstractPlanNode {
 public:
  /**
   * @brief Construct a limit.
   *
   * @param output The output schema, which is the child's schema.
   * @param child The child plan.
   * @param limit The maximum number of tuples to emit; nullopt (an OFFSET without a LIMIT) for no maximum.
   * @param offset How many tuples to skip first.
   */
  LimitPlanNode(SchemaRef output, AbstractPlanNodeRef child, std::optional<std::size_t> limit, std::size_t offset = 0)
      : AbstractPlanNode(std::move(output), {std::move(child)}), limit_{limit}, offset_{offset} {}

  auto GetType() const -> PlanType override { return PlanType::Limit; }

  /** @return The maximum number of tuples to emit, or nullopt for no maximum. */
  auto GetLimit() const -> std::optional<std::size_t> { return limit_; }

  /** @return How many tuples to skip before the first one emitted. */
  auto GetOffset() const -> std::size_t { return offset_; }

  /** @return The child plan. */
  auto GetChildPlan() const -> AbstractPlanNodeRef {
    BUMBLEBEE_ASSERT(GetChildren().size() == 1, "Limit should have exactly one child plan.");
    return GetChildAt(0);
  }

  BUMBLEBEE_PLAN_NODE_CLONE_WITH_CHILDREN(LimitPlanNode);

  /** The maximum number of tuples to emit; nullopt for no maximum. */
  std::optional<std::size_t> limit_;
  /** How many tuples to skip before the first one emitted. */
  std::size_t offset_;

 protected:
  auto PlanNodeToString() const -> std::string override;
};

}  // namespace bumblebee
