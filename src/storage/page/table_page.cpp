//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// table_page.cpp
//
// Identification: src/storage/page/table_page.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/page/table_page.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <tuple>
#include <vector>

#include "common/config.h"
#include "common/exception.h"
#include "common/macros.h"

namespace bumblebee {

/** @brief Has the version stamped `ts` been committed (or rolled back), so that nobody needs its spare bytes? */
static auto IsSettled(timestamp_t ts) -> bool { return ts < TXN_START_ID; }

void TablePage::Init() {
  next_page_id_ = INVALID_PAGE_ID;
  num_tuples_ = 0;
  num_deleted_tuples_ = 0;
}

auto TablePage::GetNextRowOffset(uint16_t row_size) const -> std::optional<uint16_t> {
  size_t slot_end_offset;
  if (num_tuples_ > 0) {
    const auto &[offset, size, meta] = tuple_info_[num_tuples_ - 1];
    slot_end_offset = offset;
  } else {
    slot_end_offset = PAGE_SIZE;
  }

  auto offset_size = TABLE_PAGE_HEADER_SIZE + TUPLE_INFO_SIZE * (num_tuples_ + 1);
  // Bug #1: reject before the unsigned subtraction can wrap. A row larger than the space left
  // (or than the page) never yields a bogus offset that would corrupt the heap on memcpy.
  if (static_cast<size_t>(row_size) > slot_end_offset || slot_end_offset - row_size < offset_size) {
    return std::nullopt;
  }
  return static_cast<uint16_t>(slot_end_offset - row_size);
}

auto TablePage::InsertRow(const TupleMeta &meta, const_data_ptr_t row_data, uint16_t row_size) -> std::optional<uint16_t> {
  auto row_offset = GetNextRowOffset(row_size);
  if (!row_offset.has_value()) {
    const auto spare = SpareBytes([](const TupleMeta &other) { return IsSettled(other.ts_); });
    if (spare == 0 || FreeBytes(1) + static_cast<int64_t>(spare) < row_size) {
      return std::nullopt;
    }
    Repack(0, 0, 0);
    row_offset = GetNextRowOffset(row_size);
  }
  auto slot = num_tuples_;
  tuple_info_[slot] = std::make_tuple(*row_offset, row_size, meta);
  num_tuples_++;
  std::memcpy(page_start_ + *row_offset, row_data, row_size);
  return slot;
}

void TablePage::UpdateTupleMeta(const TupleMeta &meta, uint16_t slot) {
  if (slot >= num_tuples_) {
    throw Exception("Slot out of range");
  }
  auto &[offset, size, old_meta] = tuple_info_[slot];
  if (!old_meta.is_deleted_ && meta.is_deleted_) {
    num_deleted_tuples_++;
  }
  tuple_info_[slot] = std::make_tuple(offset, size, meta);
}

auto TablePage::GetRow(uint16_t slot) const -> std::tuple<TupleMeta, const_data_ptr_t, uint16_t> {
  if (slot >= num_tuples_) {
    throw Exception("Slot out of range");
  }
  const auto &[offset, size, meta] = tuple_info_[slot];
  return {meta, reinterpret_cast<const_data_ptr_t>(page_start_ + offset), size};
}

auto TablePage::GetTupleMeta(uint16_t slot) const -> TupleMeta {
  if (slot >= num_tuples_) {
    throw Exception("Slot out of range");
  }
  const auto &[offset, size, meta] = tuple_info_[slot];
  return meta;
}

void TablePage::UpdateRowInPlaceUnsafe(const TupleMeta &meta, const_data_ptr_t row_data, uint16_t row_size, uint16_t slot) {
  if (slot >= num_tuples_) {
    throw Exception("Slot out of range");
  }
  auto &[offset, size, old_meta] = tuple_info_[slot];
  if (size != row_size) {
    throw Exception("Row size mismatch");
  }
  if (!old_meta.is_deleted_ && meta.is_deleted_) {
    num_deleted_tuples_++;
  }
  tuple_info_[slot] = std::make_tuple(offset, size, meta);
  std::memcpy(page_start_ + offset, row_data, row_size);
}

auto TablePage::FreeBytes(uint16_t new_slots) const -> int64_t {
  const auto rows_begin = static_cast<int64_t>(RowsEnd(num_tuples_));
  return rows_begin - static_cast<int64_t>(TABLE_PAGE_HEADER_SIZE + TUPLE_INFO_SIZE * (num_tuples_ + new_slots));
}

template <class Fn>
auto TablePage::SpareBytes(Fn &&usable) const -> size_t {
  size_t spare = 0;
  for (uint16_t i = 0; i < num_tuples_; i++) {
    const auto &[offset, size, meta] = tuple_info_[i];
    if (usable(meta)) {
      spare += GetRoom(i) - size;
    }
  }
  return spare;
}

void TablePage::Repack(uint16_t slot, size_t extra, timestamp_t ts) {
  std::vector<size_t> rooms(num_tuples_);
  auto free = static_cast<size_t>(FreeBytes(0));
  for (uint16_t i = 0; i < num_tuples_; i++) {
    const auto &[offset, size, meta] = tuple_info_[i];
    rooms[i] = GetRoom(i);
    if (IsSettled(meta.ts_) && (i != slot || extra == 0)) {
      free += rooms[i] - size;
      rooms[i] = size;
    }
  }
  if (extra > 0) {
    auto missing = extra - std::min(extra, free);
    for (uint16_t i = 0; i < num_tuples_ && missing > 0; i++) {
      const auto &[offset, size, meta] = tuple_info_[i];
      if (i != slot && meta.ts_ == ts) {
        const auto taken = std::min(missing, rooms[i] - size);
        rooms[i] -= taken;
        missing -= taken;
      }
    }
    rooms[slot] += extra;
  }

  const std::vector<char> old_page(page_start_, page_start_ + PAGE_SIZE);
  size_t end = PAGE_SIZE;
  for (uint16_t i = 0; i < num_tuples_; i++) {
    auto &[offset, size, meta] = tuple_info_[i];
    end -= rooms[i];
    std::memcpy(page_start_ + end, old_page.data() + offset, size);
    offset = static_cast<uint16_t>(end);
  }
}

auto TablePage::UpdateRow(const TupleMeta &meta, const_data_ptr_t row_data, uint16_t row_size, uint16_t slot) -> bool {
  if (slot >= num_tuples_) {
    throw Exception("Slot out of range");
  }
  const size_t room = GetRoom(slot);
  if (row_size > room) {
    const size_t extra = row_size - room;
    const auto free = static_cast<size_t>(FreeBytes(0));
    if (extra <= free) {
      // Slide the rows below, one contiguous block, towards the slot array.
      const size_t rows_begin = RowsEnd(num_tuples_);
      std::memmove(page_start_ + rows_begin - extra, page_start_ + rows_begin,
                   std::get<0>(tuple_info_[slot]) - rows_begin);
      for (uint16_t i = slot; i < num_tuples_; i++) {
        auto &offset = std::get<0>(tuple_info_[i]);
        offset = static_cast<uint16_t>(offset - extra);
      }
    } else {
      const auto spare =
          SpareBytes([&](const TupleMeta &other) { return IsSettled(other.ts_) || other.ts_ == meta.ts_; });
      // The slot's own spare bytes are part of its room already.
      const auto &[offset, size, old_meta] = tuple_info_[slot];
      const bool counted = IsSettled(old_meta.ts_) || old_meta.ts_ == meta.ts_;
      if (extra > free + spare - (counted ? room - size : 0)) {
        return false;
      }
      Repack(slot, extra, meta.ts_);
    }
  }

  auto &[offset, size, old_meta] = tuple_info_[slot];
  if (!old_meta.is_deleted_ && meta.is_deleted_) {
    num_deleted_tuples_++;
  }
  size = row_size;
  old_meta = meta;
  std::memcpy(page_start_ + offset, row_data, row_size);
  return true;
}

void TablePage::DropDeletedRow(uint16_t slot) {
  BUMBLEBEE_ASSERT(slot < num_tuples_ && std::get<2>(tuple_info_[slot]).is_deleted_,
                   "only a deleted row can be dropped");
  std::get<1>(tuple_info_[slot]) = 0;
}

}  // namespace bumblebee
