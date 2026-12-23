//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_grace_hash_join.cpp
//
// Identification: src/execution/operator/join/physical_grace_hash_join.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/join/physical_grace_hash_join.h"

#include <algorithm>
#include <memory>
#include <mutex>  // NOLINT
#include <numeric>
#include <utility>
#include <vector>

#include "common/helper.h"
#include "execution/expression_executor.h"
#include "execution/join/join_residual.h"
#include "execution/prl_hash_table.h"
#include "execution/spill/spill_collection.h"
#include "parallel/pipeline.h"
#include "parallel/pipeline_builder.h"
#include "type/vector/chunk_collection.h"

namespace bumblebee {

static_assert((GH_PARTITION_COUNT & (GH_PARTITION_COUNT - 1)) == 0, "GH_PARTITION_COUNT must be a power of two");
constexpr idx_t PARTITION_BITS = 6;  // log2(64); each recursion level consumes the next 6 hash bits

/**
 * @brief Which of the `GH_PARTITION_COUNT` buckets a key hash routes to at recursion `depth`.
 *
 * Each level uses the next 6 bits of the 64-bit key hash, so a partition pair that overflows can be
 * split again with fresh bits — UNLESS every row shares one key (a hot key), which maps to a single
 * bucket at every level and so never splits (→ the NLJ fallback).
 */
static auto PartitionAt(hash_t hash, idx_t depth) -> idx_t {
  return (hash >> (depth * PARTITION_BITS)) & (GH_PARTITION_COUNT - 1);
}

static void BuildKeyExec(const std::vector<AbstractExpressionRef> &keys, ExpressionExecutor &exec,
                         std::vector<LogicalType> &types) {
  for (const auto &k : keys) {
    exec.AddExpression(*k);
    types.push_back(k->GetReturnType().GetType());
  }
}

/** @brief Lazily create the 64 spill partitions of one side. */
static void EnsurePartitions(std::vector<std::unique_ptr<SpillCollection>> &parts, BufferPoolManager *bpm,
                             const SchemaRef &schema) {
  if (parts.empty()) {
    for (idx_t p = 0; p < GH_PARTITION_COUNT; p++) {
      parts.push_back(std::make_unique<SpillCollection>(bpm, schema));
    }
  }
}

/** @brief The key columns of a spilled chunk, which lead it (see PhysicalGraceHashJoin::build_schema_). */
static auto KeysOf(DataChunk &chunk, const std::vector<LogicalType> &key_types) -> DataChunk {
  DataChunk keys;
  keys.InitializeEmpty(key_types);
  for (idx_t c = 0; c < key_types.size(); c++) {
    keys.data_[c].Reference(chunk.data_[c]);
  }
  keys.SetCardinality(chunk.GetSize());
  return keys;
}

/**
 * @brief One task's write buffer in front of a set of shared partitions.
 *
 * A chunk split 64 ways leaves a handful of rows per partition, and appending those one by one makes
 * the tasks queue for the partition's and the buffer pool's latches. Rows are collected here instead
 * and appended a vector at a time.
 */
class PartitionWriter {
 public:
  /** @param max_bytes How much to buffer at most: past it everything is appended, full vector or not. */
  PartitionWriter(std::vector<std::unique_ptr<SpillCollection>> &parts, idx_t max_bytes)
      : parts_(parts), buffers_(parts.size()), max_bytes_(max_bytes) {}

  /** @brief Buffer a few rows of partition `p` (copied). */
  void Add(idx_t p, DataChunk &rows) {
    auto &buffer = buffers_[p];
    if (buffer == nullptr) {
      buffer = std::make_unique<DataChunk>();
      buffer->Initialize(rows.GetTypes());
    }
    if (buffer->GetSize() + rows.GetSize() > STANDARD_VECTOR_SIZE) {
      FlushOne(p);
    }
    buffer->Append(rows);
  }

  /** @brief Account for `bytes` of rows added since the last call. */
  void AddBytes(idx_t bytes) {
    bytes_ += bytes;
    if (bytes_ > max_bytes_) {
      Flush();
    }
  }

  /** @brief Append everything still buffered. Must be called before the partitions are read. */
  void Flush() {
    for (idx_t p = 0; p < buffers_.size(); p++) {
      if (buffers_[p] != nullptr && buffers_[p]->GetSize() > 0) {
        FlushOne(p);
      }
    }
    bytes_ = 0;
  }

 private:
  void FlushOne(idx_t p) {
    parts_[p]->Append(*buffers_[p]);
    buffers_[p]->Reset();
  }

  std::vector<std::unique_ptr<SpillCollection>> &parts_;
  std::vector<std::unique_ptr<DataChunk>> buffers_;
  idx_t max_bytes_;
  idx_t bytes_{0};
};

/** @brief What one task's write buffer may hold: all of them together, an eighth of the query's memory. */
static auto WriteBufferBytes(const ClientContext &client) -> idx_t {
  return client.mem_.Budget() / (8 * std::max<idx_t>(1, client.config_.max_threads_));
}

/**
 * @brief Route a spill-format chunk into the partitions of `writer` by the key-hash bits of recursion `depth`.
 *
 * Chunk-at-a-time: one vectorized hash pass, then one zero-copy slice + buffered append per non-empty
 * partition. When `filter_null_keys` is set, NULL-keyed rows are dropped — or diverted to
 * `null_sink` when given (LEFT probe side: those rows are preserved, just never joinable).
 */
static void AppendPartitioned(DataChunk &chunk, const std::vector<LogicalType> &key_types, idx_t depth,
                              bool filter_null_keys, PartitionWriter &writer, SpillCollection *null_sink = nullptr) {
  const idx_t count = chunk.GetSize();
  const auto row_types = chunk.GetTypes();
  auto key_chunk = KeysOf(chunk, key_types);
  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, count};
  key_chunk.Hash(hashes);
  hashes.Normalify(count);
  auto hash_data = FlatVector::GetData<hash_t>(hashes);

