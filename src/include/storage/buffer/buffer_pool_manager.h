//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// buffer_pool_manager.h
//
// Identification: src/include/storage/buffer/buffer_pool_manager.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <condition_variable>  // NOLINT
#include <list>
#include <memory>
#include <mutex>  // NOLINT
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/config.h"
#include "storage/buffer/arc_replacer.h"
#include "storage/disk/disk_scheduler.h"
#include "storage/page/page_guard.h"

namespace bumblebee {

class BufferPoolManager;
class ReadPageGuard;
class WritePageGuard;

/**
 * @brief Metadata for one frame of the buffer pool: the latch, pin count, dirty flag, and data.
 *
 * Each frame allocates its own `data_` buffer (rather than carving from one big block) so that
 * AddressSanitizer catches any out-of-bounds page access during development.
 */
class FrameHeader {
  friend class BufferPoolManager;
  friend class ReadPageGuard;
  friend class WritePageGuard;

 public:
  explicit FrameHeader(frame_id_t frame_id);
  ~FrameHeader();

 private:
  auto GetData() const -> const_data_ptr_t;
  auto GetDataMut() -> data_ptr_t;
  void ResetLatch();
  void Reset();

  /** The index of this frame in the buffer pool. */
  const frame_id_t frame_id_;

  /**
   * The reader/writer latch — a read guard holds it shared, a write guard exclusive.
   * Reset whenever this frame is recycled, so its synchronization identity belongs to the current
   * logical page rather than accumulating lock-order history across unrelated pages.
   */
  std::shared_mutex rwlatch_;

  /** How many guards currently pin this frame in memory. */
  std::atomic<size_t> pin_count_;

  /** Whether the page has been modified since it was read in. */
  bool is_dirty_;

  /**
   * The page's data: a fixed PAGE_SIZE heap buffer (its own allocation so ASan flags OOB access).
   *
   * The pool is sized for the worst case (`BUFFER_POOL_SIZE` frames), and allocating every buffer
   * up front means zero-filling hundreds of megabytes at startup that a short query never touches
   * — a fixed cost bigger than most queries. A frame therefore takes its buffer the first time it
   * is bound to a page, and keeps it afterwards (a Reset back to the free list does not give it
   * up), so nothing on the steady-state path allocates.
   */
  std::unique_ptr<data_t[]> data_;

  /** The page currently in this frame, or nullopt when free. */
  std::optional<page_id_t> page_id_;
};

/**
 * @brief Moves pages between memory frames and the disk backend, caching hot pages.
 *
 * The buffer pool hands out `page_id`s from a monotonic counter (`NewPage`) and materializes a page
 * lazily the first time it is read or written. Pages are accessed exclusively through page guards.
 */
class BufferPoolManager {
 public:
  BufferPoolManager(size_t num_frames, DiskManager *disk_manager, page_id_t initial_next_page_id = 0);
  ~BufferPoolManager();

  BufferPoolManager(const BufferPoolManager &) = delete;
  auto operator=(const BufferPoolManager &) -> BufferPoolManager & = delete;
  BufferPoolManager(BufferPoolManager &&) = delete;
  auto operator=(BufferPoolManager &&) -> BufferPoolManager & = delete;

  /** @return The number of frames in the pool. */
  auto Size() const -> size_t;

  /** @return A freshly allocated page id: a reclaimed one from the free list, else the next new id. */
  auto NewPage() -> page_id_t;

  /** @brief Delete a page from memory and disk, reclaiming its id for reuse. False if it is pinned. */
  auto DeletePage(page_id_t page_id) -> bool;

  // --- Allocator persistence (for the durable Database owner) ---------------------------------

  /** @return The next-new-id high-water mark (ids below this were handed out at some point). */
  auto GetNextPageId() const -> page_id_t { return next_page_id_.load(); }

  /** @return A snapshot of the free list of reclaimed, reusable page ids. `NewPage` takes the last one first. */
  auto GetFreePages() -> std::vector<page_id_t>;

  /** @brief Restore the free list of reusable page ids (on reopen). */
  void SetFreePages(std::vector<page_id_t> free_pages);

  /**
   * @brief Allocate a fresh page id by bumping the high-water mark only, bypassing the free list.
   *
   * Used for pages the buffer pool never sees (the catalog chain). It changes only the fixed-width
   * high-water mark, so a record that embeds the allocator state keeps its size.
   */
  auto AllocateRawPageId() -> page_id_t { return next_page_id_.fetch_add(1); }

  /** @brief Acquire an exclusive write guard, or nullopt if the pool is out of frames. */
  auto CheckedWritePage(page_id_t page_id, AccessType access_type = AccessType::Unknown) -> std::optional<WritePageGuard>;

  /** @brief Acquire a shared read guard, or nullopt if the pool is out of frames. */
  auto CheckedReadPage(page_id_t page_id, AccessType access_type = AccessType::Unknown) -> std::optional<ReadPageGuard>;

