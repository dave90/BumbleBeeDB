//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// physical_parquet_row_fetch.cpp
//
// Identification: src/execution/operator/scan/physical_parquet_row_fetch.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/operator/scan/physical_parquet_row_fetch.h"

#include <algorithm>
#include <atomic>
#include <mutex>  // NOLINT

#include "common/macros.h"
#include "fmt/format.h"
#include "parallel/pipeline.h"
#include "parallel/pipeline_builder.h"
#include "type/value.h"

namespace bumblebee {

/** One morsel: a row group and the wanted rows inside it, `rows_[begin_, end_)` of the sink state. */
struct RowFetchMorsel {
  idx_t file_idx_;
  idx_t group_idx_;
  idx_t file_row_start_;  // absolute row offset of the group within its file
  idx_t begin_;
  idx_t end_;
};

struct RowFetchGlobalSinkState : GlobalSinkState {
  std::mutex mu_;
  std::vector<int64_t> rows_;  // sorted by Finalize, i.e. by (file, row in file)
  std::vector<RowFetchMorsel> morsels_;
};

struct RowFetchLocalSinkState : LocalSinkState {
  std::vector<int64_t> rows_;
};

struct RowFetchGlobalSourceState : GlobalSourceState {
  const RowFetchGlobalSinkState *sink_{nullptr};
  std::shared_ptr<ParquetSnapshot> snapshot_;
  std::vector<idx_t> column_ids_;                      // file column per output column; the sentinel where not wanted
  std::vector<idx_t> null_columns_;                    // the output columns nobody reads
  std::vector<std::unique_ptr<Vector>> null_vectors_;  // their shared constant NULLs, by output column
  std::atomic<idx_t> next_morsel_{0};

