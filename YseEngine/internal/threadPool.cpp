/*
  ==============================================================================

    threadPool.cpp
    Created: 1 Oct 2014 12:37:59pm
    Author:  yvan

  ==============================================================================
*/

#include "threadPool.h"
#include "threadName.h"
#include <assert.h>
#include <chrono>
#include <thread>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace {
  // Relax the CPU inside a spin loop: PAUSE on x86, YIELD on ARM, a portable
  // no-op elsewhere. Not a scheduling yield.
  inline void cpuRelax() {
#if defined(_MSC_VER)
    _mm_pause();
#elif defined(__i386__) || defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield");
#else
    std::this_thread::yield();
#endif
  }

  // Spin, then yield: the wait inside join(). Never sleeps, so a join returns
  // within a scheduling quantum of the job finishing.
  inline void joinBackoff(int& spins) {
    constexpr int YIELD_AFTER = 8192;
    if (spins < YIELD_AFTER) {
      cpuRelax();
      ++spins;
    } else {
      std::this_thread::yield();
    }
  }

  // The pool whose worker this thread is, or nullptr on any other thread. Set
  // once by threadPoolThread::run(); read by join() to tell a worker joining a
  // job from a control thread joining one (issue #1257), and by onWorker().
  thread_local YSE::INTERNAL::threadPool* t_workerPool = nullptr;
} // namespace

YSE::INTERNAL::threadPoolJob::threadPoolJob() : shouldStop(false), queued(0) {}

YSE::INTERNAL::threadPoolJob::~threadPoolJob() {
  join();
}

void YSE::INTERNAL::threadPoolJob::join() {
  // Wait for the queued count to reach zero. The worker's subtraction in
  // activate() is its genuinely last access to this job (issue #239: an earlier
  // join() returned before the worker's final store, which then landed in freed
  // memory), and at zero no ring entry points at it either (issue #1503). A job
  // that was never queued has a zero count and returns immediately. A start()
  // made while run() is executing keeps the count above zero, so join() also
  // waits for the extra run that start() asked for (issue #1190).
  //
  // Background jobs are usually joined from control threads and teardown
  // paths, never from the audio callback, so the wait may yield. (The render
  // path's help-running join() of issue #284 left with the channel fan-out;
  // rendering runs on the renderScheduler, issue #859.)
  //
  // A join made on one of the pool's own workers cannot just wait (issue
  // #1257). The slow pool has one worker, and a job it is running can destroy
  // an object that owns background jobs: the sound manager's delete job frees a
  // patcher a sound owned, and ~patcherImplementation joins its reclaim jobs. A
  // reclaim job queued behind the delete job is then waiting for the very
  // thread that is waiting for it, and the delete job holds the sound manager's
  // implementationsMutex the whole time, so the host blocks in the next
  // sound::create too. That worker help-runs the job's ring entry instead.
  if (threadPool* pool = t_workerPool) {
    pool->helpUntilIdle(*this);
    return;
  }
  int spins = 0;
  while (isQueued())
    joinBackoff(spins);
}

bool YSE::INTERNAL::threadPoolJob::activate() {
  // Snapshot the outstanding start()s, run once for all of them, then subtract
  // exactly that snapshot (issue #1190). A start() that lands while run() is
  // executing is not in the snapshot, so it leaves the count above zero: the
  // caller puts the job back on the ring, which runs run() again, and
  // join()/isQueued() keep reporting the job as queued until it has. The old
  // inQueue/isDone epilogue overwrote such a start() instead, and the re-pushed
  // entry was then skipped as already done.
  //
  // That start() did not push an entry of its own. When each one did, a job
  // started twice before a worker reached it was in the ring twice, the first
  // entry released both counts, and the second still pointed at the job after
  // join() had let its owner destroy it (issue #1503).
  //
  // A stopped job is not run, but the count is still released on the way out, or
  // a later join() would spin forever (issue #285).
  const std::uint32_t n = queued.load();
  assert(n != 0 && "threadPoolJob activated without a start()");
  if (!shouldStop) run();
  // Last access to this job unless a start() is left over: once the count
  // reaches zero, join() may return and the owner may destroy it (issue #239).
  return queued.fetch_sub(n) != n;
}

YSE::INTERNAL::threadPoolThread::threadPoolThread(threadPool* pool) : pool(pool) {}

void YSE::INTERNAL::threadPoolThread::run() {
  setCurrentThreadName("YSE background"); // issue #1259
  t_workerPool = pool;
  while (!threadShouldExit()) {
    threadPoolJob* job = pool->getJob();
    if (job == nullptr) return;
    if (job->activate())
      pool->push(job);
    else
      pool->finished.fetch_add(1, std::memory_order_release);
  }
}

YSE::INTERNAL::threadPool::threadPool(Int numThreads)
  : jobs(CAPACITY), poolSize(numThreads < 1 ? 1 : numThreads), active(false) {
  startup();
}