  /** @brief Acquire a write guard, aborting the process if the pool is out of frames. */
  auto WritePage(page_id_t page_id, AccessType access_type = AccessType::Unknown) -> WritePageGuard;

  /**
   * @brief Try once to acquire an exclusive guard without waiting on the page latch.
   *
   * Returns nullopt when another guard holds the page. Like WritePage, aborts if the pool is out of
   * frames; callers may therefore retry nullopt only when their higher-level locking guarantees that
   * the current holder will make progress.
   */
  auto TryWritePage(page_id_t page_id, AccessType access_type = AccessType::Unknown) -> std::optional<WritePageGuard>;

  /** @brief Acquire a read guard, aborting the process if the pool is out of frames. */
  auto ReadPage(page_id_t page_id, AccessType access_type = AccessType::Unknown) -> ReadPageGuard;

  /**
   * @brief Flush a page to disk under its latch.
   * @return False if the page is not in memory, or if the write failed: the page then stays dirty.
   */
  auto FlushPage(page_id_t page_id) -> bool;

  /** @brief Flush every in-memory page to disk. @return False if a write failed: that page stays dirty. */
  auto FlushAllPages() -> bool;

  /**
   * @brief Flush the in-memory pages that were allocated since the pool was created.
   *
   * They are the ones a catalog saved before that does not use, so writing them cannot damage what it leads to.
   * @return False if a write failed: that page stays dirty.
   */
  auto FlushNewPages() -> bool;

  /** @return Whether an eviction wrote a page in place that was allocated before the pool was created. */
  auto HasOverwrittenPages() const -> bool { return has_overwritten_pages_.load(); }

  /** @return Whether an in-memory page has changes that are not in the file. */
  auto HasDirtyPages() -> bool;

  /** @brief The pin count of a page, or nullopt if it is not in memory. */
  auto GetPinCount(page_id_t page_id) -> std::optional<size_t>;

 private:
  /** @brief Bring a page into a frame, pin it, and return it (nullptr on out-of-memory). */
  auto CheckedPage(page_id_t page_id, AccessType access_type) -> std::shared_ptr<FrameHeader>;

  /**
   * @brief Free one frame so a caller can reuse it, flushing a dirty victim to disk *outside* the pool
   * latch (`lk` is passed in and released around the I/O).
   *
   * The victim is detached from the page table and registered in `flushing_` before the lock is
   * dropped, so a concurrent fetch of that same page waits on `page_io_cv_` rather than racing a read
   * against the in-flight write. @return true if a frame was freed; false on out-of-memory / I/O error.
   */
  auto EvictOneLocked(std::unique_lock<std::mutex> &lk) -> bool;

  /**
   * @brief Take an unused frame, creating one while the pool is below its size. Needs the pool latch.
   *
   * @return The frame id, or nullopt when every frame holds a page and one must be evicted.
   */
  auto TakeFrameLocked() -> std::optional<frame_id_t>;

  /** @return Whether the page was allocated, from the free list or not, since the pool was created. */
  auto IsNewPage(page_id_t page_id) -> bool;

  /** @return The page ids currently resident, snapshotted under the pool latch. */
  auto GetAllPages() -> std::vector<page_id_t>;

  const size_t num_frames_;
  /** The high-water mark the pool was created with: ids from here on are new. */
  const page_id_t first_new_page_id_;
  std::atomic<page_id_t> next_page_id_;
  /** Guards `free_pages_`, the list of reclaimed page ids `NewPage` reuses before `next_page_id_`. */
  std::mutex alloc_latch_;
  std::vector<page_id_t> free_pages_;
  /** The ids below `first_new_page_id_` that `NewPage` took from the free list. Also under `alloc_latch_`. */
  std::unordered_set<page_id_t> reused_pages_;
  /** See `HasOverwrittenPages`. */
  std::atomic<bool> has_overwritten_pages_{false};

  /** The pool latch: guards `frames_`, `page_table_`, `free_frames_`, `replacer_`, and page I/O state. */
  std::mutex latch_;
  /** Created on demand, up to `num_frames_`: building all of them up front costs more than a short query. */
  std::vector<std::shared_ptr<FrameHeader>> frames_;
  std::unordered_map<page_id_t, frame_id_t> page_table_;
  /** Frames that were created and hold no page now. */
  std::list<frame_id_t> free_frames_;
  /** Pages allocated by `NewPage` and not fetched yet: their first fetch zero-fills instead of reading. */
  std::unordered_set<page_id_t> fresh_pages_;
  std::unique_ptr<ArcReplacer> replacer_;
  /** Pages whose initial read is in flight. Fetches wait until their frame is fully populated. */
  std::unordered_set<page_id_t> loading_;
  /** Pages with an eviction write-back in flight; a fetch of one waits on `page_io_cv_`. */
  std::unordered_set<page_id_t> flushing_;
  std::condition_variable page_io_cv_;

  std::unique_ptr<DiskScheduler> disk_scheduler_;
};

}  // namespace bumblebee