  SelectionVector valid(count);
  idx_t n_valid = count;
  if (filter_null_keys) {
    n_valid = PRLHashTable::NonNullKeyRows(key_chunk, valid);
    if (null_sink != nullptr && n_valid < count) {
      // The complement of `valid`, in row order.
      SelectionVector invalid(count);
      idx_t n_invalid = 0;
      idx_t v = 0;
      for (idx_t i = 0; i < count; i++) {
        if (v < n_valid && valid.GetIndex(v) == i) {
          v++;
        } else {
          invalid.SetIndex(n_invalid++, i);
        }
      }
      DataChunk nulls;
      nulls.InitializeEmpty(row_types);
      nulls.Slice(chunk, invalid, n_invalid);
      null_sink->Append(nulls);
    }
  }

  std::vector<std::vector<sel_t>> by_part(GH_PARTITION_COUNT);
  for (idx_t k = 0; k < n_valid; k++) {
    const idx_t i = filter_null_keys ? valid.GetIndex(k) : k;
    by_part[PartitionAt(hash_data[i], depth)].push_back(static_cast<sel_t>(i));
  }
  for (idx_t p = 0; p < GH_PARTITION_COUNT; p++) {
    if (by_part[p].empty()) {
      continue;
    }
    SelectionVector sel(by_part[p].data());
    DataChunk part;
    part.InitializeEmpty(row_types);
    part.Slice(chunk, sel, by_part[p].size());
    writer.Add(p, part);
  }
  writer.AddBytes(chunk.EstimatedBytes());
}

/**
 * @brief The staged rows: the live build columns, then the live probe columns.
 *
 * Only these are joined and staged. The operator's output keeps its full width; every other column
 * surfaces as a constant NULL nothing reads, the scans' convention for a pruned column.
 */
struct OutputLayout {
  bool left_;                       // LEFT OUTER join?
  idx_t key_count_;                 // the keys leading a spilled row, ahead of its live columns
  idx_t build_cols_;                // how many staged columns come from the build side
  idx_t probe_cols_;                // and from the probe side
  std::vector<LogicalType> types_;  // of the staged columns
  std::vector<idx_t> slots_;        // the output column each staged column is
  std::vector<idx_t> dead_;         // the output columns that are not staged
};

/** @brief Reference the rows `sel` of the live columns of a spilled `from` in `to`, from column `to_col` on. */
static void SliceLiveColumns(DataChunk &from, idx_t key_count, const SelectionVector &sel, idx_t n, DataChunk &to,
                             idx_t to_col, idx_t col_count) {
  SelCache cache;  // columns under one dictionary share the composed selection
  for (idx_t c = 0; c < col_count; c++) {
    to.data_[to_col + c].Reference(from.data_[key_count + c]);
    to.data_[to_col + c].Slice(sel, n, cache);
  }
}

/**
 * @brief Append one batch of joined rows to the staging collection.
 *
 * Build columns are gathered from the table rows, probe columns are sliced from the probe chunk. The
 * append deep-copies, so nothing staged outlives its source.
 */
static void StageMatches(const OutputLayout &out, DataChunk &probe_chunk, const SelectionVector &probe_sel,
                         const PRLHashTable &ht, std::vector<data_ptr_t> &addrs, idx_t n, ChunkCollection &staging) {
  DataChunk stage;
  stage.Initialize(out.types_);
  Vector addr_vec{LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(addrs.data())};
  SelectionVector identity;
  for (idx_t c = 0; c < out.build_cols_; c++) {
    RowOperations::Gather(ht.GetLayout(), addr_vec, identity, stage.data_[c], identity, n, out.key_count_ + c);
  }
  SliceLiveColumns(probe_chunk, out.key_count_, probe_sel, n, stage, out.build_cols_, out.probe_cols_);
  stage.SetCardinality(n);
  staging.Append(stage);
}

/**
 * @brief LEFT: stage probe rows with the build columns NULL — the unmatched rows of a chunk (when
 * `matched` is given), or the whole chunk (the NULL-keyed spill, which never joins by definition).
 */
static void StageNullPadded(const OutputLayout &out, DataChunk &probe_chunk, const std::vector<uint8_t> *matched,
                            ChunkCollection &staging) {
  const idx_t count = probe_chunk.GetSize();
  std::vector<sel_t> rows;
  for (idx_t i = 0; i < count; i++) {
    if (matched == nullptr || (*matched)[i] == 0) {
      rows.push_back(static_cast<sel_t>(i));
    }
  }
  if (rows.empty()) {
    return;
  }
  DataChunk stage;
  stage.InitializeEmpty(out.types_);
  SelectionVector sel(rows.data());
  for (idx_t c = 0; c < out.build_cols_; c++) {
    stage.data_[c].Reference(Value::Null(out.types_[c]));
  }
  SliceLiveColumns(probe_chunk, out.key_count_, sel, rows.size(), stage, out.build_cols_, out.probe_cols_);
  stage.SetCardinality(rows.size());
  staging.Append(stage);  // deep copy — the local selection may die after this
}

/** @brief Every column of `schema`. */
static auto AllColumnsOf(const Schema &schema) -> std::vector<idx_t> {
  std::vector<idx_t> all(schema.GetColumnCount());
  std::iota(all.begin(), all.end(), idx_t{0});
  return all;
}

/** @brief The schema one side is spilled with: its evaluated keys, then its live columns. */
static auto SpillSchema(const std::vector<AbstractExpressionRef> &keys, const std::vector<idx_t> &live,
                        const Schema &input) -> SchemaRef {
  std::vector<Column> columns;
  columns.reserve(keys.size() + live.size());
  for (idx_t k = 0; k < keys.size(); k++) {
    columns.push_back(keys[k]->GetReturnType().WithColumnName(fmt::format("__key{}", k)));
  }
  for (const auto c : live) {
    columns.push_back(input.GetColumn(c));
  }
  return std::make_shared<Schema>(columns);
}

