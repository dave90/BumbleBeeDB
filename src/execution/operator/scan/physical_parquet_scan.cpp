//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_parquet_scan.cpp
//
// Identification: src/execution/operator/scan/physical_parquet_scan.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/scan/physical_parquet_scan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <set>
#include <vector>

#include "common/exception.h"
#include "common/limits.h"
#include "common/macros.h"
#include "execution/expression_executor.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/in_expression.h"
#include "execution/expressions/like_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/sort/top_n_dynamic_filter.h"
#include "fmt/format.h"
#include "parallel/pipeline_builder.h"
#include "storage/parquet/parquet_reader.h"
#include "storage/parquet/parquet_zone_filter.h"
#include "type/value.h"
#include "type/vector/operations/vector_operations.h"

namespace bumblebee {

/** One morsel: one row group of one live file. */
struct ParquetMorsel {
  idx_t file_idx_;        // index into the snapshot's file list (the RID high half)
  idx_t group_idx_;       // row group within the file
  idx_t file_row_start_;  // absolute row offset of this group within its file (RID low half base)
};

/** @brief The manifest snapshot + flattened row-group morsel space, shared by all workers. */
struct ParquetScanGlobalState : GlobalSourceState {
  std::shared_ptr<ParquetSnapshot> snapshot_;  // the live files, footers parsed once
  std::vector<ParquetMorsel> morsels_;
  std::atomic<idx_t> next_morsel_{0};
  std::vector<idx_t> column_ids_;    // file column per output column (identity + optional RID tail)
  std::vector<idx_t> live_columns_;  // the other output columns, the RID tail included
  std::vector<idx_t> null_columns_;  // pruned output columns, constant-NULLed per emitted chunk
  // One shared constant-NULL vector per pruned column: every emitted chunk references it instead
  // of allocating a fresh constant (immutable, so sharing across worker threads is safe).
  std::vector<std::unique_ptr<Vector>> null_vectors_;
  // Row-level filter pushdown: the output columns the pushed WHERE reads. Non-empty ⟺ the scan
  // evaluates the predicate itself (the plan carries no Filter operator above it).
  std::vector<idx_t> filter_columns_;
  /** The pushed WHERE split at its top-level ANDs, cheapest part first (see FilterStageCost). */
  struct FilterStage {
    const AbstractExpression *expr_;  // owned by the operator's predicate
    std::vector<idx_t> new_columns_;  // columns no earlier stage decoded
    std::vector<idx_t> expr_columns_;  // every column `expr_` reads
    bool on_dictionary_{false};        // may be tested on the values of a dictionary (see TestsOneString)
  };
  std::vector<FilterStage> filter_stages_;
  /** A TopN above shares its running cutoff on this decoded column (see TopNDynamicFilter). */
  bool dynamic_{false};

  auto MaxThreads() -> idx_t override { return std::max<idx_t>(1, morsels_.size()); }
};

/** @brief One worker's cursor over the row group it is currently draining. */
struct ParquetScanLocalState : LocalSourceState {
  std::unique_ptr<ParquetReaderScanState> state_;
  idx_t file_idx_{0};
  idx_t next_rid_base_{0};  // absolute row offset in the file of the next chunk's first row
  // Pushed-filter evaluation state (one per worker): an executor per filter stage, reusable
  // selections, and a view chunk holding just the still-live rows a later stage evaluates.
  std::vector<std::unique_ptr<ExpressionExecutor>> filter_execs_;
  SelectionVector filter_sel_;
  SelectionVector live_sel_;
  DataChunk live_view_;
  DataChunk dictionary_view_;  // holds a batch of dictionary entries, in place of the filtered column
  // Merging of small batches (see MergeBatch): the chunk being filled, and the one the rows that did not fit
  // go to. Their columns are the scan's live ones.
  std::array<DataChunk, 2> merged_;
  idx_t filling_{0};
  idx_t merged_batches_{0};
};

/** A filter that leaves at most this many rows of a batch has it merged with the next ones: everything above
 * the scan pays per chunk as well as per row. */
static constexpr idx_t kMergeBatchesUpTo = STANDARD_VECTOR_SIZE / 4;
/** Emit after this many merged batches even if the chunk is not full, so that a LIMIT ends the scan early. */
static constexpr idx_t kMaxMergedBatches = 32;

/** @brief The top-level AND parts of `e` (a non-AND expression is its own single part). */
static void SplitConjuncts(const AbstractExpression &e, std::vector<const AbstractExpression *> &out) {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(&e);
      logic != nullptr && logic->logic_type_ == LogicType::And) {
    SplitConjuncts(*logic->GetChildAt(0), out);
    SplitConjuncts(*logic->GetChildAt(1), out);
    return;
  }
  out.push_back(&e);
}

