//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// parquet_reader_test.cpp
//
// Identification: test/unit/storage/parquet/parquet_reader_test.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/parquet/parquet_reader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <numeric>
#include <unordered_set>

#include "parquet_test_base.h"
#include "storage/parquet/decimal_column_reader.h"

namespace bumblebee {

/**
 * Scans corpus files (produced by external writers: pandas/pyarrow, various codecs) and compares
 * every cell against the expected CSVs generated from the same files by an external reader.
 */
class ParquetScanTest : public ParquetTestBase {
 protected:
  auto GetFilePath(const std::string &filename) -> std::string override {
    std::filesystem::path test_file_path = __FILE__;
    return (test_file_path.parent_path() / "data" / filename).string();
  }

  auto GetExpectedFilePath(const std::string &filename) -> std::string override {
    std::filesystem::path test_file_path = __FILE__;
    return (test_file_path.parent_path() / "expected" / filename).string();
  }

  void TestParquetReader(const std::string &file, std::vector<std::string> columns = {}) {
    auto filepath = GetFilePath(file);
    ParquetReader reader(allocator_, filepath);
    auto &all_column_names = reader.names_;
    std::vector<idx_t> column_ids;
    std::vector<idx_t> slice_cols;
    if (columns.empty()) {
      for (idx_t i = 0; i < all_column_names.size(); ++i) {
        column_ids.push_back(i);
        columns.push_back(StringUtil::Lower(all_column_names[i]));
        slice_cols.push_back(i);
      }
    } else {
      std::unordered_set<std::string> columns_set(columns.begin(), columns.end());
      for (idx_t i = 0; i < all_column_names.size(); ++i) {
        if (columns_set.contains(StringUtil::Lower(all_column_names[i]))) {
          column_ids.push_back(i);
          slice_cols.push_back(i);
        } else {
          column_ids.push_back(COLUMN_IDENTIFIER_ROW_ID);
        }
      }
    }
    ASSERT_EQ(slice_cols.size(), columns.size());

    auto rows = reader.NumRows();
    std::vector<idx_t> groups_to_read;
    for (idx_t i = 0; i < reader.NumRowGroups(); ++i) {
      groups_to_read.push_back(i);
    }

    ParquetReaderScanState state;
    reader.InitializeScan(state, column_ids, groups_to_read);
    DataChunk chunk;
    chunk.Initialize(reader.return_types_);

    // Load the expected CSV (same filename, but in expected/ and .csv extension).
    const auto expected_csv_path = GetExpectedFilePath(ReplaceExtensionToCsv(file));
    auto expected_all = LoadExpectedCsvColumnMajor(expected_csv_path, columns);

    ASSERT_EQ(static_cast<idx_t>(expected_all.empty() ? 0 : expected_all[0].size()), rows)
        << "Expected CSV row count does not match parquet row count";

    // Scan + compare chunk-by-chunk.
    idx_t offset = 0;

    reader.Scan(state, chunk);
    while (chunk.GetSize() > 0) {
      const idx_t chunk_sz = chunk.GetSize();

      ASSERT_LE(offset + chunk_sz, static_cast<idx_t>(expected_all[0].size())) << "Chunk exceeds expected CSV size";

      auto expected_slice = SliceExpected(expected_all, offset, chunk_sz);
      DataChunk projected;
      projected.InitAndReference(chunk, slice_cols);

      CompareResult(expected_slice, projected);

      offset += chunk_sz;

      chunk.Reset();
      reader.Scan(state, chunk);
    }

    EXPECT_EQ(offset, rows) << "Total scanned rows do not match parquet metadata rows";
  }
};

TEST_F(ParquetScanTest, SimpleParquetScanTest) { TestParquetReader("t1.parquet"); }

TEST_F(ParquetScanTest, SimpleParquetScanOneColTest) {
  TestParquetReader("t1.parquet", {"i"});
  TestParquetReader("t1.parquet", {"j"});
}

TEST_F(ParquetScanTest, LineItemParquetScanTest) { TestParquetReader("lineitem-arrow.parquet"); }

TEST_F(ParquetScanTest, LineItemParquetSelectScanTest) {
  TestParquetReader("lineitem-arrow.parquet", {"l_partkey", "l_suppkey", "l_discount"});
}

TEST_F(ParquetScanTest, GZipParquetScanTest) { TestParquetReader("data_gzip.parquet"); }

TEST_F(ParquetScanTest, SnappyParquetScanTest) { TestParquetReader("data_snappy.parquet"); }

TEST_F(ParquetScanTest, ZSTDParquetScanTest) { TestParquetReader("data_zstd.parquet"); }

TEST_F(ParquetScanTest, Int32DecimalParquetScanTest) { TestParquetReader("int32_decimal.parquet"); }

TEST_F(ParquetScanTest, TimestampParquetScanTest) { TestParquetReader("timestamp.parquet"); }

TEST_F(ParquetScanTest, TimestampMsParquetScanTest) { TestParquetReader("timestamp-ms.parquet"); }

TEST_F(ParquetScanTest, MiniHitsParquetScanTest) { TestParquetReader("mini_hits.parquet"); }

TEST_F(ParquetScanTest, NullParquetScanTest) { TestParquetReader("null.parquet"); }

/** Path of a fixture of the end-to-end tests. */
static auto FixturePath(const std::string &filename) -> std::string {
  std::filesystem::path test_file_path = __FILE__;
  return (test_file_path.parent_path() / "../../../e2e/fixtures" / filename).string();
}

/** Version 2 data pages of every codec. The expected cells are the formulas of make_pages_v2.py. */
TEST_F(ParquetScanTest, PagesV2) {
  const auto null_or = [](bool is_null, const std::string &value) { return is_null ? std::string("NULL") : value; };
  for (const std::string codec : {"none", "snappy", "zstd", "gzip"}) {
    SCOPED_TRACE(codec);
    ParquetReader reader(allocator_, FixturePath("pages_v2_" + codec + ".parquet"));
    std::vector<idx_t> column_ids(reader.names_.size());
    std::iota(column_ids.begin(), column_ids.end(), 0);
    std::vector<idx_t> groups(reader.NumRowGroups());
    std::iota(groups.begin(), groups.end(), 0);
    ASSERT_EQ(column_ids.size(), 9);
    ASSERT_EQ(groups.size(), 2);

    ParquetReaderScanState state;
    reader.InitializeScan(state, column_ids, groups);
    DataChunk chunk;
    chunk.Initialize(reader.return_types_);
    idx_t k = 0;
    for (reader.Scan(state, chunk); chunk.GetSize() > 0; chunk.Reset(), reader.Scan(state, chunk)) {
      for (idx_t row = 0; row < chunk.GetSize(); row++, k++) {
        const bool boolean = k >= 1000 && k < 2000 ? k % 3 == 0 : (k / 100) % 2 == 0;
        const auto random = static_cast<int32_t>(static_cast<uint32_t>(k) * 2654435761U);
        const std::vector<std::string> expected{"'" + codec + "'",
                                                std::to_string(k),
                                                std::to_string(random),
                                                null_or(k % 7 == 0, std::to_string(k % 100)),
                                                null_or(k % 5 == 0, "'v" + std::to_string(k % 50) + "'"),
                                                null_or(k % 4 == 0, "'row-" + std::to_string(k) + "'"),
                                                boolean ? "true" : "false",
                                                null_or(k % 11 == 0, boolean ? "true" : "false"),
                                                "NULL"};
        for (idx_t col = 0; col < expected.size(); col++) {
          const auto value = chunk.GetValue(col, row);
          ASSERT_EQ(value.IsNull() ? "NULL" : value.ToString(), expected[col]) << "row " << k << ", column " << col;
        }
      }
    }
    EXPECT_EQ(k, 3000);
  }
}

/** The big-endian bytes of `value`, sign-extended to `length` bytes. */
static auto BigEndian(int64_t value, idx_t length) -> std::vector<uint8_t> {
  std::vector<uint8_t> bytes(length);
  for (idx_t i = 0; i < length; i++) {
    bytes[length - 1 - i] = static_cast<uint8_t>(value >> std::min<idx_t>(8 * i, 63));
  }
  return bytes;
}

/** Values around every power of two: each length a file may choose gives the value, or throws if it does not fit. */
template <class T>
static void TestDecimalLengths() {
  std::vector<int64_t> values{0, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max()};
  for (int bit = 0; bit < 63; bit++) {
    const int64_t power = int64_t{1} << bit;
    values.insert(values.end(), {power - 1, power, -power, -power - 1});
  }
  for (idx_t length = 1; length <= 20; length++) {
    for (const auto value : values) {
      SCOPED_TRACE(std::to_string(value) + " in " + std::to_string(length) + " bytes");
      if (length < sizeof(int64_t) && (value >> (8 * length - 1)) != (value < 0 ? -1 : 0)) {
        continue;  // cannot be stored in so few bytes
      }
      const auto bytes = BigEndian(value, length);
      if (value >= std::numeric_limits<T>::min() && value <= std::numeric_limits<T>::max()) {
        EXPECT_EQ(DecimalParquetValueConversion<T>::ReadBigEndian(bytes.data(), length), value);
      } else {
        EXPECT_THROW(DecimalParquetValueConversion<T>::ReadBigEndian(bytes.data(), length), Exception);
      }
    }
  }
}

TEST_F(ParquetScanTest, DecimalOfAnyLength) {
  TestDecimalLengths<int16_t>();
  TestDecimalLengths<int32_t>();
  TestDecimalLengths<int64_t>();
}

/** Bytes that are lost must be the sign, wherever the difference is. */
TEST_F(ParquetScanTest, DecimalBytesAboveTheValue) {
  for (const int64_t value : {5, -5}) {
    for (idx_t pos = 0; pos < 14; pos++) {
      auto bytes = BigEndian(value, 16);
      bytes[pos] ^= 1;
      EXPECT_THROW(DecimalParquetValueConversion<int16_t>::ReadBigEndian(bytes.data(), 16), Exception) << pos;
    }
  }
}

/** A page that is not a gzip stream has to raise the exception type that a query reports. */
TEST_F(ParquetScanTest, CorruptGzipPageThrows) {
  ParquetReader reader(allocator_, FixturePath("gzip_corrupt.parquet"));
  ParquetReaderScanState state;
  reader.InitializeScan(state, {0}, {0});
  DataChunk chunk;
  chunk.Initialize(reader.return_types_);
  EXPECT_THROW(reader.Scan(state, chunk), Exception);
}

/** Damaged files (make_damaged_pages.py) have to raise the exception type that a query reports, and for the right
 * reason. */
TEST_F(ParquetScanTest, DamagedFilesThrow) {
  const auto error_of = [&](const std::string &name) -> std::string {
    try {
      ParquetReader reader(allocator_, FixturePath("damaged_" + name + ".parquet"));
      ParquetReaderScanState state;
      reader.InitializeScan(state, {0}, {0});
      DataChunk chunk;
      chunk.Initialize(reader.return_types_);
      do {
        chunk.Reset();
        reader.Scan(state, chunk);
      } while (chunk.GetSize() > 0);
    } catch (const Exception &e) {
      return e.what();
    }
    return "no error";
  };
  const std::vector<std::pair<std::string, std::string>> cases = {{"header", "Invalid parquet page header"},
                                                                  {"footer", "Invalid parquet footer"},
                                                                  {"gzip", "shorter than declared"},
                                                                  {"index_int", "Dictionary index out of range"},
                                                                  {"index_str", "Dictionary index out of range"}};
  for (const auto &[name, reason] : cases) {
    const auto error = error_of(name);
    EXPECT_NE(error.find(reason), std::string::npos) << name << ": " << error;
  }
}

}  // namespace bumblebee
