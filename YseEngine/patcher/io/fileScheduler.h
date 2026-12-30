#pragma once
#include "../../headers/enums.hpp"
#include "../../internal/threadPool.h"
#include "../messageCause.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace YSE {
  class pathResolver;

  namespace PATCHER {

    class pObject;
    class voiceSource;
    struct GraphState;

    /** @brief Which kind of request it is — ``read``, ``write``, or a
     *         ``task`` the requesting object supplied (issue #1039). */
    enum class FILE_OP : std::uint8_t {
      READ,
      WRITE,
      TASK,
    };

    /**
     *  @brief Background work a ``TASK`` request runs (issue #1039).
     *
     *  Called on the background pool with the slot's copy of the request's
     *  arguments. It may block, lock and allocate — it is off the audio
     *  thread — but it must not touch the requesting object, which may be
     *  gone: everything it needs travels in @p args (a name to look up, a
     *  path, numbers). It may overwrite @p args with a reply of at most
     *  @p argBytes bytes, which the completion hands back. Returns the
     *  result's ``ok``.
     */
    using fileTaskFunction = bool (*)(char* args, std::size_t argBytes);

    /**
     *  @brief A ``TASK`` that opens a file by name (issue #1255).
     *
     *  The same contract as ``fileTaskFunction``, plus the path to open.
     *  @p path is null when no host path resolver is installed: the task then
     *  uses the name it carries in @p args exactly as it always did. Otherwise
     *  it is the resolver's answer, and the task opens that instead.
     *
     *  Without a resolver, a task armed with ``PA_WRITE`` runs only when the
     *  name it asked with stays inside the working directory, the confinement
     *  a ``WRITE`` gets (issues #1315, #1321): a name with a root, or one that
     *  climbs out through ``..``, fails the request without calling the task.
     *  So the name in @p args must be the one passed to ``RequestPathTask``.
     */
    using filePathTaskFunction = bool (*)(char* args, std::size_t argBytes, const char* path);

    /**
     *  @brief What became of an ``OfferTask`` / ``OfferPathTask`` (issue
     *         #1374).
     *
     *  ``FULL`` is the one refusal that passes: every slot was taken, so the
     *  same request can be offered again once a render has delivered one.
     *  ``REFUSED`` never passes (a null task or target, a path that is empty
     *  or too long, arguments over ``BYTES_CAPACITY``, or over
     *  ``SMALL_CAPACITY`` without ``AddLargePlaces``) and is counted in
     *  ``Dropped`` like any refusal.
     */
    enum class FILE_REQUEST : std::uint8_t {
      ARMED,
      FULL,
      REFUSED,
    };

    /**
     *  @brief Whose rules a request is held to (issues #1371, #1379).
     *
     *  A request made while the host's path resolver is installed asks that
     *  resolver, or fails if it is gone by then; one made without a resolver
     *  takes the engine's own rules. The policy is the one in force when the
     *  request was made, which for a request that waited for a slot in a
     *  ``fileBacklog`` is when its message arrived, not when it was armed.
     */
    enum class FILE_POLICY : std::uint8_t {
      CURRENT, ///< whatever is installed when the request takes its slot
      RESOLVER, ///< made while a resolver was installed
      ENGINE, ///< made while none was
    };

    /**
     *  @brief One finished file request, as ``pObject::DeliverFileResult``
     *         receives it (issue #683).
     *
     *  ``tag`` is whatever the requesting object passed at request time — a
     *  private discriminator, so an object with more than one kind of file
     *  request (``.seq``'s MIDI file against its text form, say) can tell them
     *  apart. ``ok`` is false for every failure alike: no such file, a file
     *  larger than a slot holds, a write while the host's read-only virtual
     *  file system is installed, or a background pool that never ran the job.
     *
     *  ``bytes`` points into scheduler-owned storage and is only meaningful for
     *  a successful ``READ``, and for a ``TASK``, where it holds the arguments
     *  as the task left them. It is valid for the duration of the callback and
     *  not one instruction longer: the slot is released the moment the callback
     *  returns, so a consumer parses out of it rather than keeping the pointer.
     */
    struct fileResult {
      int tag;
      FILE_OP op;
      bool ok;
      const char* bytes;
      std::size_t byteCount;
    };

    /**
     *  @brief The patcher's file-I/O scheduler — "read this file, and tell me
     *         when you have" — delivered inside the patcher's own dispatch
     *         (issue #683).
     *
     *  ### Why a patcher object cannot simply open a file
     *
     *  A patcher message handler runs on **whichever thread dispatched the
     *  message**. In-patcher delivery dispatches on ``T_DSP``, and ``THREAD``
     *  is a *dispatch-semantics* tag rather than a thread identity —
     *  ``messageScheduler::DeliverDue`` is itself called from the audio
     *  callback carrying ``T_GUI``. (``patcherImplementation::CallingThread``
     *  answers the thread-identity question since #690, but only for a patcher
     *  that is mid-block — and a handler that is *not* on the audio thread this
     *  time may be the next.) A ``read`` handler that opened a file would block
     *  that callback in exactly the cases that matter, which is why an object
     *  asks for a file instead of opening one, no matter what thread it is on.
     *  This is why ``read`` and ``write`` were left inert on ``.coll``
     *  (#494), ``.textfile`` (#499), ``.qlist`` (#500), ``.mtr`` (#501) and
     *  ``.seq`` (#502), and it is the whole reason this class exists.
     *
     *  ### The shape
     *
     *  Exactly ``messageScheduler``'s, because it answers the same question
     *  from the same constraints:
     *
     *  - **Requesting is wait-free.** ``RequestRead`` / ``RequestWrite`` claim
     *    a slot from a fixed-capacity table with at most one CAS attempt per
     *    slot — a bounded, lock-free walk, no allocation, no syscall — so any
     *    message handler may ask for a file no matter which thread is
     *    dispatching it. A full table refuses (returns false) rather than
     *    blocking; refusals are counted (``Dropped``) rather than logged,
     *    since the requesting thread may be the audio callback. The payload of
     *    a write is *copied* into the slot at request time (a bounded
     *    ``memcpy``, no allocation), because the requesting object may be gone
     *    long before the bytes reach the disk.
     *
     *  - **The disk work is on the background pool.** Each slot owns a
     *    pre-allocated ``INTERNAL::threadPoolJob``, so arming one is a push
     *    onto the pool's lock-free ring —
     *    ``poolClass::background``, whose documented purpose is already "file
     *    loading". Nothing is allocated to submit and nothing is joined to
     *    submit.
     *
     *  - **The job never touches the requesting object.** It reads and writes
     *    only its own slot, which the scheduler owns and which outlives every
     *    object in the patcher. That is what makes a ``DeleteObject`` racing a
     *    read in flight safe *by construction* rather than by timing: there is
     *    no pointer for the job to dangle on. (An object-owned job could not be
     *    made safe cheaply — the epoch reclaimer frees retired objects on the
     *    background pool itself, so a destructor joining its own still-queued
     *    job would wait on the one worker thread that is inside that
     *    destructor.)
     *
     *  - **Completion is a real dispatch frame.** ``DeliverComplete`` runs on
     *    the audio thread at the top of ``patcherImplementation::Calculate``,
     *    right after the deferred-message drain, and wraps each callback in a
     *    ``messageEventScope`` — so whatever a finished read goes on to cause
     *    shares one fresh logical-event id (#471), exactly as if the file had
     *    been the stimulus. The target is re-resolved against the block's
     *    pinned ``GraphState`` by pointer *and* instance tag
     *    (``pObject::InstanceTag``, issue #733), the same check
     *    ``messageScheduler`` uses: an object deleted or structurally replaced
     *    between request and completion is simply absent from the snapshot and
     *    its result is dropped, and a recycled allocation at the same address
     *    cannot impersonate it. The tag rather than the storage ID, which this
     *    compared until #733 — a storage ID is reused once its object dies, so
     *    it can no longer answer "is this the same object".
     *
     *  Note that ``DeliverComplete`` dispatches with ``T_GUI``, matching the
     *  value drain and the deferred-message drain beside it. A consumer whose
     *  completion path sends to a named receiver forwards that tag unchanged:
     *  ``patcherImplementation::PassBang`` / ``PassData`` pick their mechanism
     *  from ``CallingThread``, not from the tag, so a completion that addresses
     *  a receiver from the audio callback takes the lock-free dispatch while
     *  keeping T_GUI semantics downstream. Before #690 the tag was read as
     *  thread identity and such a send took ``mtx`` on the callback; nothing
     *  needs to pass ``T_DSP`` by hand any more.
     *
     *  ### It is bounded, and lazily built
     *
     *  ``CAPACITY`` requests in flight per patcher, paths up to
     *  ``PATH_CAPACITY`` characters, payloads up to ``BYTES_CAPACITY``. A file
     *  larger than a slot is **refused whole** rather than truncated — half a
     *  collection is a different collection — and so is a write payload that
     *  does not fit.
     *
     *  A patcher builds the table when the first object that needs one joins it:
     *  the object calls ``pObject::EnableFileIO`` from its ``SetParent`` override
     *  (control thread), and ``pObject::FileIO`` returns null until it has. The
     *  slots hold ``SMALL_CAPACITY`` bytes, enough for the arguments of a
     *  ``TASK``, which is all that most objects ask for: looking a buffer up by
     *  name. The places for a whole file are half a megabyte, so they come only
     *  with an object that reads or writes one, or whose tasks are larger, and
     *  that calls ``pObject::EnableLargeFileIO`` instead (issue #1482).
     *
     *  ### Time, and what happens when the engine is not running
     *
     *  A completed request is delivered by the patcher's next block, so — like
     *  every other deferred path here — results land only while the patcher
     *  renders. A patcher that never renders holds its completions and
     *  eventually refuses new requests once the table fills. ``WaitIdle`` is
     *  the control-thread escape hatch tests use to make the background half
     *  deterministic; it does not deliver anything, because delivery is the
     *  audio thread's job.
     *
     *  An offline render waits for the pool: before each block, and in a block
     *  as soon as a request is made. So a result is delivered by the first
     *  ``DeliverComplete`` after its request, however slow the disk is, unless
     *  the host's path resolver keeps it parked (issue #1684).
     *
     *  ### The host's path resolver (issue #1255)
     *
     *  A host may install a ``pathResolver`` (``SetResolver``, reached through
     *  ``patcher::SetPathResolver``). While one is installed, every request
     *  that names a file — a ``READ``, a ``WRITE``, or a ``TASK`` armed with
     *  ``RequestPathTask`` — asks it before the disk is touched. The job posts
     *  the name to the resolver on the background pool, parks its slot in
     *  ``STATE_RESOLVING`` and returns, so the pool's one worker is not held
     *  while the host thinks. ``Reply`` (any thread) resumes the slot: with a
     *  path it re-arms the slot's job, which then opens exactly that path;
     *  with a refusal it completes the slot as a failure. ``DeliverComplete``
     *  fails a slot still parked at its deadline. A reply is matched to its slot by a
     *  process-wide request id through a registry of live schedulers, so a
     *  reply for a scheduler that is gone, or a slot that timed out or was
     *  answered already, finds nothing and is refused.
     *
     *  Parking does not reorder a patcher's requests (issue #1376). Every
     *  request that names a file is posted to the resolver as its job comes
     *  up, so the host is asked about several at once. But a request's work
     *  — its disk access, its task — waits until every request made before it
     *  is finished: a plain ``RequestTask`` behind a parked path task, or a
     *  path task the host answered before an earlier one, is held in
     *  ``STATE_HELD`` and re-armed by the slot whose finishing makes it next.
     *  Results are delivered in request order too.
     *
     *  The resolver a request was made under is the policy it keeps (issue
     *  #1371). Removing the resolver before the job has asked it fails the
     *  request, the way an unanswered one fails, rather than opening the name
     *  under the engine's own rules. ``InFlightCount`` tells a host whether
     *  any request still needs its resolver.
     *
     *  ### The recipe for a consuming object
     *
     *  Four issues are queued on this — #687 (``.textfile``), #689
     *  (``.qlist``), #691 (``.mtr``) and #692 (``.seq``) — and all four do the
     *  same five things:
     *
     *  1. override ``SetParent`` to call ``pObject::SetParent`` and then
     *     ``EnableLargeFileIO()``;
     *  2. from the ``read`` / ``write`` message handler, call
     *     ``FileIO()->RequestRead(this, tag, path, len)`` or
     *     ``RequestWrite(this, tag, path, len, bytes, count)``, giving up
     *     quietly when ``FileIO()`` is null (a standalone object has no
     *     patcher and so no plumbing);
     *  3. build a write payload into a buffer **reserved at construction** —
     *     the request path may be the audio thread, so it may not allocate;
     *  4. override ``DeliverFileResult`` to parse ``result.bytes`` into the
     *     object's own fixed store, still without allocating, and to fire
     *     whatever "file read" outlet the object has;
     *  5. **append** that outlet at the end of the object's existing ones
     *     rather than inserting it in Max's position, so no saved patch's cords
     *     shift. This is ``.coll``'s rule and the whole family follows it.
     */
    class fileScheduler {
    public:
      /**
       *  @brief Most requests in flight at once, patcher-wide. Small on
       *         purpose: each slot has room for a whole payload, and the
       *         background pool runs them one at a time anyway.
       */
      static constexpr std::size_t CAPACITY = 4;

      /** @brief Longest path a slot carries, including the terminator. */
      static constexpr std::size_t PATH_CAPACITY = 512;

      /**
       *  @brief Largest file a slot reads or writes — 128 KiB.
       *
       *  Chosen to clear the largest thing the first consumer can hold: a full
       *  ``.coll`` of 256 entries at their maximum address, alias and message
       *  lengths serialises to just under 98 KiB (81 before issue #695 gave
       *  each record a second address). A file bigger than this is refused
       *  rather than truncated.
       */
      static constexpr std::size_t BYTES_CAPACITY = 131072;

      /**
       *  @brief Most argument bytes of a task without ``AddLargePlaces``. Every
       *         object but ``~polybuffer``, whose tasks carry an answer of 16 KB,
       *         stays below this.
       */
      static constexpr std::size_t SMALL_CAPACITY = 2048;

      fileScheduler();
      ~fileScheduler();
      fileScheduler(const fileScheduler&) = delete;
      fileScheduler& operator=(const fileScheduler&) = delete;
      fileScheduler(fileScheduler&&) = delete;
      fileScheduler& operator=(fileScheduler&&) = delete;

      /**
       *  @brief Make the places of ``BYTES_CAPACITY`` that reads, writes and tasks
       *         over ``SMALL_CAPACITY`` need (issue #1482). Control thread, one at a
       *         time, also while requests run. Again: nothing.
       */
      void AddLargePlaces();

      /** @brief ``AddLargePlaces`` was called. Any thread. */
      bool HasLargePlaces() const {
        return large_.load(std::memory_order_acquire) != nullptr;
      }

      /**
       *  @brief Ask for the contents of @p path. Any thread; wait-free; no
       *         allocation.
       *
       *  Returns false when the table is full, the path is empty or longer
       *  than ``PATH_CAPACITY - 1``, @p target is null, or ``AddLargePlaces`` was
       *  not called — never because the
       *  file is missing, which is only discovered on the background pool and
       *  reported as a completion with ``ok == false``.
       */
      bool RequestRead(pObject* target, int tag, const char* path, std::size_t pathLength);

      /**
       *  @brief Write @p byteCount bytes to @p path. Same contract as
       *         ``RequestRead``, plus a refusal when the payload is larger than
       *         ``BYTES_CAPACITY``.
       *
       *  The bytes are copied into the slot before this returns, so the caller
       *  may reuse its buffer immediately. Writing through the host's ``IO()``
       *  virtual file system is not possible — that layer exposes open, read
       *  and seek callbacks but no write — so a write while it is active
       *  completes with ``ok == false``.
       */
      bool RequestWrite(pObject* target, int tag, const char* path, std::size_t pathLength,
                        const char* bytes, std::size_t byteCount);

      /**
       *  @brief Run @p task on the background pool with a copy of @p args,
       *         and deliver its result like a file request's (issue #1039).
       *
       *  For work that is not a plain file read or write but must stay off
       *  the audio thread: ``~buffer`` decoding an audio file into a
       *  ``DSP::sampleBuffer``, or resizing one. Same contract as
       *  ``RequestRead``: any thread, wait-free, no allocation, refused when
       *  the table is full, @p task is null, or @p argBytes is over
       *  ``BYTES_CAPACITY`` (``SMALL_CAPACITY`` without ``AddLargePlaces``).
       *  Tasks run one at a time, in the order they were
       *  requested, because the background pool has one worker, and a task
       *  requested after one that waits for the host's path resolver waits
       *  for it in turn (issue #1376). The same holds for every request of a
       *  patcher, reads and writes included, and for their results.
       */
      bool RequestTask(pObject* target, int tag, fileTaskFunction task, const void* args,
                       std::size_t argBytes);

      /**
       *  @brief ``RequestTask`` for a task that opens the file @p path names
       *         (issue #1255), so the host's path resolver is asked about it
       *         first. @p access says whether the file is read or written.
       *
       *  Same contract as ``RequestTask``, plus ``RequestRead``'s refusal of an
       *  empty or over-long path. The task receives the resolver's answer, or
       *  null when no resolver is installed (see ``filePathTaskFunction``).
       */
      bool RequestPathTask(pObject* target, int tag, PATH_ACCESS access, const char* path,
                           std::size_t pathLength, filePathTaskFunction task, const void* args,
                           std::size_t argBytes);

      /**
       *  @brief ``RequestTask`` for a requester that keeps what a full table
       *         turns away and offers it again (issue #1374).
       *
       *  The same claim, wait-free and allocation-free, but it says why it
       *  failed, and a full table is not counted in ``Dropped``: the request
       *  is not lost yet. A requester that does give up on one calls
       *  ``CountDropped``. ``fileBacklog`` queues an object's messages
       *  this way (issue #1377).
       */
      FILE_REQUEST OfferTask(pObject* target, int tag, fileTaskFunction task, const void* args,
                             std::size_t argBytes, FILE_POLICY policy = FILE_POLICY::CURRENT);

      /**
       *  @brief ``RequestPathTask`` as an offer (issue #1374): see
       *         ``OfferTask``.
       *
       *  @p policy is the one the request was made under (issue #1379): a
       *  requester that kept it waiting passes what ``Policy()`` said when
       *  it arrived, so a resolver removed in between fails it rather than
       *  handing it to the engine's rules. ``CURRENT`` takes ``Policy()`` now.
       */
      FILE_REQUEST OfferPathTask(pObject* target, int tag, PATH_ACCESS access, const char* path,
                                 std::size_t pathLength, filePathTaskFunction task,
                                 const void* args, std::size_t argBytes,
                                 FILE_POLICY policy = FILE_POLICY::CURRENT);

      /**
       *  @brief Count a request its object gave up on after the table had
       *         no slot for it (issue #1374), in ``Dropped``: its own queue
       *         was full too, or it keeps no queue. Any thread; wait-free.
       */
      void CountDropped();

      /**
       *  @brief Install (or clear, with null) the host's path resolver and its
       *         timeout in milliseconds, 0 meaning
       *         ``patcher::DEFAULT_RESOLVE_TIMEOUT_MS`` (issue #1255).
       *
       *  Control thread. Returns once no other thread is still inside the
       *  resolver it replaced. Requests already posted stay parked and can
       *  still be answered with ``Reply`` or time out. A request made under
       *  a resolver that is cleared before its job posts it fails rather than
       *  opening its name unresolved (issue #1371).
       */
      void SetResolver(pathResolver* resolver, unsigned int timeoutMs);

      /**
       *  @brief Refuse every request that writes a file, and tell @p source of it
       *         (issue #1479): all the voices of a synth would write the same
       *         one. Once, before anything is requested.
       */
      void RefuseWrites(voiceSource& source) {
        refusesWritesFor_ = &source;
      }

      /** @brief True while a path resolver is installed. Any thread. */
      bool HasResolver() const;

      /**
       *  @brief The policy a request made now is held to (issue #1379):
       *         ``RESOLVER`` while a path resolver is installed, ``ENGINE``
       *         otherwise. Any thread; one atomic load.
       */
      FILE_POLICY Policy() const;

      /**
       *  @brief Answer the parked request @p requestId with @p path, or refuse
       *         it with null, an empty path or one of ``PATH_CAPACITY`` bytes or
       *         more (issue #1255).
       *
       *  Any thread but the audio thread — it takes the registry lock —
       *  including from inside ``pathResolver::Resolve``. Returns false when
       *  no live scheduler has a request parked under @p requestId.
       */
      static bool Reply(unsigned int requestId, const char* path);

      /**
       *  @brief Hand every finished request to its target, each inside its own
       *         ``messageEventScope``.
       *
       *  Audio thread only, from the top of Calculate with the block's
       *  GraphState pinned. Results whose target is absent from @p graph
       *  (deleted, replaced, or @p graph is null) are dropped. @p thread is
       *  forwarded to ``pObject::DeliverFileResult``.
       */
      void DeliverComplete(const GraphState* graph, THREAD thread);

      /** @brief Requests made and not yet delivered. Diagnostics / tests. */
      std::size_t PendingCount() const;

      /**
       *  @brief Requests whose file work is not finished yet (issue #1371).
       *         Any thread; wait-free.
       *
       *  Counts the slots that are waiting for the background pool, running
       *  on it, parked on the host's path resolver or held behind an earlier
       *  request that is (issue #1376), but not the finished
       *  ones that only wait for a render to deliver them: an unmounted
       *  patcher never renders, and a finished request has nothing left to
       *  lose. A host that wants a patcher's file requests to land keeps its
       *  resolver installed and answering until this reads 0, then destroys
       *  the patcher. A parked request counts until it is answered or its
       *  timeout is checked, which only a render does, so that wait needs a
       *  bound of its own.
       *
       *  A finished request still holds its slot until that render (issue
       *  #1374), so ``CAPACITY - InFlightCount()`` is not the room a new
       *  request has: ``PendingCount`` counts every taken slot.
       */
      std::size_t InFlightCount() const;

      /**
       *  @brief Requests lost so far (full table, over-long path, over-large
       *         payload, and the ones an offering object gave up on). A
       *         counter rather than a log line because the refusing thread
       *         may be the audio callback. A full table met by
       *         ``OfferTask`` / ``OfferPathTask`` is not counted (issue
       *         #1374). Any thread.
       */
      std::uint64_t Dropped() const;

      /**
       *  @brief Block until no request is still waiting on the background pool.
       *
       *  Control thread only — it spins. Delivers nothing: after this returns,
       *  every request has either finished, been abandoned, or is parked on
       *  the host's path resolver or held behind one that is (issue #1376),
       *  and the next ``DeliverComplete`` hands the finished ones out. Written so a test can
       *  assert on a file round trip without sleeping.
       */
      void WaitIdle();

    private:
      // Slot lifecycle. One atomic word, no generation counter: a request
      // cannot be cancelled, so no handle outlives a slot and there is no ABA
      // to guard against.
      //
      //   FREE --Request*--> CLAIMED --publish--> ARMED --job--> RUNNING
      //        <--DeliverComplete-- COMPLETE <--job--/
      //
      // With a path resolver installed (issue #1255), a slot that names a file
      // takes a detour before its disk work:
      //
      //   RUNNING --job posts the name--> RESOLVING --Reply(path)--> REPLYING
      //     --> ARMED (resolved; the job runs again and does the disk work)
      //   RESOLVING --Reply(refusal) / deadline--> COMPLETE (failed)
      //
      // A slot whose work is due while a request made before it is not
      // finished yet waits its turn (issue #1376):
      //
      //   RUNNING --an earlier request unfinished--> HELD
      //     --the last earlier one finishes--> ARMED (the job runs the work)
      //
      // Payload fields are written only in CLAIMED (and `resolved` /
      // `resolvedPath` only in REPLYING), read only in RUNNING, and read again
      // only in COMPLETE, so they are never touched concurrently. While a slot
      // is RESOLVING the job may still be inside the resolver call; it reads
      // only `path` and the requester fields there, which nothing rewrites.
      static constexpr std::uint32_t STATE_FREE = 0;
      static constexpr std::uint32_t STATE_CLAIMED = 1;
      static constexpr std::uint32_t STATE_ARMED = 2;
      static constexpr std::uint32_t STATE_RUNNING = 3;
      static constexpr std::uint32_t STATE_COMPLETE = 4;
      static constexpr std::uint32_t STATE_RESOLVING = 5;
      static constexpr std::uint32_t STATE_REPLYING = 6;
      static constexpr std::uint32_t STATE_HELD = 7;

      struct Entry;

      // One slot's worth of disk work. Pre-allocated with the slot, so arming
      // it allocates nothing; it holds only its owner and its own slot, never a
      // pObject, which is what makes it immune to a concurrent DeleteObject.
      //
      // It points *at* its slot rather than carrying an index into
      // ``entries_``, and that is load-bearing rather than a style choice:
      // ``unique_ptr::reset`` nulls its pointer **before** running the element
      // destructors, so a job that reached through ``entries_`` while
      // ~fileScheduler was in progress would index off a null member (issue
      // #706). The slot's own address stays valid until ``operator delete[]``,
      // which is after every join.
      struct fileJob : INTERNAL::threadPoolJob {
        fileScheduler* owner = nullptr;
        Entry* slot = nullptr;
        void run() override;
      };

      struct Entry {
        std::atomic<std::uint32_t> state{STATE_FREE};
        pObject* target = nullptr;
        // The requesting object's pObject::InstanceTag(), not its storage ID:
        // an ID is reused once its object dies (issue #733), a tag never is.
        std::uint64_t targetTag = 0;
        int tag = 0;
        FILE_OP op = FILE_OP::READ;
        fileTaskFunction task = nullptr; // TASK only
        filePathTaskFunction pathTask = nullptr; // TASK by RequestPathTask only
        PATH_ACCESS access = PA_READ;
        // What the resolver is told about the requester (issue #1255), copied
        // at request time because the job never touches the object. Type()
        // answers a string literal, so the pointer outlives any object.
        const char* objectType = "";
        unsigned int objectId = 0;
        // voiceSource::Cause() at the request, for what its result causes in a
        // synth voice (issue #1574).
        messageCause cause;
        // The request's place in the patcher's order (issue #1376), from
        // `nextSequence_`, written in CLAIMED before the slot is published.
        std::atomic<std::uint64_t> sequence{0};
        // The request the slot is parked under while RESOLVING; 0 otherwise.
        std::atomic<unsigned int> requestId{0};
        // steady_clock nanoseconds after which a parked slot fails.
        std::atomic<std::int64_t> deadline{0};
        // Set by Reply in REPLYING: `resolvedPath` is the path to open.
        bool resolved = false;
        // A resolver was installed when the request was made (issue #1371).
        // Such a request is never handed to the engine's own rules: if the
        // resolver is gone by the time the job would ask it, the request
        // fails instead of opening the unresolved name.
        bool underResolver = false;
        // Set when the slot was HELD (issue #1376): it has been past the
        // resolver step already, and runs its work when its job comes back.
        bool pastResolver = false;
        bool ok = false;
        std::uint32_t byteCount = 0;
        char path[PATH_CAPACITY] = {};
        // Apart from `path` because a synchronous resolver replies from inside
        // the call that is still reading `path`.
        char resolvedPath[PATH_CAPACITY] = {};
        // The payload: `small`, or this slot's part of large_. Set in CLAIMED.
        char* bytes = small;
        char small[SMALL_CAPACITY] = {};
        // Declared last so it is destroyed *first*: ~fileJob joins, and a job
        // that is still running reads every field above it (issue #706).
        fileJob job;
      };

      // Shared claim path behind every Request* and Offer* front. Counts a
      // REFUSED in dropped_; a FULL is the front's to count or not.
      FILE_REQUEST Arm(pObject* target, int tag, FILE_OP op, const char* path,
                       std::size_t pathLength, const char* bytes, std::size_t byteCount,
                       fileTaskFunction task = nullptr, filePathTaskFunction pathTask = nullptr,
                       PATH_ACCESS access = PA_READ, FILE_POLICY policy = FILE_POLICY::CURRENT);

      // A Request* front's answer: a full table counts as dropped there.
      bool Counted(FILE_REQUEST outcome);

      // Background pool: hand @p entry's name to the installed resolver and
      // park it. False when no resolver is installed, and the job goes on with
      // the name as given.
      bool PostToResolver(Entry& entry);

      // Re-arm a slot Reply moved to REPLYING with a path, or fail it.
      static void Resume(Entry& entry, const char* path, std::size_t pathLength);

      // Background pool: fail a slot made under a resolver that was removed
      // before the job could ask it (issue #1371), and log why.
      static void FailUnasked(Entry& entry);

      // Background pool: do @p entry's I/O and publish the outcome.
      void RunSlot(Entry& entry);

      // Issue #1376. True while a request made before @p entry is not
      // finished: armed, running, parked on the resolver or held itself.
      bool HasEarlierWork(const Entry& entry) const;

      // Background pool, in RunSlot: true when @p entry may do its work now.
      // Otherwise the slot is HELD and the run is over; the slot that
      // finishes last before it re-arms it.
      bool TakeTurn(Entry& entry);

      // Mark @p entry finished and re-arm the slot that was waiting for it.
      void Finish(Entry& entry);

      // Re-arm the held slot that has no earlier request left, if any. Any
      // thread, the audio thread included: wait-free, no allocation.
      void ReleaseHeld();

      // The two halves of the disk work. Background pool only — both block.
      static bool ReadSlot(Entry& entry);
      static bool WriteSlot(Entry& entry);

      // BYTES_CAPACITY for each slot, in the order of entries_, or null until
      // AddLargePlaces. Published atomically because a task of an object that was
      // there before may be asked for at that moment; it never changes again.
      // Declared before entries_, whose jobs may read it.
      std::unique_ptr<char[]> largeStore_;
      std::atomic<char*> large_{nullptr};
      // One heap block, allocated with the scheduler and never resized. The
      // destructor joins every job before this is touched (issue #706), so
      // nothing is left reading a slot when it goes.
      std::unique_ptr<Entry[]> entries_;
      std::atomic<std::uint64_t> dropped_{0};
      // See RefuseWrites. Fixed once the scheduler is published.
      voiceSource* refusesWritesFor_ = nullptr;
      // The last request's place in order (issue #1376).
      std::atomic<std::uint64_t> nextSequence_{0};

      // The host's path resolver (issue #1255). Read once per post, inside the
      // `resolving_` bracket SetResolver's grace period waits on — the same
      // handshake patcherImplementation::SetHandler uses for the osc handler.
      std::atomic<pathResolver*> resolver_{nullptr};
      std::atomic<unsigned int> resolving_{0};
      std::atomic<unsigned int> timeoutMs_{0};
    };

  } // namespace PATCHER
} // namespace YSE