  // Asked once before anything runs (sizing the thread pool) and again when the pipeline starts;
  // the morsels exist only by then, and there are few of them, so the early answer is just 1.
  auto MaxThreads() -> idx_t override { return std::max<idx_t>(1, sink_->morsels_.size()); }
};

struct RowFetchLocalSourceState : LocalSourceState {
  std::unique_ptr<ParquetReaderScanState> state_;
  idx_t file_idx_{0};
  idx_t next_row_{0};  // first wanted row of the current morsel not emitted yet
  idx_t end_row_{0};
};

auto PhysicalParquetRowFetch::GetGlobalSinkState(ClientContext & /*context*/) const
    -> std::unique_ptr<GlobalSinkState> {
  return std::make_unique<RowFetchGlobalSinkState>();
}

auto PhysicalParquetRowFetch::GetLocalSinkState(ExecutionContext & /*context*/) const
    -> std::unique_ptr<LocalSinkState> {
  return std::make_unique<RowFetchLocalSinkState>();
}

auto PhysicalParquetRowFetch::Sink(ExecutionContext & /*context*/, DataChunk &input, GlobalSinkState & /*gstate*/,
                                   LocalSinkState &lstate) const -> SinkResultType {
  auto &ls = static_cast<RowFetchLocalSinkState &>(lstate);
  VectorData vd;
  input.data_[input.ColumnCount() - 1].Orrify(input.GetSize(), vd);
  const auto *rids = reinterpret_cast<const int64_t *>(vd.data_);
  for (idx_t i = 0; i < input.GetSize(); i++) {
    ls.rows_.push_back(rids[vd.sel_->GetIndex(i)]);
  }
  return SinkResultType::NEED_MORE_INPUT;
}

void PhysicalParquetRowFetch::Combine(ExecutionContext & /*context*/, GlobalSinkState &gstate,
                                      LocalSinkState &lstate) const {
  auto &gs = static_cast<RowFetchGlobalSinkState &>(gstate);
  auto &ls = static_cast<RowFetchLocalSinkState &>(lstate);
  std::lock_guard lock(gs.mu_);
  gs.rows_.insert(gs.rows_.end(), ls.rows_.begin(), ls.rows_.end());
}

auto PhysicalParquetRowFetch::Finalize(ClientContext & /*context*/, GlobalSinkState &gstate, idx_t /*stage*/,
                                       idx_t /*task_idx*/, idx_t /*task_count*/) const -> SinkFinalizeType {
  auto &gs = static_cast<RowFetchGlobalSinkState &>(gstate);
  std::sort(gs.rows_.begin(), gs.rows_.end());
  // Walk the sorted rows and the row groups together, keeping only the groups holding a row.
  const auto &readers = snapshot_->snapshot_->readers_;
  idx_t row = 0;
  for (idx_t f = 0; f < readers.size() && row < gs.rows_.size(); f++) {
    const auto &groups = readers[f]->GetFileMetadata()->row_groups;
    idx_t start = 0;
    for (idx_t g = 0; g < groups.size(); g++) {
      const idx_t group_end = start + static_cast<idx_t>(groups[g].num_rows);
      const idx_t begin = row;
      while (row < gs.rows_.size() && gs.rows_[row] < MakeParquetRid(f, group_end)) {
        row++;
      }
      if (row > begin) {
        gs.morsels_.push_back({f, g, start, begin, row});
      }
      start = group_end;
    }
  }
  BUMBLEBEE_ENSURE(row == gs.rows_.size(), "row fetch: a row id lies outside the snapshot it came from");
  return SinkFinalizeType::READY;
}

auto PhysicalParquetRowFetch::GetGlobalSourceState(ClientContext &context, GlobalSinkState *own_sink_state) const
    -> std::unique_ptr<GlobalSourceState> {
  auto gs = std::make_unique<RowFetchGlobalSourceState>();
  gs->sink_ = static_cast<const RowFetchGlobalSinkState *>(own_sink_state);
  gs->snapshot_ = snapshot_->GetOrOpen(context, table_oid_, table_name_);
  const idx_t column_count = output_schema_->GetColumnCount();
  gs->column_ids_.assign(column_count, COLUMN_IDENTIFIER_ROW_ID);
  for (const auto c : columns_) {
    gs->column_ids_[c] = c;
  }
  gs->null_vectors_.resize(column_count);
  for (idx_t c = 0; c < column_count; c++) {
    if (gs->column_ids_[c] == COLUMN_IDENTIFIER_ROW_ID) {
      gs->null_columns_.push_back(c);
      gs->null_vectors_[c] = std::make_unique<Vector>(Value::Null(output_schema_->GetColumn(c).GetType()));
    }
  }
  return gs;
}

auto PhysicalParquetRowFetch::GetLocalSourceState(ExecutionContext & /*context*/, GlobalSourceState & /*gstate*/) const
    -> std::unique_ptr<LocalSourceState> {
  return std::make_unique<RowFetchLocalSourceState>();
}

auto PhysicalParquetRowFetch::GetData(ExecutionContext & /*context*/, DataChunk &output, GlobalSourceState &gstate,
                                      LocalSourceState &lstate) const -> SourceResultType {
  auto &gs = static_cast<RowFetchGlobalSourceState &>(gstate);
  auto &ls = static_cast<RowFetchLocalSourceState &>(lstate);
  while (true) {
    // Stop at the last wanted row: the rest of the row group is never decoded.
    if (ls.state_ && ls.next_row_ < ls.end_row_) {
      gs.snapshot_->readers_[ls.file_idx_]->Scan(*ls.state_, output);
      BUMBLEBEE_ENSURE(output.GetSize() > 0, "row fetch: a row group ended before its last wanted row");
      if (!gs.null_columns_.empty() &&
          output.data_[gs.null_columns_.front()].GetVectorType() != VectorType::CONSTANT_VECTOR) {
        for (const auto c : gs.null_columns_) {
          output.data_[c].Reference(*gs.null_vectors_[c]);
        }
      }
      return SourceResultType::HAVE_MORE_OUTPUT;
    }
    ls.state_.reset();
    const auto morsel_idx = gs.next_morsel_.fetch_add(1);
    if (morsel_idx >= gs.sink_->morsels_.size()) {
      return SourceResultType::FINISHED;
    }
    const auto &morsel = gs.sink_->morsels_[morsel_idx];
    ls.file_idx_ = morsel.file_idx_;
    ls.next_row_ = morsel.begin_;
    ls.end_row_ = morsel.end_;
    ls.state_ = std::make_unique<ParquetReaderScanState>();
    gs.snapshot_->readers_[morsel.file_idx_]->InitializeScan(*ls.state_, gs.column_ids_, {morsel.group_idx_});
    // The wanted rows are a filter that needs no column: it only turns positions into mask bits.
    const auto *rows = gs.sink_->rows_.data();
    const int64_t group_rid = MakeParquetRid(morsel.file_idx_, morsel.file_row_start_);
    ls.state_->filter_stages_.push_back(
        {{}, [&ls, rows, group_rid](DataChunk & /*chunk*/, idx_t count, parquet_filter_t &mask) {
           mask.ClearAll();
           const int64_t batch_rid = group_rid + static_cast<int64_t>(ls.state_->group_offset_);
           while (ls.next_row_ < ls.end_row_ && rows[ls.next_row_] < batch_rid + static_cast<int64_t>(count)) {
             mask.Set(static_cast<idx_t>(rows[ls.next_row_++] - batch_rid));
           }
         }});
  }
}

void PhysicalParquetRowFetch::BuildPipelines(Pipeline &current, PipelineBuilder &builder) const {
  current.source_ = this;
  auto &build = builder.CreateChildPipeline(current, *this);
  children_[0]->BuildPipelines(build, builder);
}

auto PhysicalParquetRowFetch::ParamsToString() const -> std::string {
  return fmt::format("{{ table={}, columns={} }}", table_name_, columns_.size());
}

}  // namespace bumblebee
