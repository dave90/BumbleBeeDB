//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// single_file_disk_manager.cpp
//
// Identification: src/storage/disk/single_file_disk_manager.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/disk/single_file_disk_manager.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <mutex>  // NOLINT
#include <string>

#include "common/exception.h"
#include "common/logger.h"

namespace bumblebee {

/** @return The byte offset of a page: a pure function of its id. */
static auto PageOffset(page_id_t page_id) -> off_t { return static_cast<off_t>(page_id) * PAGE_SIZE; }

/** @brief Force what was written through `fd` to stable storage. @return False on an I/O error. */
static auto SyncDescriptor(int fd) -> bool {
#ifdef F_FULLFSYNC
  // On macOS fsync leaves the bytes in the drive's own cache. Not every file system knows F_FULLFSYNC.
  if (fcntl(fd, F_FULLFSYNC) == 0) {
    return true;
  }
#endif
  int result = 0;
  do {
    result = fsync(fd);
  } while (result != 0 && errno == EINTR);
  return result == 0;
}

SingleFileDiskManager::SingleFileDiskManager(const std::filesystem::path &db_file)
    : fd_(open(db_file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666)) {
  if (fd_ < 0) {
    throw Exception("can't open db file");
  }

  // Adopt an existing file's size so a reopened database is NOT truncated (positional offsets mean the
  // file already holds every page N at N*PAGE_SIZE). Grow to the default minimum, but never shrink.
  const auto file_size = GetDbFileSize();
  page_capacity_ = std::max<size_t>(DEFAULT_DB_IO_SIZE, file_size / PAGE_SIZE);
  if (file_size == 0) {
    unsynced_folder_ = db_file.has_parent_path() ? db_file.parent_path() : std::filesystem::path(".");
  }
  if (file_size < page_capacity_ * PAGE_SIZE) {
    if (!Resize(page_capacity_)) {
      const std::string reason = std::strerror(errno);
      ShutDown();  // no destructor runs for a constructor that throws
      throw Exception("can't resize db file: " + reason);
    }
  }
}

SingleFileDiskManager::~SingleFileDiskManager() { ShutDown(); }

auto SingleFileDiskManager::Sync() -> bool {
  if (!SyncDescriptor(fd_)) {
    LOG_DEBUG("I/O error while syncing the db file");
    return false;
  }
  if (!unsynced_folder_.empty()) {
    // A new file can only be found again once its folder is on disk too. Some file systems cannot sync a
    // folder, which is no reason to refuse the data, so an error here is not one of the caller's.
    const int folder = open(unsynced_folder_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder >= 0) {
      SyncDescriptor(folder);
      close(folder);
    }
    unsynced_folder_.clear();
  }
  return true;
}

void SingleFileDiskManager::ShutDown() {
  if (fd_ >= 0) {
    close(fd_);
    fd_ = -1;
  }
}

auto SingleFileDiskManager::Resize(size_t pages) -> bool {
  return ftruncate(fd_, static_cast<off_t>(pages * PAGE_SIZE)) == 0;
}

auto SingleFileDiskManager::EnsureCapacity(page_id_t page_id) -> bool {
  const auto needed = static_cast<size_t>(page_id) + 1;  // pages [0, page_id] must fit
  if (needed <= page_capacity_.load(std::memory_order_acquire)) {
    return true;
  }
  std::scoped_lock lock(grow_latch_);
  auto capacity = page_capacity_.load(std::memory_order_relaxed);
  if (needed <= capacity) {
    return true;  // another writer grew the file meanwhile
  }
  while (capacity < needed) {
    capacity *= 2;
  }
  // Published after the file has grown: a writer that sees the new capacity never writes past the end,
  // where this resize could still cut its page off.
  if (!Resize(capacity)) {
    return false;
  }
  page_capacity_.store(capacity, std::memory_order_release);
  return true;
}

auto SingleFileDiskManager::WriteAt(page_id_t page_id, const_data_ptr_t data) -> bool {
  const auto offset = PageOffset(page_id);
  size_t written = 0;
  while (written < PAGE_SIZE) {
    const auto n = pwrite(fd_, data + written, PAGE_SIZE - written, offset + static_cast<off_t>(written));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    written += static_cast<size_t>(n);
  }
  return true;
}

auto SingleFileDiskManager::WritePage(page_id_t page_id, const_data_ptr_t page_data) -> bool {
  if (page_id < 0) {
    return false;
  }
  if (!EnsureCapacity(page_id) || !WriteAt(page_id, page_data)) {
    LOG_DEBUG("I/O error while writing page %d", page_id);
    return false;
  }
  num_writes_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

auto SingleFileDiskManager::ReadPage(page_id_t page_id, data_ptr_t page_data) -> bool {
  if (page_id < 0) {
    std::memset(page_data, 0, PAGE_SIZE);
    return false;
  }
  const auto offset = PageOffset(page_id);
  size_t done = 0;
  while (done < PAGE_SIZE) {
    const auto n = pread(fd_, page_data + done, PAGE_SIZE - done, offset + static_cast<off_t>(done));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      LOG_DEBUG("I/O error while reading page %d", page_id);
      return false;
    }
    if (n == 0) {
      // The end of the file. A never-written page reads back as zeros; a read never allocates.
      std::memset(page_data + done, 0, PAGE_SIZE - done);
      break;
    }
    done += static_cast<size_t>(n);
  }
  return true;
}

auto SingleFileDiskManager::DeletePage(page_id_t page_id) -> void {
  if (page_id < 0 || static_cast<size_t>(page_id) >= page_capacity_.load(std::memory_order_acquire)) {
    return;  // beyond the end of the file: nothing on disk to clear (idempotent)
  }
  // Zero-fill the slot so a subsequent read of this page sees an empty page. The id itself is
  // reclaimed for reuse by the buffer pool's free list, not here.
  static constexpr std::array<data_t, PAGE_SIZE> kZeros{};
  if (!WriteAt(page_id, kZeros.data())) {
    LOG_DEBUG("I/O error while deleting page %d", page_id);
  }
}

auto SingleFileDiskManager::GetDbFileSize() -> size_t {
  struct stat stat_buf{};
  if (fstat(fd_, &stat_buf) != 0) {
    LOG_DEBUG("I/O error: fail to get db file size");
    return 0;
  }
  return static_cast<size_t>(stat_buf.st_size);
}

}  // namespace bumblebee
