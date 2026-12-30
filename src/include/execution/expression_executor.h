//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// expression_executor.h
//
// Identification: src/include/execution/expression_executor.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "execution/expressions/abstract_expression.h"
#include "execution/expressions/case_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "type/regexp_replacer.h"
#include "type/vector/data_chunk.h"
#include "type/vector/selection_vector.h"
#include "type/vector/vector.h"

namespace bumblebee {

/**
 * @brief Evaluates a bound expression tree over a whole `DataChunk` at once — the vectorized eval
 * entry point `AbstractExpression` deliberately deferred (see its class comment).
 *
 * An executor holds one or more *root* expressions and evaluates them against an input chunk. It is
 * cheap to build but owns intermediate `Vector`s during evaluation, so it is **per-thread by
 * construction** — the plan puts one in each operator's `LocalOperatorState` rather than sharing it.
 *
 * Three entry points cover every operator's need:
 *  - `ExecuteExpression(input, out_vec)` — one root → one column (projection column, join/group key).
 *  - `Execute(input, out_chunk)`         — every root → the columns of `out_chunk` (projection).
 *  - `Select(input, sel)`                — a boolean root → the selection vector of matching rows
 *                                          (filter, join residual), returning the match count.
 *
 * Column references and bare projections are **zero-copy**: the result vector references the input
 * column's data manager rather than copying it.
 */
class ExpressionExecutor {
 public:
  ExpressionExecutor() = default;

  /** @brief Build an executor over a single root expression. */
  explicit ExpressionExecutor(const AbstractExpression &expr) { AddExpression(expr); }

  /** @brief Build an executor over several root expressions (e.g. a projection's output columns). */
  explicit ExpressionExecutor(const std::vector<const AbstractExpression *> &exprs) {
    for (const auto *e : exprs) {
      AddExpression(*e);
    }
  }

  /** @brief Append another root expression. */
  void AddExpression(const AbstractExpression &expr) {
    roots_.push_back(&expr);
    MarkFailing(expr);
  }

  /** @brief Evaluate root `expr_idx` over `input` into `result` (a single vector). */
  void ExecuteExpression(idx_t expr_idx, DataChunk &input, Vector &result);

  /** @brief Evaluate the sole root over `input` into `result`. */
  void ExecuteExpression(DataChunk &input, Vector &result) { ExecuteExpression(0, input, result); }

  /** @brief Evaluate every root into the matching column of `result` (already initialized). */
  void Execute(DataChunk &input, DataChunk &result);

  /**
   * @brief Evaluate the sole (boolean) root over `input` as a filter.
   *
   * @param input The rows to test.
   * @param sel   Filled with the indices of the matching rows (caller sizes it to `input.GetSize()`).
   * @return The number of matching rows.
   */
  auto Select(DataChunk &input, SelectionVector &sel) -> idx_t;

  /**
   * @brief May evaluating `expr` fail on one row and not on another? True if it casts, strictly, what it reads,
   * unless every value has a counterpart (INT to BIGINT, a number to BOOLEAN): narrowing such a term costs time.
   *
   * Such a term of a condition must only see the rows the terms before it left: `s <> '' AND CAST(s AS INT) = 1`
   * is no error if some `s` is empty. Walks the whole tree: while running, ask `CanFail`.
   */
  static auto CanFailOnARow(const AbstractExpression &expr) -> bool;

 private:
  /** Lets a set of `std::string` be asked for a view, without copying it. */
  struct StringViewHash {
    using is_transparent = void;  // NOLINT(readability-identifier-naming): the name the standard looks for
    auto operator()(std::string_view s) const -> size_t { return std::hash<std::string_view>{}(s); }
  };

  /**
   * @brief What an IN list needs that does not depend on the rows, prepared once and reused for every chunk.
   *
   * The general kernel runs a full vectorized `Equals` over every row for EVERY list element, and
   * re-materializes the whole list as vectors per chunk: `k IN (<500 ids>)` over a 20k-row table is
   * 10M comparisons and 10k vector constructions. A list of constants is instead looked up: integers
   * are sorted once and searched, strings go into a hash set. A list with an element to compute and the
   * remaining types (floats — NaN has no total order) leave `searchable_` false and take the general path.
   */
  struct InList {
    /** The type both sides are compared at. Finding it visits every element, so it is kept too. */
    LogicalType common_{LogicalTypeId::UNKNOWN};
    /** Every element is a constant. */
    bool constants_{false};
    /** The values are in `sorted_` or `strings_`, depending on the common type. */
    bool searchable_{false};
    /** A NULL in the list: a row that matches nothing is then NULL, not false (both polarities). */
    bool has_null_{false};
    /** `count_` integers of the common type, ascending, as raw bytes. */
    std::vector<uint8_t> sorted_;
    idx_t count_{0};
    std::unordered_set<std::string, StringViewHash, std::equal_to<>> strings_;
  };

  /** What evaluating one CASE needs, prepared once and reused for every chunk. */
  struct CaseState {
    /** The input columns each child of the CASE reads, in child order. */
    std::vector<std::vector<idx_t>> columns_;
    /** The comparisons AND-ed in each WHEN, if it can be tested in place (see EvaluateCase); else empty. */
    std::vector<std::vector<const ComparisonExpression *>> conjuncts_;
    /** The rows no WHEN matched so far, ascending. */
    SelectionVector remaining_;
    /** The rows the current WHEN matched, ascending. */
    SelectionVector matched_;
    /** The same as positions in the view, for a WHEN tested on one. */
    SelectionVector view_matched_;
    SelectionVector scratch_;
    /** How many rows the selections have room for. */
    idx_t capacity_{0};
    /** The input narrowed to some of its rows. Holds only the columns being read, and only while they are. */
    DataChunk view_;
  };

