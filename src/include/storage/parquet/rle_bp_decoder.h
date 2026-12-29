//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// rle_bp_decoder.h
//
// Identification: src/include/storage/parquet/rle_bp_decoder.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include "storage/parquet/resizeable_buffer.h"

namespace bumblebee {

/**
 * @brief Decoder for parquet's hybrid RLE / bit-packed encoding (definition levels, repetition
 * levels, and dictionary offsets).
 */
class RleBpDecoder {
 public:
  RleBpDecoder(const uint8_t *buffer, uint32_t buffer_len, uint32_t bit_width)
      : buffer_(const_cast<char *>(reinterpret_cast<const char *>(buffer)), buffer_len),
        bit_width_(bit_width),
        current_value_(0),
        repeat_count_(0),
        literal_count_(0) {
    // No level or dictionary index needs more than 31 bits: a dictionary's size is a signed 32-bit number.
    if (bit_width > 31) {
      throw Exception("Decode bit width too large");
    }
    byte_encoded_len_ = ((bit_width_ + 7) / 8);
    max_val_ = (uint32_t{1} << bit_width_) - 1;
  }

  /** @brief Decode `batch_size` values of type `T` into `values_target_ptr`. */
  template <typename T>
  void GetBatch(char *values_target_ptr, uint32_t batch_size) {
    Decode<T, false>(reinterpret_cast<T *>(values_target_ptr), batch_size, 0);
  }

  /**
   * @brief Decode `count` dictionary indices into `indices`, or throw if one is not below `dictionary_size`.
   *
   * The readers use the indices unchecked. A run is compared once, not once per row: columns of long runs decode so
   * fast that a pass over the rows shows in the time of a query.
   */
  void GetIndices(uint32_t *indices, uint32_t count, uint32_t dictionary_size) {
    Decode<uint32_t, true>(indices, count, dictionary_size);
  }

  /**
   * @brief Consume the next `count` values if they all are one repeated value.
   *
   * @param value Out: that value.
   * @return False, with nothing consumed, if they are not stored as part of one run.
   */
  auto TakeRun(uint32_t count, uint32_t &value) -> bool {
    if (repeat_count_ == 0 && literal_count_ == 0) {
      NextCounts();
    }
    if (repeat_count_ < count) {
      return false;
    }
    value = static_cast<uint32_t>(current_value_);
    repeat_count_ -= count;
    return true;
  }

  /** @brief Consume the next `count` values without decoding them. */
  void Skip(idx_t count) {
    while (count > 0) {
      if (repeat_count_ > 0) {
        const auto skipped = MinValue<idx_t>(count, repeat_count_);
        repeat_count_ -= static_cast<uint32_t>(skipped);
        count -= skipped;
      } else if (literal_count_ > 0) {
        const auto skipped = MinValue<idx_t>(count, literal_count_);
        const idx_t bits = static_cast<idx_t>(bitpack_pos_) + skipped * static_cast<idx_t>(bit_width_);
        buffer_.Inc(bits >> 3);
        bitpack_pos_ = static_cast<int8_t>(bits & 7);
        literal_count_ -= static_cast<uint32_t>(skipped);
        count -= skipped;
      } else {
        NextCounts();
      }
    }
  }

 private:
  ByteBuffer buffer_;

  int bit_width_;
  uint64_t current_value_;
  uint32_t repeat_count_;
  uint32_t literal_count_;
  uint8_t byte_encoded_len_;
  uint32_t max_val_;

  int8_t bitpack_pos_{0};

  static const uint32_t BITPACK_MASKS[];
  static const uint8_t BITPACK_DLEN;

  /** @brief Decode `batch_size` values. CHECKED: throw if one is not below `limit`. */
  template <typename T, bool CHECKED>
  void Decode(T *values, uint32_t batch_size, uint32_t limit) {
    uint32_t values_read = 0;

    while (values_read < batch_size) {
      if (repeat_count_ > 0) {
        if constexpr (CHECKED) {
          if (current_value_ >= limit) {
            throw Exception("Dictionary index out of range (corrupt page?)");
          }
        }
        auto repeat_batch = MinValue(batch_size - values_read, static_cast<uint32_t>(repeat_count_));
        std::fill(values + values_read, values + values_read + repeat_batch, static_cast<T>(current_value_));
        repeat_count_ -= repeat_batch;
        values_read += repeat_batch;
      } else if (literal_count_ > 0) {
        uint32_t literal_batch = MinValue(batch_size - values_read, static_cast<uint32_t>(literal_count_));
        uint32_t actual_read = BitUnpack<T>(values + values_read, literal_batch);
        if (literal_batch != actual_read) {
          throw Exception("RLE decode did not find enough values");
        }
        if constexpr (CHECKED) {
          CheckBelow(values + values_read, literal_batch, limit);
        }
        literal_count_ -= literal_batch;
        values_read += literal_batch;
      } else {
        if (!NextCounts()) {
          if (values_read != batch_size) {
            throw Exception("RLE decode did not find enough values");
          }
          return;
        }
      }
    }
    if (values_read != batch_size) {
      throw Exception("RLE decode did not find enough values");
    }
  }

