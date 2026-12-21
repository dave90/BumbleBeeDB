//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// top_n_dynamic_filter_test.cpp
//
// Identification: test/unit/execution/top_n_dynamic_filter_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/sort/top_n_dynamic_filter.h"

#include <unistd.h>

#include <filesystem>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "bumblebee_instance.h"
#include "execution/sort/top_n_heap.h"
#include "gtest/gtest.h"
#include "type/vector/data_chunk.h"

namespace bumblebee {

TEST(TopNDynamicFilterTest, PublishKeepsTheSmallestCutoff) {
  TopNDynamicFilter f(0, LogicalType(LogicalTypeId::BIGINT), /*desc=*/false);
  EXPECT_EQ(f.Cutoff(), TopNDynamicFilter::NO_CUTOFF);
  f.Publish(f.Code<int64_t>(50));
  f.Publish(f.Code<int64_t>(70));  // a worse bound never replaces a better one
  EXPECT_EQ(f.Cutoff(), f.Code<int64_t>(50));
  f.Publish(f.Code<int64_t>(-3));
  EXPECT_EQ(f.Cutoff(), f.Code<int64_t>(-3));
}

// Many tasks publishing at once (run under TSan too): the result is the minimum of everything.
TEST(TopNDynamicFilterTest, ConcurrentPublishConvergesToTheMinimum) {
  TopNDynamicFilter f(0, LogicalType(LogicalTypeId::INTEGER), /*desc=*/false);
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; t++) {
    threads.emplace_back([&f, t]() {
      for (int32_t v = 100000; v >= t; v -= 4) {
        f.Publish(f.Code<int32_t>(v));
      }
    });
  }
  for (auto &th : threads) {
    th.join();
  }
  EXPECT_EQ(f.Cutoff(), f.Code<int32_t>(0));
}

// Order-codes preserve the key order (signed via the sign bit, DESC inverted) and decode back.
TEST(TopNDynamicFilterTest, CodesPreserveOrderAndRoundTrip) {
  TopNDynamicFilter asc(0, LogicalType(LogicalTypeId::BIGINT), false);
  EXPECT_LT(asc.Code<int64_t>(-5), asc.Code<int64_t>(3));
  EXPECT_EQ(asc.ValueOf(asc.Code<int64_t>(-5)).GetAs<int64_t>(), -5);

  TopNDynamicFilter desc(0, LogicalType(LogicalTypeId::INTEGER), true);
  EXPECT_LT(desc.Code<int32_t>(9), desc.Code<int32_t>(2));  // DESC: larger keys come first
  EXPECT_EQ(desc.ValueOf(desc.Code<int32_t>(-7)).GetAs<int32_t>(), -7);

  TopNDynamicFilter uns(0, LogicalType(LogicalTypeId::UINTEGER), false);
  EXPECT_EQ(uns.ValueOf(uns.Code<uint32_t>(4000000000U)).GetAs<uint32_t>(), 4000000000U);
}

// The heap reports its worst first key once full — the bound the TopN publishes.
TEST(TopNDynamicFilterTest, HeapThresholdIsTheWorstKeptFirstKey) {
  const LogicalType int_type(LogicalTypeId::INTEGER);
  TopNHeap heap({int_type}, {int_type}, {OrderModifiers{OrderType::ASCENDING}}, 3);
  DataChunk input;
  input.Initialize(std::vector<LogicalType>{int_type});
  for (int32_t i = 0; i < 5; i++) {
    input.SetValue(0, i, Value(static_cast<int32_t>(10 - i)));  // 10, 9, 8, 7, 6
  }
  uint64_t code = 0;
  input.SetCardinality(2);
  DataChunk keys;
  keys.InitAndReference(input, {0});
  heap.Sink(input, keys);
  EXPECT_FALSE(heap.Threshold(code));  // only 2 of 3 rows: no bound yet

  input.SetCardinality(5);
  DataChunk keys2;
  keys2.InitAndReference(input, {0});
  heap.Sink(input, keys2);
  ASSERT_TRUE(heap.Threshold(code));
  TopNDynamicFilter f(0, int_type, false);
  EXPECT_EQ(code, f.Code<int32_t>(8));  // keeps 6, 7, 8: the worst is 8
}

// The plan generator wires the filter only when the first sort key is an integer column read
// straight from a parquet scan; results stay exact.
TEST(TopNDynamicFilterTest, PlanWiresScanAndKeepsResultsExact) {
  const auto dir = std::filesystem::temp_directory_path() / ("bumblebee_topn_dyn_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  BumbleBeeInstance instance;
  auto run = [&instance](const std::string &sql) {
    std::stringstream ss;
    SimpleStreamWriter writer(ss);
    instance.ExecuteSql(sql, writer);
    return ss.str();
  };
  run("CREATE TABLE t (k BIGINT, s VARCHAR) WITH (format='parquet', location='" + dir.string() + "');");
  // Several part files (one row group each) with disjoint key ranges, so groups can be pruned.
  for (int f = 3; f >= 0; f--) {
    std::string values;
    for (int i = 0; i < 50; i++) {
      values += (values.empty() ? "" : ",") + std::string("(") + std::to_string(f * 1000 + i) + ",'r" +
                std::to_string(f * 1000 + i) + "')";
    }
    run("INSERT INTO t VALUES " + values + ";");
  }
  const auto plan_asc = run("EXPLAIN (physical) SELECT k, s FROM t ORDER BY k LIMIT 3;");
  EXPECT_NE(plan_asc.find("topn_filter=#0.0"), std::string::npos);
  const auto plan_desc = run("EXPLAIN (physical) SELECT k, s FROM t WHERE s <> '' ORDER BY k DESC, s LIMIT 3;");
  EXPECT_NE(plan_desc.find("topn_filter=#0.0"), std::string::npos);
  // A string first key gets no filter.
  EXPECT_EQ(run("EXPLAIN (physical) SELECT s FROM t ORDER BY s LIMIT 3;").find("topn_filter"), std::string::npos);

  const auto asc = run("SELECT k FROM t ORDER BY k LIMIT 3;");
  EXPECT_NE(asc.find('0'), std::string::npos);
  EXPECT_NE(asc.find('2'), std::string::npos);
  EXPECT_EQ(asc.find("3049"), std::string::npos);
  const auto desc = run("SELECT k FROM t ORDER BY k DESC LIMIT 2;");
  EXPECT_NE(desc.find("3049"), std::string::npos);
  EXPECT_NE(desc.find("3048"), std::string::npos);
  std::filesystem::remove_all(dir);
}

}  // namespace bumblebee