PhysicalGraceHashJoin::PhysicalGraceHashJoin(SchemaRef output_schema, std::vector<AbstractExpressionRef> left_keys,
                                             std::vector<AbstractExpressionRef> right_keys, JoinType join_type,
                                             idx_t left_column_count, std::unique_ptr<PhysicalOperator> left,
                                             std::unique_ptr<PhysicalOperator> right)
    : PhysicalOperator(PhysicalOperatorType::GRACE_HASH_JOIN, std::move(output_schema),
                       (join_type == JoinType::LEFT ? left : right)->estimated_cardinality_),
      left_keys_(std::move(left_keys)),
      right_keys_(std::move(right_keys)),
      join_type_(join_type),
      left_column_count_(left_column_count) {
  key_modifiers_.assign(left_keys_.size(), OrderModifiers(OrderType::ASCENDING));
  children_.push_back(std::move(left));   // child 0 = left input
  children_.push_back(std::move(right));  // child 1 = right input
  SetLiveColumns(AllColumnsOf(*children_[BuildChildIdx()]->output_schema_),
                 AllColumnsOf(*children_[ProbeChildIdx()]->output_schema_));
}

void PhysicalGraceHashJoin::SetLiveColumns(std::vector<idx_t> build_live, std::vector<idx_t> probe_live) {
  if (build_live.empty() && probe_live.empty()) {
    probe_live.push_back(0);  // a COUNT(*) reads no column, but staged rows need one to exist
  }
  live_build_columns_ = std::move(build_live);
  live_probe_columns_ = std::move(probe_live);
  build_schema_ = SpillSchema(BuildKeys(), live_build_columns_, *children_[BuildChildIdx()]->output_schema_);
  probe_schema_ = SpillSchema(ProbeKeys(), live_probe_columns_, *children_[ProbeChildIdx()]->output_schema_);
}

// --------------------------------------------------------------------------------------------------
// Sink: two partitioning passes through one state, ordered by the pipeline DAG.
// --------------------------------------------------------------------------------------------------

struct GraceGlobalSinkState : GlobalSinkState {
  /** Which pass is running. Flipped by Finalize, which the scheduler serializes between pipelines. */
  enum class Phase { PARTITION_BUILD, PARTITION_PROBE, DONE };

  Phase phase_{Phase::PARTITION_BUILD};
  // The shared partitions, created up front. Sink tasks append to them CONCURRENTLY: the routing
  // work (keys, hashes, slices) is task-local, and SpillCollection::Append synchronizes internally.
  std::vector<std::unique_ptr<SpillCollection>> build_parts_;
  std::vector<std::unique_ptr<SpillCollection>> probe_parts_;
  std::unique_ptr<SpillCollection> null_probe_rows_;  // LEFT: NULL-keyed preserved rows (never joinable)
  idx_t build_count_{0};                              // summed at the first Finalize, once the build tasks are done
};

struct GraceLocalSinkState : LocalSinkState {
  std::unique_ptr<ExpressionExecutor> build_exec_;
  std::unique_ptr<ExpressionExecutor> probe_exec_;
  std::vector<LogicalType> build_key_types_;
  std::vector<LogicalType> probe_key_types_;
  /** Over the partitions of the side being sunk (a local state serves one pipeline, so one side). */
  std::unique_ptr<PartitionWriter> writer_;
};

auto PhysicalGraceHashJoin::GetGlobalSinkState(ClientContext &context) const -> std::unique_ptr<GlobalSinkState> {
  auto gs = std::make_unique<GraceGlobalSinkState>();
  EnsurePartitions(gs->build_parts_, context.bpm_, build_schema_);
  EnsurePartitions(gs->probe_parts_, context.bpm_, probe_schema_);
  if (IsLeftJoin()) {
    gs->null_probe_rows_ = std::make_unique<SpillCollection>(context.bpm_, probe_schema_);
  }
  return gs;
}

auto PhysicalGraceHashJoin::GetLocalSinkState(ExecutionContext & /*context*/) const -> std::unique_ptr<LocalSinkState> {
  auto ls = std::make_unique<GraceLocalSinkState>();
  ls->build_exec_ = std::make_unique<ExpressionExecutor>();
  BuildKeyExec(BuildKeys(), *ls->build_exec_, ls->build_key_types_);
  ls->probe_exec_ = std::make_unique<ExpressionExecutor>();
  BuildKeyExec(ProbeKeys(), *ls->probe_exec_, ls->probe_key_types_);
  return ls;
}

/** @brief Turn an input chunk of one side into the chunk to spill: its evaluated keys, then its live columns. */
static void MakeSpillChunk(DataChunk &input, ExpressionExecutor &key_exec, const std::vector<LogicalType> &key_types,
                           const std::vector<idx_t> &live, const Schema &spill_schema, DataChunk &spilled) {
  DataChunk keys;
  keys.InitializeEmpty(key_types);
  key_exec.Execute(input, keys);
  spilled.InitializeEmpty(spill_schema.GetTypes());
  for (idx_t k = 0; k < key_types.size(); k++) {
    spilled.data_[k].Reference(keys.data_[k]);
  }
  for (idx_t c = 0; c < live.size(); c++) {
    spilled.data_[key_types.size() + c].Reference(input.data_[live[c]]);
  }
  spilled.SetCardinality(input.GetSize());
}