/**
 * @brief Rough per-row cost class of one WHERE part, to run the cheap ones first: a plain
 * comparison or IN list is a tight vectorized kernel, a LIKE scans each string, anything else
 * (an OR, a function) may do more. Cheap parts usually reject most rows, and every rejected row
 * is one the later parts' columns never decode. A part that may fail on a row comes last: the part that
 * keeps it from seeing that row may be any of the others.
 */
static auto FilterStageCost(const AbstractExpression &e) -> int {
  if (ExpressionExecutor::CanFailOnARow(e)) {
    return 4;
  }
  if (dynamic_cast<const ComparisonExpression *>(&e) != nullptr) {
    return 0;
  }
  if (dynamic_cast<const InExpression *>(&e) != nullptr) {
    return 1;
  }
  if (dynamic_cast<const LikeExpression *>(&e) != nullptr) {
    return 2;
  }
  return 3;
}

/**
 * @brief Is `e` a comparison, IN or LIKE of one string column with string constants?
 *
 * Such a test can run on dictionary entries, whether or not a row holds them: it raises no error and is
 * never true of a NULL.
 */
static auto TestsOneString(const AbstractExpression &e) -> bool {
  if (dynamic_cast<const ComparisonExpression *>(&e) == nullptr && dynamic_cast<const InExpression *>(&e) == nullptr &&
      dynamic_cast<const LikeExpression *>(&e) == nullptr) {
    return false;
  }
  idx_t columns = 0;
  for (const auto &child : e.GetChildren()) {
    if (child->GetReturnType().GetType().GetTypeId() != LogicalTypeId::STRING) {
      return false;
    }
    if (dynamic_cast<const ColumnValueExpression *>(child.get()) != nullptr) {
      columns++;
    } else if (dynamic_cast<const ConstantValueExpression *>(child.get()) == nullptr) {
      return false;
    }
  }
  return columns == 1;
}

void PhysicalParquetScan::BuildPipelines(Pipeline &current, PipelineBuilder & /*builder*/) const {
  current.source_ = this;  // a scan closes the pipeline: it is a source only
}