YSE::INTERNAL::threadPool::~threadPool() {
  shutdown();
}

void YSE::INTERNAL::threadPool::startup() {
  if (active) return; // already running — startup() is idempotent
  active = true;
  for (Int i = 0; i < poolSize; i++) {
    threads.emplace_front(this);
    threads.front().start();
  }
}

void YSE::INTERNAL::threadPool::shutdown() {
  if (!active) return; // already shut down — nothing to join or drain
  active = false;

  // Release any queued jobs so a pending join() returns instead of spinning
  // forever. Zeroing the queued count is enough (join() exits on zero); we do
  // not run them. getJob() stops popping once active is false. The store is the
  // last one this drain makes into the job (issue #239). A job a worker is
  // running has no ring entry, so its join() still waits for that run; push()
  // drops what was start()ed during it (issue #1503).
  drainRing();

  for (auto i = threads.begin(); i != threads.end(); ++i) {
    i->stop();
  }
  // Drop the now-joined worker objects; startup() re-populates the list when
  // the pool is revived for the next session (issue #140). Clearing also lets
  // ~threadPoolThread's assert(!isRunning()) pass — every handle is null now.
  threads.clear();
}

void YSE::INTERNAL::threadPool::addJob(threadPoolJob* job) {
  if (!active) return;
  // Already queued or running: the thread holding the job runs it for this
  // start() too, and a second ring entry would outlive join() (issue #1503).
  if (job->start()) {
    given.fetch_add(1, std::memory_order_relaxed);
    push(job);
  }
}

std::uint64_t YSE::INTERNAL::threadPool::awaitIdle() {
  int spins = 0;
  for (;;) {
    // `finished` first. Acquire: a job that is in it has added what it asked for
    // to `given` before.
    const std::uint64_t done = finished.load(std::memory_order_acquire);
    const std::uint64_t all = given.load(std::memory_order_relaxed);
    if (done == all || t_workerPool == this) return all;
    joinBackoff(spins);
  }
}

bool YSE::INTERNAL::threadPool::onWorker() {
  return t_workerPool != nullptr;
}

void YSE::INTERNAL::threadPool::push(threadPoolJob* job) {
  const bool running = active;
  if (running && jobs.try_push(job)) {
    // A shutdown() that drained the ring before this push has left the entry
    // behind with a live count; drain again so its join() still returns.
    if (!active) drainRing();
    return;
  }
  // Pool shut down: drop the job as the drain does. Ring full: never run inline
  // (the caller may be the audio thread and the work touches disk) but drop it
  // too; the manager/refill schedulers are self-healing and re-enqueue next
  // tick. Effectively unreachable at the chosen capacity.
  assert(!running && "background threadPool ring overflow");
  drop(job);
}

void YSE::INTERNAL::threadPool::drop(threadPoolJob* job) {
  job->queued.store(0); // its owner may destroy it from here on
  finished.fetch_add(1, std::memory_order_release);
}

YSE::INTERNAL::threadPoolJob* YSE::INTERNAL::threadPool::getJob() {
  // Adaptive backoff: pick up work within nanoseconds while the pool is hot,
  // fall to a cooperative yield, and only start sleeping once the pool has
  // been idle for a while so an idle engine doesn't peg a core. No
  // producer-side wakeup is needed, so addJob() never has to lock or notify.
  using clock = std::chrono::steady_clock;
  auto idleStart = clock::now();
  threadPoolJob* job = nullptr;

  while (active) {
    if (jobs.try_pop(job)) return job;

    auto idle = clock::now() - idleStart;
    if (idle < std::chrono::microseconds(50)) {
      cpuRelax();
    } else if (idle < std::chrono::milliseconds(5)) {
      std::this_thread::yield();
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  return nullptr;
}

void YSE::INTERNAL::threadPool::drainRing() {
  threadPoolJob* job = nullptr;
  while (jobs.try_pop(job)) {
    drop(job);
  }
}

void YSE::INTERNAL::threadPool::helpUntilIdle(threadPoolJob& job) {
  // `job` is queued, so it is in the ring or running on another worker. Every
  // ring entry popped here is either `job`'s, which this worker runs through
  // activate() exactly as getJob()'s caller would, or someone else's, which goes
  // straight back. Running a foreign job here would nest it inside the caller's
  // run(), under whatever locks that holds. The order of the foreign entries
  // changes only by the ones that cycle past `job`'s; nothing relies on ring
  // order beyond "every pushed job runs", which still holds.
  int spins = 0;
  while (job.isQueued()) {
    threadPoolJob* next = nullptr;
    if (jobs.try_pop(next)) {
      if (next == &job) {
        if (next->activate())
          push(next);
        else
          finished.fetch_add(1, std::memory_order_release);
        continue;
      }
      push(next);
    }
    joinBackoff(spins);
  }
}