auto PhysicalGraceHashJoin::Sink(ExecutionContext &context, DataChunk &input, GlobalSinkState &gstate,
                                 LocalSinkState &lstate) const -> SinkResultType {
  auto &gs = static_cast<GraceGlobalSinkState &>(gstate);
  auto &ls = static_cast<GraceLocalSinkState &>(lstate);

  const bool is_build = gs.phase_ == GraceGlobalSinkState::Phase::PARTITION_BUILD;
  if (ls.writer_ == nullptr) {
    ls.writer_ = std::make_unique<PartitionWriter>(is_build ? gs.build_parts_ : gs.probe_parts_,
                                                   WriteBufferBytes(context.client_));
  }
  DataChunk spilled;
  if (is_build) {
    // A NULL build key can never equi-match: dropped for good.
    MakeSpillChunk(input, *ls.build_exec_, ls.build_key_types_, live_build_columns_, *build_schema_, spilled);
    AppendPartitioned(spilled, ls.build_key_types_, 0, /*filter_null_keys=*/true, *ls.writer_);
  } else {
    // A NULL probe key never joins either — but a LEFT join must still preserve the row, so it is
    // diverted to the dedicated spill and emitted NULL-padded by the source.
    MakeSpillChunk(input, *ls.probe_exec_, ls.probe_key_types_, live_probe_columns_, *probe_schema_, spilled);
    AppendPartitioned(spilled, ls.probe_key_types_, 0, /*filter_null_keys=*/true, *ls.writer_,
                      gs.null_probe_rows_.get());
  }
  return SinkResultType::NEED_MORE_INPUT;
}

void PhysicalGraceHashJoin::Combine(ExecutionContext & /*context*/, GlobalSinkState & /*gstate*/,
                                    LocalSinkState &lstate) const {
  // The sink tasks route their rows straight into the shared partitions (SpillCollection::Append is
  // concurrency-safe); only what is still buffered is left to do.
  auto &ls = static_cast<GraceLocalSinkState &>(lstate);
  if (ls.writer_ != nullptr) {
    ls.writer_->Flush();
    ls.writer_.reset();
  }
}

auto PhysicalGraceHashJoin::Finalize(ClientContext & /*context*/, GlobalSinkState &gstate, idx_t /*stage*/,
                                     idx_t /*task_idx*/, idx_t /*task_count*/) const -> SinkFinalizeType {
  auto &gs = static_cast<GraceGlobalSinkState &>(gstate);
  if (gs.phase_ == GraceGlobalSinkState::Phase::PARTITION_BUILD) {
    gs.phase_ = GraceGlobalSinkState::Phase::PARTITION_PROBE;
    for (const auto &part : gs.build_parts_) {
      gs.build_count_ += part->Count();
    }
    // INNER against an empty build produces nothing: suppress the dependents' sources — the probe is
    // never even scanned. (A LEFT join still preserves every probe row, so it must keep going.)
    if (join_type_ == JoinType::INNER && gs.build_count_ == 0) {
      return SinkFinalizeType::NO_OUTPUT_POSSIBLE;
    }
    return SinkFinalizeType::READY;
  }
  gs.phase_ = GraceGlobalSinkState::Phase::DONE;
  return SinkFinalizeType::READY;
}

// --------------------------------------------------------------------------------------------------
// Source: join the partition pairs, one resident build table at a time.
// --------------------------------------------------------------------------------------------------

/** @brief One unit of join work: a build partition and the probe partition with the same hash bits. */
struct PartitionPair {
  SpillCollection *build_{nullptr};  // may be null/empty
  SpillCollection *probe_{nullptr};  // never null (empty probes are not enqueued)
  idx_t depth_{0};
};

/**
 * @brief The shared join-phase state: a work queue of partition pairs claimed by parallel tasks.
 *
 * Pairs are fully independent (hash partitioning puts a key's rows in exactly one pair), so each
 * task joins its claimed pair end to end without touching another task's state. The one mutex only
 * guards claiming work, publishing recursion sub-pairs, and the one-time seeding.
 */
struct GraceGlobalSourceState : GlobalSourceState {
  GraceGlobalSinkState *sink_{nullptr};
  BufferPoolManager *bpm_{nullptr};
  idx_t total_budget_rows_{0};  // the whole query's resident-row allowance
  idx_t write_buffer_bytes_{0};  // see WriteBufferBytes
  idx_t budget_rows_{0};         // one task's share (set at seeding: total / concurrent tasks)

  // Read-only after GetGlobalSourceState — shared by every task without locking.
  std::vector<LogicalType> build_key_types_;
  std::vector<LogicalType> probe_key_types_;
  std::vector<LogicalType> build_types_;  // of a spilled build row: keys, then live columns
  std::vector<LogicalType> probe_types_;  // of a spilled probe row
  OutputLayout out_;

  std::mutex mu_;                    // guards everything below
  bool seeded_{false};               // the work list is seeded on the FIRST GetData call: the source state is
                                     // created at executor initialization, before the sink pipelines have run
  bool null_rows_claimed_{false};    // LEFT: one task drains the NULL spill
  std::vector<PartitionPair> work_;  // pairs still to join (LIFO)
  std::vector<std::unique_ptr<SpillCollection>> sub_spills_;  // owns every recursion sub-partition
  idx_t task_count_{1};                                       // recorded by MaxThreads for the budget split

  auto MaxThreads() -> idx_t override {
    // Called when this pipeline's tasks are created — after both partitioning pipelines finalized,
    // so the fan-out can be sized from the actual work: one task per non-empty probe partition
    // (plus one for the LEFT NULL spill). Extra tasks beyond the scheduler's workers just queue.
    idx_t pairs = 0;
    for (const auto &part : sink_->probe_parts_) {
      if (part != nullptr && part->Count() > 0) {
        pairs++;
      }
    }
    if (sink_->null_probe_rows_ != nullptr) {
      pairs++;
    }
    task_count_ = std::max<idx_t>(1, pairs);
    return task_count_;
  }
};

/** @brief One task's private join state: the pair it is draining and its staged output. */
struct GraceLocalSourceState : LocalSourceState {
  // The claimed pair: its resident build table (HT mode) or its build spill (NLJ mode), and a
  // streaming scan over its probe partition.
  bool pair_open_{false};
  bool pair_is_nlj_{false};
  std::unique_ptr<PRLHashTable> ht_;
  SpillCollection *nlj_build_{nullptr};
  SpillCollection *pair_probe_{nullptr};  // freed eagerly once this pair is drained
  std::unique_ptr<TableScan> probe_scan_;

  // LEFT: set on the one task that claimed the NULL-keyed preserved rows.
  std::unique_ptr<TableScan> null_scan_;

