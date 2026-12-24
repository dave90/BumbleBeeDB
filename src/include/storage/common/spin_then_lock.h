//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// spin_then_lock.h
//
// Identification: src/include/storage/common/spin_then_lock.h
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#pragma once

#include <mutex>  // NOLINT

namespace bumblebee {

/** How often `SpinThenLock` retries before it sleeps: a few microseconds, about what a sleep costs. */
static constexpr int LOCK_SPIN_TRIES = 200;

/** @brief Tell the CPU that this is a busy-wait loop. */
inline void CpuRelax() {
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__)
  __asm__ __volatile__("yield");
#endif
}

/**
 * @brief Lock a mutex that is held for well under a microsecond at a time, but taken very often.
 *
 * A plain `lock()` puts the thread to sleep as soon as the mutex is taken, and going to sleep and being
 * woken costs many times what the holder needs to finish. Trying again for a moment avoids nearly all of
 * those sleeps; a thread that still has no luck then sleeps like any other.
 *
 * @param mutex The mutex to lock.
 * @return The held lock.
 */
inline auto SpinThenLock(std::mutex &mutex) -> std::unique_lock<std::mutex> {
  std::unique_lock lock(mutex, std::try_to_lock);
  for (int i = 0; !lock.owns_lock() && i < LOCK_SPIN_TRIES; i++) {
    CpuRelax();
    (void)lock.try_lock();
  }
  if (!lock.owns_lock()) {
    lock.lock();
  }
  return lock;
}

}  // namespace bumblebee
