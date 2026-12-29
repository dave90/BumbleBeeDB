//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// column_reader.cpp
//
// Identification: src/storage/parquet/column_reader.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/parquet/column_reader.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>

#include "miniz/miniz_wrapper.hpp"
#include "storage/parquet/boolean_column_reader.h"
#include "storage/parquet/callback_column_reader.h"
#include "storage/parquet/decimal_column_reader.h"
#include "storage/parquet/parquet_reader.h"
#include "storage/parquet/parquet_timestamp.h"
#include "storage/parquet/string_column_reader.h"
#include "storage/parquet/templated_column_reader.h"
#include "snappy/snappy.h"
#include "zstd/include/zstd.h"

namespace bumblebee {

using format::CompressionCodec;
using format::ConvertedType;
using format::Encoding;
using format::PageType;
using format::Type;

const uint32_t RleBpDecoder::BITPACK_MASKS[] = {
    0,       1,       3,        7,        15,       31,        63,        127,       255,        511,       1023,
    2047,    4095,    8191,     16383,    32767,    65535,     131071,    262143,    524287,     1048575,   2097151,
    4194303, 8388607, 16777215, 33554431, 67108863, 134217727, 268435455, 536870911, 1073741823, 2147483647};

const uint8_t RleBpDecoder::BITPACK_DLEN = 8;

ColumnReader::ColumnReader(ParquetReader &reader, LogicalType type_l, const SchemaElement &schema, idx_t file_idx,
                           idx_t max_define, idx_t max_repeat)
    : schema_(schema),
      file_idx_(file_idx),
      max_define_(max_define),
      max_repeat_(max_repeat),
      reader_(reader),
      logical_type_(std::move(type_l)),
      page_rows_available_(0) {}

ColumnReader::~ColumnReader() = default;

auto ColumnReader::CreateReader(ParquetReader &reader, const LogicalType &type_l, const SchemaElement &schema,
                                idx_t file_idx, idx_t max_define, idx_t max_repeat) -> std::unique_ptr<ColumnReader> {
  switch (type_l.GetTypeId()) {
    case LogicalTypeId::BOOLEAN:
      return std::make_unique<BooleanColumnReader>(reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::DECIMAL:
      // The backing integer is selected by the decimal's declared width.
      switch (type_l.GetPhysicalType()) {
        case PhysicalType::SMALLINT:
          return std::make_unique<DecimalColumnReader<int16_t>>(reader, type_l, schema, file_idx, max_define,
                                                                max_repeat);
        case PhysicalType::INTEGER:
          return std::make_unique<DecimalColumnReader<int32_t>>(reader, type_l, schema, file_idx, max_define,
                                                                max_repeat);
        case PhysicalType::BIGINT:
          return std::make_unique<DecimalColumnReader<int64_t>>(reader, type_l, schema, file_idx, max_define,
                                                                max_repeat);
        default:
          throw NotImplementedException("DECIMAL logical type does not have a proper physical type");
      }
    case LogicalTypeId::DATE:
      return std::make_unique<CallbackColumnReader<int32_t, date_t, ParquetIntToDate>>(reader, type_l, schema,
                                                                                       file_idx, max_define,
                                                                                       max_repeat);
    case LogicalTypeId::TIMESTAMP:
      switch (schema.type) {
        case Type::INT96:
          return std::make_unique<CallbackColumnReader<Int96, timestamp_t, ImpalaTimestampToTimestamp>>(
              reader, type_l, schema, file_idx, max_define, max_repeat);
        case Type::INT64:
          switch (schema.converted_type) {
            case ConvertedType::TIMESTAMP_MICROS:
              return std::make_unique<CallbackColumnReader<int64_t, timestamp_t, ParquetTimestampMicrosToTimestamp>>(
                  reader, type_l, schema, file_idx, max_define, max_repeat);
            case ConvertedType::TIMESTAMP_MILLIS:
              return std::make_unique<CallbackColumnReader<int64_t, timestamp_t, ParquetTimestampMsToTimestamp>>(
                  reader, type_l, schema, file_idx, max_define, max_repeat);
            default:
              break;
          }
          break;
        default:
          break;
      }
      break;
    case LogicalTypeId::UTINYINT:
      return std::make_unique<TemplatedColumnReader<uint8_t, TemplatedParquetValueConversion<uint32_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::USMALLINT:
      return std::make_unique<TemplatedColumnReader<uint16_t, TemplatedParquetValueConversion<uint32_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::UINTEGER:
      return std::make_unique<TemplatedColumnReader<uint32_t, TemplatedParquetValueConversion<uint32_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::HASH:
    case LogicalTypeId::ADDRESS:
    case LogicalTypeId::UBIGINT:
      return std::make_unique<TemplatedColumnReader<uint64_t, TemplatedParquetValueConversion<uint64_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::TINYINT:
      return std::make_unique<TemplatedColumnReader<int8_t, TemplatedParquetValueConversion<int32_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::SMALLINT:
      return std::make_unique<TemplatedColumnReader<int16_t, TemplatedParquetValueConversion<int32_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::INTEGER:
      return std::make_unique<TemplatedColumnReader<int32_t, TemplatedParquetValueConversion<int32_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::BIGINT:
      return std::make_unique<TemplatedColumnReader<int64_t, TemplatedParquetValueConversion<int64_t>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::FLOAT:
      return std::make_unique<TemplatedColumnReader<float, TemplatedParquetValueConversion<float>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::DOUBLE:
      return std::make_unique<TemplatedColumnReader<double, TemplatedParquetValueConversion<double>>>(
          reader, type_l, schema, file_idx, max_define, max_repeat);
    case LogicalTypeId::STRING:
      return std::make_unique<StringColumnReader>(reader, type_l, schema, file_idx, max_define, max_repeat);
    default:
      break;
  }
  throw NotImplementedException(fmt::format("Unsupported parquet column type {}", type_l.ToString()));
}

void ColumnReader::PrepareRead(idx_t &skip) {
  dict_decoder_.reset();
  defined_decoder_.reset();
  boolean_decoder_.reset();
  block_.reset();

  PageHeader page_hdr;
  ReadThrift(page_hdr, *protocol_, "page header");
  if (page_hdr.compressed_page_size < 0 || page_hdr.uncompressed_page_size < 0) {
    throw Exception("Invalid page size in page header (corrupt page?)");
  }

  if (page_hdr.type == PageType::DATA_PAGE || page_hdr.type == PageType::DATA_PAGE_V2) {
    const auto rows =
        static_cast<idx_t>(page_hdr.type == PageType::DATA_PAGE ? page_hdr.data_page_header.num_values
                                                                : page_hdr.data_page_header_v2.num_values);
    if (rows <= skip && !HasRepeats()) {
      auto &trans = reinterpret_cast<ThriftFileTransport &>(*protocol_->getTransport());
      trans.SetLocation(trans.GetLocation() + page_hdr.compressed_page_size);
      skip -= rows;
      return;
    }
  }

  // Dictionary pages are moved into the dictionary and live for the whole row group, so they
  // are allocated fresh; only per-page data buffers are drawn from the pool.
  const bool poolable = page_hdr.type != PageType::DICTIONARY_PAGE;
  PreparePage(page_hdr, poolable);

  switch (page_hdr.type) {
    case PageType::DATA_PAGE_V2:
    case PageType::DATA_PAGE:
      PrepareDataPage(page_hdr);
      BeginDataPage();
      break;
    case PageType::DICTIONARY_PAGE: {
      // An entry takes at least one byte. The readers allocate by this count, so it is checked before that.
      const auto entries = page_hdr.dictionary_page_header.num_values;
      if (entries < 0 || static_cast<idx_t>(entries) > block_->len_) {
        throw Exception("Invalid dictionary size in page header (corrupt page?)");
      }
      dictionary_size_ = static_cast<idx_t>(entries);
      dictionary_pass_.clear();
      Dictionary(std::move(block_), dictionary_size_);
      break;
    }
    default:
      break;  // ignore INDEX page type and any other custom extensions
  }
}

auto ColumnReader::AcquireDecompressed(idx_t size) -> std::shared_ptr<ResizeableBuffer> {
  // Reuse a pooled buffer no longer referenced by any live output chunk. block_ has been reset
  // by the time this runs, so use_count == 1 means only the pool entry holds it and no
  // zero-copy reference into it is still alive.
  for (auto &buf : decompressed_pool_) {
    if (buf.use_count() == 1) {
      buf->Resize(reader_.allocator_, size);
      return buf;
    }
  }
  auto buf = std::make_shared<ResizeableBuffer>(reader_.allocator_, size);
  decompressed_pool_.push_back(buf);
  return buf;
}

/** @brief Decompress `size` bytes at `data` into exactly `out_size` bytes at `out`, or throw. */
static void Decompress(CompressionCodec::type codec, const char *data, idx_t size, char *out, idx_t out_size) {
  switch (codec) {
    case CompressionCodec::GZIP: {
      MiniZStream s;
      try {
        s.decompress(data, size, out, out_size);
      } catch (const std::runtime_error &e) {
        // The wrapper throws a plain runtime_error, which nothing above a query catches.
        throw Exception(std::string("GZIP decompression failure: ") + e.what());
      }
      break;
    }
    case CompressionCodec::SNAPPY: {
      // RawUncompress trusts the length in the data: compare it with the room there is.
      size_t length = 0;
      if (!snappy::GetUncompressedLength(data, size, &length) || length != out_size ||
          !snappy::RawUncompress(data, size, out)) {
        throw Exception("Snappy decompression failure");
      }
      break;
    }
    case CompressionCodec::ZSTD: {
      auto res = ZSTD_decompress(out, out_size, data, size);
      if (ZSTD_isError(res) || res != static_cast<size_t>(out_size)) {
        throw Exception("ZSTD decompression failure");
      }
      break;
    }
    default: {
      std::stringstream codec_name;
      codec_name << codec;
      throw NotImplementedException("Unsupported compression codec \"" + codec_name.str() +
                                    "\". Supported options are uncompressed, gzip, snappy or zstd");
    }
  }
}

void ColumnReader::PreparePage(const PageHeader &page_hdr, bool poolable) {
  auto &trans = reinterpret_cast<ThriftFileTransport &>(*protocol_->getTransport());
  const auto compressed_size = static_cast<idx_t>(page_hdr.compressed_page_size);
  const auto uncompressed_size = static_cast<idx_t>(page_hdr.uncompressed_page_size);

  // A version 2 page starts with its levels, which are never compressed. The values after them may be left
  // uncompressed too, whatever the codec of the column.
  idx_t levels_size = 0;
  bool compressed = chunk_->meta_data.codec != CompressionCodec::UNCOMPRESSED;
  if (page_hdr.type == PageType::DATA_PAGE_V2) {
    const auto &v2 = page_hdr.data_page_header_v2;
    if (v2.repetition_levels_byte_length < 0 || v2.definition_levels_byte_length < 0) {
      throw Exception("Invalid level size in page header (corrupt page?)");
    }
    levels_size =
        static_cast<idx_t>(v2.repetition_levels_byte_length) + static_cast<idx_t>(v2.definition_levels_byte_length);
    if (levels_size > compressed_size || levels_size > uncompressed_size) {
      throw Exception("Invalid level size in page header (corrupt page?)");
    }
    compressed = compressed && v2.is_compressed;
  }

  // Decompressing every page into a freshly allocated buffer faults in a new OS page every
  // 4 KiB of output; reuse buffers across pages so their pages stay resident:
  //  - the compressed read buffer is pure transient input to the decompressor (never
  //    referenced afterwards) so it is always reused;
  //  - decompressed data-page buffers are referenced zero-copy by string columns, so they are
  //    drawn from a pool that hands back only buffers no live chunk still holds; dictionary
  //    pages (poolable == false) live for the whole row group and are allocated fresh.
  const idx_t block_size = compressed ? uncompressed_size : compressed_size;
  auto block = poolable ? AcquireDecompressed(block_size + 1)
                        : std::make_shared<ResizeableBuffer>(reader_.allocator_, block_size + 1);
  if (!compressed) {
    // The read buffer is the data buffer (referenced).
    trans.read(reinterpret_cast<uint8_t *>(block->ptr_), compressed_size);
    block_ = std::move(block);
    return;
  }

  if (levels_size > 0) {
    trans.read(reinterpret_cast<uint8_t *>(block->ptr_), levels_size);
  }
  const idx_t values_size = compressed_size - levels_size;
  compressed_buffer_.Resize(reader_.allocator_, values_size + 1);
  trans.read(reinterpret_cast<uint8_t *>(compressed_buffer_.ptr_), values_size);
  // A page of NULLs only may have no values at all, and then not even an empty compressed stream.
  if (uncompressed_size > levels_size) {
    Decompress(chunk_->meta_data.codec, compressed_buffer_.ptr_, values_size, block->ptr_ + levels_size,
               uncompressed_size - levels_size);
  }
  block_ = std::move(block);
}

static auto ComputeBitWidth(idx_t val) -> uint8_t {
  if (val == 0) {
    return 0;
  }
  uint8_t ret = 1;
  while ((static_cast<idx_t>(1u << ret) - 1) < val) {
    ret++;
  }
  return ret;
}

void ColumnReader::PrepareDataPage(PageHeader &page_hdr) {
  if (page_hdr.type == PageType::DATA_PAGE && !page_hdr.__isset.data_page_header) {
    throw Exception("Missing data page header from data page");
  }
  if (page_hdr.type == PageType::DATA_PAGE_V2 && !page_hdr.__isset.data_page_header_v2) {
    throw Exception("Missing data page header from data page v2");
  }

  page_rows_available_ = page_hdr.type == PageType::DATA_PAGE ? page_hdr.data_page_header.num_values
                                                              : page_hdr.data_page_header_v2.num_values;
  auto page_encoding = page_hdr.type == PageType::DATA_PAGE ? page_hdr.data_page_header.encoding
                                                            : page_hdr.data_page_header_v2.encoding;

  if (HasRepeats()) {
    uint32_t rep_length = page_hdr.type == PageType::DATA_PAGE
                              ? block_->Read<uint32_t>()
                              : page_hdr.data_page_header_v2.repetition_levels_byte_length;
    block_->Available(rep_length);
    repeated_decoder_ = std::make_unique<RleBpDecoder>(reinterpret_cast<const uint8_t *>(block_->ptr_), rep_length,
                                                       ComputeBitWidth(max_repeat_));
    block_->Inc(rep_length);
  }

  if (HasDefines()) {
    uint32_t def_length = page_hdr.type == PageType::DATA_PAGE
                              ? block_->Read<uint32_t>()
                              : page_hdr.data_page_header_v2.definition_levels_byte_length;
    block_->Available(def_length);
    defined_decoder_ = std::make_unique<RleBpDecoder>(reinterpret_cast<const uint8_t *>(block_->ptr_), def_length,
                                                      ComputeBitWidth(max_define_));
    block_->Inc(def_length);
  }

  switch (page_encoding) {
    case Encoding::RLE_DICTIONARY:
    case Encoding::PLAIN_DICTIONARY: {
      auto dict_width = block_->Read<uint8_t>();
      dict_decoder_ =
          std::make_unique<RleBpDecoder>(reinterpret_cast<const uint8_t *>(block_->ptr_), block_->len_, dict_width);
      block_->Inc(block_->len_);
      break;
    }
    case Encoding::RLE: {
      // Only booleans use it for values. The runs come after their length in bytes.
      if (schema_.type != Type::BOOLEAN || logical_type_.GetTypeId() != LogicalTypeId::BOOLEAN) {
        throw NotImplementedException("Unsupported page encoding");
      }
      const auto length = block_->Read<uint32_t>();
      block_->Available(length);
      boolean_decoder_ = std::make_unique<RleBpDecoder>(reinterpret_cast<const uint8_t *>(block_->ptr_), length, 1);
      block_->Inc(length);
      break;
    }
    case Encoding::PLAIN:
      // Nothing to do here, the payload will be read directly.
      break;
    default:
      throw NotImplementedException("Unsupported page encoding");
  }
}

auto ColumnReader::Read(uint64_t num_values, parquet_filter_t &filter, uint8_t *define_out, uint8_t *repeat_out,
                        Vector &result) -> idx_t {
  ReadInternal(num_values, filter, define_out, repeat_out, result, nullptr);
  return num_values;
}

auto ColumnReader::ReadFiltered(uint64_t num_values, parquet_filter_t &filter, uint8_t *define_out, uint8_t *repeat_out,
                                Vector &result, const dictionary_filter_t &dictionary_filter) -> bool {
  return ReadInternal(num_values, filter, define_out, repeat_out, result, &dictionary_filter);
}

auto ColumnReader::ReadInternal(idx_t num_values, parquet_filter_t &filter, uint8_t *define_out, uint8_t *repeat_out,
                                Vector &result, const dictionary_filter_t *dictionary_filter) -> bool {
  // We need to reset the location because multiple column readers share the same protocol.
  auto &trans = reinterpret_cast<ThriftFileTransport &>(*protocol_->getTransport());
  trans.SetLocation(chunk_read_offset_);
  if (pending_skip_ > 0) {
    ApplyPendingSkip();
  }

  // Reset the reused result so stale NULL bits don't leak.
  result.Validity().SetAllValid();

  bool all_tested = dictionary_filter != nullptr;
  idx_t result_offset = 0;
  auto to_read = num_values;

  while (to_read > 0) {
    while (page_rows_available_ == 0) {
      idx_t no_skip = 0;
      PrepareRead(no_skip);
    }

    BUMBLEBEE_ASSERT(block_, "parquet invariant violated");
    auto read_now = MinValue<idx_t>(to_read, page_rows_available_);

    BUMBLEBEE_ASSERT(read_now <= STANDARD_VECTOR_SIZE, "parquet invariant violated");

    if (HasRepeats()) {
      BUMBLEBEE_ASSERT(repeated_decoder_, "parquet invariant violated");
      repeated_decoder_->GetBatch<uint8_t>(reinterpret_cast<char *>(repeat_out) + result_offset, read_now);
    }

    if (HasDefines()) {
      BUMBLEBEE_ASSERT(defined_decoder_, "parquet invariant violated");
      defined_decoder_->GetBatch<uint8_t>(reinterpret_cast<char *>(define_out) + result_offset, read_now);
    }

    if (dict_decoder_) {
      // We need the null count because the offsets and plain values have no entries for nulls.
      idx_t null_count = 0;
      if (HasDefines()) {
        for (idx_t i = 0; i < read_now; i++) {
          if (define_out[i + result_offset] != max_define_) {
            null_count++;
          }
        }
      }

      const uint8_t *pass = nullptr;
      if (dictionary_filter != nullptr) {
        if (auto *entries = FilterableDictionary(); entries != nullptr) {
          if (dictionary_pass_.empty()) {
            TestDictionary(*dictionary_filter, entries);
          }
          pass = dictionary_pass_.data();
        } else {
          all_tested = false;
        }
      }

      offset_buffer_.Resize(reader_.allocator_, sizeof(uint32_t) * (read_now - null_count));
      auto *offsets = reinterpret_cast<uint32_t *>(offset_buffer_.ptr_);
      uint32_t run_value = 0;
      bool dropped = false;
      if (pass != nullptr && null_count == 0 && dict_decoder_->TakeRun(read_now, run_value)) {
        CheckDictionaryIndices(&run_value, 1);
        dropped = pass[run_value] == 0;
        if (dropped) {
          filter.ClearRange(result_offset, read_now);
        } else {
          std::fill_n(offsets, read_now, run_value);
        }
      } else {
        dict_decoder_->GetBatch<uint32_t>(offset_buffer_.ptr_, read_now - null_count);
        CheckDictionaryIndices(offsets, read_now - null_count);
        if (pass != nullptr) {
          const uint32_t *next = offsets;
          if (null_count == 0) {
            filter.KeepWhere(result_offset, read_now, [&](idx_t) { return pass[*next++] != 0; });
          } else {
            filter.KeepWhere(result_offset, read_now,
                             [&](idx_t row) { return define_out[row] == max_define_ && pass[*next++] != 0; });
          }
          dropped = filter.None();
        }
      }
      if (!dropped) {
        DictReference(result);
        Offsets(offsets, define_out, read_now, filter, result_offset, result);
      }
    } else {
      all_tested = false;
      PlainReference(block_, result);
      Plain(block_, define_out, read_now, filter, result_offset, result);
    }

    result_offset += read_now;
    page_rows_available_ -= read_now;
    to_read -= read_now;
  }
  group_rows_available_ -= num_values;
  chunk_read_offset_ = trans.GetLocation();
  return all_tested;
}

void ColumnReader::CheckDictionaryIndices(const uint32_t *indices, idx_t count) const {
  // Every index is below 2^31 (see RleBpDecoder), so adding 2^31 - size sets the top bit of those outside only. This is
  // on the hot path: blocks of a fixed size and one accumulator per position let compilers vectorize it at -O2.
  constexpr idx_t BLOCK = 16;
  const uint32_t bias = (uint32_t{1} << 31) - static_cast<uint32_t>(dictionary_size_);
  uint32_t seen[BLOCK] = {};
  idx_t i = 0;
  for (; i + BLOCK <= count; i += BLOCK) {
    for (idx_t j = 0; j < BLOCK; j++) {
      seen[j] |= indices[i + j] + bias;
    }
  }
  for (; i < count; i++) {
    seen[0] |= indices[i] + bias;
  }
  uint32_t any = 0;
  for (const auto bits : seen) {
    any |= bits;
  }
  if ((any >> 31) != 0) {
    throw Exception("Dictionary index out of range (corrupt page?)");
  }
}

void ColumnReader::TestDictionary(const dictionary_filter_t &filter, data_ptr_t entries) {
  // Never empty: that would mean "not tested yet". (A chunk of NULLs only may have a dictionary of no entries.)
  dictionary_pass_.assign(std::max<idx_t>(dictionary_size_, 1), 0);
  const idx_t width = LogicalType::SizeOf(logical_type_.GetPhysicalType());
  for (idx_t start = 0; start < dictionary_size_; start += STANDARD_VECTOR_SIZE) {
    const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, dictionary_size_ - start);
    Vector batch(logical_type_, entries + start * width);
    filter(batch, count, dictionary_pass_.data() + start);
  }
}

void ColumnReader::ApplyPendingSkip() {
  idx_t to_skip = pending_skip_;
  pending_skip_ = 0;
  group_rows_available_ -= to_skip;
  std::vector<uint8_t> levels;
  while (to_skip > 0) {
    while (page_rows_available_ == 0 && to_skip > 0) {
      PrepareRead(to_skip);
    }
    const auto skip_now = MinValue<idx_t>(to_skip, page_rows_available_);
    // The levels say how many of the rows have a value in the page: a NULL has none.
    idx_t values = skip_now;
    if (HasRepeats()) {
      repeated_decoder_->Skip(skip_now);
    }
    if (HasDefines() && skip_now > 0) {
      levels.resize(skip_now);
      defined_decoder_->GetBatch<uint8_t>(reinterpret_cast<char *>(levels.data()), skip_now);
      values = static_cast<idx_t>(std::count(levels.begin(), levels.end(), static_cast<uint8_t>(max_define_)));
    }
    if (dict_decoder_) {
      dict_decoder_->Skip(values);
    } else if (values > 0) {
      SkipPlain(*block_, values);
    }
    page_rows_available_ -= skip_now;
    to_skip -= skip_now;
  }
}

}  // namespace bumblebee
