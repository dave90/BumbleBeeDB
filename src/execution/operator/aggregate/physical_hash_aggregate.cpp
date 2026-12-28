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
#include "execution/aggregate/aggregate_partitioning.h"
#include "execution/aggregate/aggregate_semantics.h"
#include "execution/aggregate/aggregate_update_kernels.h"
#include "execution/aggregate/distinct_set.h"
#include "execution/expression_executor.h"
#include "execution/prl_hash_table.h"
#include "storage/row/row_operations.h"
#include "parallel/pipeline.h"
#include "parallel/pipeline_builder.h"
#include "type/string_heap.h"
#include "type/value.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

/** @return Each aggregate's argument type (what its state is shaped around). */
static auto ArgTypes(const std::vector<AbstractExpressionRef> &aggregates) -> std::vector<LogicalType> {
  std::vector<LogicalType> types;
  types.reserve(aggregates.size());
  for (const auto &a : aggregates) {
    types.push_back(a->GetReturnType().GetType());
  }
  return types;
}

/**
 * @brief Each aggregate's state slot, with its row columns placed after the group-by columns in
 * aggregate order. Byte offsets are filled in by the table that uses them.
 */
static auto MakeSlots(const std::vector<AggregationType> &agg_types, const std::vector<LogicalType> &arg_types,
                      idx_t num_groups) -> std::vector<GroupedAggSlot> {
  std::vector<GroupedAggSlot> slots;
  slots.reserve(agg_types.size());
  idx_t col = num_groups;
  for (idx_t a = 0; a < agg_types.size(); a++) {
    auto slot = MakeGroupedAggSlot(agg_types[a], arg_types[a]);
    slot.val_col_ = col;
    col += slot.ColumnCount();
    slots.push_back(std::move(slot));
  }
  return slots;
}

/**
 * @brief The group-table layout: the group-by columns (the key), then each aggregate's state
 * columns (see GroupedAggKind) — the state lives INSIDE the row, next to its key. One row = one
 * group = one contiguous blob; no per-group heap allocations to chase (except a string MIN/MAX,
 * whose extreme lives off-row via an index slot).
 */
static auto GroupTableTypes(const std::vector<LogicalType> &group_types, const std::vector<GroupedAggSlot> &slots)
    -> std::vector<LogicalType> {
  auto types = group_types;
  for (const auto &slot : slots) {
    types.push_back(slot.val_type_);
    if (slot.kind_ == GroupedAggKind::AVG) {
      types.emplace_back(LogicalTypeId::BIGINT);
    }
  }
  return types;
}

/** @brief A one-value constant of `type`: zero, and NULL when `is_null` (a new group's initial state). */
static auto ZeroConstant(const LogicalType &type, bool is_null) -> Vector {
  Vector v(type, /*create_data=*/true, /*zero_data=*/true, 1);
  v.SetVectorType(VectorType::CONSTANT_VECTOR);
  ConstantVector::SetNull(v, is_null);
  return v;
}

/**
 * @brief One aggregation table: the group rows with embedded state. Used both for a sink task's
 * local table and for a source task's per-partition final table (all share one row layout).
 *
 * String MIN/MAX aggregates keep their running extreme OFF the row: the row slot holds a 1-based
 * index into `str_vals_` (0 = unset), and the extreme's bytes are owned by `str_heap_`. Because the
 * table owns both, every group row referencing them stays valid for the table's whole lifetime.
 */
struct GroupedAggState {
  GroupedAggState(const std::vector<LogicalType> &group_types, std::vector<GroupedAggSlot> slots,
                  idx_t initial_capacity = PRLHashTable::INITIAL_CAPACITY)
      : ht_(GroupTableTypes(group_types, slots), group_types.size(), /*null_equal_keys=*/true, initial_capacity),
        num_groups_(group_types.size()),
        slots_(std::move(slots)) {
    const auto &offsets = ht_.GetLayout().GetOffsets();
    for (auto &slot : slots_) {
      slot.val_off_ = offsets[slot.val_col_];
      switch (slot.kind_) {
        case GroupedAggKind::COUNT:
        case GroupedAggKind::STR_MINMAX:
          init_.push_back(ZeroConstant(slot.val_type_, /*is_null=*/false));
          break;
        case GroupedAggKind::AVG:
          slot.cnt_off_ = offsets[slot.val_col_ + 1];
          init_.push_back(ZeroConstant(slot.val_type_, /*is_null=*/false));
          init_.push_back(ZeroConstant(LogicalType(LogicalTypeId::BIGINT), /*is_null=*/false));
          break;
        default:
          // SUM/MIN/MAX: no value yet, which the value column's validity bit records. The zero
          // underneath is what a SUM adds its first value to.
          init_.push_back(ZeroConstant(slot.val_type_, /*is_null=*/true));
          break;
      }
    }
    init_chunk_.Initialize(ht_.GetTypes());
  }

