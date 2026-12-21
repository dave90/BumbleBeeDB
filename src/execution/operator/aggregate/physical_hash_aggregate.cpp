//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_hash_aggregate.cpp
//
// Identification: src/execution/operator/aggregate/physical_hash_aggregate.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/aggregate/physical_hash_aggregate.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>  // NOLINT
#include <utility>
#include <vector>

#include "common/helper.h"
#include "execution/aggregate/aggregate_semantics.h"
#include "execution/aggregate/aggregate_update_kernels.h"
#include "execution/expression_executor.h"
#include "execution/prl_hash_table.h"
#include "storage/row/row_operations.h"
#include "parallel/pipeline.h"
#include "parallel/pipeline_builder.h"
#include "type/string_heap.h"
#include "type/value.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

/**
 * How many hash partitions the merge boundary uses. Each sink task writes its group rows into these
 * partitions as it creates them; Combine publishes them (one small mutex per partition), and each
 * source task then builds and emits whole partitions independently: the merge of a high-cardinality
 * GROUP BY parallelizes instead of serializing behind one mutex. 256 keeps one partition's final
 * table near cache size on ~100M-group aggregates (32 measured ~1.3x slower merges there). A power
 * of two; kPartitionShift must match.
 */
constexpr idx_t kMergePartitions = 256;

/**
 * Rows a source task gathers (by claiming consecutive partitions) before it builds a table: with
 * 256 partitions a small aggregate would otherwise pay 256 tiny merge tables and output chunks.
 */
constexpr idx_t kMinMergeRowsPerTask = idx_t{1} << 15;

/**
 * Default directory slot cap of a sink task's table (16-byte slots: 2 MiB) — small enough to stay
 * cache-resident. See PRLHashTable::CapDirectory; `agg_sink_directory_cap_` overrides it (tests).
 */
constexpr idx_t kSinkDirectoryCap = idx_t{1} << 17;

/** The partition of a group hash. The TOP bits: the table directory indexes with the low bits, so
 * partition and bucket choice stay independent. */
constexpr idx_t kPartitionShift = 56;  // 64 - log2(kMergePartitions)
static_assert((kMergePartitions << kPartitionShift) == 0, "the partition bits are the hash's top bits");
static auto PartitionOf(hash_t hash) -> idx_t {
  return static_cast<idx_t>(hash >> kPartitionShift) & (kMergePartitions - 1);
}

// Column addressing for the group-table row and for every chunk shaped like it (the transport and
// merge chunks): the group-by columns come first, then a (count, value) PAIR per aggregate.
//
// Spelling `num_groups + 2 * a` and `num_groups + 2 * a + 1` at each of the ~17 use sites is how a
// count slot ends up read as a value slot, so the convention is named here instead.

/** @return The column holding aggregate `a`'s running count. */
static constexpr auto CountColumnOf(idx_t num_groups, idx_t a) -> idx_t { return num_groups + 2 * a; }

/** @return The column holding aggregate `a`'s running value (or its off-row string index). */
static constexpr auto ValueColumnOf(idx_t num_groups, idx_t a) -> idx_t { return num_groups + 2 * a + 1; }

/** @return True when aggregate `a` is MIN/MAX over a VARCHAR — the string extreme needs off-row state. */
static auto IsStringMinMax(AggregationType type, const LogicalType &out_type) -> bool {
  return IsExtremeAgg(type) && out_type.GetPhysicalType() == PhysicalType::STRING;
}

/** @brief Per-aggregate flag: is this a string MIN/MAX (1) or a numeric aggregate (0)? */
static auto StringMinMaxFlags(const std::vector<AggregationType> &agg_types, const Schema &schema, idx_t num_groups)
    -> std::vector<char> {
  std::vector<char> flags(agg_types.size(), 0);
  for (idx_t a = 0; a < agg_types.size(); a++) {
    flags[a] = IsStringMinMax(agg_types[a], schema.GetColumn(num_groups + a).GetType()) ? 1 : 0;
  }
  return flags;
}

/**
 * @brief The physical type of each aggregate's in-row value slot.
 *
 * A numeric aggregate accumulates a DOUBLE in place. A string MIN/MAX cannot store a growable
 * payload inside the fixed-width row, so its slot holds a BIGINT: a 1-based index (0 = "no value
 * yet") into the table's off-row `str_vals_`, whose bytes live in the table's own `StringHeap`.
 */
static auto RowValueTypes(const std::vector<char> &str_flags) -> std::vector<LogicalType> {
  std::vector<LogicalType> types;
  types.reserve(str_flags.size());
  for (const char is_str : str_flags) {
    types.emplace_back(is_str ? LogicalTypeId::BIGINT : LogicalTypeId::DOUBLE);
  }
  return types;
}

/**
 * @brief The physical type of each aggregate's value column when the state is TRANSPORTED between
 * tasks (Combine → merge buffers): VARCHAR for a string MIN/MAX (the extreme rides across as a real
 * string, re-homed into the buffer's heap), DOUBLE otherwise.
 */
