//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// prl_hash_table.h
//
// Identification: src/include/execution/prl_hash_table.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>  // NOLINT
#include <vector>

#include "common/config.h"
#include "storage/row/row_layout.h"
#include "storage/row/row_operations.h"
#include "type/vector/data_chunk.h"
#include "type/vector/selection_vector.h"
#include "type/vector/vector.h"

namespace bumblebee {

/** One directory slot: the row's full 64-bit hash and its address. `row_ == nullptr` means empty. */
struct HTEntry {
  hash_t hash_{0};
  data_ptr_t row_{nullptr};
};

/**
 * @brief Probe Row Layout hash table — the vectorized engine of the hash join and the hash aggregate.
 *
 * Rows are packed as `RowLayout` bytes into bump-allocated blocks (variable-length payloads inline, so
 * rows are addressed by pointer, never by stride); a separate open-addressed directory of `HTEntry`
 * maps hash buckets to row addresses with linear probing. All operations are chunk-at-a-time:
 *
 * - `FindOrCreateGroups` (group mode, GROUP BY / DISTINCT): per input chunk, classify every row against
 *   the directory in rounds — empty bucket → create the group (one batched `RowOperations::Scatter`
 *   for all new rows), equal hash → verify with one vectorized `RowOperations::Match` over the key
 *   prefix, mismatch → advance to the next bucket. Two NULL keys compare equal when the table is
 *   built with `null_equal_keys` (IS NOT DISTINCT FROM — SQL GROUP BY semantics).
 * - `Append` (join mode): insert every selected row unconditionally — SQL bag semantics. The directory
 *   holds one entry per distinct HASH; the rows sharing it form a list, each pointing to the next. (An
 *   entry per row would make every duplicate step over all the earlier ones: a quadratic build.) The
 *   pointer sits in the 8 bytes BEFORE the row, so the layout is the one of group mode.
 * - `BeginProbe` + `NextMatches`: look the probe rows up once, then follow their lists, one step for
 *   every row at a time, verifying candidates with `RowOperations::Match`. Yields at most a vector of
 *   (row address, probe row) pairs per call, however many rows share a key.
 *
 * A table is used in group mode or in join mode, never both.
 * - `Scan`: read the rows back in insertion order, one vectorized gather per column.
 *
 * The first `key_count` layout columns are the comparison key; any further columns are payload
 * (carried, never compared).
 *
 * Not thread-safe; each task builds its own table and merges under the operator's lock. The exceptions
 * are `BuildDirectoryPart`, and probing, which only reads the table.
 */
class PRLHashTable {
 public:
  /** The directory load factor beyond which the table doubles. */
  static constexpr float LOAD_FACTOR = 0.75;
  /** The initial directory capacity (a power of two). */
  static constexpr idx_t INITIAL_CAPACITY = 1024;
  /** The default payload block size in bytes (a single larger row gets a dedicated block). */
  static constexpr idx_t BLOCK_SIZE = 256 * 1024;
  /** Join mode: how many partitions the rows are kept in (a power of two). */
  static constexpr idx_t JOIN_PARTITION_BITS = 6;
  static constexpr idx_t JOIN_PARTITIONS = idx_t{1} << JOIN_PARTITION_BITS;

  /**
   * @param types The layout columns: the `key_count` key columns first, then the payload columns.
   * @param key_count How many leading columns form the comparison key.
   * @param null_equal_keys True for GROUP BY semantics (NULL == NULL), false for join semantics.
   * @param initial_capacity Directory capacity to start from (rounded up to a power of two).
   */
  PRLHashTable(std::vector<LogicalType> types, idx_t key_count, bool null_equal_keys,
               idx_t initial_capacity = INITIAL_CAPACITY);

  PRLHashTable(const PRLHashTable &) = delete;
  auto operator=(const PRLHashTable &) -> PRLHashTable & = delete;

  /**
   * @brief One probing task's reusable scratch for `Probe`.
   *
   * A probe pipeline calls `Probe` once per chunk — tens of thousands of times over a large scan —
   * so the candidate batch and the match selections are allocated (and zeroed) here ONCE and reused,
   * not rebuilt per call. One state per task: the table itself is shared read-only while probing,
   * this is not. Between `BeginProbe` and the last `NextMatches` it also holds how far the probe got.
   */
  struct ProbeState {
    ProbeState();