  PRLHashTable ht_;
  idx_t num_groups_;
  std::vector<GroupedAggSlot> slots_;
  /** Off-row running extremes for string MIN/MAX (index-referenced from the rows); bytes in `str_heap_`. */
  std::vector<string_t> str_vals_;
  StringHeap str_heap_;
  /** A new group's initial state, one constant per state column; `init_chunk_` pairs them with keys. */
  std::vector<Vector> init_;
  DataChunk init_chunk_;

  /** @brief Fold one string into the group at `addr`'s extreme for aggregate `a` (allocates on first). */
  void FoldString(idx_t a, data_ptr_t addr, const string_t &incoming) {
    const auto val_off = slots_[a].val_off_;
    const auto idx = Load<int64_t>(addr + val_off);
    if (idx == 0) {
      str_vals_.push_back(str_heap_.AddString(incoming));
      Store<int64_t>(static_cast<int64_t>(str_vals_.size()), addr + val_off);  // 1-based; 0 stays "unset"
      return;
    }
    auto &cur = str_vals_[idx - 1];
    if (TakesExtreme(slots_[a].type_, cur, incoming)) {
      cur = str_heap_.AddString(incoming);  // copy only once we know it wins
    }
  }

  /**
   * @brief Find-or-create the groups whose keys are `keys` (the group-by columns only); a new group
   * starts with the initial state. Writes every row's group-row address to `addresses`.
   */
  void FindOrCreate(DataChunk &keys, Vector &hashes, Vector &addresses) {
    for (idx_t g = 0; g < num_groups_; g++) {
      init_chunk_.data_[g].Reference(keys.data_[g]);
    }
    for (idx_t c = 0; c < init_.size(); c++) {
      init_chunk_.data_[num_groups_ + c].Reference(init_[c]);
    }
    init_chunk_.SetCardinality(keys.GetSize());
    ht_.FindOrCreateGroups(hashes, init_chunk_, addresses);
  }

  /** @brief Fold a whole vector of string arguments into aggregate `a` for each row's group. */
  void UpdateStringAggregate(idx_t a, Vector &arg, data_ptr_t *addrs, idx_t count) {
    VectorData vdata;
    arg.Orrify(count, vdata);
    const auto *data = reinterpret_cast<const string_t *>(vdata.data_);
    for (idx_t i = 0; i < count; i++) {
      const idx_t row = vdata.sel_->GetIndex(i);
      if (vdata.validity_ != nullptr && !vdata.validity_->RowIsValid(row)) {
        continue;  // NULL argument: MIN/MAX skip it
      }
      FoldString(a, addrs[i], data[row]);
    }
  }