static auto TransportValueTypes(const std::vector<char> &str_flags, const Schema &schema, idx_t num_groups)
    -> std::vector<LogicalType> {
  std::vector<LogicalType> types;
  types.reserve(str_flags.size());
  for (idx_t a = 0; a < str_flags.size(); a++) {
    types.emplace_back(str_flags[a] ? schema.GetColumn(num_groups + a).GetType() : LogicalType(LogicalTypeId::DOUBLE));
  }
  return types;
}

/**
 * @brief The group-table layout: the group-by columns (the key), then per aggregate a BIGINT count
 * and a value slot (`val_types[a]`) — the accumulator state lives INSIDE the row, next to its key.
 * One row = one group = one contiguous blob; no per-group heap allocations to chase (except a
 * string MIN/MAX, whose extreme lives off-row via the index slot). COUNT uses only the count; SUM
 * accumulates in the value; MIN/MAX keep the extreme in the value, where "state initialized" is
 * simply count > 0 (every non-NULL update bumps the count).
 */
static auto GroupTableTypes(const std::vector<LogicalType> &group_types, const std::vector<LogicalType> &val_types)
    -> std::vector<LogicalType> {
  auto types = group_types;
  for (const auto &val_type : val_types) {
    types.emplace_back(LogicalTypeId::BIGINT);
    types.emplace_back(val_type);
  }
  return types;
}

/**
 * @brief One aggregation table: the group rows with embedded state, plus the layout offsets of each
 * aggregate's count/value slot. Used both for a sink task's local table and for a source task's
 * per-partition final table.
 *
 * String MIN/MAX aggregates keep their running extreme OFF the row: the row slot holds a 1-based
 * index into `str_vals_` (0 = unset), and the extreme's bytes are owned by `str_heap_`. Because the
 * table owns both, every group row referencing them stays valid for the table's whole lifetime.
 */
struct GroupedAggState {
  GroupedAggState(const std::vector<LogicalType> &group_types, const std::vector<AggregationType> &agg_types,
                  std::vector<char> str_flags, const std::vector<LogicalType> &row_val_types,
                  idx_t initial_capacity = PRLHashTable::INITIAL_CAPACITY)
      : ht_(GroupTableTypes(group_types, row_val_types), group_types.size(), /*null_equal_keys=*/true,
            initial_capacity),
        num_groups_(group_types.size()),
        agg_types_(agg_types),
        str_flags_(std::move(str_flags)) {
    const auto &offsets = ht_.GetLayout().GetOffsets();
    cnt_offs_.reserve(agg_types.size());
    val_offs_.reserve(agg_types.size());
    for (idx_t a = 0; a < agg_types.size(); a++) {
      cnt_offs_.push_back(offsets[CountColumn(a)]);
      val_offs_.push_back(offsets[ValueColumn(a)]);
    }
  }

  /** @return The column holding aggregate `a`'s count, in this table's row layout. */
  [[nodiscard]] auto CountColumn(idx_t a) const -> idx_t { return CountColumnOf(num_groups_, a); }

  /** @return The column holding aggregate `a`'s value, in this table's row layout. */
  [[nodiscard]] auto ValueColumn(idx_t a) const -> idx_t { return ValueColumnOf(num_groups_, a); }

  PRLHashTable ht_;
  idx_t num_groups_;
  std::vector<AggregationType> agg_types_;
  std::vector<char> str_flags_;
  std::vector<idx_t> cnt_offs_;
  std::vector<idx_t> val_offs_;
  /** Off-row running extremes for string MIN/MAX (index-referenced from the rows); bytes in `str_heap_`. */
  std::vector<string_t> str_vals_;
  StringHeap str_heap_;

  /** @brief Fold one string into the group at `addr`'s extreme for aggregate `a` (allocates on first). */
  void FoldString(idx_t a, data_ptr_t addr, const string_t &incoming) {
    const auto val_off = val_offs_[a];
    const auto idx = Load<int64_t>(addr + val_off);
    if (idx == 0) {
      str_vals_.push_back(str_heap_.AddString(incoming));
      Store<int64_t>(static_cast<int64_t>(str_vals_.size()), addr + val_off);  // 1-based; 0 stays "unset"
      return;
    }
    auto &cur = str_vals_[idx - 1];
    if (TakesExtreme(agg_types_[a], cur, incoming)) {
      cur = str_heap_.AddString(incoming);  // copy only once we know it wins
    }
  }

  /**
   * @brief Sink path: find-or-create the groups of `group_chunk`; new groups start with zeroed state
   * (the zero constants ride the scatter). Returns the group-row address of every input row.
   */
  void AddGroups(DataChunk &group_chunk, Vector &hashes, Vector &addresses) {
    const idx_t count = group_chunk.GetSize();
    if (!add_scratch_ready_) {
      // Reusable: a partitioned sink calls this up to kMergePartitions times per input chunk,
      // so a per-call Initialize (an allocation per column) would dominate small sub-batches.
      add_scratch_.Initialize(ht_.GetTypes());
      add_scratch_ready_ = true;
    }
    for (idx_t g = 0; g < num_groups_; g++) {
      add_scratch_.data_[g].Reference(group_chunk.data_[g]);
    }
    for (idx_t a = 0; a < agg_types_.size(); a++) {
      add_scratch_.data_[CountColumn(a)].Reference(zero_cnt_);
      add_scratch_.data_[ValueColumn(a)].Reference(str_flags_[a] ? zero_idx_ : zero_dbl_);
    }
    add_scratch_.SetCardinality(count);
    ht_.FindOrCreateGroups(hashes, add_scratch_, addresses);
  }

