//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// top_n_dynamic_filter.h
//
// Identification: src/include/execution/sort/top_n_dynamic_filter.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "common/config.h"
#include "type/logical_type.h"
#include "type/value.h"

namespace bumblebee {

/**
 * @brief The running cutoff a TopN shares with the scan feeding it (DuckDB's "dynamic filter").
 *
 * Once a TopN task's heap is full, no row whose FIRST sort key sorts strictly after the heap's
 * worst entry can enter the result. Every task publishes its own worst first key here; the scan
 * reads the best (smallest) one so far and drops rows — whole parquet row groups, by their
 * min/max statistics, and single rows before their other columns are decoded — that can no
 * longer qualify.
 *
 * Any task's local cutoff is a valid bound for the global result (the global top n is at least
 * as good as one task's top n), and the published value only ever decreases, so readers need no
 * synchronization beyond the atomic: a stale value is merely a looser bound.
 *
 * Keys are compared as order-codes (the same mapping as TopNHeap's prefilter: signed integers are
 * offset by the sign bit, DESC inverts), so one `code <= cutoff` test serves ASC and DESC. A row
 * whose key EQUALS the cutoff is kept — a later sort key may still break the tie in its favor.
 * NULL keys sort last under ASC (never better than a cutoff) but first under DESC (always kept).
 */
class TopNDynamicFilter {
 public:
  /** No cutoff published yet: every row qualifies. */
  static constexpr uint64_t NO_CUTOFF = UINT64_MAX;

  /**
   * @param scan_column The scan output column holding the first sort key.
   * @param type        That column's type (an integer physical type).
   * @param desc        Whether the first sort key is DESC.
   */
  TopNDynamicFilter(idx_t scan_column, LogicalType type, bool desc)
      : scan_column_(scan_column), type_(std::move(type)), desc_(desc) {}

  /** @brief Lower the cutoff to `code` if it is better than the current one. */
  void Publish(uint64_t code) {
    auto cur = cutoff_.load(std::memory_order_relaxed);
    while (code < cur && !cutoff_.compare_exchange_weak(cur, code, std::memory_order_relaxed)) {
    }
  }

  /** @return The best cutoff published so far, or NO_CUTOFF. */
  [[nodiscard]] auto Cutoff() const -> uint64_t { return cutoff_.load(std::memory_order_relaxed); }

  [[nodiscard]] auto ScanColumn() const -> idx_t { return scan_column_; }
  [[nodiscard]] auto Type() const -> const LogicalType & { return type_; }
  [[nodiscard]] auto Descending() const -> bool { return desc_; }

  /** @return The order-code of `v` (an integer of the key's physical type). */
  template <class T>
  [[nodiscard]] auto Code(T v) const -> uint64_t {
    uint64_t code;
    if constexpr (std::is_signed_v<T>) {
      code = static_cast<uint64_t>(static_cast<int64_t>(v)) ^ SIGN;
    } else {
      code = static_cast<uint64_t>(v);
    }
    return desc_ ? ~code : code;
  }

  /** @return The key value whose order-code is `code`, as a Value of the key's physical type. */
  [[nodiscard]] auto ValueOf(uint64_t code) const -> Value {
    const uint64_t raw = desc_ ? ~code : code;
    const auto as_signed = static_cast<int64_t>(raw ^ SIGN);
    switch (type_.GetPhysicalType()) {
      case PhysicalType::TINYINT:
        return Value(static_cast<int8_t>(as_signed));
      case PhysicalType::SMALLINT:
        return Value(static_cast<int16_t>(as_signed));
      case PhysicalType::INTEGER:
        return Value(static_cast<int32_t>(as_signed));
      case PhysicalType::BIGINT:
        return Value(as_signed);
      case PhysicalType::UTINYINT:
        return Value(static_cast<uint8_t>(raw));
      case PhysicalType::USMALLINT:
        return Value(static_cast<uint16_t>(raw));
      case PhysicalType::UINTEGER:
        return Value(static_cast<uint32_t>(raw));
      default:
        return Value(raw);
    }
  }

  /** @return True for the key types the filter supports (the integer physical types). */
  static auto Supports(const LogicalType &type) -> bool {
    switch (type.GetPhysicalType()) {
      case PhysicalType::TINYINT:
      case PhysicalType::SMALLINT:
      case PhysicalType::INTEGER:
      case PhysicalType::BIGINT:
      case PhysicalType::UTINYINT:
      case PhysicalType::USMALLINT:
      case PhysicalType::UINTEGER:
      case PhysicalType::UBIGINT:
        return true;
      default:
        return false;
    }
  }

 private:
  static constexpr uint64_t SIGN = 0x8000000000000000ULL;

  idx_t scan_column_;
  LogicalType type_;
  bool desc_;
  std::atomic<uint64_t> cutoff_{NO_CUTOFF};
};

}  // namespace bumblebee