  std::unique_ptr<JoinResidual> residual_;  // null without a residual condition

  // The probe chunk being joined. Every step stages at most a vector of its pairs, so memory does not
  // depend on how many rows share a key.
  bool probing_{false};
  std::unique_ptr<DataChunk> probe_chunk_;
  std::unique_ptr<DataChunk> probe_keys_;
  std::vector<uint8_t> matched_;  // LEFT: which of its rows matched anything
  PRLHashTable::ProbeState probe_state_;
  std::vector<data_ptr_t> pair_addrs_ = std::vector<data_ptr_t>(STANDARD_VECTOR_SIZE);
  std::vector<sel_t> pair_rows_ = std::vector<sel_t>(STANDARD_VECTOR_SIZE);

  // NLJ mode: the table over that probe chunk, and the build chunk being streamed through it.
  std::unique_ptr<PRLHashTable> nlj_ht_;
  std::unique_ptr<TableScan> nlj_scan_;
  bool nlj_probing_{false};
  std::unique_ptr<DataChunk> nlj_chunk_;
  std::unique_ptr<DataChunk> nlj_keys_;
  std::vector<sel_t> nlj_probe_rows_ = std::vector<sel_t>(STANDARD_VECTOR_SIZE);

  // The staged output of the current step, emitted one chunk per GetData call.
  ChunkCollection staging_;
  idx_t staging_cursor_{0};
};

/** @brief Load one build partition into a fresh resident table, whose rows are laid out like the spilled ones. */
static auto LoadBuildTable(const GraceGlobalSourceState &src, SpillCollection *spill) -> std::unique_ptr<PRLHashTable> {
  const idx_t count = spill != nullptr ? spill->Count() : 0;
  auto ht = std::make_unique<PRLHashTable>(src.build_types_, src.build_key_types_.size(),
                                           /*null_equal_keys=*/false, count * 2);
  if (spill == nullptr || count == 0) {
    return ht;  // an empty table: every probe row of this pair misses (the LEFT empty-build case)
  }
  auto scan = spill->MakeScan();
  DataChunk chunk;
  chunk.Initialize(src.build_types_);
  SelectionVector identity;
  while (scan->Next(chunk)) {
    Vector h{LogicalType{LogicalTypeId::UBIGINT}, chunk.GetSize()};
    KeysOf(chunk, src.build_key_types_).Hash(h);
    ht->AppendUnbuilt(h, chunk, identity, chunk.GetSize());
    chunk.Reset();
  }
  ht->BuildDirectory();  // one sized-once pass over the whole partition
  return ht;
}

/** @brief LEFT: note which probe rows matched. */
static void MarkRows(const OutputLayout &out, const std::vector<sel_t> &rows, idx_t n, std::vector<uint8_t> &matched) {
  for (idx_t i = 0; out.left_ && i < n; i++) {
    matched[rows[i]] = 1;
  }
}

/**
 * @brief HT mode: look the claimed probe chunk up in the resident build table.
 *
 * NLJ mode (hot key): flip the roles. Index this chunk's probe rows (keyed on the probe keys, payload =
 * the probe row number), for the oversized build partition to be streamed through — memory stays bounded
 * by one chunk plus the tiny table.
 */
static void StartProbeChunk(const GraceGlobalSourceState &src, GraceLocalSourceState &ls, const OutputLayout &out) {
  const idx_t count = ls.probe_chunk_->GetSize();
  ls.probing_ = true;
  ls.matched_.assign(out.left_ ? count : 0, 0);
  ls.probe_keys_ = std::make_unique<DataChunk>(KeysOf(*ls.probe_chunk_, src.probe_key_types_));
  auto &keys = *ls.probe_keys_;
  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, count};
  keys.Hash(hashes);
  SelectionVector identity;
  if (!ls.pair_is_nlj_) {
    ls.ht_->BeginProbe(ls.probe_state_, hashes, keys, identity, count);
    return;
  }

  auto probe_types = src.probe_key_types_;
  probe_types.emplace_back(LogicalTypeId::BIGINT);  // the probe row number
  ls.nlj_ht_ =
      std::make_unique<PRLHashTable>(probe_types, src.probe_key_types_.size(), /*null_equal_keys=*/false, count * 2);
  DataChunk full;
  full.InitializeEmpty(probe_types);
  for (idx_t c = 0; c < src.probe_key_types_.size(); c++) {
    full.data_[c].Reference(keys.data_[c]);
  }
  Vector row_numbers{LogicalType{LogicalTypeId::BIGINT}, count};
  auto rn = FlatVector::GetData<int64_t>(row_numbers);
  for (idx_t i = 0; i < count; i++) {
    rn[i] = static_cast<int64_t>(i);
  }
  full.data_[src.probe_key_types_.size()].Reference(row_numbers);
  full.SetCardinality(count);
  ls.nlj_ht_->Append(hashes, full, identity, count);

  ls.nlj_scan_ = ls.nlj_build_->MakeScan();
  ls.nlj_chunk_ = std::make_unique<DataChunk>();
  ls.nlj_chunk_->Initialize(src.build_types_);
  ls.nlj_probing_ = false;
}

/** @brief HT mode: stage the next batch of pairs of the current probe chunk; false if there is none left. */
static auto StageNextHashed(GraceLocalSourceState &ls, const OutputLayout &out) -> bool {
  idx_t n = ls.ht_->NextMatches(ls.probe_state_, *ls.probe_keys_, ls.pair_addrs_.data(), ls.pair_rows_.data());
  if (n == 0) {
    return false;
  }
  if (ls.residual_ != nullptr) {
    n = ls.residual_->FilterPairs(ls.ht_->GetLayout(), *ls.probe_chunk_, ls.pair_addrs_.data(), ls.pair_rows_.data(),
                                  n);
  }
  MarkRows(out, ls.pair_rows_, n, ls.matched_);
  if (n > 0) {
    SelectionVector probe_sel(ls.pair_rows_.data());
    StageMatches(out, *ls.probe_chunk_, probe_sel, *ls.ht_, ls.pair_addrs_, n, ls.staging_);
  }
  return true;
}

