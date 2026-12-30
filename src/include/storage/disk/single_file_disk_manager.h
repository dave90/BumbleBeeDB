//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// single_file_disk_manager.h
//
// Identification: src/include/storage/disk/single_file_disk_manager.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <filesystem>
#include <mutex>  // NOLINT

#include "storage/disk/disk_manager.h"

namespace bumblebee {

/**
 * @brief A disk manager that stores every page in a single file at a fixed, self-describing offset.
 *
 * Page N lives at byte offset `N * PAGE_SIZE` — the offset is a pure function of the id, so nothing
 * needs to be persisted to locate a page and the file survives a restart with no in-memory mapping to
 * rebuild. A never-written (or deleted) page reads back as zeros; deleting a page zero-fills its slot.
 * Page-id reuse (reclaiming a deleted slot) is the buffer pool's responsibility via its free list.
 * Pages are read and written with positional system calls, so any number of threads can do IO at once;
 * the buffer pool never has two of them on the same page.
 * There is no log / write-ahead subsystem here — crash recovery is a later milestone.
 */
class SingleFileDiskManager : public DiskManager {
 public:
  explicit SingleFileDiskManager(const std::filesystem::path &db_file);

  ~SingleFileDiskManager() override;

  auto WritePage(page_id_t page_id, const_data_ptr_t page_data) -> bool override;

  auto ReadPage(page_id_t page_id, data_ptr_t page_data) -> bool override;

  auto DeletePage(page_id_t page_id) -> void override;

  /**
   * @brief Force every page written so far to stable storage, so that it survives a power cut.
   * @return False if the device reported an error. What was written since the last call may then be lost, and
   *         calling again does not tell: the kernel reports a failed write-back once.
   */
  auto Sync() -> bool;

  /**
   * @brief Make sure that no later write reaches stable storage before every page written so far.
   *
   * That is all a caller needs who is going to call `Sync` anyway, and on macOS it is much cheaper. Elsewhere
   * it is a `Sync`.
   * @return False if the device reported an error, as for `Sync`.
   */
  auto SyncBarrier() -> bool;

  /** @brief Close the file. Safe to call more than once, but not while a page is read or written. */
  void ShutDown();

  /** @return The number of successful page writes. */
  auto GetNumWrites() const -> int { return num_writes_.load(std::memory_order_relaxed); }

  /** @return The size of the database file in bytes, or 0 if it cannot be stat'd. */
  auto GetDbFileSize() -> size_t;

 private:
  /**
   * @brief Ensure the file is large enough to hold `page_id` (grow, doubling capacity, if needed).
   * @return False if the file could not grow.
   */
  auto EnsureCapacity(page_id_t page_id) -> bool;

  /** @brief Set the file's size, in pages. @return False on an error. */
  auto Resize(size_t pages) -> bool;

  /** @brief Write one whole page at its offset. @return False on an I/O error. */
  auto WriteAt(page_id_t page_id, const_data_ptr_t data) -> bool;

  std::atomic<int> num_writes_{0};

  /** The number of pages the file is currently sized for. Doubles on demand; never shrinks. */
  std::atomic<size_t> page_capacity_{0};

  /** Lets one writer at a time grow the file. */
  std::mutex grow_latch_;

  /** The folder whose entry for a file created here is not on stable storage yet, else empty. */
  std::filesystem::path unsynced_folder_;

  /** The open file, or -1 once closed. */
  int fd_{-1};
};

}  // namespace bumblebee
