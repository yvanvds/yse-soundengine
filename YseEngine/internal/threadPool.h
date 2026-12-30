/*
  ==============================================================================

    threadPool.h
    Created: 1 Oct 2014 12:37:59pm
    Author:  yvan

  ==============================================================================
*/

#ifndef THREADPOOL_H_INCLUDED
#define THREADPOOL_H_INCLUDED

#include "../headers/types.hpp"
#include "../utils/mpmcQueue.hpp"
#include <atomic>
#include <cstdint>
#include <forward_list>
#include "thread.h"

namespace YSE {
  namespace INTERNAL {
    class threadPool;

    // A fire-and-forget background job (manager setup/delete, file loading,
    // stream refill, patcher I/O). Rendering does not go through this pool:
    // it runs on the task-graph renderScheduler (issue #859).
    //
    // A job is in the pool's ring at most once. While its queued count is above
    // zero it has exactly one holder: the thread pushing its entry, then the
    // ring, then the worker that popped the entry and runs the job. A start()
    // made meanwhile only adds to the count, and the worker runs the job for it
    // too. So once the count is zero nothing in the pool refers to the job, and
    // its owner may destroy it (issue #1503).
    class threadPoolJob {
    public:
      threadPoolJob();
      virtual ~threadPoolJob();

      virtual void run() = 0;

      // Wait until the job is no longer queued or running. Spins, then
      // yields; never called from the audio callback. Called on one of a
      // pool's own workers (a job whose run() destroys an object that owns
      // background jobs), it help-runs the joined job's ring entry instead of
      // waiting for a worker to reach it, because the worker that would is the
      // one waiting (issue #1257). See threadPool::helpUntilIdle.
      void join();
      void stop() {
        shouldStop = true;
      }
      // Mark the job queued. Called by threadPool::addJob; wait-free, so safe on
      // the audio thread. Each call adds one to the queued count, so a start()
      // that lands while a worker is still inside run() survives that worker's
      // epilogue (issue #1190). True when the count was zero: the caller holds
      // the job now and pushes its ring entry.
      bool start() {
        shouldStop = false;
        return queued.fetch_add(1) == 0;
      }
      // Run the job for every start() made so far. Called by the thread that
      // popped its ring entry. True when a start() landed during run(): the
      // caller still holds the job and puts it back on the ring. On false the
      // owner may already have destroyed it.
      bool activate();
      // True while the job is waiting in the ring or running.
      bool isQueued() {
        return queued.load() != 0;
      }

    private:
      aBool shouldStop;
      // Outstanding start()s not yet consumed by an activate(). Only start()
      // raises it, only the thread holding the job lowers it. Replaces the
      // former inQueue/isDone pair, whose epilogue stores overwrote a start()
      // made while run() was still executing (issue #1190).
      std::atomic<std::uint32_t> queued;
      friend class threadPool;
    };

    class threadPoolThread : public thread {
    public:
      explicit threadPoolThread(threadPool* pool);
      void run() override;

    private:
      threadPool* pool;
    };

    // Background worker pool: default-priority workers draining a lock-free
    // job ring. A fire-and-forget queue that never runs a job inline on the
    // caller — the caller may be the audio thread and the work touches disk.
    class threadPool {
    public:
      // numThreads is clamped to at least one: nothing else ever runs a
      // background job, so a pool without workers would silently drop work.
      explicit threadPool(Int numThreads = 1);
      ~threadPool();

      // Resolved worker count.
      Int workerCount() const {
        return poolSize;
      }

      // Wait-free on the producer side: pushes the job into the lock-free ring
      // and lets a worker pick it up. A job already queued or running is not
      // pushed a second time; it runs (again) for this call all the same. Never
      // locks, allocates, or blocks — safe to call from the audio callback. A
      // full ring (unreachable at the chosen capacity) drops the job with its
      // queued count cleared; the manager and refill schedulers re-enqueue on
      // their next tick.
      void addJob(threadPoolJob* job);

      // Wait until the pool has nothing left to do, what its jobs asked for
      // meanwhile included. Returns how many jobs it was given until then, so a
      // caller that waits again sees whether something was asked in between.
      // For an offline render (issue #1684): never on the audio thread of a
      // device. On a worker it returns at once: that would wait for itself.
      std::uint64_t awaitIdle();

      // Whether the calling thread is a worker of a background pool. A worker
      // must not wait for a thread that can itself be waiting for the pool
      // (issue #1525).
      static bool onWorker();

      // only used by threadPoolThread, returns nullptr when the pool shuts down
      threadPoolJob* getJob();

      // (Re)spawn the worker threads and mark the pool active. Called by the
      // constructor and, after a shutdown(), by global::init() to revive the
      // pool for a fresh engine session (issue #140). Idempotent.
      void startup();

      // shutdown this pool: mark inactive, drain the ring, join every worker,
      // and drop the (now-joined) thread objects so a later startup() re-spawns
      // cleanly. Call before deconstructing; safe on an already-inactive pool.
      void shutdown();

    private:
      // join() on one of this pool's workers (issue #1257). Pops the ring until
      // `job` is no longer queued, running `job`'s own entry here and putting
      // every other entry back. Foreign jobs are never run inline: the caller
      // is inside some job's run() and may hold a lock another job takes (the
      // sound manager's delete job holds implementationsMutex, which its setup
      // job also takes). Never locks or allocates.
      void helpUntilIdle(threadPoolJob& job);

      // Put a job the calling thread holds on the ring: a first start(), one
      // that landed during run(), or a foreign entry helpUntilIdle popped. If the
      // pool is shut down or the ring is full, drop it with its count cleared.
      // The caller no longer holds it either way. Never locks or allocates.
      void push(threadPoolJob* job);

      // Clear the queued count of a job that will not run. The caller holds it,
      // and no longer does after this.
      void drop(threadPoolJob* job);

      // Pop every entry and zero its queued count, so a pending join() returns
      // instead of spinning on a job no worker will run.
      void drainRing();

      friend class threadPoolJob;
      friend class threadPoolThread;

      // Holds the handful of manager/setup/refill jobs in flight; far above
      // any realistic live count.
      static constexpr std::size_t CAPACITY = 1024;

      mpmcQueue<threadPoolJob*> jobs;
      std::forward_list<threadPoolThread> threads;
      Int poolSize; // resolved worker count, reused when startup() re-spawns
      aBool active;
      // Jobs that came to be held (queued or running), and jobs that no longer
      // are. Equal: the pool is idle. A job that asks for another is still in
      // the difference while it does, so that never looks like idle.
      std::atomic<std::uint64_t> given{0};
      std::atomic<std::uint64_t> finished{0};
    };

  } // namespace INTERNAL
} // namespace YSE

#endif // THREADPOOL_H_INCLUDED
