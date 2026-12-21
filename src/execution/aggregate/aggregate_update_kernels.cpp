//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// aggregate_update_kernels.cpp
//
// Identification: src/execution/aggregate/aggregate_update_kernels.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/aggregate/aggregate_update_kernels.h"

#include <type_traits>

#include "common/exception.h"
#include "common/helper.h"
#include "common/macros.h"
#include "execution/aggregate/aggregate_semantics.h"
#include "storage/row/row_operations.h"
#include "type/physical_type_dispatch.h"
#include "type/value.h"

namespace bumblebee {

auto MakeGroupedAggSlot(AggregationType type, const LogicalType &arg_type) -> GroupedAggSlot {
  GroupedAggSlot slot{type, GroupedAggKind::COUNT, LogicalType(LogicalTypeId::BIGINT)};
  const auto ptype = arg_type.GetPhysicalType();
  bool numeric = false;
  DispatchNumericPhysicalType(ptype, [&]<class T>() { numeric = true; }, [&]() {});
  switch (type) {
    case AggregationType::CountStarAggregate:
    case AggregationType::CountAggregate:
      break;
    case AggregationType::SumAggregate:
      switch (arg_type.GetTypeId()) {
        case LogicalTypeId::TINYINT:
        case LogicalTypeId::SMALLINT:
        case LogicalTypeId::INTEGER:
        case LogicalTypeId::BIGINT:
        case LogicalTypeId::UTINYINT:
        case LogicalTypeId::USMALLINT:
        case LogicalTypeId::UINTEGER:
          slot.kind_ = GroupedAggKind::SUM_INT;  // the output is BIGINT: sum it exactly as one
          break;
        default:
          slot.kind_ = GroupedAggKind::SUM_DBL;
          slot.val_type_ = LogicalType(LogicalTypeId::DOUBLE);
          break;
      }
      break;
    case AggregationType::MinAggregate:
    case AggregationType::MaxAggregate:
      if (ptype == PhysicalType::STRING) {
        slot.kind_ = GroupedAggKind::STR_MINMAX;
      } else if (numeric) {
        slot.kind_ = GroupedAggKind::MINMAX;
        slot.val_type_ = arg_type;  // MIN/MAX return their input type: keep it exact
      } else {
        slot.kind_ = GroupedAggKind::MINMAX_DBL;
        slot.val_type_ = LogicalType(LogicalTypeId::DOUBLE);
      }
      break;
    case AggregationType::AvgAggregate:
      slot.kind_ = GroupedAggKind::AVG;
      slot.val_type_ = LogicalType(LogicalTypeId::DOUBLE);
      break;
  }
  return slot;
}

namespace {

/** The value column's validity bit, located once per call: "this group has a value". */
struct HasValueBit {
  explicit HasValueBit(idx_t col) : byte_(col >> 3), mask_(static_cast<uint8_t>(uint8_t(1) << (col & 7))) {}
  [[nodiscard]] auto Get(const_data_ptr_t row) const -> bool { return (row[byte_] & mask_) != 0; }
  void Set(data_ptr_t row) const { row[byte_] |= mask_; }
  idx_t byte_;
  uint8_t mask_;
};

inline void BumpCount(data_ptr_t addr, idx_t off, int64_t n = 1) {
  Store<int64_t>(Load<int64_t>(addr + off) + n, addr + off);
}

inline auto CheckedAdd(int64_t a, int64_t b) -> int64_t {
  int64_t r;
  if (__builtin_add_overflow(a, b, &r)) {
    throw DataException("SUM out of range for BIGINT");
  }
  return r;
}

/**
 * @brief Lift "are there NULLs" and "is the argument read through a selection" to template
 *        arguments, then invoke `fn.operator()<HAS_NULLS, HAS_SEL>()`: the all-valid flat case
 *        becomes a branch-free loop.
 */
template <class FN>
inline void DispatchNullsAndSelection(bool has_nulls, bool has_sel, FN &&fn) {
  if (has_sel) {
    return has_nulls ? fn.template operator()<true, true>() : fn.template operator()<false, true>();
  }
  return has_nulls ? fn.template operator()<true, false>() : fn.template operator()<false, false>();
}

/** @brief Visit every non-NULL argument row: `fn(i, row)` with `i` the input row, `row` the data index. */
template <bool HAS_NULLS, bool HAS_SEL, class FN>
inline void ForEachValid(const SelectionVector *sel, const ValidityMask &validity, idx_t count, FN &&fn) {
  for (idx_t i = 0; i < count; i++) {
    const idx_t row = HAS_SEL ? sel->GetIndex(i) : i;
    if constexpr (HAS_NULLS) {
      if (!validity.RowIsValid(row)) {
        continue;
      }
    }
    fn(i, row);
  }
}

/** @brief The typed update of one numeric argument type `T`. */
template <class T>
void UpdateTyped(const GroupedAggSlot &slot, const T *data, const SelectionVector *sel, const ValidityMask &validity,
                 data_ptr_t *addrs, idx_t count) {
  const auto off = slot.val_off_;
  const HasValueBit bit(slot.val_col_);
  DispatchNullsAndSelection(!validity.AllValid(), sel != nullptr, [&]<bool HAS_NULLS, bool HAS_SEL>() {
    switch (slot.kind_) {
      case GroupedAggKind::COUNT:
        ForEachValid<HAS_NULLS, HAS_SEL>(sel, validity, count, [&](idx_t i, idx_t) { BumpCount(addrs[i], off); });
        return;
      case GroupedAggKind::SUM_INT:
        if constexpr (std::is_integral_v<T>) {
          ForEachValid<HAS_NULLS, HAS_SEL>(sel, validity, count, [&](idx_t i, idx_t row) {
            auto *p = addrs[i];
            Store<int64_t>(CheckedAdd(Load<int64_t>(p + off), static_cast<int64_t>(data[row])), p + off);
            bit.Set(p);
          });
          return;
        }
        break;
      case GroupedAggKind::SUM_DBL:
        ForEachValid<HAS_NULLS, HAS_SEL>(sel, validity, count, [&](idx_t i, idx_t row) {
          auto *p = addrs[i];
          Store<double>(Load<double>(p + off) + static_cast<double>(data[row]), p + off);
          bit.Set(p);
        });
        return;
      case GroupedAggKind::AVG: {
        const auto cnt_off = slot.cnt_off_;
        ForEachValid<HAS_NULLS, HAS_SEL>(sel, validity, count, [&](idx_t i, idx_t row) {
          auto *p = addrs[i];
          Store<double>(Load<double>(p + off) + static_cast<double>(data[row]), p + off);
          BumpCount(p, cnt_off);
        });
        return;
      }
      case GroupedAggKind::MINMAX: {
        auto fold = [&]<bool MIN>() {
          ForEachValid<HAS_NULLS, HAS_SEL>(sel, validity, count, [&](idx_t i, idx_t row) {
            auto *p = addrs[i];
            const T x = data[row];
            if (bit.Get(p)) {
              Store<T>(FoldExtreme<MIN>(Load<T>(p + off), x), p + off);
            } else {
              Store<T>(x, p + off);  // the first value seeds the extreme
              bit.Set(p);
            }
          });
        };
        if (slot.type_ == AggregationType::MinAggregate) {
          fold.template operator()<true>();
        } else {
          fold.template operator()<false>();
        }
        return;
      }
      case GroupedAggKind::MINMAX_DBL:
      case GroupedAggKind::STR_MINMAX:
        break;
    }
    UNREACHABLE("UpdateGroupedAggregate: state kind does not match the argument type");
  });
}

/** @brief A non-numeric argument (the per-row boundary path, double-valued as before). */
void UpdateFallback(const GroupedAggSlot &slot, Vector &arg, data_ptr_t *addrs, idx_t count) {
  const auto off = slot.val_off_;
  const HasValueBit bit(slot.val_col_);
  for (idx_t i = 0; i < count; i++) {
    const auto val = arg.GetValue(i);
    if (val.IsNull()) {
      continue;
    }
    auto *p = addrs[i];
    switch (slot.kind_) {
      case GroupedAggKind::COUNT:
        BumpCount(p, off);
        continue;
      case GroupedAggKind::SUM_DBL:
      case GroupedAggKind::AVG:
        Store<double>(Load<double>(p + off) + val.GetAs<double>(), p + off);
        if (slot.kind_ == GroupedAggKind::AVG) {
          BumpCount(p, slot.cnt_off_);
        } else {
          bit.Set(p);
        }
        continue;
      case GroupedAggKind::MINMAX_DBL: {
        const auto x = val.GetAs<double>();
        Store<double>(bit.Get(p) ? FoldExtreme(slot.type_, Load<double>(p + off), x) : x, p + off);
        bit.Set(p);
        continue;
      }
      default:
        UNREACHABLE("UpdateGroupedAggregate: state kind does not match the argument type");
    }
  }
}

template <class T, bool MIN>
void CombineExtreme(const GroupedAggSlot &slot, const data_ptr_t *src, const data_ptr_t *dst, idx_t count) {
  const auto off = slot.val_off_;
  const HasValueBit bit(slot.val_col_);
  for (idx_t i = 0; i < count; i++) {
    if (!bit.Get(src[i])) {
      continue;
    }
    const T x = Load<T>(src[i] + off);
    auto *d = dst[i];
    Store<T>(bit.Get(d) ? FoldExtreme<MIN>(Load<T>(d + off), x) : x, d + off);
    bit.Set(d);
  }
}

template <class T>
void CombineExtremeTyped(const GroupedAggSlot &slot, const data_ptr_t *src, const data_ptr_t *dst, idx_t count) {
  if (slot.type_ == AggregationType::MinAggregate) {
    CombineExtreme<T, true>(slot, src, dst, count);
  } else {
    CombineExtreme<T, false>(slot, src, dst, count);
  }
}

}  // namespace

void UpdateGroupedAggregate(const GroupedAggSlot &slot, Vector &arg, data_ptr_t *addrs, idx_t count) {
  if (slot.type_ == AggregationType::CountStarAggregate) {
    for (idx_t i = 0; i < count; i++) {
      BumpCount(addrs[i], slot.val_off_);
    }
    return;
  }
  if (arg.GetVectorType() == VectorType::CONSTANT_VECTOR && ConstantVector::IsNull(arg)) {
    return;  // a NULL constant contributes nothing
  }
  // A FLAT argument is read directly; anything else goes through Orrify — a dictionary hands over
  // its child data + selection with no materialization.
  const_data_ptr_t data = nullptr;
  const SelectionVector *sel = nullptr;
  const ValidityMask *validity = nullptr;
  VectorData vdata;
  if (arg.GetVectorType() == VectorType::FLAT_VECTOR) {
    data = FlatVector::GetData(arg);
    validity = &arg.Validity();
  } else {
    arg.Orrify(count, vdata);
    data = vdata.data_;
    sel = vdata.sel_;
    validity = vdata.validity_;
  }
  if (slot.kind_ == GroupedAggKind::COUNT && validity->AllValid()) {
    for (idx_t i = 0; i < count; i++) {
      BumpCount(addrs[i], slot.val_off_);  // COUNT never reads the data
    }
    return;
  }
  if (slot.kind_ == GroupedAggKind::MINMAX_DBL) {
    return UpdateFallback(slot, arg, addrs, count);
  }
  DispatchNumericPhysicalType(
      arg.GetLogicalType().GetPhysicalType(),
      [&]<class T>() {
        UpdateTyped<T>(slot, reinterpret_cast<const T *>(data), sel, *validity, addrs, count);
      },
      [&]() { UpdateFallback(slot, arg, addrs, count); });
}

void CombineGroupedAggregate(const GroupedAggSlot &slot, const data_ptr_t *src, const data_ptr_t *dst, idx_t count) {
  const auto off = slot.val_off_;
  const HasValueBit bit(slot.val_col_);
  switch (slot.kind_) {
    case GroupedAggKind::COUNT:
      for (idx_t i = 0; i < count; i++) {
        BumpCount(dst[i], off, Load<int64_t>(src[i] + off));
      }
      return;
    case GroupedAggKind::SUM_INT:
      for (idx_t i = 0; i < count; i++) {
        if (bit.Get(src[i])) {
          Store<int64_t>(CheckedAdd(Load<int64_t>(dst[i] + off), Load<int64_t>(src[i] + off)), dst[i] + off);
          bit.Set(dst[i]);
        }
      }
      return;
    case GroupedAggKind::SUM_DBL:
      for (idx_t i = 0; i < count; i++) {
        if (bit.Get(src[i])) {
          Store<double>(Load<double>(dst[i] + off) + Load<double>(src[i] + off), dst[i] + off);
          bit.Set(dst[i]);
        }
      }
      return;
    case GroupedAggKind::AVG: {
      const auto cnt_off = slot.cnt_off_;
      for (idx_t i = 0; i < count; i++) {
        Store<double>(Load<double>(dst[i] + off) + Load<double>(src[i] + off), dst[i] + off);
        BumpCount(dst[i], cnt_off, Load<int64_t>(src[i] + cnt_off));
      }
      return;
    }
    case GroupedAggKind::MINMAX:
      DispatchNumericPhysicalType(
          slot.val_type_.GetPhysicalType(), [&]<class T>() { CombineExtremeTyped<T>(slot, src, dst, count); },
          [&]() { UNREACHABLE("CombineGroupedAggregate: MIN/MAX over a non-numeric state"); });
      return;
    case GroupedAggKind::MINMAX_DBL:
      CombineExtremeTyped<double>(slot, src, dst, count);
      return;
    case GroupedAggKind::STR_MINMAX:
      break;
  }
  UNREACHABLE("CombineGroupedAggregate: string MIN/MAX is combined by its table");
}

}  // namespace bumblebee