    /** Candidate build-row addresses awaiting key verification. */
    std::vector<data_ptr_t> cand_addr_;
    /** The probe row each candidate came from, parallel to `cand_addr_`. */
    std::vector<sel_t> cand_row_;
    /** `cand_addr_` seen as a vector of row pointers, for the batched Match. */
    Vector cand_rows_vec_;
    /** `cand_row_` seen as a selection into the probe key columns. */
    SelectionVector cand_col_sel_;
    /** The identity selection Match reads its left side through. */
    SelectionVector identity_;
    SelectionVector match_sel_;
    SelectionVector no_match_sel_;

    /** The probe rows not done yet, and the build row each looks at next. */
    std::vector<sel_t> active_row_;
    std::vector<data_ptr_t> active_addr_;
    /** Room for what `MarkMatched` finds. */
    std::vector<data_ptr_t> first_addr_;
    std::vector<sel_t> first_row_;
    idx_t active_count_{0};
    /** Position of the current step in the active rows, and how many it kept for the next one. */
    idx_t position_{0};
    idx_t kept_{0};
    /** The probe keys, in uniform form. */
    array_vector_data_t key_data_;
  };

  /**
   * @brief The selection of rows whose every key column is non-NULL (a NULL key never equi-matches).
   *
   * The shared probe/build-side filter of the equi-joins: SQL `=` treats `NULL = NULL` as unknown, so a
   * NULL-keyed row is dropped from the build table and (for INNER) from the probe.
   */
  static auto NonNullKeyRows(DataChunk &key_chunk, SelectionVector &sel) -> idx_t;

  /**
   * @brief Group mode: find each row's group, creating missing groups. Bag-deduplicating.
   *
   * @param hashes The key hash of every row of `groups` (a flat UBIGINT vector).
   * @param groups The full layout chunk (key columns first, then payload columns).
   * @param addresses Out: the group row address of every input row (flat `data_ptr_t` vector,
   *        capacity >= groups.GetSize()).
   * @param new_group_sel Out (optional): the input rows that created a new group, in creation order.
   * @param new_group_count Out (optional): how many groups were created.
   */
  void FindOrCreateGroups(Vector &hashes, DataChunk &groups, Vector &addresses,
                          SelectionVector *new_group_sel = nullptr, idx_t *new_group_count = nullptr);

  /**
   * @brief Group mode: index rows that another table of the same layout holds, without copying them.
   *
   * This is how the partitions of several tables are merged. The first row of each key becomes its group's
   * row, where it is: it is counted and scanned like a row of this table. A later row of the same key is
   * reported, for the caller to combine its payload into the group's. The other table must outlive this one.
   * Only for a table with `null_equal_keys`, without `PartitionRows`.
   *
   * @param rows The rows to index, with their key hashes.
   * @param count How many: at most STANDARD_VECTOR_SIZE.
   * @param duplicates Out: the rows whose key was there already (room for `count`).
   * @param groups Out: the group row of each of `duplicates` (same).
   * @return How many duplicates there are.
   */
  auto AdoptRows(const HTEntry *rows, idx_t count, data_ptr_t *duplicates, data_ptr_t *groups) -> idx_t;

  /**
   * @brief Join mode: append the selected rows unconditionally (no key deduplication).
   *
   * @param hashes The key hash of every row of `rows`, indexed by input row (flat UBIGINT vector).
   * @param rows The full layout chunk (key columns first, then payload columns).
   * @param sel Which input rows to append.
   * @param count How many.
   */
  void Append(Vector &hashes, DataChunk &rows, const SelectionVector &sel, idx_t count);

  /**
   * @brief Join mode, parallel-build phase: append rows WITHOUT touching the directory.
   *
   * This is the thread-local half of the DuckDB-style build: each sink task scatters its rows into
   * its own table's blocks (keys hashed, rows materialized), the tables are then spliced together
   * with `Merge`, and one `BuildDirectory` pass links every row in. The directory is stale after
   * this call — `Probe`/`FindOrCreateGroups` assert against it until `BuildDirectory` runs.
   */
  void AppendUnbuilt(Vector &hashes, DataChunk &rows, const SelectionVector &sel, idx_t count);

