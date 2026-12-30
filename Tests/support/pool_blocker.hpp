// Parks the background pool's one worker, for tests that have to state what has
// *not* happened yet: while a PoolBlocker is inside run(), nothing else the pool
// has been handed can have started. No bet on how fast a parse or a file request
// is. The only definition of the struct: yse_tests links every test into one
// program, so a second one under this name breaks the one-definition rule (#1483).
//
// While the worker is parked, do not destroy anything that joins a job on this
// pool: it would wait for a worker that is waiting for the test. A patcher is
// the usual trap, because ~patcherImplementation joins its reclaim job. Declare
// it before the blocker, or Unpark() first; a failed REQUIRE destroys the locals
// in reverse order too. System::renderOffline() waits for the pool as well: render
// with support/device_block.hpp while it is parked.

#ifndef YSE_TESTS_SUPPORT_POOL_BLOCKER_HPP
#define YSE_TESTS_SUPPORT_POOL_BLOCKER_HPP

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "yse.hpp"
#include "internal/global.h"
#include "internal/threadPool.h"
#include "support/timer_pacing.hpp"

namespace TestHelpers {

  struct PoolBlocker : YSE::INTERNAL::threadPoolJob {
    std::atomic<bool> running{false};
    std::atomic<bool> release{false};

    // Lets the worker go on the way out as well, so a REQUIRE firing inside the
    // parked window reports its failure instead of hanging. Joins here, not only
    // in ~threadPoolJob, because by then run() is no longer this one.
    ~PoolBlocker() override {
      Unpark();
    }

    void run() override {
      running.store(true, std::memory_order_release);
      while (!release.load(std::memory_order_acquire))
        std::this_thread::yield();
    }

    // Queue it and wait until the worker is really inside run(): queued is not
    // parked. False if it never got there, so the caller REQUIREs it.
    bool Park() {
      YSE::INTERNAL::Global().addSlowJob(this);
      return pacedUntil(5000, [this] { return running.load(std::memory_order_acquire); });
    }

    // Let the worker go and wait for it to leave run(), so whatever queued
    // behind it can start.
    void Unpark() {
      release.store(true, std::memory_order_release);
      join();
    }
  };

  // Keeps the pool's one worker busy for this long, as on a slow machine: what is
  // queued after it waits (issue #1680).
  struct PoolDelay final : YSE::INTERNAL::threadPoolJob {
    explicit PoolDelay(std::chrono::milliseconds time) : time(time) {
      YSE::INTERNAL::Global().addSlowJob(this);
    }
    ~PoolDelay() override {
      join();
    }
    void run() override {
      std::this_thread::sleep_for(time);
    }

  private:
    const std::chrono::milliseconds time;
  };

  // Close the engine while the background worker is parked, so that every job
  // queued so far is dropped without a run (issue #1572). The marker is queued
  // last and the ring is drained in order: once it is out, so are the others,
  // and close() can have its worker back.
  inline void closeDroppingJobs(PoolBlocker& parked) {
    struct : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> ran{false};
      void run() override {
        ran = true;
      }
    } marker;
    YSE::INTERNAL::Global().addSlowJob(&marker);
    std::thread unpark([&] {
      while (marker.isQueued())
        std::this_thread::yield();
      parked.release.store(true, std::memory_order_release);
    });
    YSE::System().close();
    unpark.join();
    CHECK_FALSE(marker.ran);
  }

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_POOL_BLOCKER_HPP