  /** AddGroups scratch (see there) plus the shared zero-state constants new groups scatter with. */
  DataChunk add_scratch_;
  bool add_scratch_ready_{false};
  Vector zero_cnt_{Value(static_cast<int64_t>(0))};
  Vector zero_dbl_{Value(static_cast<double>(0))};
  Vector zero_idx_{Value(static_cast<int64_t>(0))};  // string MIN/MAX: 0 = "no extreme yet"

  /** @brief Fold a whole vector of string arguments into aggregate `a` for each row's group. */
  void UpdateStringAggregate(idx_t a, Vector &arg, data_ptr_t *addrs, idx_t count) {
    VectorData vdata;
    arg.Orrify(count, vdata);
    const auto *data = reinterpret_cast<const string_t *>(vdata.data_);
    const auto cnt_off = cnt_offs_[a];
    for (idx_t i = 0; i < count; i++) {
      const idx_t row = vdata.sel_->GetIndex(i);
      if (vdata.validity_ != nullptr && !vdata.validity_->RowIsValid(row)) {
        continue;  // NULL argument: MIN/MAX skip it
      }
      auto *addr = addrs[i];
      FoldString(a, addr, data[row]);
      Store<int64_t>(Load<int64_t>(addr + cnt_off) + 1, addr + cnt_off);
    }
  }

  /**
   * @brief Merge path: fold a full-layout chunk (group columns + carried state columns) in.
   *
   * A row whose group is NEW carries its numeric state into the table via the scatter itself; a row
   * whose group already exists merges state-into-state (counts add; SUM adds values; MIN/MAX keep
   * the extreme, where a zero source count means "no state to merge"). String MIN/MAX never rides
   * the scatter (the row slot is only an index): its extreme is folded off-row for new and existing
   * groups alike, and its count is bumped exactly like the numeric aggregates.
   */
  void MergeChunk(DataChunk &full_chunk, Vector *stored_hashes = nullptr) {
    const idx_t count = full_chunk.GetSize();
    if (count == 0) {
      return;
    }
    // Rows coming from another table carry their key hash: reuse it rather than re-hashing the keys
    // (for long string keys the hash is a large share of the merge).
    Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, count};
    if (stored_hashes != nullptr) {
      hashes.Reference(*stored_hashes);
    } else {
      DataChunk group_view;
      group_view.Initialize(std::vector<LogicalType>(ht_.GetTypes().begin(), ht_.GetTypes().begin() + num_groups_));
      for (idx_t g = 0; g < num_groups_; g++) {
        group_view.data_[g].Reference(full_chunk.data_[g]);
      }
      group_view.SetCardinality(count);
      group_view.Hash(hashes);
    }

    // Scatter new groups using a ROW-typed view: the transported string columns are VARCHAR, but the
    // row's string slot is a BIGINT index, so a new group's string slot must start at 0 (unset) —
    // its extreme is folded off-row below, never through the scatter.
    Vector zero_idx{Value(static_cast<int64_t>(0))};
    DataChunk row_view;
    row_view.Initialize(ht_.GetTypes());
    for (idx_t g = 0; g < num_groups_; g++) {
      row_view.data_[g].Reference(full_chunk.data_[g]);
    }
    for (idx_t a = 0; a < agg_types_.size(); a++) {
      row_view.data_[CountColumn(a)].Reference(full_chunk.data_[CountColumn(a)]);
      row_view.data_[ValueColumn(a)].Reference(str_flags_[a] ? zero_idx : full_chunk.data_[ValueColumn(a)]);
    }
    row_view.SetCardinality(count);

    Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, count};
    SelectionVector new_sel(count);
    idx_t new_count = 0;
    ht_.FindOrCreateGroups(hashes, row_view, addresses, &new_sel, &new_count);

    std::array<bool, STANDARD_VECTOR_SIZE> is_new{};
    for (idx_t k = 0; k < new_count; k++) {
      is_new[new_sel.GetIndex(k)] = true;
    }

    auto *addrs = FlatVector::GetData<data_ptr_t>(addresses);
    for (idx_t a = 0; a < agg_types_.size(); a++) {
      full_chunk.data_[CountColumn(a)].Normalify(count);
      full_chunk.data_[ValueColumn(a)].Normalify(count);
      const auto *src_cnt = FlatVector::GetData<int64_t>(full_chunk.data_[CountColumn(a)]);
      const auto cnt_off = cnt_offs_[a];
      const auto val_off = val_offs_[a];
      const auto type = agg_types_[a];

      if (str_flags_[a]) {
        // A new group's count rode the scatter; an existing group's count adds. The extreme is
        // folded off-row for both (the index slot started unset for a new group).
        const auto *src_val = FlatVector::GetData<string_t>(full_chunk.data_[ValueColumn(a)]);
        for (idx_t i = 0; i < count; i++) {
          if (src_cnt[i] == 0) {
            continue;
          }
          auto *addr = addrs[i];
          FoldString(a, addr, src_val[i]);
          if (!is_new[i]) {
            Store<int64_t>(Load<int64_t>(addr + cnt_off) + src_cnt[i], addr + cnt_off);
          }
        }
        continue;
      }

      const auto *src_val = FlatVector::GetData<double>(full_chunk.data_[ValueColumn(a)]);
      const bool sum_like = IsSumLike(type);
      for (idx_t i = 0; i < count; i++) {
        if (is_new[i] || src_cnt[i] == 0) {
          continue;  // a new group's state rode the scatter; an empty source state merges to nothing
        }
        auto *addr = addrs[i];
        const auto dst_cnt = Load<int64_t>(addr + cnt_off);
        const auto cur = Load<double>(addr + val_off);
        if (sum_like) {
          // AVG merges like SUM: add the partial value sums (and counts, handled below).
          Store<double>(cur + src_val[i], addr + val_off);
        } else if (IsExtremeAgg(type)) {
          // dst_cnt == 0 means this group has no extreme yet, so the source's seeds it.
          Store<double>(dst_cnt == 0 ? src_val[i] : FoldExtreme(type, cur, src_val[i]), addr + val_off);
        }
        Store<int64_t>(dst_cnt + src_cnt[i], addr + cnt_off);
      }
    }
  }
};

