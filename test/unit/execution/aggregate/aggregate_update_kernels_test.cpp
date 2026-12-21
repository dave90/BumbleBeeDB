//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// aggregate_update_kernels_test.cpp
//
// Identification: test/unit/execution/aggregate/aggregate_update_kernels_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/aggregate/aggregate_update_kernels.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "common/exception.h"
#include "common/helper.h"
#include "gtest/gtest.h"
#include "storage/row/row_operations.h"

namespace bumblebee {

namespace {

// A hand-built "group row": byte 0 is the validity prefix (the state is column 0), the value lives at
// byte 8 and an AVG count at byte 16. A new group starts with value 0 and its bit cleared (no value).
constexpr idx_t kValOff = 8;
constexpr idx_t kCntOff = 16;

struct TestRow {
  alignas(8) std::array<data_t, 24> bytes_{};
  auto Ptr() -> data_ptr_t { return bytes_.data(); }
};

auto SlotFor(AggregationType type, LogicalTypeId arg) -> GroupedAggSlot {
  auto slot = MakeGroupedAggSlot(type, LogicalType(arg));
  slot.val_col_ = 0;
  slot.val_off_ = kValOff;
  slot.cnt_off_ = kCntOff;
  return slot;
}

/** @brief A flat BIGINT vector; `nulls` marks the NULL positions. */
auto BigintVector(const std::vector<int64_t> &vals, const std::vector<bool> &nulls = {}) -> Vector {
  Vector v(LogicalType(LogicalTypeId::BIGINT), STANDARD_VECTOR_SIZE);
  auto *data = FlatVector::GetData<int64_t>(v);
  for (idx_t i = 0; i < vals.size(); i++) {
    data[i] = vals[i];
    if (i < nulls.size() && nulls[i]) {
      FlatVector::Validity(v).SetInvalid(i);
    }
  }
  return v;
}

}  // namespace

TEST(AggregateUpdateKernelsTest, StateKindFollowsAggregateAndArgumentType) {
  EXPECT_EQ(MakeGroupedAggSlot(AggregationType::CountStarAggregate, LogicalType(LogicalTypeId::INTEGER)).kind_,
            GroupedAggKind::COUNT);
  const auto sum_int = MakeGroupedAggSlot(AggregationType::SumAggregate, LogicalType(LogicalTypeId::INTEGER));
  EXPECT_EQ(sum_int.kind_, GroupedAggKind::SUM_INT);
  EXPECT_EQ(sum_int.val_type_.GetTypeId(), LogicalTypeId::BIGINT);
  EXPECT_EQ(MakeGroupedAggSlot(AggregationType::SumAggregate, LogicalType(LogicalTypeId::DOUBLE)).kind_,
            GroupedAggKind::SUM_DBL);
  // A UBIGINT can exceed the BIGINT accumulator on its own: it stays on the double path.
  EXPECT_EQ(MakeGroupedAggSlot(AggregationType::SumAggregate, LogicalType(LogicalTypeId::UBIGINT)).kind_,
            GroupedAggKind::SUM_DBL);
  const auto min_int = MakeGroupedAggSlot(AggregationType::MinAggregate, LogicalType(LogicalTypeId::SMALLINT));
  EXPECT_EQ(min_int.kind_, GroupedAggKind::MINMAX);
  EXPECT_EQ(min_int.val_type_.GetTypeId(), LogicalTypeId::SMALLINT);
  EXPECT_EQ(MakeGroupedAggSlot(AggregationType::MaxAggregate, LogicalType(LogicalTypeId::STRING)).kind_,
            GroupedAggKind::STR_MINMAX);
  const auto avg = MakeGroupedAggSlot(AggregationType::AvgAggregate, LogicalType(LogicalTypeId::INTEGER));
  EXPECT_EQ(avg.kind_, GroupedAggKind::AVG);
  EXPECT_EQ(avg.ColumnCount(), 2U);
}

TEST(AggregateUpdateKernelsTest, IntegerSumIsExactPastDoublePrecision) {
  const auto slot = SlotFor(AggregationType::SumAggregate, LogicalTypeId::BIGINT);
  TestRow row;
  std::array<data_ptr_t, 3> addrs{row.Ptr(), row.Ptr(), row.Ptr()};
  auto v = BigintVector({(int64_t{1} << 53) + 1, 0, 1}, {false, true, false});
  UpdateGroupedAggregate(slot, v, addrs.data(), 3);
  EXPECT_TRUE(RowIsValid(row.Ptr(), 0));
  EXPECT_EQ(Load<int64_t>(row.Ptr() + kValOff), (int64_t{1} << 53) + 2);  // a double sum gives 2^53 + 0 or + 4
}

TEST(AggregateUpdateKernelsTest, SumOfOnlyNullsHasNoValue) {
  const auto slot = SlotFor(AggregationType::SumAggregate, LogicalTypeId::BIGINT);
  TestRow row;
  std::array<data_ptr_t, 2> addrs{row.Ptr(), row.Ptr()};
  auto v = BigintVector({5, 6}, {true, true});
  UpdateGroupedAggregate(slot, v, addrs.data(), 2);
  EXPECT_FALSE(RowIsValid(row.Ptr(), 0));
}

TEST(AggregateUpdateKernelsTest, IntegerSumOverflowThrows) {
  const auto slot = SlotFor(AggregationType::SumAggregate, LogicalTypeId::BIGINT);
  TestRow row;
  std::array<data_ptr_t, 2> addrs{row.Ptr(), row.Ptr()};
  auto v = BigintVector({INT64_MAX, 1});
  EXPECT_THROW(UpdateGroupedAggregate(slot, v, addrs.data(), 2), DataException);
}

TEST(AggregateUpdateKernelsTest, MinMaxKeepTheInputTypeExactly) {
  const auto min_slot = SlotFor(AggregationType::MinAggregate, LogicalTypeId::BIGINT);
  const auto max_slot = SlotFor(AggregationType::MaxAggregate, LogicalTypeId::BIGINT);
  TestRow min_row;
  TestRow max_row;
  // Neighbours above 2^62 collapse to one double; the native state tells them apart.
  const int64_t base = int64_t{1} << 62;
  auto v = BigintVector({base + 3, base + 1, base + 2});
  std::array<data_ptr_t, 3> min_addrs{min_row.Ptr(), min_row.Ptr(), min_row.Ptr()};
  std::array<data_ptr_t, 3> max_addrs{max_row.Ptr(), max_row.Ptr(), max_row.Ptr()};
  UpdateGroupedAggregate(min_slot, v, min_addrs.data(), 3);
  UpdateGroupedAggregate(max_slot, v, max_addrs.data(), 3);
  EXPECT_EQ(Load<int64_t>(min_row.Ptr() + kValOff), base + 1);
  EXPECT_EQ(Load<int64_t>(max_row.Ptr() + kValOff), base + 3);
}

TEST(AggregateUpdateKernelsTest, CombineMergesRowToRowAndSkipsEmptySources) {
  const auto sum = SlotFor(AggregationType::SumAggregate, LogicalTypeId::INTEGER);
  const auto min = SlotFor(AggregationType::MinAggregate, LogicalTypeId::BIGINT);
  const auto avg = SlotFor(AggregationType::AvgAggregate, LogicalTypeId::INTEGER);

  // SUM: a source with a value adds into a fresh target; a source with none leaves the target alone.
  TestRow src_a;
  TestRow src_empty;
  TestRow dst;
  Store<int64_t>(7, src_a.Ptr() + kValOff);
  RowSetValid(src_a.Ptr(), 0);
  std::array<data_ptr_t, 2> srcs{src_a.Ptr(), src_empty.Ptr()};
  std::array<data_ptr_t, 2> dsts{dst.Ptr(), dst.Ptr()};
  CombineGroupedAggregate(sum, srcs.data(), dsts.data(), 2);
  EXPECT_TRUE(RowIsValid(dst.Ptr(), 0));
  EXPECT_EQ(Load<int64_t>(dst.Ptr() + kValOff), 7);

  // MIN: an unset target takes the source's extreme; a set one folds it.
  TestRow m_src1;
  TestRow m_src2;
  TestRow m_dst;
  Store<int64_t>(-3, m_src1.Ptr() + kValOff);
  RowSetValid(m_src1.Ptr(), 0);
  Store<int64_t>(-9, m_src2.Ptr() + kValOff);
  RowSetValid(m_src2.Ptr(), 0);
  std::array<data_ptr_t, 2> m_srcs{m_src1.Ptr(), m_src2.Ptr()};
  std::array<data_ptr_t, 2> m_dsts{m_dst.Ptr(), m_dst.Ptr()};
  CombineGroupedAggregate(min, m_srcs.data(), m_dsts.data(), 2);
  EXPECT_EQ(Load<int64_t>(m_dst.Ptr() + kValOff), -9);

  // AVG: sums and counts both add.
  TestRow a_src;
  TestRow a_dst;
  Store<double>(10.0, a_src.Ptr() + kValOff);
  Store<int64_t>(4, a_src.Ptr() + kCntOff);
  Store<double>(2.0, a_dst.Ptr() + kValOff);
  Store<int64_t>(1, a_dst.Ptr() + kCntOff);
  std::array<data_ptr_t, 1> a_srcs{a_src.Ptr()};
  std::array<data_ptr_t, 1> a_dsts{a_dst.Ptr()};
  CombineGroupedAggregate(avg, a_srcs.data(), a_dsts.data(), 1);
  EXPECT_EQ(Load<double>(a_dst.Ptr() + kValOff), 12.0);
  EXPECT_EQ(Load<int64_t>(a_dst.Ptr() + kCntOff), 5);
}

}  // namespace bumblebee
