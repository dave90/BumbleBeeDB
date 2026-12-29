//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// row_mask_test.cpp
//
// Identification: test/unit/storage/parquet/row_mask_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/parquet/row_mask.h"

#include <algorithm>
#include <random>
#include <vector>

#include "gtest/gtest.h"
#include "storage/parquet/rle_bp_decoder.h"

namespace bumblebee {

TEST(ParquetRowMaskTest, RangesCrossWords) {
  std::mt19937 gen(5);
  for (int round = 0; round < 200; round++) {
    const idx_t count = 1 + gen() % STANDARD_VECTOR_SIZE;
    ParquetRowMask mask;
    EXPECT_TRUE(mask.None());
    mask.SetFirst(count);
    ASSERT_EQ(mask.Count(), count);
    std::vector<bool> expected(STANDARD_VECTOR_SIZE, false);
    std::fill_n(expected.begin(), count, true);

    const idx_t begin = gen() % count;
    const idx_t length = gen() % (count - begin + 1);
    idx_t next = begin;
    mask.KeepWhere(begin, length, [&](idx_t row) {
      EXPECT_EQ(row, next++);
      return row % 3 != 0;
    });
    EXPECT_EQ(next, begin + length) << "every row of the range is tested";
    for (idx_t row = begin; row < begin + length; row++) {
      expected[row] = row % 3 != 0;
    }
    const idx_t cleared = gen() % count;
    const idx_t cleared_length = gen() % (count - cleared + 1);
    mask.ClearRange(cleared, cleared_length);
    std::fill_n(expected.begin() + static_cast<int64_t>(cleared), cleared_length, false);

    SelectionVector sel(STANDARD_VECTOR_SIZE);
    const idx_t selected = mask.Select(count, sel);
    idx_t k = 0;
    for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; row++) {
      ASSERT_EQ(mask[row], expected[row]) << row;
      if (expected[row]) {
        ASSERT_LT(k, selected);
        ASSERT_EQ(sel.GetIndex(k++), row);
      }
    }
    EXPECT_EQ(k, selected);
    EXPECT_EQ(mask.None(), selected == 0);
  }
}

TEST(ParquetRowMaskTest, SetClearIntersect) {
  ParquetRowMask a;
  ParquetRowMask b;
  a.SetFirst(100);
  b.Set(3);
  b.Set(99);
  b.Set(100);
  a.Intersect(b);
  EXPECT_EQ(a.Count(), 2U);
  EXPECT_TRUE(a[3] && a[99] && !a[100]);
  a.Clear(3);
  EXPECT_EQ(a.Count(), 1U);
  a.ClearAll();
  EXPECT_TRUE(a.None());
}

/** Values of `width` bits as alternating runs: repeated ones and bit-packed groups of 8. */
static auto Encode(uint32_t width, std::mt19937 &gen, std::vector<uint32_t> &values) -> std::vector<uint8_t> {
  std::vector<uint8_t> bytes;
  const auto header = [&](uint32_t value) {
    for (; value >= 128; value >>= 7) {
      bytes.push_back(static_cast<uint8_t>(value | 128));
    }
    bytes.push_back(static_cast<uint8_t>(value));
  };
  for (int run = 0; run < 12; run++) {
    if (run % 2 == 0) {
      const uint32_t count = 1 + gen() % 400;
      const uint32_t value = gen() & ((1U << width) - 1);
      header(count << 1);
      for (uint32_t b = 0; b < (width + 7) / 8; b++) {
        bytes.push_back(static_cast<uint8_t>(value >> (8 * b)));
      }
      values.insert(values.end(), count, value);
    } else {
      const uint32_t groups = 1 + gen() % 30;
      header((groups << 1) | 1);
      const size_t start = bytes.size();
      bytes.resize(start + static_cast<size_t>(groups) * width);
      for (uint32_t i = 0; i < groups * 8; i++) {
        const uint32_t value = gen() & ((1U << width) - 1);
        values.push_back(value);
        for (uint32_t bit = 0; bit < width; bit++) {
          const size_t pos = static_cast<size_t>(i) * width + bit;
          bytes[start + pos / 8] |= static_cast<uint8_t>(((value >> bit) & 1) << (pos % 8));
        }
      }
    }
  }
  return bytes;
}

// Skipping, taking runs and decoding, in any order, stay in step with one another.
TEST(RleBpDecoderTest, SkipAndTakeRunKeepThePosition) {
  std::mt19937 gen(9);
  for (const uint32_t width : {1U, 3U, 8U, 11U, 17U}) {
    for (int round = 0; round < 40; round++) {
      std::vector<uint32_t> values;
      auto bytes = Encode(width, gen, values);
      RleBpDecoder decoder(bytes.data(), static_cast<uint32_t>(bytes.size()), width);
      std::vector<uint32_t> out(values.size());
      for (idx_t pos = 0; pos < values.size();) {
        const auto count = static_cast<uint32_t>(std::min<idx_t>(values.size() - pos, 1 + gen() % 90));
        uint32_t run = 0;
        switch (gen() % 3) {
          case 0:
            decoder.Skip(count);
            pos += count;
            break;
          case 1:
            if (decoder.TakeRun(count, run)) {
              for (uint32_t i = 0; i < count; i++) {
                ASSERT_EQ(values[pos + i], run);
              }
              pos += count;
            }
            break;
          default:
            decoder.GetBatch<uint32_t>(reinterpret_cast<char *>(out.data()), count);
            for (uint32_t i = 0; i < count; i++) {
              ASSERT_EQ(out[i], values[pos + i]) << "width " << width << " at " << pos + i;
            }
            pos += count;
        }
      }
    }
  }
}

// The width comes from the page. No dictionary needs more than 31 bits.
TEST(RleBpDecoderTest, WidestValues) {
  std::mt19937 gen(3);
  std::vector<uint32_t> values;
  auto bytes = Encode(31, gen, values);
  const auto size = static_cast<uint32_t>(bytes.size());
  RleBpDecoder decoder(bytes.data(), size, 31);
  std::vector<uint32_t> out(values.size());
  decoder.GetBatch<uint32_t>(reinterpret_cast<char *>(out.data()), static_cast<uint32_t>(out.size()));
  EXPECT_EQ(out, values);
  EXPECT_THROW(RleBpDecoder(bytes.data(), size, 32), Exception);
}

// Every index is compared with the size of the dictionary, in runs and in bit-packed groups, wherever a batch ends.
TEST(RleBpDecoderTest, IndicesAreChecked) {
  std::mt19937 gen(17);
  for (int round = 0; round < 30; round++) {
    std::vector<uint32_t> values;
    auto bytes = Encode(7, gen, values);
    const auto count = static_cast<uint32_t>(values.size());
    const uint32_t largest = *std::max_element(values.begin(), values.end());
    const uint32_t batch = 1 + gen() % 300;
    std::vector<uint32_t> out(count);
    const auto decode = [&](uint32_t dictionary_size) {
      RleBpDecoder decoder(bytes.data(), static_cast<uint32_t>(bytes.size()), 7);
      for (uint32_t pos = 0; pos < count; pos += batch) {
        decoder.GetIndices(out.data() + pos, std::min(batch, count - pos), dictionary_size);
      }
    };
    decode(largest + 1);
    EXPECT_EQ(out, values);
    EXPECT_THROW(decode(largest), Exception);
  }
}

}  // namespace bumblebee
