//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// buffer_pool_manager.cpp
//
// Identification: src/storage/buffer/buffer_pool_manager.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/buffer/buffer_pool_manager.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>  // NOLINT
#include <optional>
#include <shared_mutex>
#if defined(__linux__) && defined(__GLIBCXX__)
#include <pthread.h>
#endif
#include <utility>
#include <vector>

#include "common/macros.h"
#include "storage/common/spin_then_lock.h"

namespace bumblebee {

FrameHeader::FrameHeader(frame_id_t frame_id) : frame_id_(frame_id) { Reset(); }

FrameHeader::~FrameHeader() {
#if defined(__linux__) && defined(__GLIBCXX__)
  auto *native_latch = static_cast<pthread_rwlock_t *>(rwlatch_.native_handle());
  BUMBLEBEE_ENSURE(pthread_rwlock_destroy(native_latch) == 0, "failed to destroy frame latch");
#endif
}

auto FrameHeader::GetData() const -> const_data_ptr_t { return data_.get(); }

auto FrameHeader::GetDataMut() -> data_ptr_t { return data_.get(); }

void FrameHeader::ResetLatch() {
  // A frame's latch protects whichever logical page is currently bound to the frame. Resetting the
  // unlocked latch on reuse gives the next page a fresh synchronization identity and lock history.
  // Linux libstdc++ statically initializes its pthread rwlock, so reconstructing std::shared_mutex
  // alone emits no pthread destroy/init events and TSan retains the old page's lock-order edges.
#if defined(__linux__) && defined(__GLIBCXX__)
  auto *native_latch = static_cast<pthread_rwlock_t *>(rwlatch_.native_handle());
  BUMBLEBEE_ENSURE(pthread_rwlock_destroy(native_latch) == 0, "failed to destroy recycled frame latch");
  BUMBLEBEE_ENSURE(pthread_rwlock_init(native_latch, nullptr) == 0, "failed to initialize recycled frame latch");
#else
  std::destroy_at(&rwlatch_);
  std::construct_at(&rwlatch_);
#endif
}

void FrameHeader::Reset() {
  ResetLatch();
  pin_count_.store(0);
  is_dirty_ = false;
  page_id_ = std::nullopt;
}

BufferPoolManager::BufferPoolManager(size_t num_frames, DiskManager *disk_manager, page_id_t initial_next_page_id)
    : num_frames_(num_frames),
      first_new_page_id_(initial_next_page_id),
      next_page_id_(initial_next_page_id),
      replacer_(std::make_unique<ArcReplacer>(num_frames)),
      disk_scheduler_(std::make_unique<DiskScheduler>(disk_manager)) {
  // Room for the pointers only: the frames themselves are created as pages need them (TakeFrameLocked).
  frames_.reserve(num_frames);
}

BufferPoolManager::~BufferPoolManager() = default;

auto BufferPoolManager::Size() const -> size_t { return num_frames_; }

auto BufferPoolManager::NewPage() -> page_id_t {
  page_id_t page_id = INVALID_PAGE_ID;
  {
    std::lock_guard lk(alloc_latch_);
    if (!free_pages_.empty()) {
      page_id = free_pages_.back();  // reuse a reclaimed id (positional layout refills its slot)
      free_pages_.pop_back();
      if (page_id < first_new_page_id_) {
        reused_pages_.insert(page_id);
      }
    }
  }
  if (page_id == INVALID_PAGE_ID) {
    page_id = next_page_id_.fetch_add(1);
  }
  auto lk = SpinThenLock(latch_);
  fresh_pages_.insert(page_id);
  return page_id;
}

auto BufferPoolManager::TakeFrameLocked() -> std::optional<frame_id_t> {
  if (!free_frames_.empty()) {
    auto frame_id = free_frames_.back();
    free_frames_.pop_back();
    return frame_id;
  }
  if (frames_.size() < num_frames_) {
    auto frame_id = static_cast<frame_id_t>(frames_.size());
    frames_.push_back(std::make_shared<FrameHeader>(frame_id));
    return frame_id;
  }
  return std::nullopt;
}

auto BufferPoolManager::GetFreePages() -> std::vector<page_id_t> {
  std::lock_guard lk(alloc_latch_);
  return free_pages_;
}

void BufferPoolManager::SetFreePages(std::vector<page_id_t> free_pages) {
  std::lock_guard lk(alloc_latch_);
  free_pages_ = std::move(free_pages);
}

auto BufferPoolManager::DeletePage(page_id_t page_id) -> bool {
  {
    auto lk = SpinThenLock(latch_);
    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
      fresh_pages_.erase(page_id);  // allocated but never used
    } else {
      auto frame_id = it->second;
      BUMBLEBEE_ASSERT(frame_id < static_cast<frame_id_t>(frames_.size()), "Frame out of index");
      auto frame = frames_[frame_id];
      if (frame->pin_count_ > 0) {
        return false;  // still pinned — not deleted, id not reclaimed
      }
      page_table_.erase(it);
      frame->Reset();
      free_frames_.push_back(frame_id);
      replacer_->Remove(frame_id);
    }
  }