auto PhysicalParquetScan::GetGlobalSourceState(ClientContext &context, GlobalSinkState * /*own*/) const
    -> std::unique_ptr<GlobalSourceState> {
  auto gs = std::make_unique<ParquetScanGlobalState>();

  // Zone pruning: provable `col <op> const` conjuncts of the WHERE, checked against each row
  // group's min/max statistics. The streaming filter above the scan still applies the full
  // predicate, so pruning is pure optimization.
  std::vector<ZonePredicate> zone_predicates;
  ExtractZonePredicates(predicate_, zone_predicates);

  // The statement-level snapshot: the newest manifest, read exactly once per scan (or once for the
  // scan and the operator that resolves its row ids).
  gs->snapshot_ = shared_snapshot_ != nullptr ? shared_snapshot_->GetOrOpen(context, table_oid_, table_name_)
                                              : ParquetSnapshot::Open(context, table_oid_, table_name_);

  for (idx_t file_idx = 0; file_idx < gs->snapshot_->readers_.size(); file_idx++) {
    const auto &reader = gs->snapshot_->readers_[file_idx];
    // Flatten this file's row groups into the morsel space, skipping groups whose statistics
    // prove no row can satisfy the predicate.
    idx_t row_start = 0;
    auto *metadata = reader->GetFileMetadata();
    for (idx_t g = 0; g < metadata->row_groups.size(); g++) {
      if (zone_predicates.empty() ||
          RowGroupCanMatch(metadata->row_groups[g], reader->return_types_, zone_predicates)) {
        gs->morsels_.push_back(ParquetMorsel{file_idx, g, row_start});
      }
      row_start += metadata->row_groups[g].num_rows;
    }
  }

  // Output columns map 1:1 onto file columns (validated above); a trailing RID column, when
  // present, has no file column behind it. Pruned columns get the same "no file column" marker,
  // so the reader never touches their pages at all.
  const idx_t column_count = output_schema_->GetColumnCount() - (emit_rids_ ? 1 : 0);
  std::set<idx_t> wanted(projection_.begin(), projection_.end());
  for (idx_t i = 0; i < column_count; i++) {
    const bool pruned = count_only_ || (!projection_.empty() && !wanted.contains(i));
    gs->column_ids_.push_back(pruned ? COLUMN_IDENTIFIER_ROW_ID : i);
    if (pruned) {
      gs->null_columns_.push_back(i);
    } else {
      gs->live_columns_.push_back(i);
    }
  }
  if (emit_rids_) {
    gs->live_columns_.push_back(gs->column_ids_.size());
    gs->column_ids_.push_back(COLUMN_IDENTIFIER_ROW_ID);
  }
  gs->null_vectors_.resize(column_count);
  for (auto c : gs->null_columns_) {
    gs->null_vectors_[c] = std::make_unique<Vector>(Value::Null(output_schema_->GetColumn(c).GetType()));
  }

  // Row-level filter pushdown (mirrors the plan-time decision in PhysicalPlanGenerator: a
  // non-RID parquet scan gets no Filter operator above it, so the scan MUST apply the predicate).
  // The predicate is split at its top-level ANDs into stages, cheapest first: each stage decodes
  // the columns it newly needs (only for rows still alive) and prunes the reader's row mask, so a
  // selective cheap part spares an expensive part's column most of its decoding.
  // The TopN's dynamic filter runs before every WHERE part: its column is a cheap integer, and
  // once the cutoff settles it rejects nearly every row.
  if (dynamic_filter_ != nullptr && FiltersRows() &&
      gs->column_ids_[dynamic_filter_->ScanColumn()] != COLUMN_IDENTIFIER_ROW_ID) {
    gs->dynamic_ = true;
    gs->filter_columns_.push_back(dynamic_filter_->ScanColumn());
  }
  if (predicate_ != nullptr && FiltersRows()) {
    std::function<void(const AbstractExpression &, std::vector<idx_t> &)> collect =
        [&](const AbstractExpression &e, std::vector<idx_t> &cols) {
          if (const auto *col = dynamic_cast<const ColumnValueExpression *>(&e); col != nullptr) {
            BUMBLEBEE_ASSERT(col->GetTupleIdx() == 0, "a scan predicate reads tuple 0 only");
            if (std::find(cols.begin(), cols.end(), col->GetColIdx()) == cols.end()) {
              cols.push_back(col->GetColIdx());
            }
          }
          for (const auto &child : e.GetChildren()) {
            collect(*child, cols);
          }
        };
    std::vector<const AbstractExpression *> parts;
    SplitConjuncts(*predicate_, parts);
    std::stable_sort(parts.begin(), parts.end(), [](const AbstractExpression *a, const AbstractExpression *b) {
      return FilterStageCost(*a) < FilterStageCost(*b);
    });
    for (const auto *part : parts) {
      ParquetScanGlobalState::FilterStage stage{part, {}, {}};
      collect(*part, stage.expr_columns_);
      for (const auto c : stage.expr_columns_) {
        if (std::find(gs->filter_columns_.begin(), gs->filter_columns_.end(), c) == gs->filter_columns_.end()) {
          gs->filter_columns_.push_back(c);
          stage.new_columns_.push_back(c);
        }
      }
      gs->filter_stages_.push_back(std::move(stage));
    }
    // Only the first test may run on whole dictionaries: a later one sees fewer rows, maybe fewer than a
    // dictionary has entries.
    gs->filter_stages_.front().on_dictionary_ = !gs->dynamic_ && TestsOneString(*gs->filter_stages_.front().expr_);
    for (const auto c : gs->filter_columns_) {
      // Column pruning collects the scan's own filter refs, so a filter column is always decoded.
      BUMBLEBEE_ENSURE(gs->column_ids_[c] != COLUMN_IDENTIFIER_ROW_ID,
                       "parquet filter pushdown: predicate reads a pruned column");
    }
  }
  return gs;
}