  /**
   * @brief Evaluate a CASE lazily: every child runs only over the rows that reach it.
   *
   * @param expr The CASE.
   * @param input The rows.
   * @param count The number of rows.
   * @return The result of each row.
   */
  auto EvaluateCase(const CaseExpression &expr, DataChunk &input, idx_t count) -> Vector;

  /** @brief The prepared state of `expr`, with room for `count` rows. */
  auto GetCaseState(const CaseExpression &expr, DataChunk &input, idx_t count) -> CaseState &;

  /**
   * @brief Find the rows of `input` where the boolean `expr` is true.
   *
   * @param expr The predicate.
   * @param input The rows.
   * @param count The number of rows.
   * @param sel Filled with the matching rows, ascending.
   * @param scratch Room for `count` rows. Must not be in use further up the evaluation stack.
   * @return The number of matching rows.
   */
  auto SelectRows(const AbstractExpression &expr, DataChunk &input, idx_t count, SelectionVector &sel,
                  SelectionVector &scratch) -> idx_t;

  /**
   * @brief Run AND-ed comparisons as a narrowing chain over the rows `rows` (nullptr = all) names.
   *
   * The operands are evaluated over the whole input, only the comparisons are restricted to the rows. So no
   * comparison but one that is given all rows may fail on a row (`CanFailOnARow`).
   *
   * @param conjuncts The comparisons, at least one.
   * @param input The rows.
   * @param count The number of rows in `input`.
   * @param rows The rows to test, or nullptr.
   * @param row_count How many rows to test.
   * @param sel Filled with the matching rows. Neither it nor `scratch` may be `rows`.
   * @param scratch Room for `count` rows.
   * @return The number of matching rows.
   */
  auto SelectConjuncts(const std::vector<const ComparisonExpression *> &conjuncts, DataChunk &input, idx_t count,
                       const SelectionVector *rows, idx_t row_count, SelectionVector &sel, SelectionVector &scratch)
      -> idx_t;

  /**
   * @brief `SelectRows` restricted to the rows `rows` (nullptr = all) names, for any predicate.
   *
   * An AND passes each term only the rows the previous ones kept, an OR only the rows no previous one
   * matched, an IN over strings compares each item with the rows still unmatched.
   *
   * @param rows The rows to test, ascending, or nullptr.
   * @param row_count How many rows to test.
   * @param sel Filled with the matching rows, ascending. May not be `rows`.
   */
  auto SelectNarrowed(const AbstractExpression &expr, DataChunk &input, idx_t count, const SelectionVector *rows,
                      idx_t row_count, SelectionVector &sel) -> idx_t;

  /** @brief `SelectNarrowed` for a predicate without a kernel that takes the rows to test. */
  auto SelectEvaluated(const AbstractExpression &expr, DataChunk &input, idx_t count, const SelectionVector *rows,
                       idx_t row_count, SelectionVector &sel) -> idx_t;

  /** @brief A selection with room for `count` rows, borrowed from `spare_selections_` until it goes out of scope. */
  class BorrowedSelection {
   public:
    BorrowedSelection(ExpressionExecutor &owner, idx_t count);
    ~BorrowedSelection() { owner_.spare_selections_.push_back(std::move(sel_)); }
    BorrowedSelection(const BorrowedSelection &) = delete;
    auto operator=(const BorrowedSelection &) -> BorrowedSelection & = delete;
    auto operator*() -> SelectionVector & { return sel_->sel_; }

    struct Sized {
      SelectionVector sel_;
      idx_t size_{0};
    };

   private:
    ExpressionExecutor &owner_;
    std::unique_ptr<Sized> sel_;
  };

  /** What `SelectEvaluated` needs to run a predicate over some of the rows. */
  struct ViewState {
    std::vector<idx_t> columns_;
    DataChunk view_;
  };

  /** @brief Recursively evaluate `expr` over `input` (`count` rows), returning its column vector. */
  auto Evaluate(const AbstractExpression &expr, DataChunk &input, idx_t count) -> Vector;

  /** @brief The prepared list for `expr`, building it on first use. */
  auto GetInList(const AbstractExpression &expr) -> const InList &;

  /** @brief Add to `failing_` the nodes of `expr` for which `CanFailOnARow` holds. @return Whether `expr` is one. */
  auto MarkFailing(const AbstractExpression &expr) -> bool;

  /** @brief `CanFailOnARow` of a node of a root, decided when the root was added: this is asked for every chunk. */
  auto CanFail(const AbstractExpression &expr) const -> bool { return !failing_.empty() && failing_.contains(&expr); }

  std::vector<const AbstractExpression *> roots_;
  /** Empty for nearly every query. */
  std::unordered_set<const AbstractExpression *> failing_;
  /** Scratch selection for Select's conjunct-narrowing fast path (allocated on first use). */
  SelectionVector narrow_scratch_;
  idx_t narrow_scratch_size_{0};
  /** Prepared IN lists, keyed by the InExpression node (stable for the query). */
  std::unordered_map<const AbstractExpression *, InList> in_lists_;
  /** The compiled pattern of each regexp_replace node: once per thread, not per chunk. */
  std::unordered_map<const AbstractExpression *, RegexpReplacer> regexp_replacers_;
  std::vector<std::unique_ptr<BorrowedSelection::Sized>> spare_selections_;
  std::unordered_map<const AbstractExpression *, ViewState> view_states_;
  /** The state of each CASE node. */
  std::unordered_map<const AbstractExpression *, CaseState> case_states_;
};

}  // namespace bumblebee