struct HashAggGlobalSinkState : GlobalSinkState {
  /**
   * One merge partition: every sink task's rows (groups + carried state) that hash here, as
   * slices of the sink tables. Its mutex only guards the slice push — the expensive work (building
   * the final table) happens later, in parallel, one partition per source task.
   */
  struct MergePartition {
    std::mutex mu_;
    /**
     * One sink table's rows that hash to this partition (their addresses and hashes). The table is
     * shared by all 32 partitions' slices and freed when the last of them has been merged: Combine
     * moves no row and copies no string, it only sorts row indices by partition.
     */
    struct Slice {
      std::shared_ptr<GroupedAggState> table_;
      PRLHashTable::PartitionRowSet rows_;
    };
    std::vector<Slice> slices_;
  };

  std::vector<LogicalType> group_types_;
  std::vector<char> str_flags_;
  std::vector<LogicalType> row_val_types_;
  /** Row layout (string value slots are BIGINT indices) — the hash table and the local/final scans. */
  std::vector<LogicalType> row_types_;
  /** Transport layout (string value columns are VARCHAR) — the merge buffers crossing tasks. */
  std::vector<LogicalType> transport_types_;
  std::array<MergePartition, kMergePartitions> partitions_;
};

struct HashAggLocalSinkState : LocalSinkState {
  std::unique_ptr<ExpressionExecutor> group_exec_;
  std::unique_ptr<ExpressionExecutor> agg_exec_;
  std::vector<LogicalType> group_types_;
  std::vector<LogicalType> arg_types_;
  std::unique_ptr<GroupedAggState> state_;
  /** Reused per Sink call: Execute() re-references their columns, so no per-chunk allocation. */
  DataChunk group_chunk_;
  DataChunk args_;

  std::vector<char> str_flags_;
  std::vector<LogicalType> row_val_types_;
  std::vector<LogicalType> row_types_;
  std::vector<LogicalType> transport_types_;
};

struct HashAggGlobalSourceState : GlobalSourceState {
  GlobalSinkState *sink_{nullptr};
  /** The next merge partition to hand out; each source task builds and drains whole partitions. */
  std::atomic<idx_t> next_partition_{0};
  auto MaxThreads() -> idx_t override { return kMergePartitions; }
};

struct HashAggLocalSourceState : LocalSourceState {
  /** The partition table this task is currently emitting, and the scan cursor into it. */
  std::unique_ptr<GroupedAggState> table_;
  idx_t scan_offset_{0};
};

auto PhysicalHashAggregate::GetGlobalSinkState(ClientContext & /*context*/) const -> std::unique_ptr<GlobalSinkState> {
  auto gs = std::make_unique<HashAggGlobalSinkState>();
  gs->group_types_.reserve(group_bys_.size());
  for (const auto &g : group_bys_) {
    gs->group_types_.push_back(g->GetReturnType().GetType());
  }
  gs->str_flags_ = StringMinMaxFlags(agg_types_, *output_schema_, group_bys_.size());
  gs->row_val_types_ = RowValueTypes(gs->str_flags_);
  gs->row_types_ = GroupTableTypes(gs->group_types_, gs->row_val_types_);
  gs->transport_types_ =
      GroupTableTypes(gs->group_types_, TransportValueTypes(gs->str_flags_, *output_schema_, group_bys_.size()));
  return gs;
}

