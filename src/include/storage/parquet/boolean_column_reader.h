//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// boolean_column_reader.h
//
// Identification: src/include/storage/parquet/boolean_column_reader.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <vector>

#include "storage/parquet/templated_column_reader.h"

namespace bumblebee {

struct BooleanParquetValueConversion;

/** @brief Reader for BOOLEAN columns (bit-packed plain or run-length encoding; physical uint8 in-memory). */
class BooleanColumnReader : public TemplatedColumnReader<uint8_t, BooleanParquetValueConversion> {
 public:
  BooleanColumnReader(ParquetReader &reader, LogicalType type_l, const SchemaElement &schema, idx_t schema_idx,
                      idx_t max_define, idx_t max_repeat)
      : TemplatedColumnReader<uint8_t, BooleanParquetValueConversion>(reader, type_l, schema, schema_idx, max_define,
                                                                     max_repeat),
        byte_pos_(0) {}

  /** Position in the current byte of a bit-packed plain page. */
  uint8_t byte_pos_;

  void InitializeRead(const std::vector<ColumnChunk> &columns, TProtocol &protocol) override {
    byte_pos_ = 0;
    TemplatedColumnReader<uint8_t, BooleanParquetValueConversion>::InitializeRead(columns, protocol);
  }

  void Plain(std::shared_ptr<ByteBuffer> plain_data, uint8_t *defines, idx_t num_values, parquet_filter_t &filter,
             idx_t result_offset, Vector &result) override;

  void SkipPlain(ByteBuffer &plain_data, idx_t num_values) override;

 protected:
  void BeginDataPage() override { byte_pos_ = 0; }

 private:
  /** Decoded values of a run-length encoded page that has NULLs, before they are spread over their rows. */
  std::vector<uint8_t> values_;
};

struct BooleanParquetValueConversion {
  static auto DictRead(ByteBuffer &dict, uint32_t &offset, ColumnReader &reader) -> uint8_t {
    throw NotImplementedException("Dicts for booleans make no sense");
  }

  static auto PlainRead(ByteBuffer &plain_data, ColumnReader &reader) -> uint8_t {
    plain_data.Available(1);
    auto &byte_pos = static_cast<BooleanColumnReader &>(reader).byte_pos_;
    bool ret = (*plain_data.ptr_ >> byte_pos) & 1;
    byte_pos++;
    if (byte_pos == 8) {
      byte_pos = 0;
      plain_data.Inc(1);
    }
    return ret ? 1 : 0;
  }

  static void PlainSkip(ByteBuffer &plain_data, ColumnReader &reader) { PlainRead(plain_data, reader); }

  static auto Null() -> uint8_t { return NumericLimits<uint8_t>::Maximum(); }
};

inline void BooleanColumnReader::Plain(std::shared_ptr<ByteBuffer> plain_data, uint8_t *defines, idx_t num_values,
                                       parquet_filter_t &filter, idx_t result_offset, Vector &result) {
  if (!boolean_decoder_) {
    TemplatedColumnReader<uint8_t, BooleanParquetValueConversion>::Plain(std::move(plain_data), defines, num_values,
                                                                         filter, result_offset, result);
    return;
  }
  // As for the other fast paths, a filtered row's slot is never read, so decoding it too does no harm.
  auto *out = FlatVector::GetData<uint8_t>(result) + result_offset;
  if (AllDefined(defines, result_offset, num_values)) {
    boolean_decoder_->GetBatch<uint8_t>(reinterpret_cast<char *>(out), num_values);
    return;
  }
  const uint8_t *levels = defines + result_offset;
  values_.resize(num_values);
  const auto defined = std::count(levels, levels + num_values, static_cast<uint8_t>(max_define_));
  boolean_decoder_->GetBatch<uint8_t>(reinterpret_cast<char *>(values_.data()), defined);
  const uint8_t *next = values_.data();
  for (idx_t i = 0; i < num_values; i++) {
    if (levels[i] == max_define_) {
      out[i] = *next++;
    } else {
      result.SetInvalid(result_offset + i);
      out[i] = BooleanParquetValueConversion::Null();
    }
  }
}

inline void BooleanColumnReader::SkipPlain(ByteBuffer &plain_data, idx_t num_values) {
  if (boolean_decoder_) {
    boolean_decoder_->Skip(num_values);
    return;
  }
  TemplatedColumnReader<uint8_t, BooleanParquetValueConversion>::SkipPlain(plain_data, num_values);
}

}  // namespace bumblebee
