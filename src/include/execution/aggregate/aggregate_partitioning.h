//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// aggregate_partitioning.h
//
// Identification: src/include/execution/aggregate/aggregate_partitioning.h
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include "common/config.h"
#include "main/client_context.h"

namespace bumblebee {

/**
 * How many hash partitions the merge boundary uses. Each sink task writes its rows into these
 * partitions as it creates them; Combine publishes them (one small mutex per partition), and each
 * later task then builds whole partitions independently: the merge of a high-cardinality
 * GROUP BY parallelizes instead of serializing behind one mutex. 256 keeps one partition's final
 * table near cache size on ~100M-group aggregates (32 measured ~1.3x slower merges there). A power
 * of two; kPartitionShift must match.
 */
constexpr idx_t kMergePartitions = 256;

/** The partition of a row is the TOP bits of its hash: the table directory indexes with the low
 * bits, so partition and bucket choice stay independent. */
constexpr idx_t kPartitionShift = 56;  // 64 - log2(kMergePartitions)
static_assert((kMergePartitions << kPartitionShift) == 0, "the partition bits are the hash's top bits");

/**
 * Rows a merge task gathers (by claiming consecutive partitions) before it builds a table: with
 * 256 partitions a small aggregate would otherwise pay 256 tiny merge tables and output chunks.
 */
constexpr idx_t kMinMergeRowsPerTask = idx_t{1} << 15;

/**
 * Default directory slot cap of a sink task's table (16-byte slots: 2 MiB) — small enough to stay
 * cache-resident. See PRLHashTable::CapDirectory; `agg_sink_directory_cap_` overrides it (tests).
 */
constexpr idx_t kSinkDirectoryCap = idx_t{1} << 17;

/** @return The directory slot cap of a sink task's table under `context`'s configuration. */
inline auto SinkDirectoryCap(const ClientContext &context) -> idx_t {
  const idx_t cap_override = context.config_.agg_sink_directory_cap_;
  return cap_override > 0 ? cap_override : kSinkDirectoryCap;
}

}  // namespace bumblebee