  /**
   * @brief Merge path: take over the group rows `rows` of table `src` (same layout), which must stay alive.
   *
   * A row with a new key becomes the group's row where it is, state included. Any other row is folded into
   * the row its group has already. Nothing is copied, not even a string.
   *
   * @param count At most STANDARD_VECTOR_SIZE.
   */
  void Merge(const GroupedAggState &src, const HTEntry *rows, idx_t count) {
    merge_src_.resize(STANDARD_VECTOR_SIZE);
    merge_dst_.resize(STANDARD_VECTOR_SIZE);
    const idx_t first_new = ht_.Count();
    const idx_t folded = ht_.AdoptRows(rows, count, merge_src_.data(), merge_dst_.data());
    for (idx_t a = 0; a < slots_.size(); a++) {
      const auto &slot = slots_[a];
      if (slot.kind_ != GroupedAggKind::STR_MINMAX) {
        CombineGroupedAggregate(slot, merge_src_.data(), merge_dst_.data(), folded);
        continue;
      }
      // An extreme is stored as an index into its table's `str_vals_`: point the new groups' at this one's.
      const auto &addrs = ht_.RowAddresses();
      for (idx_t i = first_new; i < addrs.size(); i++) {
        if (const auto idx = Load<int64_t>(addrs[i] + slot.val_off_); idx != 0) {
          str_vals_.push_back(src.str_vals_[idx - 1]);
          Store<int64_t>(static_cast<int64_t>(str_vals_.size()), addrs[i] + slot.val_off_);
        }
      }
      for (idx_t i = 0; i < folded; i++) {
        if (const auto idx = Load<int64_t>(merge_src_[i] + slot.val_off_); idx != 0) {
          FoldString(a, merge_dst_[i], src.str_vals_[idx - 1]);
        }
      }
    }
  }

  /** The tables whose rows `Merge` took over. */
  std::vector<std::shared_ptr<GroupedAggState>> sources_;

 private:
  /** Reused by every Merge: the rows to fold, and the group rows they are folded into. */
  std::vector<data_ptr_t> merge_src_;
  std::vector<data_ptr_t> merge_dst_;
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
     * One sink table's rows that hash to this partition (with their hashes). The table is
     * shared by all its partitions' slices and freed when the last of them has been merged: Combine
     * moves no row and copies no string, it only sorts row indices by partition.
     */
    struct Slice {
      std::shared_ptr<GroupedAggState> table_;
      PRLHashTable::PartitionRowSet rows_;
    };
    std::vector<Slice> slices_;
  };

  std::vector<LogicalType> group_types_;
  /** Every aggregate's state slot (offsets are per table, but all tables share one layout). */
  std::vector<GroupedAggSlot> slots_;
  /** The group-row layout — the hash tables and the final scan. */
  std::vector<LogicalType> row_types_;
  std::array<MergePartition, kMergePartitions> partitions_;
  /** The DISTINCT aggregates' argument sets, parallel to the operator's `distinct_sets_`. */
  std::vector<std::unique_ptr<DistinctSet>> distinct_sets_;
};

struct HashAggLocalSinkState : LocalSinkState {
  std::unique_ptr<ExpressionExecutor> group_exec_;
  std::unique_ptr<ExpressionExecutor> agg_exec_;
  std::vector<LogicalType> group_types_;
  std::vector<LogicalType> arg_types_;
  /** The ordinary aggregates' groups; null when every aggregate is DISTINCT. */
  std::unique_ptr<GroupedAggState> state_;
  /** This task's share of the global state's `distinct_sets_`. */
  std::vector<std::unique_ptr<LocalDistinctSet>> distinct_sets_;
  /** Reused per Sink call: Execute() re-references their columns, so no per-chunk allocation. */
  DataChunk group_chunk_;
  DataChunk args_;
};

struct HashAggGlobalSourceState : GlobalSourceState {
  GlobalSinkState *sink_{nullptr};
  /** The next merge partition to hand out; each source task builds and drains whole partitions. */
  std::atomic<idx_t> next_partition_{0};
  auto MaxThreads() -> idx_t override { return kMergePartitions; }
};

struct HashAggLocalSourceState : LocalSourceState {
  /** The partition table this task is currently emitting, and the scan cursor into it. */
  std::shared_ptr<GroupedAggState> table_;
  idx_t scan_offset_{0};
};

/**
 * @brief A group table that writes its rows by merge partition, ready for PublishGroupTable.
 *
 * Each new group's row goes into its merge partition's blocks (DuckDB-style), so publishing hands
 * partitions off without copying and the merge reads each partition's rows sequentially. The lookup
 * index stays cache-sized (DuckDB's phase-1 pre-aggregation): a high-cardinality GROUP BY would
 * otherwise grow a multi-MB directory whose every probe misses cache. Duplicate rows this creates are
 * combined by the per-partition merge.
 */
