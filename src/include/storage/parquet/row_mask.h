//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// row_mask.h
//
// Identification: src/include/storage/parquet/row_mask.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <array>
#include <bit>
#include <cstdint>

#include "common/config.h"
#include "common/helper.h"
#include "type/vector/selection_vector.h"

namespace bumblebee {

/**
 * @brief The rows of one batch a filtered scan still wants: one bit per row, in 64-bit words.
 *
 * Unlike std::bitset it hands out whole words, so a test of many rows writes each word once and a scan of
 * the few surviving rows jumps from bit to bit.
 */
class ParquetRowMask {
 public:
  /** @brief Starts with no row. */
  ParquetRowMask() = default;

  /** @brief The rows [0, count), and no other. */
  void SetFirst(idx_t count) {
    words_.fill(0);
    for (idx_t row = 0; row < count; row += 64) {
      words_[row / 64] = RangeBits(row, MinValue<idx_t>(count, row + 64));
    }
  }
  void ClearAll() { words_.fill(0); }
  void Set(idx_t row) { words_[row / 64] |= uint64_t{1} << (row % 64); }
  void Clear(idx_t row) { words_[row / 64] &= ~(uint64_t{1} << (row % 64)); }

  auto operator[](idx_t row) const -> bool { return ((words_[row / 64] >> (row % 64)) & 1) != 0; }

  auto None() const -> bool {
    uint64_t any = 0;
    for (const auto word : words_) {
      any |= word;
    }
    return any == 0;
  }

  auto Count() const -> idx_t {
    idx_t count = 0;
    for (const auto word : words_) {
      count += static_cast<idx_t>(std::popcount(word));
    }
    return count;
  }

  void Intersect(const ParquetRowMask &other) {
    for (idx_t w = 0; w < WORDS; w++) {
      words_[w] &= other.words_[w];
    }
  }

  /** @brief Clear the rows of [begin, begin + count) for which `keep(row)` is false. It is called for every
   * one of them, in order. */
  template <class KEEP>
  void KeepWhere(idx_t begin, idx_t count, KEEP keep) {
    const idx_t end = begin + count;
    for (idx_t row = begin; row < end;) {
      const idx_t first = row;
      const idx_t word_end = MinValue<idx_t>(end, (row / 64 + 1) * 64);
      uint64_t bits = 0;
      for (; row < word_end; row++) {
        bits |= static_cast<uint64_t>(keep(row)) << (row % 64);
      }
      words_[first / 64] &= bits | ~RangeBits(first, word_end);
    }
  }

  /** @brief Clear the rows [begin, begin + count). */
  void ClearRange(idx_t begin, idx_t count) {
    const idx_t end = begin + count;
    for (idx_t row = begin; row < end;) {
      const idx_t word_end = MinValue<idx_t>(end, (row / 64 + 1) * 64);
      words_[row / 64] &= ~RangeBits(row, word_end);
      row = word_end;
    }
  }

  /** @brief Call `visit(row)` for every row of [begin, begin + count) that is set, in order. */
  template <class VISIT>
  void ForEach(idx_t begin, idx_t count, VISIT visit) const {
    const idx_t end = begin + count;
    for (idx_t row = begin; row < end;) {
      const idx_t word_end = MinValue<idx_t>(end, (row / 64 + 1) * 64);
      const idx_t base = row / 64 * 64;
      for (uint64_t bits = words_[row / 64] & RangeBits(row, word_end); bits != 0; bits &= bits - 1) {
        visit(base + static_cast<idx_t>(std::countr_zero(bits)));
      }
      row = word_end;
    }
  }

  /** @brief Write the set rows among the first `count` to `sel`. @return How many there are. */
  auto Select(idx_t count, SelectionVector &sel) const -> idx_t {
    idx_t selected = 0;
    ForEach(0, count, [&](idx_t row) { sel.SetIndex(selected++, row); });
    return selected;
  }

 private:
  static constexpr idx_t WORDS = (STANDARD_VECTOR_SIZE + 63) / 64;

  /** @return The bits of the rows [begin, end), which lie in one word (begin < end). */
  static auto RangeBits(idx_t begin, idx_t end) -> uint64_t {
    return (~uint64_t{0} >> (64 - (end - begin))) << (begin % 64);
  }

  std::array<uint64_t, WORDS> words_{};
};

}  // namespace bumblebee