/**
 * @brief Evaluate one filter stage over the rows still alive in `mask` and clear the bits of the
 * rows it rejects.
 *
 * Rows an earlier stage rejected were never decoded into this stage's columns (they hold stale
 * values from the previous batch), so they must not be evaluated: when some rows are dead the
 * stage reads a view sliced down to the live rows, and its matches are mapped back.
 */
static void EvaluateFilterStage(ParquetScanLocalState &ls, const ParquetScanGlobalState::FilterStage &stage,
                                ExpressionExecutor &exec, DataChunk &chunk, idx_t count, parquet_filter_t &mask) {
  const idx_t live = mask.Select(count, ls.live_sel_);
  if (live == 0) {
    return;
  }
  parquet_filter_t pass;  // starts all-clear
  if (live == count) {
    const idx_t n = exec.Select(chunk, ls.filter_sel_);
    if (n == count) {
      return;  // everything matched — the mask stays as-is
    }
    for (idx_t k = 0; k < n; k++) {
      pass.Set(ls.filter_sel_.GetIndex(k));
    }
  } else {
    if (ls.live_view_.ColumnCount() == 0) {
      ls.live_view_.InitializeEmpty(chunk.GetTypes());
    }
    for (const auto c : stage.expr_columns_) {
      ls.live_view_.data_[c].Slice(chunk.data_[c], ls.live_sel_, live);
    }
    ls.live_view_.SetCardinality(live);
    const idx_t n = exec.Select(ls.live_view_, ls.filter_sel_);
    for (idx_t k = 0; k < n; k++) {
      pass.Set(ls.live_sel_.GetIndex(ls.filter_sel_.GetIndex(k)));
    }
  }
  mask.Intersect(pass);
}

/**
 * @brief Can row group `group` still hold a row the TopN would keep under `cutoff`? Decided from
 * the key column's min/max statistics (missing statistics never prune). Under DESC, NULL keys sort
 * first and always qualify, so a group is prunable only when its statistics prove it has none.
 */
static auto RowGroupCanQualify(const TopNDynamicFilter &filter, uint64_t cutoff, ParquetReader &reader, idx_t group)
    -> bool {
  const auto &row_group = reader.GetFileMetadata()->row_groups[group];
  const idx_t col = filter.ScanColumn();  // scan output columns map 1:1 onto file columns
  if (col >= row_group.columns.size()) {
    return true;
  }
  if (filter.Descending()) {
    const auto &chunk = row_group.columns[col];
    const bool no_nulls = chunk.__isset.meta_data && chunk.meta_data.__isset.statistics &&
                          chunk.meta_data.statistics.__isset.null_count && chunk.meta_data.statistics.null_count == 0;
    if (!no_nulls) {
      return true;
    }
  }
  const std::vector<ZonePredicate> bound{ZonePredicate{
      col, filter.Descending() ? ComparisonType::GreaterThanOrEqual : ComparisonType::LessThanOrEqual,
      filter.ValueOf(cutoff)}};
  return RowGroupCanMatch(row_group, reader.return_types_, bound);
}

/** @brief The row-level dynamic filter: clear the mask bit of every live row whose key codes above
 * the cutoff (and of NULL keys under ASC, where they sort last). */
