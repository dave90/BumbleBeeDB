//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// spill_collection.h
//
// Identification: src/include/execution/spill/spill_collection.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <memory>
#include <mutex>  // NOLINT
#include <unordered_map>
#include <utility>
#include <vector>

#include "storage/table/table_heap.h"

namespace bumblebee {

/**
 * @brief A temporary, buffer-pool-backed row collection — the on-disk operators' spill unit.
 *
 * It is a private `TableHeap` used as scratch: append `DataChunk`s (packed to `RowLayout` bytes on
 * buffer-pool pages, which the pool evicts to disk under memory pressure), then read them back with a
 * plain scan. It is never versioned, never part of a table, and invisible to MVCC.
 *
 * Rows are not limited to a page, though: a table's row fits in one, but a spilled row can be wider
 * (parquet strings of any length, two joined rows, a row plus its sort key). Such a row keeps its
 * longest strings on overflow pages, and scans put them back.
 *
 * Pages are reclaimed two ways: the destructor frees them (so every spill dies with its operator
 * state at query end), and `Free()` returns them EAGERLY the moment the collection is provably dead —
 * the grace join calls it when a partition pair is drained or split, so peak buffer-pool usage tracks
 * the live set, not the sum of every spill ever created.
 */
class SpillCollection {
 public:
  SpillCollection(BufferPoolManager *bpm, SchemaRef schema)
      : bpm_(bpm), heap_(std::make_unique<TableHeap>(bpm, schema)), schema_(std::move(schema)) {}

  ~SpillCollection() { Free(); }
  SpillCollection(const SpillCollection &) = delete;
  auto operator=(const SpillCollection &) -> SpillCollection & = delete;

  /**
   * @brief Return every page to the buffer pool's free list. Idempotent; the collection is terminal
   * afterwards (no more appends or scans). The caller must have closed any scan over it first.
   */
  void Free();

  /**
   * @brief Append a batch of rows (copied onto spill pages).
   *
   * Safe to call from several tasks at once: `TableHeap::Append` synchronizes internally (the same
   * per-page latching the parallel write sinks rely on), the overflow state has its own mutex, and the
   * row count is atomic. That is what lets the grace join's partitioning sinks write the shared
   * partitions in parallel.
   */
  void Append(DataChunk &chunk);

  /** @brief A forward scan over everything appended so far. No row may be appended while it is open.
   * As with any scan, the strings it returns stay valid until its next `Next`. */
  auto MakeScan() -> std::unique_ptr<TableScan>;

  auto Count() const -> idx_t { return count_.load(std::memory_order_relaxed); }
  auto GetSchema() const -> const SchemaRef & { return schema_; }

 private:
  friend class SpillScan;

  /** A string moved out of its row: its column, and where its bytes are on the overflow pages. */
  struct OverflowString {
    idx_t col_;
    uint64_t start_;  // a position in the byte stream formed by `overflow_pages_`
    uint32_t length_;
  };

  /** @brief Append a chunk holding rows wider than a page, `sizes` being the width of each of its rows. */
  void AppendOversized(DataChunk &chunk, std::vector<uint32_t> &sizes);
  /** @brief Copy `len` bytes to the end of the overflow pages. Requires `overflow_mu_`. */
  auto WriteOverflow(const char *data, uint32_t len) -> uint64_t;
  /** @brief Read back what `WriteOverflow` stored at `start`. */
  void ReadOverflow(uint64_t start, uint32_t len, char *out) const;

  BufferPoolManager *bpm_;
  std::unique_ptr<TableHeap> heap_;
  SchemaRef schema_;
  std::atomic<idx_t> count_{0};

  std::mutex overflow_mu_;  // guards the overflow state while rows are appended; scans only read it
  std::vector<page_id_t> overflow_pages_;
  uint64_t overflow_size_{0};                                               // bytes written to `overflow_pages_`
  std::unordered_map<int64_t, std::vector<OverflowString>> overflow_rows_;  // by RID

  /** Set by Free(). Not atomic: freeing is done by the exclusive owner (or the destructor). */
  bool freed_{false};
};

}  // namespace bumblebee