  /**
   * @brief Splice `other`'s rows into this table: O(blocks), rows never move or re-scatter.
   *
   * Steals `other`'s payload blocks, row addresses and stored hashes (types must match). The
   * directory becomes stale; call `BuildDirectory` once after the last merge. `other` is left empty.
   */
  void Merge(PRLHashTable &other);

  /**
   * @brief (Re)build the directory over every row, sized once from the final count.
   *
   * One pass over the stored (hash, address) pairs — key bytes are never touched. Clears the
   * stale-directory state set by `AppendUnbuilt`/`Merge`.
   */
  void BuildDirectory();

  /** @brief How many tasks are worth building the directory with. */
  auto DirectoryBuildTasks() const -> idx_t {
    return std::clamp<idx_t>(count_ / BUILD_ROWS_PER_TASK, 1, JOIN_PARTITIONS);
  }

  /** @brief Allocate the directory for `BuildDirectoryPartitions`. Call once, before the first task. */
  void BeginDirectoryBuild();

  /** @return True between `BeginDirectoryBuild` and the end of the build. */
  auto IsBuildingDirectory() const -> bool { return building_directory_; }

  /**
   * @brief Build partitions of the directory until none is left. Any number of tasks may run it at once.
   *
   * A partition is a range of the directory and the rows whose slot lies in it, which the appends
   * already set apart: no task writes, or even reads, what another one works on. The task that builds the
   * last partition links in the few rows that did not fit in their range; the table can then be probed.
   */
  void BuildDirectoryPartitions();

  /**
   * @brief Find every verified match of the selected probe rows.
   *
   * Appends one (row address, probe row) pair per match to `out_addrs`/`out_rows`, in no particular
   * order. For one-shot callers (tests): it collects every match, however many there are. A probe row with a NULL key
   * matches nothing unless the table was built with `null_equal_keys`.
   *
   * @param hashes The key hash of every probe row, indexed by probe row (flat UBIGINT vector).
   * @param keys The probe key chunk — exactly the `key_count` key columns.
   * @param sel Which probe rows to look up.
   * @param count How many.
   * @param out_addrs Out: the matched build-row addresses (appended).
   * @param out_rows Out: the matching probe row of each address (appended).
   * @param matched Out (optional): flags indexed by probe row, set to 1 when the row matched anything.
   */
  void Probe(Vector &hashes, DataChunk &keys, const SelectionVector &sel, idx_t count,
             std::vector<data_ptr_t> &out_addrs, std::vector<sel_t> &out_rows,
             std::vector<uint8_t> *matched = nullptr);

  /**
   * @brief Start probing: look up the selected probe rows in the directory.
   *
   * @param hashes The key hash of every probe row, indexed by probe row (flat UBIGINT vector).
   * @param keys The probe key chunk — exactly the `key_count` key columns. Must stay unchanged until
   *        the probe is over.
   * @param sel Which probe rows to look up (at most a vector of them).
   * @param count How many.
   */
  void BeginProbe(ProbeState &state, Vector &hashes, DataChunk &keys, const SelectionVector &sel, idx_t count) const;

  /**
   * @brief Fetch the next matches of the probe `BeginProbe` started.
   *
   * @param out_addrs Out: the matched build rows (room for STANDARD_VECTOR_SIZE).
   * @param out_rows Out: the probe row of each (same).
   * @return How many pairs; 0 once there are no more.
   */
  auto NextMatches(ProbeState &state, DataChunk &keys, data_ptr_t *out_addrs, sel_t *out_rows) const -> idx_t;

  /**
   * @brief Instead of fetching the matches: fetch only the first of every probe row that has one.
   *
   * @param out_addrs Out: the build row (room for as many as were looked up).
   * @param out_rows Out: the probe row of each (same).
   * @return How many probe rows have a match.
   */
  auto FirstMatches(ProbeState &state, DataChunk &keys, data_ptr_t *out_addrs, sel_t *out_rows) const -> idx_t;

  /** @brief Start a probe of one row that goes on from its match `addr`: `NextMatches` yields it again, then the rest.
   */
  void ResumeProbe(ProbeState &state, DataChunk &keys, sel_t row, data_ptr_t addr) const;