static auto MakePartitionedGroupTable(const ClientContext &context, const std::vector<LogicalType> &group_types,
                                      std::vector<GroupedAggSlot> slots) -> std::unique_ptr<GroupedAggState> {
  auto table = std::make_unique<GroupedAggState>(group_types, std::move(slots));
  table->ht_.PartitionRows(kMergePartitions, kPartitionShift);
  table->ht_.CapDirectory(SinkDirectoryCap(context));
  return table;
}

/**
 * @brief Hand a finished group table to the merge partitions.
 *
 * The table already wrote each partition's rows into their own blocks and listed their addresses, so
 * this copies no row, moves no string and hashes nothing — it only publishes one slice per partition
 * (a pointer push under that partition's mutex). The table is shared by its slices and freed once the
 * last partition holding one has been merged.
 */
static void PublishGroupTable(HashAggGlobalSinkState &gs, std::unique_ptr<GroupedAggState> state) {
  if (state == nullptr || state->ht_.Count() == 0) {
    return;
  }
  std::shared_ptr<GroupedAggState> table(std::move(state));
  BUMBLEBEE_ASSERT(table->ht_.IsRowPartitioned(), "a sink table writes its rows by partition");
  for (idx_t p = 0; p < kMergePartitions; p++) {
    auto &rows = table->ht_.PartitionRowsOf(p);
    if (rows.empty()) {
      continue;
    }
    auto &part = gs.partitions_[p];
    std::lock_guard lock(part.mu_);
    part.slices_.push_back(HashAggGlobalSinkState::MergePartition::Slice{table, std::move(rows)});
  }
}

/** @return The key types of a distinct set: the group keys, then its argument. */
static auto DistinctKeyTypes(std::vector<LogicalType> group_types, const LogicalType &arg_type)
    -> std::vector<LogicalType> {
  group_types.push_back(arg_type);
  return group_types;
}

auto PhysicalHashAggregate::GetGlobalSinkState(ClientContext & /*context*/) const -> std::unique_ptr<GlobalSinkState> {
  auto gs = std::make_unique<HashAggGlobalSinkState>();
  gs->group_types_.reserve(group_bys_.size());
  for (const auto &g : group_bys_) {
    gs->group_types_.push_back(g->GetReturnType().GetType());
  }
  gs->slots_ = MakeSlots(agg_types_, ArgTypes(aggregates_), group_bys_.size());
  gs->row_types_ = GroupTableTypes(gs->group_types_, gs->slots_);
  for (const auto &set : distinct_sets_) {
    gs->distinct_sets_.push_back(std::make_unique<DistinctSet>(
        DistinctKeyTypes(gs->group_types_, aggregates_[set.arg_idx_]->GetReturnType().GetType())));
  }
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
  if (std::count(distinct_.begin(), distinct_.end(), true) < static_cast<int64_t>(agg_types_.size()) ||
      agg_types_.empty()) {
    ls->state_ = MakePartitionedGroupTable(context.client_, ls->group_types_,
                                           MakeSlots(agg_types_, ls->arg_types_, group_bys_.size()));
  }
  for (const auto &set : distinct_sets_) {
    ls->distinct_sets_.push_back(
        std::make_unique<LocalDistinctSet>(DistinctKeyTypes(ls->group_types_, ls->arg_types_[set.arg_idx_]),
                                           SinkDirectoryCap(context.client_), context.client_.mem_));
  }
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

  for (idx_t s = 0; s < distinct_sets_.size(); s++) {
    ls.distinct_sets_[s]->Insert(&ls.group_chunk_, ls.args_.data_[distinct_sets_[s].arg_idx_], count);
  }
  if (ls.state_ == nullptr) {
    return SinkResultType::NEED_MORE_INPUT;
  }

  Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, count};
  ls.group_chunk_.Hash(hashes);

  Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, count};
  ls.state_->FindOrCreate(ls.group_chunk_, hashes, addresses);

  // Fold each aggregate's whole argument vector into the row-embedded states: one typed columnar
  // kernel per aggregate for the numeric ones, an off-row lexicographic fold for string MIN/MAX.
  auto *addrs = FlatVector::GetData<data_ptr_t>(addresses);
  const auto &slots = ls.state_->slots_;
  for (idx_t a = 0; a < slots.size(); a++) {
    if (distinct_[a]) {
      continue;  // folded in Finalize, once per distinct value
    }
    if (slots[a].kind_ == GroupedAggKind::STR_MINMAX) {
      ls.state_->UpdateStringAggregate(a, ls.args_.data_[a], addrs, count);
    } else {
      UpdateGroupedAggregate(slots[a], ls.args_.data_[a], addrs, count);
    }
  }
  return SinkResultType::NEED_MORE_INPUT;
}