  /** @brief Throw unless all `count` indices are below `limit`, which is at most 2^31. */
  static void CheckBelow(const uint32_t *indices, uint32_t count, uint32_t limit) {
    // An index has at most 31 bits, so adding 2^31 - limit sets the top bit of those outside only. Blocks of a fixed
    // size and one accumulator per position let compilers vectorize this at -O2.
    constexpr uint32_t BLOCK = 16;
    const uint32_t bias = (uint32_t{1} << 31) - limit;
    uint32_t any = 0;
    uint32_t i = 0;
    if (count >= BLOCK) {  // a bit-packed run may be as short as eight values
      uint32_t seen[BLOCK] = {};
      for (; i + BLOCK <= count; i += BLOCK) {
        for (uint32_t j = 0; j < BLOCK; j++) {
          seen[j] |= indices[i + j] + bias;
        }
      }
      for (const auto bits : seen) {
        any |= bits;
      }
    }
    for (; i < count; i++) {
      any |= indices[i] + bias;
    }
    if ((any >> 31) != 0) {
      throw Exception("Dictionary index out of range (corrupt page?)");
    }
  }

  // Slow but rare: one varint per run header.
  auto VarintDecode() -> uint32_t {
    uint32_t result = 0;
    uint8_t shift = 0;
    while (true) {
      auto byte = buffer_.Read<uint8_t>();
      result |= (byte & 127) << shift;
      if ((byte & 128) == 0) {
        break;
      }
      shift += 7;
      if (shift > 32) {
        throw Exception("Varint-decoding found too large number");
      }
    }
    return result;
  }

  /** @brief Read the next run's header (vlq int; lsb selects literal vs repeated run). */
  auto NextCounts() -> bool {
    if (bitpack_pos_ != 0) {
      buffer_.Inc(1);
      bitpack_pos_ = 0;
    }
    auto indicator_value = VarintDecode();

    bool is_literal = indicator_value & 1;
    if (is_literal) {
      literal_count_ = (indicator_value >> 1) * 8;
    } else {
      repeat_count_ = indicator_value >> 1;
      // (ARROW-4018) this is not big-endian compatible
      current_value_ = 0;
      for (auto i = 0; i < byte_encoded_len_; i++) {
        current_value_ |= (static_cast<uint64_t>(buffer_.Read<uint8_t>()) << (i * 8));
      }
      if (repeat_count_ > 0 && current_value_ > max_val_) {
        throw Exception("Payload value bigger than allowed. Corrupted file?");
      }
    }
    return true;
  }

  template <typename T>
  auto BitUnpack(T *dest, uint32_t count) -> uint32_t {
    auto mask = BITPACK_MASKS[bit_width_];

    uint32_t i = 0;
    // Fastest path: eight values at a time. Eight consecutive values span exactly `bit_width_`
    // bytes (8 * bit_width_ bits), so after a block `bitpack_pos_` is unchanged and the buffer
    // advances by whole bytes. Inside the block every value's bit offset is a constant from the
    // block start, so the eight extractions are independent loads (no loop-carried position) and
    // pipeline/unroll freely. The slack check covers the last value's 64-bit window: it starts at
    // byte (7 + 7 * bit_width_) / 8 <= bit_width_, and reading past the run's end is harmless
    // because those bits are masked off.
    while (count - i >= 8 && buffer_.len_ >= static_cast<uint64_t>(bit_width_) + 8) {
      const auto *block = reinterpret_cast<const_data_ptr_t>(buffer_.ptr_);
      for (uint32_t j = 0; j < 8; j++) {
        const uint32_t bit = static_cast<uint32_t>(bitpack_pos_) + j * static_cast<uint32_t>(bit_width_);
        dest[i + j] = static_cast<T>((Load<uint64_t>(block + (bit >> 3)) >> (bit & 7)) & mask);
      }
      buffer_.ptr_ += bit_width_;
      buffer_.len_ -= bit_width_;
      i += 8;
    }

    // Fast path: while at least 8 bytes remain we can read a 64-bit little-endian window per
    // value (a value spans at most bitpack_pos_(<=7) + bit_width_(<=32) = 39 bits, always
    // inside the window) and advance by whole consumed bytes. This avoids the per-byte
    // boundary loop. Bit order is LSB-first, matching the scalar path below.
    while (i < count && buffer_.len_ >= 8) {
      uint64_t window = Load<uint64_t>(reinterpret_cast<data_ptr_t>(buffer_.ptr_));
      dest[i++] = static_cast<T>((window >> bitpack_pos_) & mask);
      bitpack_pos_ += bit_width_;
      idx_t consumed = bitpack_pos_ >> 3;  // whole bytes now consumed
      buffer_.ptr_ += consumed;
      buffer_.len_ -= consumed;
      bitpack_pos_ &= 7;
    }

    // Tail: byte-by-byte for the final values where fewer than 8 bytes remain.
    for (; i < count; i++) {
      T val = (buffer_.Get<uint8_t>() >> bitpack_pos_) & mask;
      bitpack_pos_ += bit_width_;
      while (bitpack_pos_ > BITPACK_DLEN) {
        buffer_.Inc(1);
        val |= (buffer_.Get<uint8_t>() << (BITPACK_DLEN - (bitpack_pos_ - bit_width_))) & mask;
        bitpack_pos_ -= BITPACK_DLEN;
      }
      dest[i] = val;
    }
    return count;
  }
};

}  // namespace bumblebee
