// Tests for YSE::INTERNAL::threadPool — the lock-free background job pool
// (manager setup/delete, file loading, stream refill). Rendering moved to the
// task-graph renderScheduler in issue #859 (see test_render_scheduler.cpp);
// the render-class pool behaviour these tests used to pin (help-running
// join(), inline overflow, park/wake) left with it.
//
// These drive the pool directly (no engine session): they verify that jobs
// dispatched via addJob() actually run, that join() waits for the worker's
// last store, and that a pool survives shutdown()/startup() cycling.

#include <doctest/doctest.h>
#include "internal/threadPool.h"
#include "internal/thread.h"
#include "support/pool_blocker.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <new>
#include <thread>
#include <vector>
#include <memory>

using YSE::INTERNAL::threadPool;
using YSE::INTERNAL::threadPoolJob;

namespace {
  // A job that bumps a shared counter.
  struct CountJob : threadPoolJob {
    std::atomic<int>* counter;
    explicit CountJob(std::atomic<int>* c) : counter(c) {}
    void run() override {
      counter->fetch_add(1, std::memory_order_relaxed);
    }
  };

  // Storage that outlives the jobs built in it (issue #1503), as the stack slot
  // of a patcher's reclaim job does from one test to the next. After
  // JoinAndReplace() a ring entry left behind by the destroyed job reaches the
  // one built over it and runs it: `strayRuns`, in any build, sanitized or not.
  struct ReusedSlot {
    alignas(CountJob) unsigned char bytes[sizeof(CountJob)];
    std::atomic<int> runs{0};
    std::atomic<int> strayRuns{0};
    CountJob* job;

    ReusedSlot() : job(new (bytes) CountJob(&runs)) {}
    ~ReusedSlot() {
      if (job->isQueued()) job->activate(); // the start() below, by hand
      job->~CountJob();
    }
    ReusedSlot(const ReusedSlot&) = delete;
    ReusedSlot& operator=(const ReusedSlot&) = delete;

    void JoinAndReplace() {
      job->join();
      job->~CountJob();
      job = new (bytes) CountJob(&strayRuns);
      job->start(); // no ring entry of its own
    }
  };

  // Everything pushed onto the pool before this call has left the ring.
  template <typename Push> void flushPool(Push push) {
    std::atomic<int> ran{0};
    CountJob last(&ran);
    push(&last);
    last.join();
  }