/** @brief NLJ mode: the same, moving on to the next build chunk when the current one is done. */
static auto StageNextNestedLoop(const GraceGlobalSourceState &src, GraceLocalSourceState &ls, const OutputLayout &out)
    -> bool {
  auto &chunk = *ls.nlj_chunk_;
  if (!ls.nlj_probing_) {
    chunk.Reset();
    if (!ls.nlj_scan_->Next(chunk)) {
      ls.nlj_keys_.reset();
      ls.nlj_chunk_.reset();
      ls.nlj_scan_.reset();
      return false;
    }
    ls.nlj_keys_ = std::make_unique<DataChunk>(KeysOf(chunk, src.build_key_types_));
    Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, chunk.GetSize()};
    ls.nlj_keys_->Hash(hashes);
    SelectionVector identity;
    ls.nlj_ht_->BeginProbe(ls.probe_state_, hashes, *ls.nlj_keys_, identity, chunk.GetSize());
    ls.nlj_probing_ = true;
  }

  // The matching build row within the streamed chunk, and the table row holding the probe row number.
  auto &build_rows = ls.pair_rows_;
  auto &probe_rows = ls.nlj_probe_rows_;
  idx_t n = ls.nlj_ht_->NextMatches(ls.probe_state_, *ls.nlj_keys_, ls.pair_addrs_.data(), build_rows.data());
  if (n == 0) {
    ls.nlj_probing_ = false;
    return true;
  }
  const idx_t row_no_offset = ls.nlj_ht_->GetLayout().GetOffsets().back();
  for (idx_t j = 0; j < n; j++) {
    probe_rows[j] = static_cast<sel_t>(Load<int64_t>(ls.pair_addrs_[j] + row_no_offset));
  }
  if (ls.residual_ != nullptr) {
    n = ls.residual_->FilterPairs(chunk, *ls.probe_chunk_, build_rows.data(), probe_rows.data(), n);
  }
  MarkRows(out, probe_rows, n, ls.matched_);
  if (n > 0) {
    DataChunk stage;
    stage.InitializeEmpty(out.types_);
    SelectionVector build_sel(build_rows.data());
    SelectionVector probe_sel(probe_rows.data());
    SliceLiveColumns(chunk, out.key_count_, build_sel, n, stage, 0, out.build_cols_);
    SliceLiveColumns(*ls.probe_chunk_, out.key_count_, probe_sel, n, stage, out.build_cols_, out.probe_cols_);
    stage.SetCardinality(n);
    ls.staging_.Append(stage);
  }
  return true;
}

/**
 * @brief Open a claimed partition pair: make it resident (HT), mark it NLJ, or split it into 64
 * sub-pairs with the next hash bits (in which case nothing opens and the caller claims again).
 *
 * The splitting work (scans, spill writes) runs OUTSIDE the queue mutex — only publishing the
 * finished sub-pairs takes it, which is also the happens-before edge that lets another task safely
 * read spills this task just wrote.
 */
static void OpenPair(GraceGlobalSourceState &src, GraceLocalSourceState &ls, const PartitionPair &pair) {
  const idx_t build_count = pair.build_ != nullptr ? pair.build_->Count() : 0;
  if (build_count <= src.budget_rows_) {
    ls.ht_ = LoadBuildTable(src, pair.build_);
    ls.pair_is_nlj_ = false;
    if (pair.build_ != nullptr) {
      pair.build_->Free();  // fully copied into the resident table — the spill is dead
    }
  } else if (pair.depth_ < GH_MAX_RECURSION) {
    // Re-partition the BUILD side with the next 6 bits; if that fails to shrink it (a single hot key
    // never splits), nested-loop the original pair instead of re-scanning it again and again.
    std::vector<std::unique_ptr<SpillCollection>> sub_build;
    for (idx_t p = 0; p < GH_PARTITION_COUNT; p++) {
      sub_build.push_back(std::make_unique<SpillCollection>(src.bpm_, pair.build_->GetSchema()));
    }
    PartitionWriter build_writer(sub_build, src.write_buffer_bytes_);
    auto scan = pair.build_->MakeScan();
    DataChunk chunk;
    chunk.Initialize(src.build_types_);
    while (scan->Next(chunk)) {
      AppendPartitioned(chunk, src.build_key_types_, pair.depth_ + 1, /*filter_null_keys=*/false, build_writer);
      chunk.Reset();
    }
    build_writer.Flush();
    idx_t max_sub = 0;
    for (const auto &sub : sub_build) {
      max_sub = std::max(max_sub, sub->Count());
    }
    if (max_sub < build_count) {
      // The split worked: re-partition the probe side the same way and publish the sub-pairs.
      std::vector<std::unique_ptr<SpillCollection>> sub_probe;
      for (idx_t p = 0; p < GH_PARTITION_COUNT; p++) {
        sub_probe.push_back(std::make_unique<SpillCollection>(src.bpm_, pair.probe_->GetSchema()));
      }
      PartitionWriter probe_writer(sub_probe, src.write_buffer_bytes_);
      auto probe_scan = pair.probe_->MakeScan();
      DataChunk pchunk;
      pchunk.Initialize(src.probe_types_);
      while (probe_scan->Next(pchunk)) {
        AppendPartitioned(pchunk, src.probe_key_types_, pair.depth_ + 1, /*filter_null_keys=*/false, probe_writer);
        pchunk.Reset();
      }
      probe_writer.Flush();
      {
        std::lock_guard lock(src.mu_);
        for (idx_t p = 0; p < GH_PARTITION_COUNT; p++) {
          if (sub_probe[p]->Count() == 0) {
            continue;  // no probe rows -> no output, INNER or LEFT alike
          }
          src.work_.push_back(PartitionPair{sub_build[p].get(), sub_probe[p].get(), pair.depth_ + 1});
          src.sub_spills_.push_back(std::move(sub_build[p]));
          src.sub_spills_.push_back(std::move(sub_probe[p]));
        }
      }
      // The parent pair's rows now live in the sub-pairs (and the sub-spills that were not enqueued
      // free themselves when the local vectors die): reclaim the parent's pages eagerly.
      pair.build_->Free();
      pair.probe_->Free();
      return;  // nothing opened; the caller claims the next pair
    }
    ls.nlj_build_ = pair.build_;
    ls.pair_is_nlj_ = true;
  } else {
    ls.nlj_build_ = pair.build_;
    ls.pair_is_nlj_ = true;
  }
  ls.probe_scan_ = pair.probe_->MakeScan();
  ls.pair_probe_ = pair.probe_;
  ls.pair_open_ = true;
}

