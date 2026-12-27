#pragma once
#include "../../internal/threadPool.h"
#include "TimerThread.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace YSE {
  namespace PATCHER {
    class pObject;

    /**
     *  @brief The bridge from a patcher message handler to ``timerThread`` —
     *         "run this every N milliseconds", askable from a handler on any
     *         thread (issue #718).
     *
     *  ### Why an object cannot simply arm a timer
     *
     *  A patcher message handler runs on **whichever thread dispatched the
     *  message**. In-patcher delivery dispatches on ``T_DSP``, and the drains at
     *  the top of ``patcherImplementation::Calculate`` dispatch ``T_GUI`` *from
     *  the audio callback*, so a ``.delay`` wired into a ``.metro``'s left inlet
     *  puts that metro's toggle on the audio thread. Everything
     *  ``timerThread`` offers is forbidden there:
     *
     *  - ``Add`` takes ``sync`` and inserts into an ``unordered_map`` and a
     *    ``multiset`` — one lock and two node allocations — plus whatever the
     *    caller's ``std::function`` costs to build;
     *  - ``SetPeriod`` takes the same mutex;
     *  - ``ClearTimer`` takes it too, and its ``destroyImpl`` **blocks** on a
     *    condition variable until an in-flight callback returns on the timer
     *    worker.
     *
     *  This is the same wall ``clockBridge`` (#688) hit with
     *  ``CLOCK::Manager().lookup`` and ``fileScheduler`` (#683) hit with
     *  ``open()``, and the answer here is the same shape: split the problem
     *  where the lock is.
     *
     *  - **Requesting is wait-free.** ``RequestStart`` / ``RequestStop`` /
     *    ``RequestPeriod`` write a handful of atomics into a slot that already
     *    exists and push a pre-allocated job onto the background pool's
     *    lock-free ring. No allocation, no lock, no syscall.
     *  - **The timer work is on the background pool.** The job holds the slot's
     *    mutex and reconciles *wanted* state against *armed* state with the
     *    ``timerThread`` calls that take its lock. It never waits for a tick
     *    that is running: see below.
     *  - **Off the audio callback nothing is deferred at all.** ``ApplyStart``
     *    and friends do the same reconcile synchronously on the calling thread,
     *    so a control-thread toggle keeps the exact timing and the exact
     *    stop-means-stopped handshake it has always had. Which of the two a
     *    caller uses is *its* decision, taken from
     *    ``patcherImplementation::CallingThread`` (#690) rather than from a
     *    ``THREAD`` tag, because the tag is dispatch semantics and not thread
     *    identity.
     *
     *  ### Wanted state, not a command queue
     *
     *  A slot carries what the owner *wants* — running or not, at which period,
     *  since which start — and the reconciler drives the timer to match. Two
     *  toggles that arrive before the pool runs collapse into the final one
     *  instead of queueing two pieces of work, and a reconcile that races a new
     *  request simply runs again. Nothing about a millisecond metronome needs
     *  the intermediate states to be replayed.
     *
     *  ``startSeq`` is what separates "start" from "still running": it is
     *  bumped by every start *and* every stop, so a restart while running is a
     *  new sequence and therefore a genuine re-phase — Max's bang method
     *  restarting a metro "from the moment we triggered it". A bare period
     *  change does not bump it, so it retimes rather than re-triggers (#625).
     *
     *  ### The pool never waits for a tick (issue #1525)
     *
     *  A tick runs the patch behind the owner, and with it whatever the host has
     *  hung there: a send handler that destroys another patcher or creates a
     *  sound waits for the pool. If the pool waited for that tick, both would
     *  hang. So:
     *
     *  - Stopping or replacing a timer only cancels it. A tick that is running
     *    finishes on its own, and one that has not reached its owner yet turns
     *    back: each takes the slot's mutex first and checks that its run is
     *    still the current one.
     *  - Nobody holds that mutex while waiting, so the job never waits for a
     *    thread that waits for a tick.
     *  - ``ApplyStart``, ``ApplyStop`` and ``Release`` still wait for a tick of
     *    a run that is over, whoever ended it, but with the mutex released.
     *    ``ApplyStart`` and ``ApplyStop`` skip that wait on a pool worker.
     *  - A tick holds an ``objectPin`` on its owner's patcher from that check to
     *    its end. So a caller that did not wait still knows when the last tick
     *    is over: after ``Close``, no pin means no tick. A patcher's timer owners
     *    are freed only after that.
     *
     *  ### Lifetime: a slot outlives its owner, and the job is never joined
     *
     *  The slot table belongs to a process-lifetime singleton, so no object ever
     *  owns a ``threadPoolJob``. That is deliberate and it is the reason this
     *  table is not a member of the object that uses it: the #227 epoch
     *  reclaimer frees retired patcher objects **on the background pool
     *  itself**, and ``~threadPoolJob`` joins, so an object-owned job would have
     *  its destructor spin on the single background worker that is already
     *  inside that destructor. ``fileScheduler``'s header states the same trap.
     *
     *  ``Release`` therefore never joins. It closes the slot under its mutex,
     *  performs the blocking ``ClearTimer`` handshake — the caller is a
     *  destructor, never the audio thread — and marks the slot free. A job still
     *  queued for that slot finds it closed or free when it eventually runs and
     *  does nothing; a job already *running* holds the mutex, so ``Release``
     *  waits for it, which cannot deadlock because a reclaimer that is itself on
     *  the pool worker cannot also be executing that job.
     */
    class timerBridge {
    public:
      /**
       *  @brief One owner's timer. 0 is never a live handle; it is what
       *         ``Claim`` returns when the table is full.
       */
      using Handle = std::uint32_t;

      /**
       *  @brief What the timer calls, and what it is called with. A function
       *         pointer and a context rather than a ``std::function``, so a
       *         request never has to build a callable — building one is one of
       *         the allocations this class exists to keep off the audio thread.
       */
      using Callback = void (*)(void*);

      /**
       *  @brief Owners that can hold a slot at once, process-wide. Far above
       *         any realistic count of running ``.metro`` objects; a refusal
       *         costs the owner its millisecond clock, so the bound is generous
       *         rather than tight.
       */
      static constexpr std::size_t CAPACITY = 256;

      timerBridge();
      ~timerBridge();

      /** @brief Join the jobs and drop every timer that is still armed: what the
       *         destructor does, and the exit of the process for the one that
       *         ``TimerBridge()`` returns. Slots can still be released after. */
      void Stop();

      timerBridge(const timerBridge&) = delete;
      timerBridge& operator=(const timerBridge&) = delete;
      timerBridge(timerBridge&&) = delete;
      timerBridge& operator=(timerBridge&&) = delete;

      /**
       *  @brief Take a slot for the life of an owner. Wait-free; no allocation.
       *
       *  Returns 0 when the table is full (counted in ``Dropped``). Called from
       *  an object's constructor, so the control thread in practice, but it is
       *  a bounded CAS walk and safe from anywhere.
       *
       *  @p owner is the object the timer belongs to; every tick pins its
       *  patcher (issue #1525). Null, or an object without a patcher: no pin,
       *  and only ``Release``'s wait keeps the owner there for a tick.
       */
      Handle Claim(Callback fn, void* ctx, const pObject* owner = nullptr);

      /**
       *  @brief Stop the slot's timer and give the slot back.
       *
       *  **Blocks**: it waits out an in-flight callback exactly as
       *  ``timerThread::ClearTimer`` does, which is the handshake that lets an
       *  owner be destroyed while its timer is firing. Callers are destructors,
       *  which never run on the audio callback. On the background pool the tick
       *  must be over already, or the pool waits for it: see ``Close``.
       */
      void Release(Handle handle);

      /**
       *  @brief ``Release``'s first half: stop the slot's timer now and for good,
       *         without waiting for a tick that is running (issue #1525).
       *
       *  No tick reaches the owner any more once this returns, except one that is
       *  past the slot's check: that one holds a pin on the owner's patcher until
       *  it is done. And no request arms the timer again, one made later included:
       *  a send that is still running can have the owner ask for it (issue #1526).
       *  All that is left to do with the slot is to ``Release`` it.
       *
       *  Takes the slot's mutex: any thread but the audio callback.
       */
      void Close(Handle handle);

      /** @name Wait-free requests — any thread, including the audio callback.
       *
       *  Each writes the slot's wanted state and arms the background job. The
       *  timer is not touched here, so the change lands a pool hop later; the
       *  owner's own immediate output (a metro's bang on start) is not deferred
       *  with it and stays synchronous.
       *  @{
       */
      /** Run every @p periodMs milliseconds, phase starting now. */
      void RequestStart(Handle handle, timerThread::millisec periodMs);
      /** Stop. Idempotent, and does *not* wait for a callback in flight. */
      void RequestStop(Handle handle);
      /** Retime a running timer without re-phasing it (issue #625). */
      void RequestPeriod(Handle handle, timerThread::millisec periodMs);
      /** @} */

      /** @name Re-asserting an interval from inside the timer's own callback.
       *
       *  An owner whose interval can also be stored by a route that notifies
       *  nobody (a live SetParams) re-asserts it on every tick. A plain
       *  ``RequestPeriod`` there is a lost update (#1206): the callback reads
       *  its interval field, a cold inlet on another thread stores a new one and
       *  retimes eagerly, and the callback's store of the value it read *before*
       *  that puts the timer straight back on the old interval for a cycle.
       *
       *  So the callback takes ``WantedPeriod`` **before** it reads its own
       *  interval field and hands both to ``RefreshPeriod``, which publishes
       *  only over the value it saw. Every writer stores its interval field
       *  before the slot's wanted period (released), so a callback that sees a
       *  newer wanted period also reads the newer field — the two agree and
       *  nothing is published — and one that saw the older one loses the
       *  compare-and-swap to it. Both wait-free.
       *  @{
       */
      /** The wanted interval, acquired. 0 for a handle that is not a slot. */
      std::int64_t WantedPeriod(Handle handle) const;
      /** Retime to @p periodMs, but only if the wanted interval is still
       *  @p seen — the value ``WantedPeriod`` returned before @p periodMs was
       *  read. */
      void RefreshPeriod(Handle handle, std::int64_t seen, timerThread::millisec periodMs);
      /** @} */

      /** @name Synchronous equivalents — every thread but the audio callback.
       *
       *  Same wanted-state writes, reconciled inline before returning, so the
       *  timer is armed (or demonstrably stopped) by the time the call is done.
       *  ``ApplyStart`` and ``ApplyStop`` also wait for a tick of the run they
       *  end, except on a background-pool worker (issue #1525): there that tick
       *  may outlast the call.
       *  @{
       */
      void ApplyStart(Handle handle, timerThread::millisec periodMs);
      void ApplyStop(Handle handle);
      void ApplyPeriod(Handle handle, timerThread::millisec periodMs);
      /** @} */

      /** @brief Claims refused so far. A counter rather than a log line,
       *         because the refusing thread may be the audio callback. */
      std::uint64_t Dropped() const;

      /**
       *  @brief Block until no reconcile job is still on the background pool.
       *
       *  Control thread only — written so a test can assert on a request made
       *  from the audio-thread path without sleeping. Never call it from a
       *  background worker.
       */
      void WaitIdle();

    private:
      // Slot lifecycle. One atomic word; no generation counter is needed
      // because a Handle is only ever held by the owner that claimed it and is
      // dropped in that owner's destructor.
      //
      //   FREE --Claim--> CLAIMED --publish--> BUSY --Close--> CLOSING --Release--> FREE
      //
      // CLOSING until Release has seen the last tick go: nobody can claim the
      // slot, and a job or a request can no longer arm its timer. Release closes
      // the slot itself if nobody did before.
      static constexpr std::uint32_t STATE_FREE = 0;
      static constexpr std::uint32_t STATE_CLAIMED = 1;
      static constexpr std::uint32_t STATE_BUSY = 2;
      static constexpr std::uint32_t STATE_CLOSING = 3;

      struct Entry;

      // One slot's worth of timer work. Pre-allocated with the slot, so arming
      // it allocates nothing, and owned by this singleton rather than by the
      // requesting object — see the class notes on why an object-owned job
      // cannot be made safe here.
      struct reconcileJob : INTERNAL::threadPoolJob {
        timerBridge* owner = nullptr;
        Entry* slot = nullptr;
        void run() override;
      };

      struct Entry {
        std::atomic<std::uint32_t> state{STATE_FREE};

        // Wanted state, written by the owner on whichever thread dispatched it
        // and read by the reconciler. `startSeq` is the publisher: it is stored
        // last with a release and read first with an acquire, so a reconcile
        // that sees a new sequence also sees the `wantOn` / `wantPeriod` that
        // belong to it.
        std::atomic<bool> wantOn{false};
        std::atomic<std::int64_t> wantPeriod{1};
        std::atomic<std::uint64_t> startSeq{0};

        // Bumped by every request; the reconciler compares it across its own
        // work to notice a request that arrived while it was running. Together
        // with `pending` this is what keeps a coalesced request from being lost
        // in the window where the job is running but no longer queueable.
        std::atomic<std::uint64_t> reqSeq{0};
        // False when a push onto the pool would be needed; set by the requester
        // that performs the push and cleared by the job.
        std::atomic<bool> pending{false};

        // Written once while CLAIMED, read under `mtx` by a tick whose run is
        // the current one.
        Callback fn = nullptr;
        void* ctx = nullptr;
        const pObject* owner = nullptr;

        // Armed state, under `mtx`. Mutable so the const diagnostic reader below
        // can take it; nothing on the audio-callback path ever does — that is
        // the whole point of the class. Never held across a wait for a tick.
        mutable std::mutex mtx;
        timerThread::timerID armedId = timerThread::noTimer;
        // The timer whose tick was still running when it was cancelled last, for
        // whoever has to wait for that tick. One is enough: the slot's next timer
        // can only tick, and so be the next one here, after that tick is over.
        timerThread::timerID retiredId = timerThread::noTimer;
        // Which arming the slot is on. Every arm and every cancel bumps it, over
        // all of the slot's owners, so a tick of an earlier one can tell.
        std::uint64_t run = 0;
        std::uint64_t armedSeq = 0;
        std::int64_t armedPeriod = 0;

        // Declared last so it is destroyed first: ~threadPoolJob joins, and a
        // job that is still running reads every field above it — clockBridge's
        // and fileScheduler's rule (#706), for the same reason.
        reconcileJob job;
      };

      // Drive `e`'s timer to its wanted state. Takes timerThread's lock but
      // never waits for a tick; the pool or a synchronous caller, never the audio
      // thread. `e.mtx` held.
      static void Reconcile(Entry& e);
      // Cancel `e`'s timer, if it has one. `e.mtx` held.
      static void Disarm(Entry& e);
      // What the timer runs: check that `run` is still current, pin the owner's
      // patcher, call the owner.
      static void Tick(Entry& e, std::uint64_t run);
      // Reconcile for a synchronous caller: then wait for a tick of a run that is
      // over, unless this is a background-pool worker.
      static void Settle(Entry& e);
      // The loop the job runs: reconcile, then look again for a request that
      // landed while it was working. See the class notes.
      void RunSlot(Entry& e);
      // Push `e`'s job unless a push is already outstanding. Wait-free.
      static void ArmJob(Entry& e);
      // The wanted-state writes shared by the Request* and Apply* fronts. Kept
      // apart because a period change must not touch `wantOn`: reading it and
      // storing it back would let a period change that straddles a stop put the
      // metro back on. Both are wait-free.
      static void WantRun(Entry& e, bool on);
      static void WantStart(Entry& e, timerThread::millisec periodMs);
      // Returns false when the interval already is what is being asked for, in
      // which case there is nothing to reconcile and no job to arm. That is
      // what lets `.metro` re-assert its period on every single tick for free.
      static bool WantPeriod(Entry& e, timerThread::millisec periodMs);

      Entry* Slot(Handle handle);
      const Entry* Slot(Handle handle) const;

      // One heap block, allocated with the bridge and never resized. Held by
      // pointer for the reason clockBridge holds its table that way, and
      // declared first because each Entry's job joins in its own destructor and
      // must do so while its slot still exists.
      std::unique_ptr<Entry[]> entries_;
      std::atomic<std::uint64_t> dropped_{0};
    };

    /** @brief The process-wide bridge. Its slots and jobs outlive every patcher
     *         object, which is the whole point — see ``timerBridge``. */
    timerBridge& TimerBridge();

  } // namespace PATCHER
} // namespace YSE
