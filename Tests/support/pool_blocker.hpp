// Holds the background pool's one worker until released (issue #1371), so a
// file request armed behind it stays ARMED, its job queued and not yet run,
// for as long as a test needs. Shared by the fileScheduler suite and the C
// API patcher suite (issue #1378).
//
// Hold() starts the blocker and reports whether the worker ever got to it.
// Release() lets the worker go and waits for the blocker to finish; whatever
// was queued behind it runs after that.

#ifndef YSE_TESTS_SUPPORT_POOL_BLOCKER_HPP
#define YSE_TESTS_SUPPORT_POOL_BLOCKER_HPP

#include <atomic>
#include <thread>

#include "internal/global.h"
#include "internal/threadPool.h"
#include "support/timer_pacing.hpp"

namespace TestHelpers {

  struct PoolBlocker : YSE::INTERNAL::threadPoolJob {
    std::atomic<bool> running{false};
    std::atomic<bool> release{false};
    void run() override {
      running.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire))
        std::this_thread::yield();
    }
    bool Hold() {
      YSE::INTERNAL::Global().addSlowJob(this);
      pacedUntil(5000, [&] { return running.load(std::memory_order_acquire); });
      return running.load(std::memory_order_acquire);
    }
    void Release() {
      release.store(true, std::memory_order_release);
      join();
    }
  };

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_POOL_BLOCKER_HPP