// --- the GetData state machine, one step per function --------------------------------------------

/** @brief Emit the next staged chunk into `output`, if any is pending. */
static auto EmitStaged(const OutputLayout &out, GraceLocalSourceState &ls, DataChunk &output) -> bool {
  if (ls.staging_cursor_ < ls.staging_.ChunkCount()) {
    // By reference: the staging lives until the next call, by when the pipeline is done with the chunk.
    auto &chunk = ls.staging_.GetChunk(ls.staging_cursor_++);
    for (idx_t c = 0; c < out.slots_.size(); c++) {
      output.data_[out.slots_[c]].Reference(chunk.data_[c]);
    }
    for (const auto c : out.dead_) {
      output.data_[c].Reference(Value::Null(output.data_[c].GetLogicalType()));
    }
    output.SetCardinality(chunk.GetSize());
    return true;
  }
  ls.staging_.Reset();
  ls.staging_cursor_ = 0;
  return false;
}

/** @brief LEFT: stage the next chunk of the claimed NULL-keyed spill (freed once drained). */
static auto DrainNullRows(GraceGlobalSinkState &gs, GraceGlobalSourceState &src, GraceLocalSourceState &ls,
                          const OutputLayout &out) -> bool {
  if (ls.null_scan_ == nullptr) {
    return false;
  }
  DataChunk chunk;
  chunk.Initialize(src.probe_types_);
  if (ls.null_scan_->Next(chunk)) {
    StageNullPadded(out, chunk, nullptr, ls.staging_);
    return true;
  }
  ls.null_scan_.reset();  // close the scan BEFORE freeing the pages it pinned
  gs.null_probe_rows_->Free();
  return true;
}

/** @brief Advance the claimed pair by one batch of output; close it (and free its spills) when drained. */
static auto AdvancePair(const GraceGlobalSourceState &src, GraceLocalSourceState &ls, const OutputLayout &out) -> bool {
  if (!ls.pair_open_) {
    return false;
  }
  if (ls.probing_) {
    if (!(ls.pair_is_nlj_ ? StageNextNestedLoop(src, ls, out) : StageNextHashed(ls, out))) {
      if (out.left_) {
        StageNullPadded(out, *ls.probe_chunk_, &ls.matched_, ls.staging_);
      }
      ls.probing_ = false;
    }
    return true;
  }
  ls.probe_chunk_ = std::make_unique<DataChunk>();
  ls.probe_chunk_->Initialize(src.probe_types_);
  if (ls.probe_scan_->Next(*ls.probe_chunk_)) {
    StartProbeChunk(src, ls, out);
    return true;
  }
  ls.probe_keys_.reset();
  ls.probe_chunk_.reset();
  ls.nlj_ht_.reset();
  // This pair is drained: its spills are dead — return their pages to the pool right now.
  ls.pair_open_ = false;
  ls.ht_.reset();
  ls.probe_scan_.reset();  // close the scan BEFORE freeing the pages it pinned
  ls.pair_probe_->Free();
  ls.pair_probe_ = nullptr;
  if (ls.nlj_build_ != nullptr) {
    ls.nlj_build_->Free();  // the HT case freed its build spill at load time already
    ls.nlj_build_ = nullptr;
  }
  return true;
}

/** What the shared queue handed this task: the NULL-rows spill, a partition pair, or nothing left. */
enum class Claim { NULL_ROWS, PAIR, NOTHING };

/**
 * @brief Claim the next unit of work under the queue mutex — the only step tasks share.
 *
 * Seeds the work list on first entry (deferred to here: the partitions only exist once both sink
 * pipelines have finished, which is guaranteed before the first GetData). A pair with no probe rows
 * produces nothing, INNER or LEFT alike; a pair with probe rows but no build side still matters to
 * LEFT (all its rows NULL-pad). The resident budget is shared by the tasks that hold a build table at
 * the same time: no more than there are workers, however many tasks are queued. (Dividing by all 64
 * tasks made partitions that easily fit be split and spilled again.)
 */
static auto ClaimWork(const ClientContext &client, GraceGlobalSinkState &gs, GraceGlobalSourceState &src,
                      GraceLocalSourceState &ls, bool left, PartitionPair &pair) -> Claim {
  std::lock_guard lock(src.mu_);
  if (!src.seeded_) {
    src.seeded_ = true;
    src.write_buffer_bytes_ = WriteBufferBytes(client);
    const idx_t concurrent = std::max<idx_t>(1, std::min(src.task_count_, client.config_.max_threads_));
    src.budget_rows_ = std::max<idx_t>(STANDARD_VECTOR_SIZE, src.total_budget_rows_ / concurrent);
    for (idx_t p = 0; p < GH_PARTITION_COUNT; p++) {
      SpillCollection *probe = p < gs.probe_parts_.size() ? gs.probe_parts_[p].get() : nullptr;
      if (probe == nullptr || probe->Count() == 0) {
        continue;
      }
      SpillCollection *build = p < gs.build_parts_.size() ? gs.build_parts_[p].get() : nullptr;
      src.work_.push_back(PartitionPair{build, probe, 0});
    }
  }
  if (left && !src.null_rows_claimed_ && gs.null_probe_rows_ != nullptr) {
    src.null_rows_claimed_ = true;
    ls.null_scan_ = gs.null_probe_rows_->MakeScan();
    return Claim::NULL_ROWS;
  }
  if (src.work_.empty()) {
    return Claim::NOTHING;
  }
  pair = src.work_.back();
  src.work_.pop_back();
  return Claim::PAIR;
}