  disk_scheduler_->DeallocatePage(page_id);
  {
    std::lock_guard lk(alloc_latch_);
    free_pages_.push_back(page_id);  // reclaim the id so NewPage can reuse its (now zero-filled) slot
  }
  return true;
}

auto BufferPoolManager::EvictOneLocked(std::unique_lock<std::mutex> &lk) -> bool {
  auto frame_evicted = replacer_->Evict();
  if (frame_evicted == std::nullopt) {
    return false;  // every frame is pinned
  }
  auto frame_id = frame_evicted.value();
  BUMBLEBEE_ASSERT(frame_id < static_cast<frame_id_t>(frames_.size()), "Frame out of index");
  auto frame = frames_[frame_id];
  BUMBLEBEE_ASSERT(frame->page_id_ != std::nullopt, "page id is null of evicted frame");
  auto page_id = frame->page_id_.value();

  if (!frame->is_dirty_) {
    // Clean victim: no I/O, so recycle it entirely under the lock (the fast, common case).
    page_table_.erase(page_id);
    frame->Reset();
    free_frames_.push_back(frame_id);
    return true;
  }

  // Dirty victim: flush OUTSIDE the pool latch. Detach it and mark the page as flushing first, so a
  // concurrent fetch of this same page blocks on page_io_cv_ instead of scheduling a read that would
  // race the in-flight write. The victim is no longer in the page table, the free list, or the
  // replacer, so no other thread can touch it except by waiting on page_io_cv_.
  page_table_.erase(page_id);
  flushing_.insert(page_id);
  // The victim is unpinned and now unreachable, so its unlocked latch can shed the old page's lock
  // history before this thread acquires it while possibly holding unrelated caller page latches.
  frame->ResetLatch();
  lk.unlock();

  frame->rwlatch_.lock();  // exclusive; the victim is unpinned so no guard contends here
  bool ok = disk_scheduler_->WritePage(page_id, frame->data_.get());
  frame->rwlatch_.unlock();
  if (ok && !has_overwritten_pages_.load() && !IsNewPage(page_id)) {
    has_overwritten_pages_ = true;
  }

  lk.lock();
  flushing_.erase(page_id);
  page_io_cv_.notify_all();
  if (!ok) {
    // The write failed: the page is not safely on disk, so re-map it (data intact) and re-register
    // it in the replacer. The caller sees no free frame (out of memory) and can retry.
    page_table_[page_id] = frame_id;
    replacer_->RecordAccess(frame_id, page_id);
    replacer_->SetEvictable(frame_id, true);
    return false;
  }
  frame->Reset();
  free_frames_.push_back(frame_id);
  return true;
}