  bool waitUntil(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done()) {
      if (std::chrono::steady_clock::now() > deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }
} // namespace

TEST_SUITE("internal") {

  TEST_CASE("threadPool: background pool runs fire-and-forget jobs") {
    threadPool pool(1);
    std::atomic<int> counter{0};

    constexpr int N = 100;
    std::vector<std::unique_ptr<CountJob>> jobs;
    jobs.reserve(N);
    for (int i = 0; i < N; ++i)
      jobs.emplace_back(std::make_unique<CountJob>(&counter));

    for (auto& j : jobs)
      pool.addJob(j.get());
    for (auto& j : jobs)
      j->join();

    CHECK(counter.load() == N);
    for (auto& j : jobs)
      CHECK(j->isQueued() == false);
  }

  TEST_CASE("threadPool: join() waits for the worker's final store (no teardown race)") {
    // Regression for issue #239. activate() published completion as
    // `isDone=true; inQueue=false;` (a single queued count since #1190, whose
    // release is the worker's last store). The old join() spun on isDone and returned in the
    // window before that trailing inQueue store, letting the owner destroy the
    // job while the worker still had a store pending — a teardown
    // use-after-free the TSan CI caught on the patcher suite.
    //
    // Reuse a single storage slot: construct a job, dispatch it, join, destroy
    // it, then immediately reconstruct another in the same bytes. If join()
    // returns too early the worker's trailing store races the destructor and
    // the placement-new that follows. Build under TSan to observe the race; a
    // plain build confirms every job still runs.
    threadPool pool(2);
    std::atomic<int> counter{0};

    alignas(CountJob) unsigned char storage[sizeof(CountJob)];
    constexpr int N = 5000;
    for (int i = 0; i < N; ++i) {
      auto* job = new (storage) CountJob(&counter);
      pool.addJob(job);
      job->join();
      job->~CountJob();
    }

    CHECK(counter.load() == N);
  }

  TEST_CASE("threadPool: activate() on a stopped queued job clears inQueue (issue #285)") {
    // Regression for issue #285. activate() used to early-return when
    // shouldStop was set WITHOUT clearing inQueue. join() waits on inQueue
    // (issue #239), so any caller that stops a still-queued job and then
    // joins or destroys it (~threadPoolJob calls join()) would spin forever.
    // activate() must clear inQueue on every exit while still not running a
    // stopped job.
    std::atomic<int> counter{0};
    CountJob job(&counter);

    job.start(); // inQueue = true, exactly as addJob() would set it
    CHECK(job.isQueued() == true);
    job.stop(); // a stop() caller marks it shouldStop
    job.activate(); // a worker picks it up

    CHECK(counter.load() == 0); // a stopped job must not run
    CHECK(job.isQueued() == false); // ...but must leave the queue flag cleared
    job.join(); // and so join() returns instead of spinning
  }

  TEST_CASE("threadPool: a start() made from inside run() runs the job again (issue #1190)") {
    // Driven by hand, the way the pool would: start() is addJob's half, each
    // activate() is one ring entry being popped. The first run() re-queues its
    // own job — what timerBridge::RunSlot's handoff lets a requester do while
    // the worker is still inside run(). The old activate() epilogue
    // (`isDone = true; inQueue = false;`) overwrote that start(): the job read as
    // idle and the second entry was skipped as already done.
    struct RequeueJob : threadPoolJob {
      int runs = 0;
      void run() override {
        if (++runs == 1) start();
      }
    };
    RequeueJob job;

    job.start();
    CHECK(job.activate() == true); // run() re-queues: the job goes back on the ring
    CHECK(job.runs == 1);
    CHECK(job.isQueued() == true); // the re-push survived the epilogue

    CHECK(job.activate() == false); // the re-pushed entry
    CHECK(job.runs == 2);
    CHECK(job.isQueued() == false);
    job.join();
  }

  TEST_CASE("threadPool: two start()s before a pop still run the job once (issue #1190)") {
    // The other half of the old isDone flag: a job started twice before a worker
    // reaches it runs once for both. Only the first start() asks for a ring
    // entry, so none is left once the count is zero (issue #1503).
    std::atomic<int> counter{0};
    CountJob job(&counter);

    CHECK(job.start() == true);
    CHECK(job.start() == false);
    CHECK(job.activate() == false);
    CHECK(counter.load() == 1);
    CHECK(job.isQueued() == false);
  }

  TEST_CASE(
      "threadPool: a re-push while run() executes runs again and join() waits (issue #1190)") {
    // The same race on a live pool, made deterministic with latches: the first
    // run() parks until this thread has queued the job a second time, and the
    // second run() parks again so isQueued() can be checked while it is pending.
    // On the old flags the second entry was popped as already done, so the
    // second run() never started and the wait below timed out.
    struct LatchJob : threadPoolJob {
      std::atomic<int> entered{0};
      std::atomic<int> finished{0};
      std::atomic<int> release{0}; // how many runs may leave
      void run() override {
        const int n = entered.fetch_add(1) + 1;
        while (release.load() < n)
          std::this_thread::yield();
        finished.fetch_add(1);
      }
    };
    auto waitFor = [](const std::atomic<int>& v, int want) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (v.load() < want) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::yield();
      }
      return true;
    };

    threadPool pool(1);
    LatchJob job;

    pool.addJob(&job);
    REQUIRE(waitFor(job.entered, 1)); // the worker is inside run()
    pool.addJob(&job); // re-push from another thread mid-run
    job.release.store(1); // let the first run return through the epilogue

    // The second entry must run the job again, and until it has finished the
    // job still reads as queued.
    const bool rerun = waitFor(job.entered, 2);
    if (!rerun) job.release.store(2); // unblock teardown before failing
    REQUIRE(rerun);
    CHECK(job.finished.load() == 1);
    CHECK(job.isQueued() == true);

