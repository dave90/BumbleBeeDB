//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_build_left_semi_join.cpp
//
// Identification: src/execution/operator/join/physical_build_left_semi_join.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/join/physical_build_left_semi_join.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>  // NOLINT
#include <utility>
#include <vector>

#include "catalog/schema.h"
#include "common/exception.h"
#include "execution/expression_executor.h"
#include "execution/prl_hash_table.h"
#include "parallel/pipeline.h"
#include "parallel/pipeline_builder.h"

namespace bumblebee {

// The flag of a row is its last column, a byte. Tasks set it concurrently, always to the same value.
static auto IsMarked(const_data_ptr_t flag) -> bool { return __atomic_load_n(flag, __ATOMIC_RELAXED) != 0; }
static void Mark(data_ptr_t flag) { __atomic_store_n(flag, data_t{1}, __ATOMIC_RELAXED); }

PhysicalBuildLeftSemiJoin::PhysicalBuildLeftSemiJoin(SchemaRef output_schema,
                                                     std::vector<AbstractExpressionRef> left_keys,
                                                     std::vector<AbstractExpressionRef> right_keys, JoinType join_type,
                                                     std::vector<idx_t> live_columns,
                                                     std::unique_ptr<PhysicalOperator> left,
                                                     std::unique_ptr<PhysicalOperator> right)
    : PhysicalOperator(PhysicalOperatorType::BUILD_LEFT_SEMI_JOIN, std::move(output_schema),
                       left->estimated_cardinality_),
      left_keys_(std::move(left_keys)),
      right_keys_(std::move(right_keys)),
      join_type_(join_type),
      live_columns_(std::move(live_columns)) {
  BUMBLEBEE_ENSURE(join_type_ == JoinType::SEMI || join_type_ == JoinType::ANTI, "a SEMI or ANTI join");
  children_.push_back(std::move(left));
  children_.push_back(std::move(right));
  for (idx_t c = 0; c < output_schema_->GetColumnCount(); c++) {
    if (std::find(live_columns_.begin(), live_columns_.end(), c) == live_columns_.end()) {
      dead_columns_.push_back(c);
    }
  }
}

/** @brief An empty table for `op`: the keys, the live left columns, the flag. */
static auto MakeTable(const PhysicalBuildLeftSemiJoin &op) -> std::unique_ptr<PRLHashTable> {
  std::vector<LogicalType> types;
  for (const auto &key : op.left_keys_) {
    types.push_back(key->GetReturnType().GetType());
  }
  for (const auto c : op.live_columns_) {
    types.push_back(op.output_schema_->GetColumn(c).GetType());
  }
  types.emplace_back(LogicalTypeId::BOOLEAN);
  return std::make_unique<PRLHashTable>(std::move(types), op.left_keys_.size(), /*null_equal_keys=*/false);
}

struct BuildLeftGlobalSinkState : GlobalSinkState {
  enum class Phase { BUILD, MARK, DONE };
  /** Changed by the last Finalize task of a pipeline; the next pipeline starts only after it. */
  Phase phase_{Phase::BUILD};
  std::atomic<idx_t> finalized_{0};
  std::mutex mu_;
  std::unique_ptr<PRLHashTable> ht_;
};

struct BuildLeftLocalSinkState : LocalSinkState {
  ExpressionExecutor left_exec_;
  ExpressionExecutor right_exec_;
  std::unique_ptr<PRLHashTable> ht_;  // the build phase's rows, without a directory
  DataChunk keys_;
  DataChunk full_;
  Vector hashes_{LogicalType{LogicalTypeId::UBIGINT}, static_cast<idx_t>(STANDARD_VECTOR_SIZE)};
  SelectionVector valid_{static_cast<idx_t>(STANDARD_VECTOR_SIZE)};
  Vector unmarked_{Value(false)};
  // The mark phase.
  PRLHashTable::ProbeState probe_;
  PRLHashTable::ProbeState list_probe_;
  std::vector<data_ptr_t> addrs_ = std::vector<data_ptr_t>(STANDARD_VECTOR_SIZE);
  std::vector<sel_t> rows_ = std::vector<sel_t>(STANDARD_VECTOR_SIZE);
  std::vector<data_ptr_t> list_addrs_ = std::vector<data_ptr_t>(STANDARD_VECTOR_SIZE);
  std::vector<sel_t> list_rows_ = std::vector<sel_t>(STANDARD_VECTOR_SIZE);
};

auto PhysicalBuildLeftSemiJoin::GetGlobalSinkState(ClientContext & /*context*/) const
    -> std::unique_ptr<GlobalSinkState> {
  return std::make_unique<BuildLeftGlobalSinkState>();
}

auto PhysicalBuildLeftSemiJoin::GetLocalSinkState(ExecutionContext & /*context*/) const
    -> std::unique_ptr<LocalSinkState> {
  auto ls = std::make_unique<BuildLeftLocalSinkState>();
  std::vector<LogicalType> key_types;
  for (idx_t k = 0; k < left_keys_.size(); k++) {
    ls->left_exec_.AddExpression(*left_keys_[k]);
    ls->right_exec_.AddExpression(*right_keys_[k]);
    key_types.push_back(left_keys_[k]->GetReturnType().GetType());
  }
  ls->ht_ = MakeTable(*this);
  ls->keys_.InitializeEmpty(key_types);
  ls->full_.InitializeEmpty(ls->ht_->GetTypes());
  return ls;
}

/** @brief Set the flag of every left row that has the key of one of the right rows in `ls.keys_`. */
static void MarkMatches(const PRLHashTable &ht, BuildLeftLocalSinkState &ls, idx_t n_valid) {
  const idx_t flag = ht.GetLayout().GetOffsets().back();
  ht.BeginProbe(ls.probe_, ls.hashes_, ls.keys_, ls.valid_, n_valid);
  const idx_t n = ht.FirstMatches(ls.probe_, ls.keys_, ls.addrs_.data(), ls.rows_.data());
  for (idx_t i = 0; i < n; i++) {
    auto *addr = ls.addrs_[i];
    // The left rows of one key are always marked together, so the first one's flag speaks for all: a key
    // repeated on both sides costs its left rows once (per task at worst), not once per right row.
    if (IsMarked(addr + flag)) {
      continue;
    }
    if (ht.IsLastOfList(addr)) {
      Mark(addr + flag);
      continue;
    }
    ht.ResumeProbe(ls.list_probe_, ls.keys_, ls.rows_[i], addr);
    while (const idx_t m = ht.NextMatches(ls.list_probe_, ls.keys_, ls.list_addrs_.data(), ls.list_rows_.data())) {
      for (idx_t j = 0; j < m; j++) {
        Mark(ls.list_addrs_[j] + flag);
      }
    }
  }
}

auto PhysicalBuildLeftSemiJoin::Sink(ExecutionContext &context, DataChunk &input, GlobalSinkState &gstate,
                                     LocalSinkState &lstate) const -> SinkResultType {
  auto &gs = static_cast<BuildLeftGlobalSinkState &>(gstate);
  auto &ls = static_cast<BuildLeftLocalSinkState &>(lstate);
  if (gs.phase_ == BuildLeftGlobalSinkState::Phase::MARK) {
    ls.right_exec_.Execute(input, ls.keys_);
    ls.keys_.Hash(ls.hashes_);
    MarkMatches(*gs.ht_, ls, PRLHashTable::NonNullKeyRows(ls.keys_, ls.valid_));
    return SinkResultType::NEED_MORE_INPUT;
  }

  // On overflow the driver lowers this node again, to the join that hashes the right side: this one was
  // chosen on a guess of the sizes.
  if (!context.client_.mem_.TryReserve(input.EstimatedBytes() + input.GetSize() * 24)) {
    throw MemoryLimitException(logical_source_);
  }
  ls.left_exec_.Execute(input, ls.keys_);
  ls.keys_.Hash(ls.hashes_);
  idx_t n = input.GetSize();
  if (join_type_ == JoinType::SEMI) {
    n = PRLHashTable::NonNullKeyRows(ls.keys_, ls.valid_);
  } else {
    // ANTI keeps the rows with a NULL key: nothing will ever mark them.
    for (idx_t i = 0; i < n; i++) {
      ls.valid_.SetIndex(i, i);
    }
  }
  const idx_t key_count = left_keys_.size();
  for (idx_t k = 0; k < key_count; k++) {
    ls.full_.data_[k].Reference(ls.keys_.data_[k]);
  }
  for (idx_t c = 0; c < live_columns_.size(); c++) {
    ls.full_.data_[key_count + c].Reference(input.data_[live_columns_[c]]);
  }
  ls.full_.data_.back().Reference(ls.unmarked_);
  ls.full_.SetCardinality(input.GetSize());
  ls.ht_->AppendUnbuilt(ls.hashes_, ls.full_, ls.valid_, n);
  return SinkResultType::NEED_MORE_INPUT;
}

void PhysicalBuildLeftSemiJoin::Combine(ExecutionContext & /*context*/, GlobalSinkState &gstate,
                                        LocalSinkState &lstate) const {
  auto &gs = static_cast<BuildLeftGlobalSinkState &>(gstate);
  auto &ls = static_cast<BuildLeftLocalSinkState &>(lstate);
  if (gs.phase_ == BuildLeftGlobalSinkState::Phase::MARK) {
    return;  // the marks are in the table already
  }
  std::lock_guard lock(gs.mu_);
  if (gs.ht_ == nullptr) {
    gs.ht_ = std::move(ls.ht_);
  } else {
    gs.ht_->Merge(*ls.ht_);
  }
}

auto PhysicalBuildLeftSemiJoin::FinalizeTaskCount(ClientContext & /*context*/, const GlobalSinkState &gstate) const
    -> idx_t {
  const auto &gs = static_cast<const BuildLeftGlobalSinkState &>(gstate);
  if (gs.phase_ != BuildLeftGlobalSinkState::Phase::BUILD || gs.ht_ == nullptr || gs.ht_->DirectoryBuildTasks() == 1) {
    return 1;
  }
  gs.ht_->BeginDirectoryBuild();  // asked once, before the tasks exist
  return gs.ht_->DirectoryBuildTasks();
}

auto PhysicalBuildLeftSemiJoin::Finalize(ClientContext & /*context*/, GlobalSinkState &gstate, idx_t /*stage*/,
                                         idx_t /*task_idx*/, idx_t task_count) const -> SinkFinalizeType {
  auto &gs = static_cast<BuildLeftGlobalSinkState &>(gstate);
  if (gs.phase_ == BuildLeftGlobalSinkState::Phase::MARK) {
    gs.phase_ = BuildLeftGlobalSinkState::Phase::DONE;
    return SinkFinalizeType::READY;
  }
  if (gs.ht_ == nullptr) {
    gs.ht_ = MakeTable(*this);  // no build task ran
  }
  // Both joins return left rows only: without any there is no need to read the right side.
  const bool empty = gs.ht_->Count() == 0;
  if (task_count > 1) {
    gs.ht_->BuildDirectoryPartitions();
  } else {
    gs.ht_->BuildDirectory();
    for (const auto &filter : key_filters_) {
      filter->Publish(*gs.ht_);
    }
  }
  if (gs.finalized_.fetch_add(1, std::memory_order_acq_rel) + 1 == task_count) {
    gs.phase_ = BuildLeftGlobalSinkState::Phase::MARK;
  }
  return empty ? SinkFinalizeType::NO_OUTPUT_POSSIBLE : SinkFinalizeType::READY;
}

struct BuildLeftGlobalSourceState : GlobalSourceState {
  BuildLeftGlobalSinkState *sink_{nullptr};
  std::mutex mu_;
  bool seeded_{false};  // on the first claim: this state is created before the sinks have run
  /** The table's rows, a list at a time, and the next list to hand out. */
  std::vector<const std::vector<HTEntry> *> lists_;
  idx_t next_list_{0};