auto BufferPoolManager::CheckedPage(page_id_t page_id, AccessType access_type) -> std::shared_ptr<FrameHeader> {
  std::unique_ptr<data_t[]> buffer;  // for a frame that never held a page, see FrameHeader::data_
  while (true) {
    std::shared_ptr<FrameHeader> frame;
    bool needs_read = false;
    bool is_fresh = false;
    {
      auto lk = SpinThenLock(latch_);
      // A loading page is already mapped to its reserved frame, but its bytes are not readable yet.
      // An evicted page remains unavailable until its dirty write-back has completed.
      page_io_cv_.wait(
          lk, [&] { return loading_.find(page_id) == loading_.end() && flushing_.find(page_id) == flushing_.end(); });

      auto it = page_table_.find(page_id);
      if (it != page_table_.end()) {
        frame = frames_[it->second];
      } else {
        auto taken = TakeFrameLocked();
        if (!taken.has_value()) {
          if (!EvictOneLocked(lk)) {
            return nullptr;  // out of memory
          }
          continue;  // EvictOneLocked may have dropped the lock — restart and re-check the page table
        }

        auto frame_id = *taken;
        frame = frames_[frame_id];
        if (frame->data_ == nullptr) {
          if (buffer == nullptr) {
            // Allocate outside the latch: the allocator may have to grow the heap, and every scan
            // task opening a cold table would queue here behind that. Then look the page up again.
            free_frames_.push_back(frame_id);
            lk.unlock();
            buffer = std::make_unique<data_t[]>(PAGE_SIZE);  // value-init → zero-filled
            continue;
          }
          frame->data_ = std::move(buffer);
        }
        page_table_[page_id] = frame_id;
        frame->page_id_ = page_id;
        loading_.insert(page_id);
        is_fresh = fresh_pages_.erase(page_id) != 0;
        needs_read = true;
      }
      frame->pin_count_.fetch_add(1);
      replacer_->RecordAccess(frame->frame_id_, page_id, access_type);
      replacer_->SetEvictable(frame->frame_id_, false);
    }

    if (needs_read) {
      // The frame is reserved and hidden behind `loading_`, so it is safe to latch only after
      // releasing the pool mutex. Keeping that lock order is important: callers commonly fetch a
      // second page while already holding a page guard, which establishes frame -> pool ordering.
      // Taking a frame latch under the pool mutex here would create the reverse edge and a potential
      // deadlock (reported by ThreadSanitizer as a lock-order inversion).
      frame->rwlatch_.lock();
      if (is_fresh) {
        // Never written since it was allocated: it is all zeros by definition, so do not ask the disk.
        std::memset(frame->data_.get(), 0, PAGE_SIZE);
      } else {
        disk_scheduler_->ReadPage(page_id, frame->data_.get());
      }
      frame->rwlatch_.unlock();

      {
        auto lk = SpinThenLock(latch_);
        loading_.erase(page_id);
      }
      page_io_cv_.notify_all();
    }
    return frame;
  }
}

auto BufferPoolManager::CheckedWritePage(page_id_t page_id, AccessType access_type) -> std::optional<WritePageGuard> {
  auto frame = CheckedPage(page_id, access_type);
  if (frame == nullptr) {
    return std::nullopt;
  }
  return WritePageGuard(page_id, frame, replacer_.get(), &latch_, disk_scheduler_.get());
}

auto BufferPoolManager::CheckedReadPage(page_id_t page_id, AccessType access_type) -> std::optional<ReadPageGuard> {
  auto frame = CheckedPage(page_id, access_type);
  if (frame == nullptr) {
    return std::nullopt;
  }
  return ReadPageGuard(page_id, frame, replacer_.get(), &latch_, disk_scheduler_.get());
}

auto BufferPoolManager::WritePage(page_id_t page_id, AccessType access_type) -> WritePageGuard {
  auto guard_opt = CheckedWritePage(page_id, access_type);
  if (!guard_opt.has_value()) {
    std::fprintf(stderr, "\n`CheckedWritePage` failed to bring in page %d\n", page_id);
    std::abort();
  }
  return std::move(guard_opt).value();
}

auto BufferPoolManager::TryWritePage(page_id_t page_id, AccessType access_type) -> std::optional<WritePageGuard> {
  auto frame = CheckedPage(page_id, access_type);
  if (frame == nullptr) {
    std::fprintf(stderr, "\n`TryWritePage` failed to bring in page %d\n", page_id);
    std::abort();
  }

  WritePageGuard guard(std::try_to_lock, page_id, frame, replacer_.get(), &latch_, disk_scheduler_.get());
  if (guard.is_valid_) {
    return std::move(guard);
  }

  // CheckedPage pinned the frame before the non-blocking latch attempt. Undo that pin on failure so
  // a retry does not leak pins or make the frame permanently ineligible for eviction.
  auto lk = SpinThenLock(latch_);
  auto pin = frame->pin_count_.fetch_sub(1);
  BUMBLEBEE_ASSERT(pin > 0, "Pin underflow");
  if (pin == 1) {
    replacer_->SetEvictable(frame->frame_id_, true);
  }
  return std::nullopt;
}