auto PhysicalHashAggregate::GetLocalSinkState(ExecutionContext &context) const -> std::unique_ptr<LocalSinkState> {
  auto ls = std::make_unique<HashAggLocalSinkState>();
  ls->group_exec_ = std::make_unique<ExpressionExecutor>();
  for (const auto &g : group_bys_) {
    ls->group_exec_->AddExpression(*g);
    ls->group_types_.push_back(g->GetReturnType().GetType());
  }
  ls->agg_exec_ = std::make_unique<ExpressionExecutor>();
  for (const auto &a : aggregates_) {
    ls->agg_exec_->AddExpression(*a);
    ls->arg_types_.push_back(a->GetReturnType().GetType());
  }
  auto str_flags = StringMinMaxFlags(agg_types_, *output_schema_, group_bys_.size());
  auto row_val_types = RowValueTypes(str_flags);
  ls->str_flags_ = str_flags;
  ls->row_val_types_ = row_val_types;
  ls->row_types_ = GroupTableTypes(ls->group_types_, row_val_types);
  ls->transport_types_ =
      GroupTableTypes(ls->group_types_, TransportValueTypes(str_flags, *output_schema_, group_bys_.size()));
  ls->state_ = std::make_unique<GroupedAggState>(ls->group_types_, agg_types_, std::move(str_flags), row_val_types);
  // Write each new group's row into its merge partition's blocks (DuckDB-style), so Combine hands
  // partitions off without copying and the merge reads each partition's rows sequentially.
  ls->state_->ht_.PartitionRows(kMergePartitions, kPartitionShift);
  // Keep the sink's lookup index cache-sized (DuckDB's phase-1 pre-aggregation): a high-cardinality
  // GROUP BY would otherwise grow a multi-MB directory whose every probe misses cache. Duplicate
  // rows this creates are combined by the per-partition merge.
  const idx_t cap_override = context.client_.config_.agg_sink_directory_cap_;
  ls->state_->ht_.CapDirectory(cap_override > 0 ? cap_override : kSinkDirectoryCap);
  ls->group_chunk_.Initialize(ls->group_types_);
  ls->args_.Initialize(ls->arg_types_);
  return ls;
}

auto PhysicalHashAggregate::Sink(ExecutionContext & /*context*/, DataChunk &input, GlobalSinkState & /*gstate*/,
                                 LocalSinkState &lstate) const -> SinkResultType {
  auto &ls = static_cast<HashAggLocalSinkState &>(lstate);
  const idx_t count = input.GetSize();

  ls.group_exec_->Execute(input, ls.group_chunk_);
  ls.agg_exec_->Execute(input, ls.args_);

  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, count};
  ls.group_chunk_.Hash(hashes);

  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, count};
  ls.state_->AddGroups(ls.group_chunk_, hashes, addresses);

  // Fold each aggregate's whole argument vector into the row-embedded states: one typed columnar
  // kernel per aggregate for the numeric ones, an off-row lexicographic fold for string MIN/MAX.
  auto *addrs = FlatVector::GetData<data_ptr_t>(addresses);
  for (idx_t a = 0; a < agg_types_.size(); a++) {
    if (ls.state_->str_flags_[a]) {
      ls.state_->UpdateStringAggregate(a, ls.args_.data_[a], addrs, count);
    } else {
      UpdateOneAggregate(agg_types_[a], ls.args_.data_[a], addrs, count, ls.state_->cnt_offs_[a],
                         ls.state_->val_offs_[a]);
    }
  }
  return SinkResultType::NEED_MORE_INPUT;
}

/**
 * @brief Materialize a scanned row chunk (string value slots = indices) into a transport chunk
 * (string value columns = real VARCHAR), so the state can cross the merge boundary as strings.
 *
 * Numeric columns (groups, counts, numeric values) are referenced zero-copy; a string MIN/MAX value
 * column is rebuilt from `state.str_vals_` (an unset index — the group saw no non-NULL string —
 * becomes an empty string, which the merge drops because its count is 0).
 */
static void BuildTransportChunk(const GroupedAggState &state, idx_t num_groups, DataChunk &row_chunk, DataChunk &out);

static void BuildTransportChunk(const GroupedAggState &state, idx_t num_groups, DataChunk &row_chunk, DataChunk &out) {
  const idx_t n = row_chunk.GetSize();
  out.Reset();
  for (idx_t c = 0; c < num_groups; c++) {
    out.data_[c].Reference(row_chunk.data_[c]);
  }
  for (idx_t a = 0; a < state.agg_types_.size(); a++) {
    const idx_t cnt_col = CountColumnOf(num_groups, a);
    const idx_t val_col = ValueColumnOf(num_groups, a);
    out.data_[cnt_col].Reference(row_chunk.data_[cnt_col]);
    if (!state.str_flags_[a]) {
      out.data_[val_col].Reference(row_chunk.data_[val_col]);
      continue;
    }
    Vector &dst = out.data_[val_col];
    dst.SetVectorType(VectorType::FLAT_VECTOR);
    const auto *idxs = FlatVector::GetData<int64_t>(row_chunk.data_[val_col]);
    auto *strs = FlatVector::GetData<string_t>(dst);
    for (idx_t i = 0; i < n; i++) {
      const auto idx = idxs[i];
      strs[i] = idx == 0 ? StringVector::AddString(dst, "", 0) : StringVector::AddString(dst, state.str_vals_[idx - 1]);
    }
  }
  out.SetCardinality(n);
}