auto PhysicalGraceHashJoin::GetGlobalSourceState(ClientContext &context, GlobalSinkState *own_sink_state) const
    -> std::unique_ptr<GlobalSourceState> {
  auto src = std::make_unique<GraceGlobalSourceState>();
  src->sink_ = static_cast<GraceGlobalSinkState *>(own_sink_state);
  src->bpm_ = context.bpm_;
  src->build_types_ = build_schema_->GetTypes();
  src->probe_types_ = probe_schema_->GetTypes();
  const auto key_count = static_cast<std::ptrdiff_t>(BuildKeys().size());
  src->build_key_types_.assign(src->build_types_.begin(), src->build_types_.begin() + key_count);
  src->probe_key_types_.assign(src->probe_types_.begin(), src->probe_types_.begin() + key_count);

  // The output is `left ++ right`: INNER builds on the left input, LEFT on the right one.
  auto &out = src->out_;
  out.left_ = IsLeftJoin();
  out.key_count_ = BuildKeys().size();
  out.build_cols_ = live_build_columns_.size();
  out.probe_cols_ = live_probe_columns_.size();
  out.types_.assign(src->build_types_.begin() + key_count, src->build_types_.end());
  out.types_.insert(out.types_.end(), src->probe_types_.begin() + key_count, src->probe_types_.end());
  for (const auto c : live_build_columns_) {
    out.slots_.push_back(c + (IsLeftJoin() ? left_column_count_ : 0));
  }
  for (const auto c : live_probe_columns_) {
    out.slots_.push_back(c + (IsLeftJoin() ? 0 : left_column_count_));
  }
  for (idx_t c = 0; c < output_schema_->GetColumnCount(); c++) {
    if (std::find(out.slots_.begin(), out.slots_.end(), c) == out.slots_.end()) {
      out.dead_.push_back(c);
    }
  }
  // Plan-time width, so no data to measure: the inline stride per column, plus an assumed average
  // out-of-line payload for variable-size types (strings, lists), plus 16 bytes of row bookkeeping.
  idx_t row_bytes = 16;
  for (const auto &type : src->build_types_) {
    const auto ptype = type.GetPhysicalType();
    row_bytes += LogicalType::SizeOf(ptype) + (LogicalType::IsConstantSize(ptype) ? 0 : 32);
  }
  src->total_budget_rows_ = std::max<idx_t>(STANDARD_VECTOR_SIZE, context.mem_.Budget() / row_bytes);
  src->budget_rows_ = src->total_budget_rows_;
  return src;
}

auto PhysicalGraceHashJoin::GetLocalSourceState(ExecutionContext & /*context*/, GlobalSourceState & /*gstate*/) const
    -> std::unique_ptr<LocalSourceState> {
  auto ls = std::make_unique<GraceLocalSourceState>();
  if (residual_ != nullptr) {
    // Both sides are spilled as their keys, then their live columns.
    const auto slot_in = [this](const std::vector<idx_t> &live) {
      return [this, &live](idx_t col) {
        const auto it = std::find(live.begin(), live.end(), col);
        BUMBLEBEE_ENSURE(it != live.end(), "a join's residual condition reads a column it dropped");
        return BuildKeys().size() + static_cast<idx_t>(it - live.begin());
      };
    };
    ls->residual_ = std::make_unique<JoinResidual>(*residual_, /*build_is_left=*/BuildChildIdx() == 0,
                                                   slot_in(live_build_columns_), slot_in(live_probe_columns_));
  }
  return ls;
}

auto PhysicalGraceHashJoin::GetData(ExecutionContext &context, DataChunk &output, GlobalSourceState &gstate,
                                    LocalSourceState &lstate) const -> SourceResultType {
  auto &src = static_cast<GraceGlobalSourceState &>(gstate);
  auto &ls = static_cast<GraceLocalSourceState &>(lstate);
  auto &gs = *src.sink_;
  const auto &out = src.out_;

  // Each step is task-local except ClaimWork; a step that made progress loops back to the top so
  // its staged rows go out one chunk per call (the re-entrancy protocol).
  while (true) {
    if (EmitStaged(out, ls, output)) {
      return SourceResultType::HAVE_MORE_OUTPUT;
    }
    if (DrainNullRows(gs, src, ls, out)) {
      continue;
    }
    if (AdvancePair(src, ls, out)) {
      continue;
    }
    PartitionPair pair;
    switch (ClaimWork(context.client_, gs, src, ls, out.left_, pair)) {
      case Claim::NULL_ROWS:
        continue;
      case Claim::PAIR:
        // Open outside the lock (a split publishes sub-pairs and loops back to claim again).
        OpenPair(src, ls, pair);
        continue;
      case Claim::NOTHING:
        // A task still splitting a pair will consume its own sub-pairs, so finishing early here
        // never loses work — it only retires this task.
        output.SetCardinality(0);
        return SourceResultType::FINISHED;
    }
  }
}

void PhysicalGraceHashJoin::BuildPipelines(Pipeline &current, PipelineBuilder &builder) const {
  // Three pipelines: partition the build, then partition the probe (same sink — the phase, flipped by
  // the first Finalize, tells the sides apart), then this operator as the SOURCE of the join output.
  current.source_ = this;
  auto &build = builder.CreateChildPipeline(current, *this);
  children_[BuildChildIdx()]->BuildPipelines(build, builder);
  auto &probe = builder.CreateChildPipeline(current, *this);
  children_[ProbeChildIdx()]->BuildPipelines(probe, builder);
  PipelineBuilder::AddDependency(probe, build);  // phase order: the build pass runs first
}

}  // namespace bumblebee
