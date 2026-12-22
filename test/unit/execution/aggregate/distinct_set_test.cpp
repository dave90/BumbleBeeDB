//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// distinct_set_test.cpp
//
// Identification: test/unit/execution/aggregate/distinct_set_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/aggregate/distinct_set.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "common/exception.h"
#include "execution/expressions/arithmetic_expression.h"
#include "gtest/gtest.h"
#include "operator_test_util.h"

namespace bumblebee {

static const LogicalType BIGINT_TYPE(LogicalTypeId::BIGINT);
static const LogicalType STRING_TYPE(LogicalTypeId::STRING);

/** @brief Insert `value(i)` for every i in [begin, end), without group keys. */
template <class FN>
static void InsertRange(LocalDistinctSet &set, const LogicalType &type, int begin, int end, FN &&value) {
  for (int start = begin; start < end; start += static_cast<int>(STANDARD_VECTOR_SIZE)) {
    const int n = std::min<int>(static_cast<int>(STANDARD_VECTOR_SIZE), end - start);
    DataChunk chunk;
    chunk.Initialize(std::vector<LogicalType>{type});
    for (int i = 0; i < n; i++) {
      chunk.SetValue(0, i, value(start + i));
    }
    chunk.SetCardinality(n);
    set.Insert(nullptr, chunk.data_[0], n);
  }
}

TEST(DistinctSetTest, AggregatesOverOneColumnShareASet) {
  const auto schema = MakeSchemaOf({{"a", BIGINT_TYPE}, {"b", BIGINT_TYPE}});
  const auto a = ColRef(schema, 0);
  const auto b = ColRef(schema, 1);
  const auto sum = std::make_shared<ArithmeticExpression>(a, b, ArithmeticType::Plus);
  const auto sets = PlanDistinctSets({a, b, a, a, sum, sum}, {true, true, false, true, true, true});
  ASSERT_EQ(sets.size(), 4U) << "expressions are not compared, so each has a set of its own";
  EXPECT_EQ(sets[0].agg_idxs_, (std::vector<idx_t>{0, 3})) << "the non-DISTINCT aggregate 2 reads no set";
  EXPECT_EQ(sets[1].agg_idxs_, (std::vector<idx_t>{1}));
}

// Parallel inserts, then parallel deduplication, with a directory so small that every task forgets
// values it has already seen. Every distinct value must come out exactly once, whoever claims it, and
// all the memory reserved on the way must be given back.
TEST(DistinctSetTest, ConcurrentTasksSeeEachDistinctValueOnce) {
  constexpr int kTasks = 4;
  constexpr int kRows = 60000;
  constexpr int kValues = 20000;
  OperatorHarness h;
  h.client.mem_.SetBudget(idx_t{1} << 30);
  for (const bool strings : {false, true}) {
    const auto type = strings ? STRING_TYPE : BIGINT_TYPE;
    const auto value = [&](int i) {
      const int v = i % kValues;
      return strings ? Value("a value too long to be inlined " + std::to_string(v)) : Value(static_cast<int64_t>(v));
    };
    std::mutex mu;
    std::vector<std::string> seen;
    {
      DistinctSet set({type});
      const auto run_tasks = [&](const std::function<void(int)> &task) {
        std::vector<std::thread> threads;
        for (int t = 0; t < kTasks; t++) {
          threads.emplace_back(task, t);
        }
        for (auto &thread : threads) {
          thread.join();
        }
      };
      run_tasks([&](int t) {
        LocalDistinctSet local({type}, /*directory_cap=*/1, h.client.mem_);
        InsertRange(local, type, t * 1000, t * 1000 + kRows, value);
        set.Publish(local);
      });
      EXPECT_GT(set.RowCount(), static_cast<idx_t>(kValues)) << "the small directory leaves duplicates to remove";
      EXPECT_GT(h.client.mem_.Used(), 0U);
      run_tasks([&](int) {
        set.ForEachDistinct(h.client, [&](DataChunk &rows) {
          std::lock_guard lock(mu);
          for (idx_t i = 0; i < rows.GetSize(); i++) {
            seen.push_back(rows.GetValue(0, i).ToString());
          }
        });
      });
    }
    EXPECT_EQ(seen.size(), static_cast<size_t>(kValues));
    std::sort(seen.begin(), seen.end());
    EXPECT_EQ(std::unique(seen.begin(), seen.end()), seen.end());
    EXPECT_EQ(h.client.mem_.Used(), 0U);
  }
}

TEST(DistinctSetTest, ThrowsOverBudgetAndReleasesWhatItReserved) {
  OperatorHarness h;
  h.client.mem_.SetBudget(256 * 1024);
  {
    LocalDistinctSet local({BIGINT_TYPE}, kSinkDirectoryCap, h.client.mem_);
    EXPECT_THROW(InsertRange(local, BIGINT_TYPE, 0, 100000, [](int i) { return Value(static_cast<int64_t>(i)); }),
                 MemoryLimitException);
  }
  EXPECT_EQ(h.client.mem_.Used(), 0U);
}

}  // namespace bumblebee
