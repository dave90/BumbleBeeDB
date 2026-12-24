//===----------------------------------------------------------------------===//
//
//                         BumbleBee
//
// spin_then_lock_test.cpp
//
// Identification: test/unit/storage/common/spin_then_lock_test.cpp
//
// Copyright (C) 2025 Davide Fuscà
//
//===----------------------------------------------------------------------===//

#include "storage/common/spin_then_lock.h"

#include <atomic>
#include <chrono>  // NOLINT
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"

namespace bumblebee {

TEST(SpinThenLockTest, ConcurrentHoldersExcludeEachOther) {
  std::mutex mutex;
  int counter = 0;  // deliberately not atomic: only the mutex protects it
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; t++) {
    threads.emplace_back([&] {
      for (int i = 0; i < 10000; i++) {
        auto lock = SpinThenLock(mutex);
        counter++;
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  EXPECT_EQ(counter, 40000);
}

// A holder that outlasts the spinning: the waiter has to fall back to sleeping, and still gets the lock.
TEST(SpinThenLockTest, ConcurrentWaiterOutlastsALongHolder) {
  std::mutex mutex;
  std::atomic<bool> released{false};
  auto held = SpinThenLock(mutex);
  std::thread waiter([&] {
    auto lock = SpinThenLock(mutex);
    EXPECT_TRUE(released.load());
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  released = true;
  held.unlock();
  waiter.join();
}

}  // namespace bumblebee