void PhysicalHashAggregate::Combine(ExecutionContext & /*context*/, GlobalSinkState &gstate,
                                    LocalSinkState &lstate) const {
  auto &gs = static_cast<HashAggGlobalSinkState &>(gstate);
  auto &ls = static_cast<HashAggLocalSinkState &>(lstate);

  // Hand the table off whole: the sink already wrote each partition's rows into their own blocks and
  // listed their indices, so Combine copies no row, moves no string and hashes nothing — it only
  // publishes one slice per partition (a pointer push under that partition's mutex). The table is
  // shared by its slices and freed once the last partition holding one has been merged.
  if (ls.state_ == nullptr || ls.state_->ht_.Count() == 0) {
    return;
  }
  std::shared_ptr<GroupedAggState> table(std::move(ls.state_));
  BUMBLEBEE_ASSERT(table->ht_.IsRowPartitioned(), "a sink table writes its rows by partition");
  for (idx_t p = 0; p < kMergePartitions; p++) {
    auto &rows = table->ht_.PartitionRowsOf(p);
    if (rows.addrs_.empty()) {
      continue;
    }
    auto &part = gs.partitions_[p];
    std::lock_guard lock(part.mu_);
    part.slices_.push_back(HashAggGlobalSinkState::MergePartition::Slice{table, std::move(rows)});
  }
}

auto PhysicalHashAggregate::Finalize(ClientContext & /*context*/, GlobalSinkState & /*gstate*/, idx_t /*stage*/,
                                     idx_t /*task_idx*/, idx_t /*task_count*/) const -> SinkFinalizeType {
  // Nothing to do: Combine published every sink table's partition slices, and the SOURCE builds them in parallel
  // (Finalize runs single-task, so building here would serialize the merge again).
  return SinkFinalizeType::READY;
}

auto PhysicalHashAggregate::GetGlobalSourceState(ClientContext & /*context*/, GlobalSinkState *own_sink_state) const
    -> std::unique_ptr<GlobalSourceState> {
  auto src = std::make_unique<HashAggGlobalSourceState>();
  src->sink_ = own_sink_state;
  return src;
}

auto PhysicalHashAggregate::GetLocalSourceState(ExecutionContext & /*context*/, GlobalSourceState & /*gstate*/) const
    -> std::unique_ptr<LocalSourceState> {
  return std::make_unique<HashAggLocalSourceState>();
}

/** @brief How many rows (from every sink task, duplicates included) a merge partition holds. */
static auto PartitionRowCount(const HashAggGlobalSinkState::MergePartition &part) -> idx_t {
  idx_t rows = 0;
  for (const auto &slice : part.slices_) {
    rows += slice.rows_.addrs_.size();
  }
  return rows;
}

/**
 * @brief Merge the slices of `parts` (their share of every sink table) into `table`.
 *
 * The rows are read where they are: the key columns are referenced in place (strings point into the
 * sink tables' rows, which stay alive until their slices are released) and the stored hashes are
 * reused. Batches are filled across slices — with many partitions one sink task's slice is often
 * only a few hundred rows, and merging slice by slice would run the lookup on tiny batches. (All
 * sink tables share one row layout, so one gather serves rows from any of them. The exception is a
 * string MIN/MAX: its state indexes the source table's own side store, so then a batch never mixes
 * slices.) A slice drops its share of its sink table once all its rows are merged, so the last
 * partition to finish frees the table.
 */