auto BufferPoolManager::ReadPage(page_id_t page_id, AccessType access_type) -> ReadPageGuard {
  auto guard_opt = CheckedReadPage(page_id, access_type);
  if (!guard_opt.has_value()) {
    std::fprintf(stderr, "\n`CheckedReadPage` failed to bring in page %d\n", page_id);
    std::abort();
  }
  return std::move(guard_opt).value();
}

auto BufferPoolManager::FlushPage(page_id_t page_id) -> bool {
  std::shared_ptr<FrameHeader> frame;
  {
    auto lk = SpinThenLock(latch_);
    page_io_cv_.wait(lk, [&] { return loading_.find(page_id) == loading_.end(); });
    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
      return false;
    }
    auto frame_id = it->second;
    BUMBLEBEE_ASSERT(frame_id < static_cast<frame_id_t>(frames_.size()), "Frame out of index");
    frame = frames_[frame_id];

    frame->pin_count_.fetch_add(1);
    replacer_->SetEvictable(frame->frame_id_, false);
  }

  bool ok = true;
  frame->rwlatch_.lock();
  if (frame->is_dirty_) {
    ok = disk_scheduler_->WritePage(frame->page_id_.value(), frame->data_.get());
    frame->is_dirty_ = !ok;
  }
  frame->rwlatch_.unlock();

  auto pin = frame->pin_count_.fetch_sub(1);
  BUMBLEBEE_ASSERT(pin > 0, "Pin underflow");
  if (pin == 1) {
    auto lk = SpinThenLock(latch_);
    if (frame->pin_count_ == 0) {
      replacer_->SetEvictable(frame->frame_id_, true);
    }
  }
  return ok;
}

auto BufferPoolManager::GetAllPages() -> std::vector<page_id_t> {
  std::vector<page_id_t> pages;
  auto lk = SpinThenLock(latch_);
  pages.reserve(page_table_.size());
  for (auto &[pid, _] : page_table_) {
    pages.push_back(pid);
  }
  return pages;
}

auto BufferPoolManager::FlushAllPages() -> bool {
  bool ok = true;
  for (auto &page_id : GetAllPages()) {
    // A page that left memory since the snapshot was written by its eviction.
    ok = (FlushPage(page_id) || !GetPinCount(page_id).has_value()) && ok;
  }
  return ok;
}

auto BufferPoolManager::IsNewPage(page_id_t page_id) -> bool {
  if (page_id >= first_new_page_id_) {
    return true;
  }
  std::lock_guard lk(alloc_latch_);
  return reused_pages_.find(page_id) != reused_pages_.end();
}

auto BufferPoolManager::FlushNewPages() -> bool {
  bool ok = true;
  for (auto &page_id : GetAllPages()) {
    if (IsNewPage(page_id)) {
      ok = (FlushPage(page_id) || !GetPinCount(page_id).has_value()) && ok;
    }
  }
  return ok;
}

auto BufferPoolManager::HasDirtyPages() -> bool {
  std::vector<std::shared_ptr<FrameHeader>> frames;
  {
    auto lk = SpinThenLock(latch_);
    frames = frames_;
  }
  return std::any_of(frames.begin(), frames.end(), [](const auto &frame) {
    std::shared_lock lk(frame->rwlatch_);
    return frame->is_dirty_;
  });
}

auto BufferPoolManager::GetPinCount(page_id_t page_id) -> std::optional<size_t> {
  auto lk = SpinThenLock(latch_);
  auto it = page_table_.find(page_id);
  if (it == page_table_.end()) {
    return std::nullopt;
  }
  auto frame_id = it->second;
  BUMBLEBEE_ASSERT(frame_id < static_cast<frame_id_t>(frames_.size()), "Frame out of index");
  auto frame = frames_[frame_id];
  return frame->pin_count_.load();
}

}  // namespace bumblebee