template <class T>
static void ApplyDynamicFilterTyped(const TopNDynamicFilter &filter, uint64_t cutoff, const VectorData &vd,
                                    idx_t count, parquet_filter_t &mask) {
  const auto *data = reinterpret_cast<const T *>(vd.data_);
  const bool keep_nulls = filter.Descending();
  mask.KeepWhere(0, count, [&](idx_t i) {
    const idx_t row = vd.sel_->GetIndex(i);
    if (vd.validity_ != nullptr && !vd.validity_->RowIsValid(row)) {
      return keep_nulls;
    }
    return filter.Code(data[row]) <= cutoff;
  });
}

static void ApplyDynamicFilter(const TopNDynamicFilter &filter, DataChunk &chunk, idx_t count,
                               parquet_filter_t &mask) {
  const auto cutoff = filter.Cutoff();
  if (cutoff == TopNDynamicFilter::NO_CUTOFF) {
    return;
  }
  VectorData vd;
  chunk.data_[filter.ScanColumn()].Orrify(count, vd);
  switch (filter.Type().GetPhysicalType()) {
    case PhysicalType::TINYINT:
      return ApplyDynamicFilterTyped<int8_t>(filter, cutoff, vd, count, mask);
    case PhysicalType::SMALLINT:
      return ApplyDynamicFilterTyped<int16_t>(filter, cutoff, vd, count, mask);
    case PhysicalType::INTEGER:
      return ApplyDynamicFilterTyped<int32_t>(filter, cutoff, vd, count, mask);
    case PhysicalType::BIGINT:
      return ApplyDynamicFilterTyped<int64_t>(filter, cutoff, vd, count, mask);
    case PhysicalType::UTINYINT:
      return ApplyDynamicFilterTyped<uint8_t>(filter, cutoff, vd, count, mask);
    case PhysicalType::USMALLINT:
      return ApplyDynamicFilterTyped<uint16_t>(filter, cutoff, vd, count, mask);
    case PhysicalType::UINTEGER:
      return ApplyDynamicFilterTyped<uint32_t>(filter, cutoff, vd, count, mask);
    case PhysicalType::UBIGINT:
      return ApplyDynamicFilterTyped<uint64_t>(filter, cutoff, vd, count, mask);
    default:
      return;  // unsupported key types never get a dynamic filter
  }
}

/** @brief Point the pruned columns at their constant NULLs, unless they still are from the last batch. */
static void ReferenceNullColumns(const ParquetScanGlobalState &gs, DataChunk &output) {
  if (gs.null_columns_.empty() ||
      output.data_[gs.null_columns_.front()].GetVectorType() == VectorType::CONSTANT_VECTOR) {
    return;
  }
  for (const auto c : gs.null_columns_) {
    output.data_[c].Reference(*gs.null_vectors_[c]);
  }
}

/** @brief Emit the merged rows as `output`. Those in the other merge chunk are the first of the next one. */
static void EmitMerged(const ParquetScanGlobalState &gs, ParquetScanLocalState &ls, DataChunk &output) {
  auto &chunk = ls.merged_[ls.filling_];
  for (idx_t i = 0; i < gs.live_columns_.size(); i++) {
    output.data_[gs.live_columns_[i]].Reference(chunk.data_[i]);
  }
  output.SetCardinality(chunk.GetSize());
  ReferenceNullColumns(gs, output);
  ls.filling_ ^= 1;
  ls.merged_batches_ = ls.merged_[ls.filling_].GetSize() > 0 ? 1 : 0;
}

/**
 * @brief Add the filtered batch `output` to the rows waiting to be emitted.
 *
 * @return True when `output` holds a chunk to emit: the batch itself if it is big enough, or the merged rows.
 */
