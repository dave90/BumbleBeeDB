//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// spill_collection.cpp
//
// Identification: src/execution/spill/spill_collection.cpp
//
// Copyright (C) 2026 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "execution/spill/spill_collection.h"

#include <algorithm>
#include <cstring>

#include "storage/buffer/buffer_pool_manager.h"
#include "storage/page/table_page.h"

namespace bumblebee {

/** @brief The heap's scan, plus the overflowed strings put back in their rows. */
class SpillScan : public TableScan {
 public:
  SpillScan(const SpillCollection &spill, std::unique_ptr<TableScan> scan) : spill_(spill), scan_(std::move(scan)) {}

  auto Next(DataChunk &out, Vector *row_ids) -> bool override {
    payloads_.clear();
    auto &rids = row_ids != nullptr ? *row_ids : rids_;
    if (!scan_->Next(out, &rids)) {
      return false;
    }
    const auto *rid_data = FlatVector::GetData<int64_t>(rids);
    for (idx_t i = 0; i < out.GetSize(); i++) {
      const auto row = spill_.overflow_rows_.find(rid_data[i]);
      if (row == spill_.overflow_rows_.end()) {
        continue;
      }
      for (const auto &overflow : row->second) {
        auto &payload = payloads_.emplace_back(std::make_unique_for_overwrite<char[]>(overflow.length_));
        spill_.ReadOverflow(overflow.start_, overflow.length_, payload.get());
        FlatVector::GetData<string_t>(out.data_[overflow.col_])[i] = string_t(payload.get(), overflow.length_);
      }
    }
    return true;
  }

 private:
  const SpillCollection &spill_;
  std::unique_ptr<TableScan> scan_;
  Vector rids_{LogicalType{LogicalTypeId::BIGINT}};
  /** The current chunk's overflowed strings: owned here, like the heap's own strings are by its page. */
  std::vector<std::unique_ptr<char[]>> payloads_;
};

void SpillCollection::Free() {
  if (freed_) {
    return;
  }
  freed_ = true;
  heap_->FreeAllPages();
  for (const auto page_id : overflow_pages_) {
    bpm_->DeletePage(page_id);
  }
  overflow_pages_.clear();
  overflow_rows_.clear();
}

void SpillCollection::Append(DataChunk &chunk) {
  BUMBLEBEE_ASSERT(!freed_, "SpillCollection::Append after Free");
  if (!heap_->GetLayout().AllConstant()) {
    auto sizes = heap_->ComputeRowSizes(chunk);
    if (std::any_of(sizes.begin(), sizes.end(), [](uint32_t size) { return size > TablePage::MAX_ROW_SIZE; })) {
      AppendOversized(chunk, sizes);
      return;
    }
  }
  Vector rids{LogicalType{LogicalTypeId::BIGINT}};
  heap_->Append(chunk, rids);
  count_.fetch_add(chunk.GetSize(), std::memory_order_relaxed);
}

void SpillCollection::AppendOversized(DataChunk &chunk, std::vector<uint32_t> &sizes) {
  const idx_t count = chunk.GetSize();
  const auto &types = heap_->GetLayout().GetTypes();

  // The same rows, but with string columns whose handles can be changed. They still view the bytes of
  // `chunk`, which outlives the append.
  DataChunk trimmed;
  trimmed.InitializeEmpty(types);
  std::vector<idx_t> string_cols;
  auto col_data = chunk.Orrify();
  for (idx_t col = 0; col < types.size(); col++) {
    if (types[col].GetPhysicalType() != PhysicalType::STRING) {
      trimmed.data_[col].Reference(chunk.data_[col]);
      continue;
    }
    string_cols.push_back(col);
    Vector strings(types[col], std::max<idx_t>(count, 1));
    auto *target = FlatVector::GetData<string_t>(strings);
    const auto *source = reinterpret_cast<const string_t *>(col_data[col].data_);
    for (idx_t i = 0; i < count; i++) {
      const auto idx = col_data[col].sel_->GetIndex(i);
      if (col_data[col].validity_ == nullptr || col_data[col].validity_->RowIsValid(idx)) {
        target[i] = source[idx];
      } else {
        target[i] = string_t("", 0);
        strings.SetInvalid(i);
      }
    }
    trimmed.data_[col].Reference(strings);
  }
  trimmed.SetCardinality(count);

  std::vector<std::vector<OverflowString>> overflow(count);
  {
    std::lock_guard lock(overflow_mu_);
    for (idx_t i = 0; i < count; i++) {
      // The longest string first, so that as few as possible move. A NULL one has length 0.
      while (sizes[i] > TablePage::MAX_ROW_SIZE) {
        string_t *longest = nullptr;
        idx_t longest_col = 0;
        for (const auto col : string_cols) {
          auto &candidate = FlatVector::GetData<string_t>(trimmed.data_[col])[i];
          if (longest == nullptr || candidate.Size() > longest->Size()) {
            longest = &candidate;
            longest_col = col;
          }
        }
        const auto length = static_cast<uint32_t>(longest->Size());
        if (length == 0) {
          break;  // the fixed-size columns alone are too wide: the heap's append reports it
        }
        overflow[i].push_back({longest_col, WriteOverflow(longest->GetDataUnsafe(), length), length});
        sizes[i] -= length;
        *longest = string_t("", 0);
      }
    }
  }

  Vector rids{LogicalType{LogicalTypeId::BIGINT}};
  heap_->Append(trimmed, rids);
  const auto *rid_data = FlatVector::GetData<int64_t>(rids);
  {
    std::lock_guard lock(overflow_mu_);
    for (idx_t i = 0; i < count; i++) {
      if (!overflow[i].empty()) {
        overflow_rows_.emplace(rid_data[i], std::move(overflow[i]));
      }
    }
  }
  count_.fetch_add(count, std::memory_order_relaxed);
}

auto SpillCollection::WriteOverflow(const char *data, uint32_t len) -> uint64_t {
  const auto start = overflow_size_;
  while (len > 0) {
    const auto offset = overflow_size_ % PAGE_SIZE;
    if (offset == 0) {
      overflow_pages_.push_back(bpm_->NewPage());
    }
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(len, PAGE_SIZE - offset));
    auto guard = bpm_->WritePage(overflow_pages_.back());
    std::memcpy(guard.GetDataMut() + offset, data, n);
    data += n;
    len -= n;
    overflow_size_ += n;
  }
  return start;
}

void SpillCollection::ReadOverflow(uint64_t start, uint32_t len, char *out) const {
  while (len > 0) {
    const auto offset = start % PAGE_SIZE;
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(len, PAGE_SIZE - offset));
    auto guard = bpm_->ReadPage(overflow_pages_[start / PAGE_SIZE]);
    std::memcpy(out, guard.GetData() + offset, n);
    out += n;
    len -= n;
    start += n;
  }
}

auto SpillCollection::MakeScan() -> std::unique_ptr<TableScan> {
  BUMBLEBEE_ASSERT(!freed_, "SpillCollection::MakeScan after Free");
  auto scan = heap_->MakeScan();
  if (overflow_rows_.empty()) {
    return scan;
  }
  return std::make_unique<SpillScan>(*this, std::move(scan));
}

}  // namespace bumblebee
