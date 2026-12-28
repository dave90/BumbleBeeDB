//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// parquet_reader.h
//
// Identification: src/include/storage/parquet/parquet_reader.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/allocator.h"
#include "common/limits.h"
#include "storage/parquet/column_reader.h"
#include "storage/parquet/parquet_file.h"
#include "storage/parquet/parquet_file_metadata_cache.h"
#include "parquet/parquet_types.h"
#include "thrift/protocol/TProtocol.h"
#include "type/vector/data_chunk.h"

namespace bumblebee {

/** Column-id sentinel for "skip this output column" (no file column behind it). */
const idx_t COLUMN_IDENTIFIER_ROW_ID = static_cast<idx_t>(-1);

/**
 * @brief The process-wide allocator for parquet page/dictionary buffers.
 *
 * The default Allocator is a stateless malloc/free indirection, and a process-wide instance can
 * never be outlived by an AllocatedData — which matters because scan-local reader state (and the
 * zero-copy page buffers referenced by emitted vectors) can outlive the operator state that
 * opened the reader.
 */
auto GlobalParquetAllocator() -> Allocator &;

/** Per-scan cursor state; one per concurrent scanner of the same ParquetReader. */
struct ParquetReaderScanState {
  std::vector<idx_t> group_idx_list_;  // row groups to read
  int64_t current_group_;
  std::vector<idx_t> column_ids_;  // file column index per output column
  idx_t group_offset_;             // row offset inside the group
  std::unique_ptr<ColumnReader> root_reader_;
  std::unique_ptr<TProtocol> thrift_file_proto_;

  bool finished_;

  ResizeableBuffer define_buf_;
  ResizeableBuffer repeat_buf_;

  /**
   * One step of in-scan filter pushdown: decode `columns_` (with the row mask as it stands, so
   * rows an earlier step rejected are skipped, not converted), then call `filter_` to clear the
   * mask bit of every row failing this step's part of the WHERE. The callback is the execution
   * layer's hook: the reader stays free of expression machinery.
   */
  struct FilterStage {
    std::vector<idx_t> columns_;  // output-column indexes first needed by this step
    std::function<void(DataChunk &chunk, idx_t count, parquet_filter_t &mask)> filter_;
    /** Optional, for a stage that reads one column and depends on nothing else: the same test on that
     * column's values alone. Rows of a dictionary-encoded page are then filtered by this instead. */
    ColumnReader::dictionary_filter_t dictionary_filter_{};
  };

  /** In-scan filter pushdown (empty = decode everything, the default). The scan runs the stages
   * in order — a cheap, selective first stage spares the later stages' columns most of their
   * decoding — then decodes the remaining columns with the final mask and emits the chunk
   * already sliced down to the surviving rows. */
  std::vector<FilterStage> filter_stages_;
  std::vector<idx_t> filter_columns_;  // every column some stage decodes (the union of `columns_`)

  /** The output columns the readers actually write (set by InitializeScan): the retry loop in
   * Scan resets only these between batches, leaving pruned/synthetic columns untouched. */
  std::vector<idx_t> reset_columns_;
};

/**
 * @brief Reads one parquet file: parses/caches the footer, derives the schema as LogicalTypes,
 * and decodes row groups into DataChunks through per-column readers.
 */
class ParquetReader {
 public:
  /**
   * @brief Open `file_name` and parse its footer.
   *
   * @param allocator Allocator for page/dictionary buffers.
   * @param file_name Path of the parquet file.
   * @param expected_types Declared column types of the table reading the file, by position (optional).
   * A column the file annotates as INT_8 / INT_16 is derived as INTEGER; when the table declares it
   * TINYINT / SMALLINT, it is decoded as that instead.
   */
  ParquetReader(Allocator &allocator, std::string file_name, std::vector<LogicalType> expected_types = {});
  ~ParquetReader();

  Allocator &allocator_;
  std::string file_name_;
  std::vector<LogicalType> return_types_;  // per-column logical type
  std::vector<std::string> names_;         // per-column name
  std::shared_ptr<ParquetFileMetadataCache> metadata_;

  /**
   * @brief Prepare a scan cursor over `groups_to_read`, producing the file columns listed in
   * `column_ids` (COLUMN_IDENTIFIER_ROW_ID entries are left untouched in the output chunk).
   */
  void InitializeScan(ParquetReaderScanState &state, std::vector<idx_t> column_ids,
                      std::vector<idx_t> groups_to_read);

  /** @brief Decode the next chunk (up to STANDARD_VECTOR_SIZE rows) into `output`. Sets an empty
   * cardinality when the scan is exhausted (`state.finished_`), or when the filters left no row of
   * `max_batches` batches in a row. */
  void Scan(ParquetReaderScanState &state, DataChunk &output, idx_t max_batches = NumericLimits<idx_t>::Maximum());

  /** @return Total rows in the file. */
  auto NumRows() -> idx_t;

  /** @return Number of row groups in the file. */
  auto NumRowGroups() -> idx_t;

  /** @return The parsed footer. */
  auto GetFileMetadata() -> const format::FileMetaData *;

 private:
  void InitializeSchema();
  auto ScanInternal(ParquetReaderScanState &state, DataChunk &output) -> bool;
  /** @param wanted The file columns to create a reader for (null = all). */
  auto CreateReader(const format::FileMetaData *file_meta_data, const std::vector<bool> *wanted = nullptr)
      -> std::unique_ptr<ColumnReader>;
  auto CreateReaderRecursive(const format::FileMetaData *file_meta_data, idx_t depth, idx_t max_define,
                             idx_t max_repeat, idx_t &next_schema_idx, idx_t &next_file_idx,
                             const std::vector<bool> *wanted) -> std::unique_ptr<ColumnReader>;
  auto GetGroup(ParquetReaderScanState &state) -> const format::RowGroup &;
  void PrepareRowGroupBuffer(ParquetReaderScanState &state, idx_t out_col_idx);
  auto DeriveLogicalType(const format::SchemaElement &s_ele) -> LogicalType;

  /** @brief The type to decode leaf column `file_idx` as: the derived one, narrowed to the declared one. */
  auto ResolveLogicalType(const format::SchemaElement &s_ele, idx_t file_idx) -> LogicalType;

  std::unique_ptr<ParquetFileHandle> file_handle_;
  std::vector<LogicalType> expected_types_;
};

using parquet_reader_ptr_t = std::unique_ptr<ParquetReader>;

}  // namespace bumblebee