static auto MergeBatch(const ParquetScanGlobalState &gs, ParquetScanLocalState &ls, DataChunk &output) -> bool {
  const idx_t count = output.GetSize();
  if (ls.merged_batches_ == 0 && count > kMergeBatchesUpTo) {
    return true;
  }
  if (ls.merged_[0].ColumnCount() == 0) {
    std::vector<LogicalType> types;
    for (const auto c : gs.live_columns_) {
      types.push_back(output.data_[c].GetLogicalType());
    }
    ls.merged_[0].Initialize(types);
    ls.merged_[1].Initialize(types);
  }
  auto &chunk = ls.merged_[ls.filling_];
  auto &next = ls.merged_[ls.filling_ ^ 1];
  if (ls.merged_batches_ == 0) {
    chunk.Reset();
  }
  const idx_t filled = chunk.GetSize();
  const idx_t fitting = MinValue<idx_t>(count, STANDARD_VECTOR_SIZE - filled);
  const bool emit = filled + fitting == STANDARD_VECTOR_SIZE || ls.merged_batches_ + 1 == kMaxMergedBatches;
  if (emit) {
    next.Reset();
  }
  for (idx_t i = 0; i < gs.live_columns_.size(); i++) {
    const auto &column = output.data_[gs.live_columns_[i]];
    VectorOperations::Copy(column, chunk.data_[i], fitting, 0, filled);
    if (fitting < count) {
      VectorOperations::Copy(column, next.data_[i], count, fitting, 0);
    }
  }
  chunk.SetCardinality(filled + fitting);
  ls.merged_batches_++;
  if (emit) {
    next.SetCardinality(count - fitting);
    output.Reset(gs.live_columns_);
    EmitMerged(gs, ls, output);
    return true;
  }
  output.Reset(gs.live_columns_);
  return false;
}

auto PhysicalParquetScan::GetLocalSourceState(ExecutionContext & /*context*/, GlobalSourceState & /*gstate*/) const
    -> std::unique_ptr<LocalSourceState> {
  return std::make_unique<ParquetScanLocalState>();
}