  /** @return True if `row` is the last of its list: no row after it can have the same key. */
  auto IsLastOfList(const_data_ptr_t row) const -> bool { return NextRow(row) == nullptr; }

  /**
   * @brief Instead of fetching the matches: set `matched[row]` to 1 for every probe row that has one.
   *
   * Looks no further than a row's first match, which is all a SEMI or ANTI join asks for.
   */
  void MarkMatched(ProbeState &state, DataChunk &keys, std::vector<uint8_t> &matched) const;

  /**
   * @brief Group mode: read rows back in insertion order: fills the first `result.ColumnCount()` layout columns.
   *
   * @param offset The first row to read.
   * @param result The output chunk (flat, capacity >= STANDARD_VECTOR_SIZE).
   * @param copy_strings When true, strings are copied into the result's heaps (so the result outlives
   *        this table); when false they reference the row bytes in place.
   * @return The number of rows produced (0 when `offset` is past the end).
   */
  auto Scan(idx_t offset, DataChunk &result, bool copy_strings = false) -> idx_t;

  /**
   * @brief Spread a hash over the high bits, which a join-mode table takes slots and partitions from.
   *
   * An integer's hash is only its product with a constant. Its low bits repeat the pattern of the key's:
   * TPC-H uses 8 of every 32 order keys, which would leave most partitions empty and overfill the rest.
   * The high bits of a product depend on all the bits below, and place evenly spaced keys evenly.
   */
  static auto SpreadHash(hash_t hash) -> hash_t { return hash * UINT64_C(0x9E3779B97F4A7C15); }
  /** @return The partition of a join-mode hash. */
  static auto JoinPartition(hash_t hash) -> idx_t { return SpreadHash(hash) >> (64 - JOIN_PARTITION_BITS); }

  /** @return Join mode: every row with its hash, as a list of lists. */
  auto JoinRows() const -> std::vector<const std::vector<HTEntry> *>;

  /** @return The number of rows in the table. */
  auto Count() const -> idx_t { return count_; }

  /** @return The current directory capacity (slots). */
  auto Capacity() const -> idx_t { return capacity_; }

  /** @return The bytes held: row blocks, the row address and hash lists, and the directory. */
  auto AllocatedBytes() const -> idx_t {
    return block_bytes_ + count_ * (sizeof(data_ptr_t) + sizeof(hash_t)) + capacity_ * sizeof(HTEntry);
  }

  /** @return The row layout (key columns first, then payload columns). */
  auto GetLayout() const -> const RowLayout & { return layout_; }

  /** @return The layout column types. */
  auto GetTypes() const -> const std::vector<LogicalType> & { return types_; }

  /** @return (Group mode.) Every row's key hash in insertion order — the same order `Scan` walks, so window
   * [offset, offset+n) of a scan pairs with these entries. Saves re-hashing the keys when the
   * rows leave the table (a high-cardinality aggregate merge re-partitions by this hash). */
  auto RowHashes() const -> const std::vector<hash_t> & { return row_hashes_; }

  /**
   * @brief Group mode: write each NEW group's row into the block chain of its hash partition,
   * `(hash >> shift) & (partition_count - 1)`, and record its address and hash per partition.
   *
   * The directory still indexes every row, so lookups are unchanged; what changes is that a
   * partition's rows sit together in memory, so a later per-partition merge reads them
   * sequentially instead of picking every Nth row out of the whole table. In this mode the table
   * keeps no table-wide row list (`Scan`, `RowAddresses` and `RowHashes` are unavailable): each
   * partition's `PartitionRowSet` is the only one, which saves 16 bytes per row. Call before any insert.
   *
   * @param partition_count Number of partitions (a power of two).
   * @param shift Right shift applied to the hash before masking.
   */
  void PartitionRows(idx_t partition_count, idx_t shift);

  /** One partition's rows (partitioned-rows mode) with their key hashes, in insertion order. */
  using PartitionRowSet = std::vector<HTEntry>;

  /** @return Partition `p`'s rows; the caller may move them out once it is done inserting. */
  auto PartitionRowsOf(idx_t p) -> PartitionRowSet & { return part_rows_[p]; }

