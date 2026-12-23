//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_result_collector_test.cpp
//
// Identification: test/unit/execution/operator/physical_result_collector_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/helper/physical_result_collector.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "operator_test_util.h"

namespace bumblebee {

// The strings an operator emits may point into memory that dies with the query (a hash table's rows). The
// collected result must hold its own copy, whatever the encoding they arrived in.
TEST(PhysicalResultCollectorTest, OwnsItsStrings) {
  OperatorHarness h;
  const LogicalType varchar(LogicalTypeId::STRING);
  const auto schema = MakeSchemaOf({{"s", varchar}});
  PhysicalResultCollector collector(std::make_unique<RowScan>(schema, std::vector<TestRow>{}, 16));
  ThreadContext thread(1);
  ExecutionContext context(h.client, thread, nullptr);
  auto global = collector.GetGlobalSinkState(h.client);
  auto local = collector.GetLocalSinkState(context);

  const std::string text = "a string long enough to live out of line";
  std::string bytes = text;
  DataChunk chunk;
  chunk.Initialize({varchar});
  for (const bool dictionary : {false, true}) {
    bytes = text;
    chunk.Reset();
    FlatVector::GetData<string_t>(chunk.data_[0])[0] = string_t(bytes.data(), static_cast<uint32_t>(bytes.size()));
    chunk.SetCardinality(1);
    SelectionVector first(1);
    first.SetIndex(0, 0);
    if (dictionary) {
      chunk.data_[0].Slice(first, 1);
    }
    collector.Sink(context, chunk, *global, *local);
    std::fill(bytes.begin(), bytes.end(), '#');
  }
  collector.Combine(context, *global, *local);
  collector.Finalize(h.client, *global, 0, 0, 1);
  const auto chunks = dynamic_cast<ResultCollectorGlobalState &>(*global).TakeChunks();
  ASSERT_EQ(chunks.size(), 2U);
  for (const auto &collected : chunks) {
    EXPECT_EQ(collected->GetValue(0, 0).ToString(), "'" + text + "'");
  }
}

}  // namespace bumblebee