static void MergeSlices(const std::vector<HashAggGlobalSinkState::MergePartition *> &parts, GroupedAggState &table,
                        idx_t num_groups, const std::vector<AggregationType> &agg_types,
                        const std::vector<char> &str_flags, const std::vector<LogicalType> &row_val_types) {
  std::vector<LogicalType> transport_vals;
  transport_vals.reserve(agg_types.size());
  bool has_string_state = false;
  for (idx_t a = 0; a < agg_types.size(); a++) {
    transport_vals.push_back(str_flags[a] ? LogicalType(LogicalTypeId::STRING) : row_val_types[a]);
    has_string_state = has_string_state || str_flags[a] != 0;
  }
  DataChunk scan_chunk;
  scan_chunk.Initialize(table.ht_.GetTypes());
  DataChunk transport_chunk;
  transport_chunk.Initialize(GroupTableTypes(std::vector<LogicalType>(table.ht_.GetTypes().begin(),
                                                                      table.ht_.GetTypes().begin() + num_groups),
                                             transport_vals));
  Vector rows{LogicalType{LogicalTypeId::UBIGINT}, STANDARD_VECTOR_SIZE};
  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, STANDARD_VECTOR_SIZE};
  auto *row_buf = FlatVector::GetData<data_ptr_t>(rows);
  auto *hash_buf = FlatVector::GetData<hash_t>(hashes);

  // Every slice to merge, in order; `released` marks the prefix whose rows are all merged.
  std::vector<HashAggGlobalSinkState::MergePartition::Slice *> slices;
  for (auto *part : parts) {
    for (auto &slice : part->slices_) {
      slices.push_back(&slice);
    }
  }
  idx_t released = 0;
  auto release_before = [&](idx_t end) {
    for (; released < end; released++) {
      slices[released]->table_.reset();
      slices[released]->rows_ = {};
    }
  };
  idx_t fill = 0;
  const GroupedAggState *batch_source = nullptr;  // the batch's source table (any, if no string state)
  auto flush = [&]() {
    if (fill == 0) {
      return;
    }
    scan_chunk.Reset();
    for (idx_t c = 0; c < scan_chunk.ColumnCount(); c++) {
      RowOperations::FullScanColumn(batch_source->ht_.GetLayout(), rows, scan_chunk.data_[c], fill, c,
                                    /*copy_strings=*/false);
    }
    scan_chunk.SetCardinality(fill);
    BuildTransportChunk(*batch_source, num_groups, scan_chunk, transport_chunk);
    table.MergeChunk(transport_chunk, &hashes);
    fill = 0;
  };

  for (idx_t si = 0; si < slices.size(); si++) {
    auto &slice = *slices[si];
    if (has_string_state && batch_source != slice.table_.get()) {
      flush();  // string state is per source table: never mix two in one batch
    }
    batch_source = slice.table_.get();
    const auto &src_addrs = slice.rows_.addrs_;
    const auto &src_hashes = slice.rows_.hashes_;
    for (idx_t start = 0; start < src_addrs.size();) {
      const idx_t take = std::min<idx_t>(STANDARD_VECTOR_SIZE - fill, src_addrs.size() - start);
      std::copy_n(src_addrs.data() + start, take, row_buf + fill);
      std::copy_n(src_hashes.data() + start, take, hash_buf + fill);
      fill += take;
      start += take;
      if (fill == STANDARD_VECTOR_SIZE) {
        flush();
        release_before(si);  // every earlier slice is fully merged now
      }
    }
  }
  flush();
  release_before(slices.size());
  for (auto *part : parts) {
    part->slices_.clear();
    part->slices_.shrink_to_fit();
  }
}

/**
 * @brief Build one partition's final table from every sink task's rows for it, releasing them.
 *
 * Every row either creates its group (its state rides the scatter) or merges into it — including
 * the duplicate rows a capped sink directory creates for one group. Partitions are disjoint by
 * hash, so each is built fully independently — this call, one per source task, is exactly the
 * merge work that runs in parallel. Each sink table is freed as soon as its last slice is merged,
 * so a large aggregation does not hold the sink tables and the final tables to peak.
 */
static auto BuildPartitionTable(const std::vector<HashAggGlobalSinkState::MergePartition *> &parts,
                                const std::vector<LogicalType> &group_types,
                                const std::vector<AggregationType> &agg_types, const std::vector<char> &str_flags,
                                const std::vector<LogicalType> &row_val_types) -> std::unique_ptr<GroupedAggState> {
  // The partitions' rows (from every sink task) bound their group count, so the directory can be
  // sized once — a high-cardinality partition (millions of mostly-unique groups) would otherwise
  // pay a dozen grow-and-rehash passes on the way up from the default capacity.
  idx_t total_rows = 0;
  for (const auto *part : parts) {
    total_rows += PartitionRowCount(*part);
  }
  idx_t capacity = PRLHashTable::INITIAL_CAPACITY;
  while (static_cast<double>(capacity) * PRLHashTable::LOAD_FACTOR <= static_cast<double>(total_rows)) {
    capacity <<= 1;
  }
  auto table = std::make_unique<GroupedAggState>(group_types, agg_types, str_flags, row_val_types, capacity);
  // Partitions never share a group, so several can be merged into one table exactly as one is.
  MergeSlices(parts, *table, group_types.size(), agg_types, str_flags, row_val_types);
  return table;
}

/**
 * @brief Finalize ONE numeric aggregate's output column from its (count, value) state columns.
 *
 * COUNT emits the count; SUM/MIN/MAX emit the value with "zero non-NULL inputs" turned into NULL.
 * The state column is referenced zero-copy when its physical type already matches the output
 * column, cast in one vectorized pass otherwise. (String MIN/MAX is finalized separately, from the
 * off-row extremes, since its state column is an index rather than a value.)
 */