  /**
   * @brief Group mode: never grow the directory past `max_capacity` slots (rounded up to a power of
   * two, at least INITIAL_CAPACITY); when a batch would, CLEAR
   * the directory instead (rows, hashes and partition lists stay).
   *
   * Turns the table into a cache-resident pre-aggregation: later rows of an already-seen group may
   * then create a second row for it (and when nearly all rows of a full directory were new, the next
   * ones are not even looked up for a while), so the table's rows are no longer one per group — the caller
   * must merge them by key afterwards (the aggregate's per-partition merge does). Requires
   * `PartitionRows` mode; call before any insert.
   */
  void CapDirectory(idx_t max_capacity);

  /** @return True once `PartitionRows` was called. */
  auto IsRowPartitioned() const -> bool { return !part_cursors_.empty(); }

  /** @brief (Group mode.) Every row's address, in insertion order (parallel to `RowHashes()`). */
  auto RowAddresses() const -> const std::vector<data_ptr_t> & { return row_addrs_; }

  /** @brief Grow the directory to `new_capacity` (a power of two, >= the current capacity) and
   * rehash every entry. Public so a merge that knows its final group count can presize once. */
  void Resize(idx_t new_capacity);

 private:
  /** What a build task should at least have to do, to be worth scheduling. */
  static constexpr idx_t BUILD_ROWS_PER_TASK = 128 * 1024;
  /** A capped directory that filled up with at least this share of new rows is not used for the next rows... */
  static constexpr double APPEND_MIN_NEW = 0.9;
  /** ...as many as this many times its slots... */
  static constexpr idx_t APPEND_CAPACITIES = 8;
  /** ...except for one batch in this many: if its keys repeat, all rows are looked up again. */
  static constexpr idx_t APPEND_SAMPLE = 8;

  /** @brief `FindOrCreateGroups` for keys of integers only: every row is looked up, compared and created in one go. */
  void FindOrCreateWordGroups(const hash_t *hashes, DataChunk &groups, data_ptr_t *addresses);
  template <idx_t WORDS>
  void ProbeWordGroups(const hash_t *hashes, idx_t count, data_ptr_t *addresses);
  /** Where the next row of a partition goes. */
  struct PartitionCursor {
    data_ptr_t block_{nullptr};
    idx_t used_{0};
    idx_t capacity_{0};
  };
  /** @brief Start a new block for a partition, with room for `size` bytes. */
  void GrowPartition(PartitionCursor &cursor, idx_t size);
  /** @brief Allocate and list the row of a new group (in its partition, if there are any). */
  auto NewGroupRow(hash_t hash, idx_t size) -> data_ptr_t {
    count_++;
    if (part_cursors_.empty()) {
      auto *row = AllocateRow(size);
      row_addrs_.push_back(row);
      row_hashes_.push_back(hash);
      return row;
    }
    const idx_t p = static_cast<idx_t>(hash >> part_shift_) & (part_cursors_.size() - 1);
    auto &cursor = part_cursors_[p];
    if (cursor.used_ + size > cursor.capacity_) {
      GrowPartition(cursor, size);
    }
    auto *row = cursor.block_ + cursor.used_;
    cursor.used_ += size;
    part_rows_[p].push_back(HTEntry{hash, row});
    dir_count_++;
    return row;
  }
  /** @brief Give every row a group of its own, without a look at the directory. */
  void AppendWordGroups(const hash_t *hashes, idx_t count, data_ptr_t *addresses);

  /** @brief Bump-allocate `size` bytes for one row. */
  auto AllocateRow(idx_t size) -> data_ptr_t;
  /** @brief The same for a join-mode row: it ends no list yet, so its next pointer is null. */
  auto AllocateJoinRow(idx_t size) -> data_ptr_t;
  /** @return The row after `row` in the list of its hash, or null. */
  static auto NextRow(const_data_ptr_t row) -> data_ptr_t;
  static void SetNextRow(data_ptr_t row, data_ptr_t next);
  /**
   * @brief Join mode: add a row to the directory, looking for its slot from `bucket` up to `end`.
   *
   * @param chained Set to true if the row joined an existing list.
   * @return False if every slot up to `end` holds another hash.
   */
  auto LinkRow(hash_t hash, data_ptr_t row, idx_t bucket, idx_t end, bool &chained) -> bool;
  /** @return The slot a join-mode hash starts looking from. Each partition covers a range of them, in order. */
  auto JoinSlot(hash_t hash) const -> idx_t { return SpreadHash(hash) >> slot_shift_; }
  /** @brief Remember a join-mode row for `BuildDirectory`. */
  void AddJoinRow(hash_t hash, data_ptr_t row) { join_rows_[JoinPartition(hash)].push_back(HTEntry{hash, row}); }