void PhysicalHashAggregate::Combine(ExecutionContext & /*context*/, GlobalSinkState &gstate,
                                    LocalSinkState &lstate) const {
  auto &gs = static_cast<HashAggGlobalSinkState &>(gstate);
  auto &ls = static_cast<HashAggLocalSinkState &>(lstate);

  for (idx_t s = 0; s < distinct_sets_.size(); s++) {
    gs.distinct_sets_[s]->Publish(*ls.distinct_sets_[s]);
  }
  PublishGroupTable(gs, std::move(ls.state_));
}

auto PhysicalHashAggregate::FinalizeTaskCount(ClientContext & /*context*/, const GlobalSinkState &gstate) const
    -> idx_t {
  return DistinctFinalizeTasks(static_cast<const HashAggGlobalSinkState &>(gstate).distinct_sets_);
}

auto PhysicalHashAggregate::Finalize(ClientContext &context, GlobalSinkState &gstate, idx_t /*stage*/,
                                     idx_t /*task_idx*/, idx_t /*task_count*/) const -> SinkFinalizeType {
  // The groups themselves need no work here: Combine published every sink table's partition slices, and
  // the SOURCE builds them in parallel. Only DISTINCT arguments are deduplicated and folded, into a group
  // table of this task's own that joins the sink's tables in the merge partitions.
  if (distinct_sets_.empty()) {
    return SinkFinalizeType::READY;
  }
  auto &gs = static_cast<HashAggGlobalSinkState &>(gstate);
  const idx_t num_groups = group_bys_.size();
  auto state = MakePartitionedGroupTable(context, gs.group_types_, gs.slots_);
  DataChunk groups;
  groups.InitializeEmpty(gs.group_types_);
  for (idx_t s = 0; s < distinct_sets_.size(); s++) {
    gs.distinct_sets_[s]->ForEachDistinct(context, [&](DataChunk &rows) {
      const idx_t count = rows.GetSize();
      for (idx_t g = 0; g < num_groups; g++) {
        groups.data_[g].Reference(rows.data_[g]);
      }
      groups.SetCardinality(count);
      Vector hashes{LogicalType{LogicalTypeId::UBIGINT}, count};
      groups.Hash(hashes);
      Vector addresses{LogicalType{LogicalTypeId::UBIGINT}, count};
      state->FindOrCreate(groups, hashes, addresses);
      auto *addrs = FlatVector::GetData<data_ptr_t>(addresses);
      for (const idx_t a : distinct_sets_[s].agg_idxs_) {
        UpdateGroupedAggregate(state->slots_[a], rows.data_[num_groups], addrs, count);
      }
    });
  }
  PublishGroupTable(gs, std::move(state));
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
    rows += slice.rows_.size();
  }
  return rows;
}

/**
 * @brief Build the final table of `parts` from every sink task's rows for them.
 *
 * Every row either becomes its group's row or is folded into it, including the duplicate rows a capped
 * sink directory creates for one group. The rows stay where the sink tasks wrote them: this only builds a
 * directory over them, and keeps their tables alive. Partitions are disjoint by hash, so each is built
 * fully independently, and several can share one table. This call, made by the source tasks, is exactly the
 * merge work that runs in parallel. A sink table is freed with the last final table built on it.
 */