  auto MaxThreads() -> idx_t override {
    constexpr idx_t ROWS_PER_TASK = 64 * 1024;
    return sink_->ht_ == nullptr ? 1 : std::max<idx_t>(1, sink_->ht_->Count() / ROWS_PER_TASK);
  }

  auto Claim() -> const std::vector<HTEntry> * {
    std::lock_guard lock(mu_);
    if (!seeded_) {
      seeded_ = true;
      lists_ = sink_->ht_->JoinRows();
    }
    return next_list_ < lists_.size() ? lists_[next_list_++] : nullptr;
  }
};

struct BuildLeftLocalSourceState : LocalSourceState {
  const std::vector<HTEntry> *list_{nullptr};
  idx_t position_{0};
  std::vector<data_ptr_t> addrs_ = std::vector<data_ptr_t>(STANDARD_VECTOR_SIZE);
  std::vector<std::unique_ptr<Vector>> nulls_;  // one per dead column
};

auto PhysicalBuildLeftSemiJoin::GetGlobalSourceState(ClientContext & /*context*/, GlobalSinkState *own_sink_state) const
    -> std::unique_ptr<GlobalSourceState> {
  auto src = std::make_unique<BuildLeftGlobalSourceState>();
  src->sink_ = static_cast<BuildLeftGlobalSinkState *>(own_sink_state);
  return src;
}

auto PhysicalBuildLeftSemiJoin::GetLocalSourceState(ExecutionContext & /*context*/,
                                                    GlobalSourceState & /*gstate*/) const
    -> std::unique_ptr<LocalSourceState> {
  auto ls = std::make_unique<BuildLeftLocalSourceState>();
  for (const auto c : dead_columns_) {
    ls->nulls_.push_back(std::make_unique<Vector>(Value::Null(output_schema_->GetColumn(c).GetType())));
  }
  return ls;
}

auto PhysicalBuildLeftSemiJoin::GetData(ExecutionContext & /*context*/, DataChunk &output, GlobalSourceState &gstate,
                                        LocalSourceState &lstate) const -> SourceResultType {
  auto &src = static_cast<BuildLeftGlobalSourceState &>(gstate);
  auto &ls = static_cast<BuildLeftLocalSourceState &>(lstate);
  const auto &layout = src.sink_->ht_->GetLayout();
  const idx_t flag = layout.GetOffsets().back();
  const bool wanted = join_type_ == JoinType::SEMI;

  idx_t n = 0;
  while (n < STANDARD_VECTOR_SIZE) {
    if (ls.list_ == nullptr || ls.position_ == ls.list_->size()) {
      ls.list_ = src.Claim();
      ls.position_ = 0;
      if (ls.list_ == nullptr) {
        break;
      }
    }
    for (; ls.position_ < ls.list_->size() && n < STANDARD_VECTOR_SIZE; ls.position_++) {
      auto *row = (*ls.list_)[ls.position_].row_;
      ls.addrs_[n] = row;
      n += static_cast<idx_t>(IsMarked(row + flag) == wanted);
    }
  }
  output.SetCardinality(n);
  if (n == 0) {
    return SourceResultType::FINISHED;
  }

  Vector addr_vec{LogicalType{LogicalTypeId::UBIGINT}, reinterpret_cast<data_ptr_t>(ls.addrs_.data())};
  SelectionVector identity;
  for (idx_t c = 0; c < live_columns_.size(); c++) {
    RowOperations::Gather(layout, addr_vec, identity, output.data_[live_columns_[c]], identity, n,
                          left_keys_.size() + c);
  }
  for (idx_t i = 0; i < dead_columns_.size(); i++) {
    output.data_[dead_columns_[i]].Reference(*ls.nulls_[i]);
  }
  return SourceResultType::HAVE_MORE_OUTPUT;
}

void PhysicalBuildLeftSemiJoin::BuildPipelines(Pipeline &current, PipelineBuilder &builder) const {
  current.source_ = this;
  auto &build = builder.CreateChildPipeline(current, *this);
  children_[0]->BuildPipelines(build, builder);
  auto &mark = builder.CreateChildPipeline(current, *this);
  children_[1]->BuildPipelines(mark, builder);
  PipelineBuilder::AddDependency(mark, build);
  for (const auto &filter : key_filters_) {
    builder.AddDependencyOfSource(*filter->scan_, build);
  }
}

}  // namespace bumblebee