  /** @brief `LinkRow` over the whole directory, wrapping around its end. Always finds a slot. */
  void LinkRowAnywhere(hash_t hash, data_ptr_t row);
  /** @brief Replace the directory by an empty one. */
  void AllocateDirectory(idx_t capacity);

  /** @brief The byte size of every row of `chunk`: the fixed width plus its varlen payloads. */
  auto ComputeRowSizes(DataChunk &chunk) const -> std::vector<uint32_t>;

  std::vector<LogicalType> types_;
  idx_t key_count_;
  bool null_equal_keys_;
  RowLayout layout_;
  RowKeyComparator keys_equal_;

  idx_t capacity_{0};
  hash_t bitmask_{0};
  idx_t count_{0};
  struct FreeDirectory {
    void operator()(HTEntry *entries) const { std::free(entries); }
  };
  /** `capacity_` slots. From calloc: the pages of a big one are zeroed when first touched, so by the
   * tasks that fill it and not by the one that allocates it. */
  std::unique_ptr<HTEntry[], FreeDirectory> directory_;

  /** Payload blocks (bump-allocated); rows never move once written. */
  std::vector<std::unique_ptr<data_t[]>> blocks_;
  idx_t block_used_{0};
  idx_t block_capacity_{0};
  /** Total size of `blocks_`. */
  idx_t block_bytes_{0};

  /** Every row address in insertion order — the Scan cursor's backing. */
  std::vector<data_ptr_t> row_addrs_;
  /** Every row's key hash, parallel to `row_addrs_` — lets `BuildDirectory` run without key bytes. */
  std::vector<hash_t> row_hashes_;
  /** Partitioned-rows mode (see `PartitionRows`): one bump cursor and one row-index list per partition. */
  std::vector<PartitionCursor> part_cursors_;
  std::vector<PartitionRowSet> part_rows_;
  idx_t part_shift_{0};
  /** CapDirectory: the directory's slot cap (0 = uncapped) and how many slots are occupied now. */
  idx_t dir_cap_{0};
  idx_t dir_count_{0};
  /** CapDirectory: the rows looked up since the directory was last cleared. */
  idx_t dir_lookups_{0};
  /** CapDirectory: the rows still to append without a lookup, because nearly all the last ones were new. */
  idx_t append_rows_{0};
  idx_t appended_batches_{0};
  /** FindOrCreateWordGroups: the input keys as row words, a new row's payload, the input rows that made a group. */
  std::vector<uint64_t> key_words_;
  std::vector<uint64_t> new_row_;
  std::vector<sel_t> created_;
  /** True while rows appended by `AppendUnbuilt`/`Merge` are missing from the directory. */
  bool directory_stale_{false};

  /** Join mode: the rows appended here, by partition. */
  std::array<std::vector<HTEntry>, JOIN_PARTITIONS> join_rows_;
  /** Join mode: the lists of the merged tables, taken over as they are. */
  std::array<std::vector<std::vector<HTEntry>>, JOIN_PARTITIONS> merged_rows_;
  /** 64 minus the number of bits in a slot number. */
  idx_t slot_shift_{0};
  bool join_mode_{false};

  /** Join mode: does any list hold more than one row? If not, a probe never reads a next pointer. */
  std::atomic<bool> has_chains_{false};
  /** Join mode: some next pointers are set, so building the directory again must clear them first. */
  bool lists_linked_{false};

  // The state shared by the tasks of a directory build.
  bool building_directory_{false};
  std::atomic<idx_t> next_partition_{0};
  std::atomic<idx_t> partitions_done_{0};
  std::mutex overflow_mutex_;
  /** Rows whose range of the directory was full from their slot to its end. */
  std::vector<HTEntry> overflow_rows_;
};

}  // namespace bumblebee
