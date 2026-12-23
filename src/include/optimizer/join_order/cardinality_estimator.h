//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// cardinality_estimator.h
//
// Identification: src/include/optimizer/join_order/cardinality_estimator.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <vector>

#include "optimizer/join_order/join_graph.h"

namespace bumblebee {

/**
 * @brief The cost oracle the join-order search consults: how big is `A ⋈ B`?
 *
 * System-R style, from row counts alone (there are no distinct-value statistics): the result of an equi-join is
 * estimated as `|A|·|B| / max(V(A.x), V(B.y))`, and without distinct-value counts the denominator is approximated by
 * `min(|A|,|B|)` — the classic FK→PK heuristic, where the smaller (dimension/PK) side bounds the distinct count. That
 * gives a single equi-join a result of `max(|A|,|B|)`: joining a big fact table to a small dimension keeps the fact
 * size (every FK row matches one PK row), NOT `min` — a subtle but decisive point (using `min` makes
 * a fact⋈dimension join look tiny and misorders the plan). A residual/non-equi predicate shrinks by a
 * fixed factor, and a bare cross product (no predicate) is the full `|A|·|B|` — which is how the
 * search learns to avoid cross products by cost rather than by rule. When distinct-value stats land,
 * only the equi denominator changes (to `max(NDV)`); everything else stays.
 */
class CardinalityEstimator {
 public:
  /** Selectivity of a single non-equi / residual conjunct when no better estimate is available. */
  static constexpr double RESIDUAL_SELECTIVITY = 0.1;

  /**
   * @brief Estimate the row count of joining two subtrees of sizes `left` and `right`, given the
   * predicates that first become evaluable at this join.
   *
   * @param left  Estimated rows on the left subtree.
   * @param right Estimated rows on the right subtree.
   * @param crossing The predicates connecting the two sides (empty ⇒ cross product).
   * @param relations The graph's relations, indexed by id. Bounds a multi-column key; may be empty.
   */
  auto EstimateJoin(double left, double right, const std::vector<const JoinEdge *> &crossing,
                    const std::vector<JoinRelation> &relations = {}) const -> double {
    if (crossing.empty()) {
      return left * right;  // cross product: no predicate to shrink it
    }
    // Equi selectivity ≈ 1/min(|A|,|B|): the smaller side bounds the distinct count under FK→PK
    // containment, so a single equi-join yields ~max(|A|,|B|) (the fact-side size), not min.
    double selectivity = 1.0;
    std::vector<const JoinEdge *> keys;
    for (const auto *edge : crossing) {
      if (!edge->is_equi_) {
        selectivity *= RESIDUAL_SELECTIVITY;
      } else if (edge->ndv_ > 0) {
        keys.push_back(edge);
      } else {
        // No key stats: fall back to 1/min(size) (FK→PK — result ≈ max(|A|,|B|)).
        const double denom = std::min(left, right);
        selectivity *= denom > 0 ? 1.0 / denom : 1.0;
      }
    }
    return std::max(1.0, left * right * selectivity / DistinctKeys(std::move(keys), relations));
  }

 private:
  /**
   * @brief How many distinct values the key made of all of `keys` can have.
   *
   * The columns of a key are not independent. TPC-H's `lineitem ⋈ partsupp` on (partkey, suppkey) has 1M
   * parts and 50k suppliers but only the 4M pairs `partsupp` holds; multiplying the two counts estimates
   * 2,400 rows instead of 30M, and the join order built on that joins the two biggest tables first. So:
   *  - the columns shared by one pair of relations have at most as many combinations as the smaller of the
   *    two has rows;
   *  - edges of one key class are one condition and count once.
   */
  static auto DistinctKeys(std::vector<const JoinEdge *> keys, const std::vector<JoinRelation> &relations) -> double {
    double distinct = 1.0;
    std::vector<int64_t> counted;  // the key classes already in `distinct`
    while (!keys.empty()) {
      // The pair of relations sharing the most columns goes first: it carries the tightest bound.
      std::vector<const JoinEdge *> widest;
      for (const auto *edge : keys) {
        std::vector<const JoinEdge *> group;
        for (const auto *other : keys) {
          const bool repeated = std::any_of(group.begin(), group.end(), [other](const JoinEdge *seen) {
            return other->key_class_ >= 0 && seen->key_class_ == other->key_class_;
          });
          if (other->relations_ == edge->relations_ && !repeated) {
            group.push_back(other);
          }
        }
        if (group.size() > widest.size()) {
          widest = std::move(group);
        }
      }
      double combinations = 1.0;
      for (const auto *edge : widest) {
        combinations *= edge->ndv_;
        if (edge->key_class_ >= 0) {
          counted.push_back(edge->key_class_);
        }
      }
      if (widest.size() > 1) {
        for (const auto &relation : relations) {
          if (widest.front()->relations_.Contains(relation.id_) && relation.unfiltered_rows_ > 0) {
            combinations = std::min(combinations, relation.unfiltered_rows_);
          }
        }
      }
      distinct *= std::max(1.0, combinations);
      std::erase_if(keys, [&](const JoinEdge *edge) {
        return std::find(widest.begin(), widest.end(), edge) != widest.end() ||
               std::find(counted.begin(), counted.end(), edge->key_class_) != counted.end();
      });
    }
    return distinct;
  }
};

}  // namespace bumblebee