auto PhysicalParquetScan::GetData(ExecutionContext & /*context*/, DataChunk &output, GlobalSourceState &gstate,
                                  LocalSourceState &lstate) const -> SourceResultType {
  auto &gs = static_cast<ParquetScanGlobalState &>(gstate);
  auto &ls = static_cast<ParquetScanLocalState &>(lstate);

  while (true) {
    if (ls.state_) {
      gs.snapshot_->readers_[ls.file_idx_]->Scan(
          *ls.state_, output, ls.merged_batches_ > 0 ? kMaxMergedBatches : NumericLimits<idx_t>::Maximum());
      if (output.GetSize() > 0) {
        ReferenceNullColumns(gs, output);
        if (emit_rids_ && ls.state_->filter_stages_.empty()) {
          // rid = (file_index << 32) | row_index_in_file, for rows [next_rid_base_, +size).
          auto *rids = FlatVector::GetData<int64_t>(output.data_[output.ColumnCount() - 1]);
          const auto base = MakeParquetRid(ls.file_idx_, ls.next_rid_base_);
          for (idx_t i = 0; i < output.GetSize(); i++) {
            rids[i] = base + static_cast<int64_t>(i);
          }
          ls.next_rid_base_ += output.GetSize();
        }
        if (gs.filter_columns_.empty() || gs.live_columns_.empty() || MergeBatch(gs, ls, output)) {
          return SourceResultType::HAVE_MORE_OUTPUT;
        }
        continue;
      }
      if (ls.state_->finished_) {
        ls.state_.reset();  // this row group is drained; pull the next
      }
      if (ls.merged_batches_ > 0) {
        // Either the morsel ends (its rows share a batch index, so the next one must not add to them), or
        // matches are so rare that waiting for more would hold up a LIMIT.
        ls.merged_[ls.filling_ ^ 1].Reset();
        EmitMerged(gs, ls, output);
        return SourceResultType::HAVE_MORE_OUTPUT;
      }
    }
    const auto morsel_idx = gs.next_morsel_.fetch_add(1);
    if (morsel_idx >= gs.morsels_.size()) {
      return SourceResultType::FINISHED;  // the morsel space is exhausted
    }
    const auto &morsel = gs.morsels_[morsel_idx];
    if (gs.dynamic_) {
      const auto cutoff = dynamic_filter_->Cutoff();
      if (cutoff != TopNDynamicFilter::NO_CUTOFF &&
          !RowGroupCanQualify(*dynamic_filter_, cutoff, *gs.snapshot_->readers_[morsel.file_idx_], morsel.group_idx_)) {
        continue;  // no row of this group can make the TopN any more: never read it
      }
    }
    ls.file_idx_ = morsel.file_idx_;
    ls.next_rid_base_ = morsel.file_row_start_;
    ls.batch_idx_ = morsel_idx;  // the serial-order position of every chunk this morsel emits
    ls.state_ = std::make_unique<ParquetReaderScanState>();
    gs.snapshot_->readers_[morsel.file_idx_]->InitializeScan(*ls.state_, gs.column_ids_, {morsel.group_idx_});
    if (!gs.filter_stages_.empty() || gs.dynamic_) {
      if (ls.filter_execs_.empty()) {
        for (const auto &stage : gs.filter_stages_) {
          ls.filter_execs_.push_back(std::make_unique<ExpressionExecutor>(*stage.expr_));
        }
        ls.filter_sel_.Initialize(STANDARD_VECTOR_SIZE);
        ls.live_sel_.Initialize(STANDARD_VECTOR_SIZE);
      }
      ls.state_->filter_columns_ = gs.filter_columns_;
      ls.state_->filter_stages_.clear();
      if (gs.dynamic_) {
        const auto *filter = dynamic_filter_.get();
        ls.state_->filter_stages_.push_back(
            {{filter->ScanColumn()}, [filter](DataChunk &chunk, idx_t count, parquet_filter_t &mask) {
               ApplyDynamicFilter(*filter, chunk, count, mask);
             }});
      }
      for (idx_t k = 0; k < gs.filter_stages_.size(); k++) {
        const auto *stage = &gs.filter_stages_[k];
        ls.state_->filter_stages_.push_back(
            {stage->new_columns_, [&ls, stage, k](DataChunk &chunk, idx_t count, parquet_filter_t &mask) {
               EvaluateFilterStage(ls, *stage, *ls.filter_execs_[k], chunk, count, mask);
             }});
        if (stage->on_dictionary_) {
          if (ls.dictionary_view_.ColumnCount() == 0) {
            ls.dictionary_view_.InitializeEmpty(output.GetTypes());
          }
          ls.state_->filter_stages_.back().dictionary_filter_ = [&ls, stage, k](Vector &entries, idx_t count,
                                                                                uint8_t *pass) {
            ls.dictionary_view_.data_[stage->expr_columns_.front()].Reference(entries);
            ls.dictionary_view_.SetCardinality(count);
            const idx_t n = ls.filter_execs_[k]->Select(ls.dictionary_view_, ls.filter_sel_);
            for (idx_t i = 0; i < n; i++) {
              pass[ls.filter_sel_.GetIndex(i)] = 1;
            }
          };
        }
      }
      if (emit_rids_) {
        // The reader is about to slice the chunk down to the surviving rows: number the rows while
        // the batch still holds all of them, and the ids are sliced along with everything else.
        const auto group_rid = MakeParquetRid(morsel.file_idx_, morsel.file_row_start_);
        ls.state_->filter_stages_.push_back(
            {{}, [&ls, group_rid](DataChunk &chunk, idx_t count, parquet_filter_t & /*mask*/) {
               auto *rids = FlatVector::GetData<int64_t>(chunk.data_[chunk.ColumnCount() - 1]);
               const auto base = group_rid + static_cast<int64_t>(ls.state_->group_offset_);
               for (idx_t i = 0; i < count; i++) {
                 rids[i] = base + static_cast<int64_t>(i);
               }
             }});
      }
    }
  }
}

auto PhysicalParquetScan::ParamsToString() const -> std::string {
  const std::string topn =
      dynamic_filter_ != nullptr ? fmt::format(", topn_filter=#0.{}", dynamic_filter_->ScanColumn()) : "";
  if (predicate_ != nullptr && FiltersRows()) {
    return fmt::format("{{ table={}, storage=parquet, filter={}{} }}", table_name_, predicate_, topn);
  }
  return fmt::format("{{ table={}, storage=parquet{} }}", table_name_, topn);
}

}  // namespace bumblebee