static auto BuildPartitionTable(const std::vector<HashAggGlobalSinkState::MergePartition *> &parts,
                                const std::vector<LogicalType> &group_types,
                                const std::vector<GroupedAggSlot> &slots) -> std::shared_ptr<GroupedAggState> {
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
  auto table = std::make_shared<GroupedAggState>(group_types, slots, capacity);
  for (auto *part : parts) {
    for (auto &slice : part->slices_) {
      const auto &rows = slice.rows_;
      for (idx_t start = 0; start < rows.size(); start += STANDARD_VECTOR_SIZE) {
        table->Merge(*slice.table_, rows.data() + start,
                     std::min<idx_t>(STANDARD_VECTOR_SIZE, rows.size() - start));
      }
      slice.rows_ = {};
      table->sources_.push_back(std::move(slice.table_));
    }
    part->slices_.clear();
    part->slices_.shrink_to_fit();
  }
  return table;
}

/** @brief Keeps a final table (and so the rows of its groups) alive for the strings a chunk references in it. */
class GroupTableBuffer : public VectorDataMngr {
 public:
  explicit GroupTableBuffer(std::shared_ptr<GroupedAggState> table)
      : VectorDataMngr(VectorDataMngrType::STRING_BUFFER), table_(std::move(table)) {}

 private:
  std::shared_ptr<GroupedAggState> table_;
};

/**
 * @brief Finalize ONE aggregate's output column from its state columns in the scanned row chunk.
 *
 * A SUM/MIN/MAX value column already carries its NULLs (the "no value yet" validity bit), so it is
 * referenced as is — or cast in one vectorized pass when the state type is not the output type
 * (COUNT's BIGINT to INTEGER, a DOUBLE SUM to DECIMAL). AVG divides; string MIN/MAX reads the
 * off-row extremes.
 */
static void FinalizeAggregateColumn(const GroupedAggState &state, const GroupedAggSlot &slot, DataChunk &rows,
                                    Vector &out, const LogicalType &out_type, idx_t n) {
  Vector &val_vec = rows.data_[slot.val_col_];
  switch (slot.kind_) {
    case GroupedAggKind::AVG: {
      // AVG = value-sum / count, as DOUBLE; a zero-count group (all inputs NULL) is NULL.
      const auto *cnt = FlatVector::GetData<int64_t>(rows.data_[slot.val_col_ + 1]);
      const auto *val = FlatVector::GetData<double>(val_vec);
      out.SetVectorType(VectorType::FLAT_VECTOR);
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
    case GroupedAggKind::STR_MINMAX: {
      const auto *idxs = FlatVector::GetData<int64_t>(val_vec);
      out.SetVectorType(VectorType::FLAT_VECTOR);
      auto *out_data = FlatVector::GetData<string_t>(out);
      auto &validity = FlatVector::Validity(out);
      for (idx_t i = 0; i < n; i++) {
        if (idxs[i] == 0) {
          validity.SetInvalid(i);  // no non-NULL string in the group
        } else {
          out_data[i] = StringVector::AddString(out, state.str_vals_[idxs[i] - 1]);
        }
      }
      return;
    }
    default:
      if (val_vec.GetLogicalType().GetPhysicalType() == out_type.GetPhysicalType()) {
        out.Reference(val_vec);
      } else {
        VectorOperations::Cast(val_vec, out, n);
      }
      return;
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
      ls.table_ = BuildPartitionTable(claimed, sink.group_types_, sink.slots_);
      ls.scan_offset_ = 0;
    }

    // Emit the next chunk of the partition in hand; a drained partition goes back for the next one.
    DataChunk scan_chunk;
    scan_chunk.Initialize(sink.row_types_);
    const idx_t n = ls.table_->ht_.Scan(ls.scan_offset_, scan_chunk, /*copy_strings=*/false);
    if (n == 0) {
      ls.table_.reset();
      continue;
    }
    ls.scan_offset_ += n;

    for (idx_t g = 0; g < num_groups; g++) {
      if (scan_chunk.data_[g].GetType() == PhysicalType::STRING) {
        // The bytes stay in the group's row: the vector shares the table that owns it.
        StringVector::AddBuffer(scan_chunk.data_[g], std::make_shared<GroupTableBuffer>(ls.table_));
      }
      output.data_[g].Reference(scan_chunk.data_[g]);
    }
    for (idx_t a = 0; a < agg_types_.size(); a++) {
      FinalizeAggregateColumn(*ls.table_, ls.table_->slots_[a], scan_chunk, output.data_[num_groups + a],
                              output_schema_->GetColumn(num_groups + a).GetType(), n);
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