static void FinalizeAggregateColumn(AggregationType type, Vector &cnt_vec, Vector &val_vec, Vector &out,
                                    const LogicalType &out_type, idx_t n) {
  if (type == AggregationType::AvgAggregate) {
    // AVG = value-sum / count, as DOUBLE; a zero-count group (all inputs NULL) is NULL.
    const auto *cnt = FlatVector::GetData<int64_t>(cnt_vec);
    const auto *val = FlatVector::GetData<double>(val_vec);
    auto *out_data = FlatVector::GetData<double>(out);
    auto &validity = FlatVector::Validity(out);
    for (idx_t i = 0; i < n; i++) {
      if (cnt[i] == 0) {
        validity.SetInvalid(i);
      } else {
        out_data[i] = val[i] / static_cast<double>(cnt[i]);
      }
    }
    return;
  }
  const bool is_count = type == AggregationType::CountStarAggregate || type == AggregationType::CountAggregate;
  Vector &result_src = is_count ? cnt_vec : val_vec;
  if (result_src.GetLogicalType().GetPhysicalType() == out_type.GetPhysicalType()) {
    out.Reference(result_src);
  } else {
    VectorOperations::Cast(result_src, out, n);
  }
  if (is_count) {
    return;  // a count is never NULL
  }
  const auto *cnt = FlatVector::GetData<int64_t>(cnt_vec);
  auto &validity = FlatVector::Validity(out);
  for (idx_t i = 0; i < n; i++) {
    if (cnt[i] == 0) {
      validity.SetInvalid(i);
    }
  }
}

/** @brief Finalize a string MIN/MAX column: read each group's off-row extreme (NULL when count 0). */
static void FinalizeStringAggregateColumn(const GroupedAggState &state, Vector &cnt_vec, Vector &val_vec, Vector &out,
                                          idx_t n) {
  const auto *cnt = FlatVector::GetData<int64_t>(cnt_vec);
  const auto *idxs = FlatVector::GetData<int64_t>(val_vec);
  out.SetVectorType(VectorType::FLAT_VECTOR);
  auto *out_data = FlatVector::GetData<string_t>(out);
  auto &validity = FlatVector::Validity(out);
  for (idx_t i = 0; i < n; i++) {
    if (cnt[i] == 0 || idxs[i] == 0) {
      validity.SetInvalid(i);  // no non-NULL string in the group
    } else {
      out_data[i] = StringVector::AddString(out, state.str_vals_[idxs[i] - 1]);
    }
  }
}

auto PhysicalHashAggregate::GetData(ExecutionContext & /*context*/, DataChunk &output, GlobalSourceState &gstate,
                                    LocalSourceState &lstate) const -> SourceResultType {
  auto &src = static_cast<HashAggGlobalSourceState &>(gstate);
  auto &ls = static_cast<HashAggLocalSourceState &>(lstate);
  auto &sink = *static_cast<HashAggGlobalSinkState *>(src.sink_);
  const idx_t num_groups = group_bys_.size();

  while (true) {
    // No partition in hand: claim the next non-empty one and build its table.
    if (ls.table_ == nullptr) {
      // Claim partitions until this task holds enough rows to be worth a table of its own: a small or
      // low-cardinality aggregate then runs a handful of merge tasks instead of one per partition.
      std::vector<HashAggGlobalSinkState::MergePartition *> claimed;
      idx_t claimed_rows = 0;
      while (claimed_rows < kMinMergeRowsPerTask) {
        const idx_t p = src.next_partition_.fetch_add(1, std::memory_order_relaxed);
        if (p >= kMergePartitions) {
          break;
        }
        auto &part = sink.partitions_[p];
        if (!part.slices_.empty()) {
          claimed.push_back(&part);
          claimed_rows += PartitionRowCount(part);
        }
      }
      if (claimed.empty()) {
        return SourceResultType::FINISHED;
      }
      ls.table_ = BuildPartitionTable(claimed, sink.group_types_, agg_types_, sink.str_flags_, sink.row_val_types_);
      ls.scan_offset_ = 0;
    }

    // Emit the next chunk of the partition in hand; a drained partition goes back for the next one.
    DataChunk scan_chunk;
    scan_chunk.Initialize(sink.row_types_);
    const idx_t n = ls.table_->ht_.Scan(ls.scan_offset_, scan_chunk, /*copy_strings=*/true);
    if (n == 0) {
      ls.table_.reset();
      continue;
    }
    ls.scan_offset_ += n;

    for (idx_t g = 0; g < num_groups; g++) {
      output.data_[g].Reference(scan_chunk.data_[g]);
    }
    for (idx_t a = 0; a < agg_types_.size(); a++) {
      Vector &cnt_vec = scan_chunk.data_[CountColumnOf(num_groups, a)];
      Vector &val_vec = scan_chunk.data_[ValueColumnOf(num_groups, a)];
      if (sink.str_flags_[a]) {
        FinalizeStringAggregateColumn(*ls.table_, cnt_vec, val_vec, output.data_[num_groups + a], n);
      } else {
        FinalizeAggregateColumn(agg_types_[a], cnt_vec, val_vec, output.data_[num_groups + a],
                                output_schema_->GetColumn(num_groups + a).GetType(), n);
      }
    }
    output.SetCardinality(n);
    return SourceResultType::HAVE_MORE_OUTPUT;
  }
}

void PhysicalHashAggregate::BuildPipelines(Pipeline &current, PipelineBuilder &builder) const {
  current.source_ = this;
  auto &build = builder.CreateChildPipeline(current, *this);
  children_[0]->BuildPipelines(build, builder);
}

}  // namespace bumblebee
