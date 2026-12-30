//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// decimal_column_reader.h
//
// Identification: src/include/storage/parquet/decimal_column_reader.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstring>

#include "common/bswap.h"
#include "storage/parquet/templated_column_reader.h"

namespace bumblebee {

template <class PHYSICAL_TYPE>
struct DecimalParquetValueConversion {
  /** `DecimalColumnReader::Dictionary` pre-converts every entry to `PHYSICAL_TYPE`, so `DictRead`
   * is a plain `dict[offset]` load and offsets can be resolved with a gather. */
  static constexpr bool DICT_IS_BITWISE = true;

  /** @brief Payload width of one decimal value; `plain_decoder` selects the direct little-endian
   * path (INT32/INT64 storage) vs the big-endian two's-complement byte-array path. */
  static auto GetByteLength(ColumnReader &reader, bool &plain_decoder) -> idx_t {
    plain_decoder = false;
    switch (reader.GetSchema().type) {
      case format::Type::INT32:
        plain_decoder = true;
        return sizeof(int32_t);
      case format::Type::INT64:
        plain_decoder = true;
        return sizeof(int64_t);
      default:
        // Positive: the constructor of DecimalColumnReader checks it.
        return static_cast<idx_t>(reader.GetSchema().type_length);
    }
  }

  /** @brief INT32/INT64-stored decimals of exactly this width are already the in-memory value, so
   * a run of them copies in bulk (see `bumblebee::PlainIsBitwise`). */
  static auto PlainIsBitwise(ColumnReader &reader) -> bool {
    bool plain_decoder = false;
    const auto byte_len = GetByteLength(reader, plain_decoder);
    return plain_decoder && byte_len == sizeof(PHYSICAL_TYPE);
  }

  static auto DictRead(ByteBuffer &dict, uint32_t &offset, ColumnReader &reader) -> PHYSICAL_TYPE {
    // memcpy rather than a reinterpret_cast dereference: the dictionary page is a byte buffer with
    // no alignment guarantee, and loading a PHYSICAL_TYPE straight out of it is undefined. On the
    // architectures we target this lowers to the same load.
    PHYSICAL_TYPE value;
    std::memcpy(&value, dict.ptr_ + (static_cast<idx_t>(offset) * sizeof(PHYSICAL_TYPE)), sizeof(PHYSICAL_TYPE));
    return value;
  }

  static auto PlainRead(ByteBuffer &plain_data, ColumnReader &reader) -> PHYSICAL_TYPE {
    bool plain_read;
    auto byte_len = GetByteLength(reader, plain_read);
    plain_data.Available(byte_len);
    if (plain_read) {
      // INT32/INT64 storage: the value is already little-endian two's complement.
      //
      // memcpy rather than a reinterpret_cast dereference — the page buffer carries no alignment
      // guarantee, so the direct load was undefined (UBSan flags it). Copying `byte_len` rather
      // than `sizeof(PHYSICAL_TYPE)` also keeps the read inside the bound `Available(byte_len)`
      // just checked: PHYSICAL_TYPE comes from the DECIMAL's *declared* width while `byte_len`
      // comes from the *file's* schema type, so the two can differ, and the old direct load of a
      // BIGINT-declared decimal stored as parquet INT32 read four bytes past the checked bound.
      // Where the widths agree — every case the corpus exercises — this is bit-identical.
      PHYSICAL_TYPE direct = 0;
      std::memcpy(&direct, plain_data.ptr_, std::min<idx_t>(byte_len, sizeof(PHYSICAL_TYPE)));
      plain_data.Inc(byte_len);
      return direct;
    }
    const auto res = ReadBigEndian(reinterpret_cast<const uint8_t *>(plain_data.ptr_), byte_len);
    plain_data.Inc(byte_len);
    return res;
  }

  /**
   * @brief Convert a big-endian two's complement number of `byte_len` bytes (at least one).
   *
   * The file chooses `byte_len` and the declared precision chooses PHYSICAL_TYPE, so either can be the
   * wider one: DECIMAL(4,2) may be stored in 16 bytes.
   *
   * @return The value; throws when it does not fit in PHYSICAL_TYPE.
   */
  static auto ReadBigEndian(const uint8_t *bytes, idx_t byte_len) -> PHYSICAL_TYPE {
    int64_t value = (bytes[0] & 0x80) != 0 ? -1 : 0;
    bool fits = true;
    if (byte_len < sizeof(int64_t)) {
      for (idx_t i = 0; i < byte_len; i++) {
        value = static_cast<int64_t>((static_cast<uint64_t>(value) << 8) | bytes[i]);
      }
    } else {
      // The last 8 bytes at once. The bytes before them must only repeat the sign, and so must the first bit kept.
      const idx_t extra = byte_len - sizeof(int64_t);
      const auto sign = static_cast<uint8_t>(value);
      value = BSwap(Load<int64_t>(bytes + extra));
      uint8_t lost = extra > 0 ? (bytes[extra] ^ sign) & 0x80 : 0;
      for (idx_t i = 0; i < extra; i++) {
        lost |= bytes[i] ^ sign;
      }
      fits = lost == 0;
    }
    const auto result = static_cast<PHYSICAL_TYPE>(value);
    if (!fits || result != value) {
      throw Exception("Parquet reader: DECIMAL value out of range for the precision of its column");
    }
    return result;
  }

  static void PlainSkip(ByteBuffer &plain_data, ColumnReader &reader) {
    bool plain_read;
    auto len = GetByteLength(reader, plain_read);
    plain_data.Inc(len);
  }

  static auto Null() -> PHYSICAL_TYPE { return NumericLimits<PHYSICAL_TYPE>::Maximum(); }
};

/** @brief Reader for DECIMAL columns; PHYSICAL_TYPE is the backing integer selected by width. */
template <class PHYSICAL_TYPE>
class DecimalColumnReader : public TemplatedColumnReader<PHYSICAL_TYPE, DecimalParquetValueConversion<PHYSICAL_TYPE>> {
 public:
  DecimalColumnReader(ParquetReader &reader, LogicalType type_l, const SchemaElement &schema, idx_t file_idx,
                      idx_t max_define, idx_t max_repeat)
      : TemplatedColumnReader<PHYSICAL_TYPE, DecimalParquetValueConversion<PHYSICAL_TYPE>>(
            reader, type_l, schema, file_idx, max_define, max_repeat) {
    if (schema.type == format::Type::FIXED_LEN_BYTE_ARRAY && schema.type_length <= 0) {
      throw Exception(
          fmt::format("Invalid length {} of a DECIMAL column in a parquet file (corrupt footer?)", schema.type_length));
    }
  }

 protected:
  void Dictionary(std::shared_ptr<ByteBuffer> dictionary_data, idx_t num_entries) override {
    this->dict_ = std::make_shared<ResizeableBuffer>(this->reader_.allocator_, num_entries * sizeof(PHYSICAL_TYPE));
    auto *dict_ptr = reinterpret_cast<PHYSICAL_TYPE *>(this->dict_->ptr_);
    for (idx_t i = 0; i < num_entries; i++) {
      dict_ptr[i] = DecimalParquetValueConversion<PHYSICAL_TYPE>::PlainRead(*dictionary_data, *this);
    }
  }
};

}  // namespace bumblebee