    job.release.store(2);
    job.join();
    CHECK(job.finished.load() == 2);
    CHECK(job.isQueued() == false);
  }

  TEST_CASE("threadPool: a job joining a job queued behind it on the one worker returns "
            "(issue #1257)") {
    // The sound manager's delete job runs on the slow pool's only worker and
    // can free a patcher, whose destructor joins its reclaim jobs. A reclaim
    // job queued behind the delete job then waits for the one thread that is
    // waiting for it. Staged here with plain jobs: `outer` holds the worker,
    // `foreign` and then `inner` are queued behind it, and `outer` joins
    // `inner`. On the old join() the worker spun forever; it must help-run
    // `inner` instead, and must not run `foreign` nested inside `outer` (the
    // delete job holds a lock the sound manager's other jobs take).
    struct OuterJob : threadPoolJob {
      threadPoolJob* target = nullptr;
      std::atomic<bool> entered{false};
      std::atomic<bool> go{false};
      std::atomic<bool> joined{false};
      void run() override {
        entered.store(true);
        while (!go.load())
          std::this_thread::yield();
        target->join();
        joined.store(true);
      }
    };
    struct ForeignJob : threadPoolJob {
      const OuterJob* outer = nullptr;
      std::atomic<bool> ran{false};
      std::atomic<bool> ranAfterOuter{false};
      void run() override {
        ranAfterOuter.store(outer->joined.load());
        ran.store(true);
      }
    };
    auto waitFor = [](const std::atomic<bool>& v) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (!v.load()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::yield();
      }
      return true;
    };

    threadPool pool(1);
    std::atomic<int> innerRuns{0};
    CountJob inner(&innerRuns);
    OuterJob outer;
    outer.target = &inner;
    ForeignJob foreign;
    foreign.outer = &outer;

    pool.addJob(&outer);
    REQUIRE(waitFor(outer.entered)); // the worker is inside outer.run()
    pool.addJob(&foreign);
    pool.addJob(&inner);
    outer.go.store(true);

    const bool returned = waitFor(outer.joined);
    // Deadlocked: shutdown() zeroes the ring's queued counts, which lets the
    // stuck join() return, so the failure is reported instead of hanging.
    if (!returned) pool.shutdown();
    REQUIRE(returned);
    CHECK(innerRuns.load() == 1);

    // The entry that was cycled past still runs, and only after outer's run().
    REQUIRE(waitFor(foreign.ran));
    CHECK(foreign.ranAfterOuter.load());
    outer.join();
    foreign.join();
    CHECK(inner.isQueued() == false);
  }

  TEST_CASE("threadPool: a job started twice has left the ring when join() returns (issue #1503)") {
    // The run for the first entry covered both start()s, so join() returned and
    // the owner destroyed the job while its second entry was still in the ring;
    // the worker then read a freed job. Staged with the worker parked: the job,
    // a gate behind it, and the job again. The gate keeps the worker away from
    // a second entry until the slot holds another job.
    ReusedSlot slot;
    TestHelpers::PoolBlocker parked;
    TestHelpers::PoolBlocker gate;
    REQUIRE(parked.Park());
    auto push = [](threadPoolJob* job) { YSE::INTERNAL::Global().addSlowJob(job); };
    push(slot.job);
    push(&gate);
    push(slot.job);

    parked.Unpark();
    slot.JoinAndReplace();
    CHECK(slot.runs.load() == 1);

    gate.Unpark();
    flushPool(push);
    CHECK(slot.strayRuns.load() == 0);
  }

  TEST_CASE("threadPool: a worker's own join() leaves no entry of the job behind (issue #1503)") {
    // The same through the help-running join of issue #1257, which took one
    // entry off the ring, ran it for both start()s and returned.
    struct OwnerJob : threadPoolJob {
      ReusedSlot* slot = nullptr;
      std::atomic<bool> entered{false};
      std::atomic<bool> go{false};
      void run() override {
        entered.store(true);
        while (!go.load())
          std::this_thread::yield();
        slot->JoinAndReplace();
      }
    };

    ReusedSlot slot;
    threadPool pool(1);
    OwnerJob owner;
    owner.slot = &slot;

    pool.addJob(&owner);
    const bool entered = waitUntil([&] { return owner.entered.load(); });
    pool.addJob(slot.job);
    pool.addJob(slot.job);
    owner.go.store(true);
    owner.join();
    REQUIRE(entered);
    CHECK(slot.runs.load() == 1);

    flushPool([&](threadPoolJob* job) { pool.addJob(job); });
    CHECK(slot.strayRuns.load() == 0);
  }

  TEST_CASE("threadPool: shutdown() does not release a job that is still running (issue #1503)") {
    // The drain zeroed the count of every entry it popped, also when that job
    // was inside run() on the worker, so join() returned under it. The start()
    // made during the run is dropped with the rest of the ring.
    struct ParkedJob : threadPoolJob {
      std::atomic<int> entered{0};
      std::atomic<bool> release{false};
      void run() override {
        entered.fetch_add(1);
        while (!release.load())
          std::this_thread::yield();
      }
    };

    std::atomic<int> markerRuns{0};
    ParkedJob job;
    CountJob marker(&markerRuns);
    threadPool pool(1);

    pool.addJob(&job);
    const bool entered = waitUntil([&] { return job.entered.load() == 1; });
    pool.addJob(&job);
    pool.addJob(&marker); // behind it, so its release means the ring is drained

    std::thread closer([&] { pool.shutdown(); });
    const bool drained = waitUntil([&] { return !marker.isQueued(); });
    const bool heldByRun = job.isQueued();
    job.release.store(true);
    closer.join();
    job.join();

    CHECK(entered);
    CHECK(drained);
    CHECK(heldByRun);
    CHECK(markerRuns.load() == 0);
    CHECK(pool.awaitIdle() == 2); // it counts what was dropped as done (issue #1684)

    pool.startup();
    flushPool([&](threadPoolJob* next) { pool.addJob(next); });
    CHECK(job.entered.load() == 1); // nothing was left for the next session
  }

  TEST_CASE("threadPool: start()s from several threads lose no request and overlap no run "
            "(issue #1503)") {
    // Producers keep hitting the moment a run ends, where a start() either
    // leaves its run to the worker or pushes the job itself. Each asks after
    // raising `asked`, so once the job is joined a run must have seen the last
    // value. Two workers, so a second entry would show as an overlap.
    struct SeenJob : threadPoolJob {
      std::atomic<int> asked{0};
      std::atomic<int> seen{0};
      std::atomic<bool> inside{false};
      std::atomic<bool> overlapped{false};
      void run() override {
        if (inside.exchange(true)) overlapped.store(true);
        seen.store(asked.load());
        inside.store(false);
      }
    };

    constexpr int ROUNDS = 100;
    constexpr int PRODUCERS = 3;
    constexpr int REQUESTS = 50;
    threadPool pool(2);
    int lost = 0;
    int overlaps = 0;
    for (int round = 0; round < ROUNDS; ++round) {
      SeenJob job;
      std::vector<std::thread> producers;
      producers.reserve(PRODUCERS);
      for (int p = 0; p < PRODUCERS; ++p) {
        producers.emplace_back([&] {
          for (int i = 0; i < REQUESTS; ++i) {
            job.asked.fetch_add(1);
            pool.addJob(&job);
          }
        });
      }
      for (auto& t : producers)
        t.join();
      job.join();
      if (job.seen.load() != PRODUCERS * REQUESTS) ++lost;
      if (job.overlapped.load()) ++overlaps;
    }
    CHECK(lost == 0);
    CHECK(overlaps == 0);
  }

  TEST_CASE("thread: setPriority reports whether the request took effect (issue #284)") {
    // setPriority used to swallow denial silently; the render scheduler's
    // startup() logs the degraded mode, which needs an observable result.
    // Elevation (`high == true`) is genuinely platform/privilege dependent, so
    // only its invariants are asserted here: false before start(), and a plain
    // normal-priority request on a running thread must succeed everywhere.
    struct NapThread : YSE::INTERNAL::thread {
      void run() override {
        while (!threadShouldExit())
          std::this_thread::yield();
      }
    };

    NapThread t;
    CHECK(t.setPriority(true) == false); // no underlying handle yet
    t.start();
    CHECK(t.setPriority(false) == true); // normal priority is always grantable
    // Best-effort elevation: result depends on OS privileges, must not crash
    // and must leave the thread joinable either way.
    (void)t.setPriority(true);
    t.stop();
    CHECK(t.isRunning() == false);
  }

  TEST_CASE("threadPool: survives shutdown()/startup() cycling") {
    threadPool pool(2);
    std::atomic<int> counter{0};

    auto runBatch = [&](int n) {
      std::vector<std::unique_ptr<CountJob>> jobs;
      jobs.reserve(n);
      for (int i = 0; i < n; ++i)
        jobs.emplace_back(std::make_unique<CountJob>(&counter));
      for (auto& j : jobs)
        pool.addJob(j.get());
      for (auto& j : jobs)
        j->join();
    };

    runBatch(50);
    pool.shutdown();
    // addJob on an inactive pool is a no-op; the job stays un-queued.
    CountJob ignored(&counter);
    pool.addJob(&ignored);
    CHECK(ignored.isQueued() == false);

    pool.startup();
    runBatch(50);

    CHECK(counter.load() == 100);
  }

  TEST_CASE("threadPool: a background pool always keeps a worker") {
    // Nothing else ever runs a background job, so a pool without workers
    // would silently drop work: the count is clamped to at least one.
    threadPool zero(0);
    CHECK(zero.workerCount() == 1);
    threadPool three(3);
    CHECK(three.workerCount() == 3);
  }

  // A job that takes a while and then asks for `next`, as a file task does that opens a
  // stream. `inside` is what awaitIdle() said on the worker.
  struct ChainedJob final : threadPoolJob {
    std::function<void(threadPoolJob*)> add;
    std::function<std::uint64_t()> awaitIdle;
    threadPoolJob* next = nullptr;
    std::atomic<int> runs{0};
    std::uint64_t inside = 0;
    ~ChainedJob() override {
      join();
    }
    void run() override {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      if (awaitIdle) inside = awaitIdle();
      if (next != nullptr) add(next);
      runs.fetch_add(1);
    }
  };

  TEST_CASE("threadPool: awaitIdle() also waits for what a job asked for (issue #1684)") {
    threadPool pool(1);
    CHECK(pool.awaitIdle() == 0); // nothing to wait for
    ChainedJob last;
    ChainedJob second;
    ChainedJob first;
    for (ChainedJob* job : {&first, &second})
      job->add = [&pool](threadPoolJob* next) { pool.addJob(next); };
    first.next = &second;
    second.next = &last;
    // It cannot wait for the job that it is in.
    first.awaitIdle = [&pool] { return pool.awaitIdle(); };

    pool.addJob(&first);
    CHECK(pool.awaitIdle() == 3);
    CHECK(last.runs.load() == 1);
    CHECK(first.inside == 1);

    // Asked again before it ran: one job, that runs for both.
    pool.addJob(&last);
    pool.addJob(&last);
    CHECK(pool.awaitIdle() >= 4);
    CHECK_FALSE(last.isQueued());
    const std::uint64_t given = pool.awaitIdle();
    CHECK(pool.awaitIdle() == given);
  }

  TEST_CASE("global: slowJobsAtOnce waits for what this thread asks for (issue #1684)") {
    YSE::INTERNAL::global& global = YSE::INTERNAL::Global();
    global.awaitSlowJobs();
    ChainedJob last;
    ChainedJob first;
    first.add = [&global](threadPoolJob* next) { global.addSlowJob(next); };
    first.next = &last;
    {
      const YSE::INTERNAL::global::slowJobsAtOnce atOnce(true);
      global.addSlowJob(&first);
      CHECK(last.runs.load() == 1);
      {
        // As a patch in an engine with a device does.
        const YSE::INTERNAL::global::slowJobsAtOnce later(false);
        TestHelpers::PoolBlocker parked;
        REQUIRE(parked.Park());
        global.addSlowJob(&first);
        CHECK(first.isQueued());
      }
      global.awaitSlowJobs();
      global.addSlowJob(&first);
      CHECK(last.runs.load() == 3);
    }
    TestHelpers::PoolBlocker parked;
    REQUIRE(parked.Park());
    global.addSlowJob(&first);
    CHECK(first.isQueued());
  }

  TEST_CASE("PoolBlocker: destroying it while parked lets the worker go (#1483)") {
    // What a failed REQUIRE inside a parked window does. Without the release in
    // ~PoolBlocker this hangs until the ctest timeout.
    {
      TestHelpers::PoolBlocker abandoned;
      REQUIRE(abandoned.Park());
    }
    TestHelpers::PoolBlocker next;
    CHECK(next.Park()); // the worker is free again
  }

} // TEST_SUITE
