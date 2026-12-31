/*
  ==============================================================================

    namedBus.h
    Created: 2026-05-22

    Global named-bus addressing primitive (issue #121, epic #119).

    Engine-internal only. Subscribers register against a UTF-8 string name and
    receive callbacks when any producer publishes a matching value. Producers
    on the main thread dispatch synchronously; producers on the audio thread
    enqueue into a lock-free SPSC queue that is drained from `system::update()`.

  ==============================================================================
*/

#ifndef NAMED_BUS_H_INCLUDED
#define NAMED_BUS_H_INCLUDED

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

#include "../headers/enums.hpp"
#include "../utils/lfQueue.hpp"

namespace YSE {
  namespace INTERNAL {

    using BusValue = std::variant<std::monostate, int, float, std::string, std::vector<float>>;
    using SubHandle = std::uint64_t;
    using Subscriber = std::function<void(const BusValue&)>;
    using TapHandle = std::uint64_t;
    using TapSubscriber = std::function<void(const std::string& name, const BusValue&)>;
    // Who published a value (issue #943). 0 means "nobody in particular" — the
    // host, the C API, an engine object — and is delivered to every subscriber.
    // A non-zero origin is skipped by a subscription registered with the same
    // ignoreOrigin: a patcher's .r already got the value from its own .s through
    // the in-patcher path, so it must not take the bus echo too.
    using BusOrigin = std::uint64_t;

    // Keeps what a subscriber's callback uses alive while the bus runs it
    // (issue #1491), for a subscriber that may be freed on another thread than
    // the one dispatching. The bus calls acquire() under its registration lock
    // just before the callback, and release() right after it, with no lock held.
    // unsubscribe() takes that lock, so once it returns every delivery that
    // will still use the target has called acquire(), and no other can start.
    // The owner then frees the target only after the matching release().
    //
    // unsubscribe() itself never waits for a delivery: the caller may be inside
    // one, or hold a lock the callback takes. acquire() must not block or call
    // the bus. The hold has to outlive its subscriptions.
    class BusDeliveryHold {
    public:
      virtual void acquire() = 0;
      virtual void release() = 0;

    protected:
      ~BusDeliveryHold() = default;
    };

    class NamedBus {
    public:
      // `renderWorkers`: see provideQueues().
      explicit NamedBus(Int renderWorkers);
      ~NamedBus();

      NamedBus(const NamedBus&) = delete;
      NamedBus& operator=(const NamedBus&) = delete;

      // Publish a value to `name`.
      //
      //   thread == T_GUI : if the caller is the control thread (the one that
      //                     constructed the bus and runs drainPending()),
      //                     dispatch synchronously to every subscriber. A T_GUI
      //                     publish arriving on ANY other thread — the gMetro
      //                     timer thread, a script thread — is instead parked in
      //                     the control-thread inbox and dispatched on the next
      //                     drainPending(). Inline dispatch off the control
      //                     thread would run a subscriber's setter, which pushes
      //                     into a per-implementation single-producer message
      //                     queue, concurrently with the control thread's own
      //                     setters — corrupting that SPSC queue (issue #193).
      //   thread == T_DSP : enqueue into this thread's lock-free SPSC queue.
      //                     Multiple render threads publish concurrently (the
      //                     audio callback thread plus every render worker), so
      //                     each has a queue of its own, drained from
      //                     `drainPending()`. This keeps every queue genuinely
      //                     single-producer/single-consumer (issue #187). A
      //                     render thread has the queue of its number
      //                     (renderScheduler::threadIndex()), so the one that
      //                     takes its place goes on with it (issue #1696). Any
      //                     other thread claims one on first use and keeps it
      //                     until the session is over: for threads that a test,
      //                     or a host that runs an insert itself, renders a
      //                     patcher on. The queue entry has a fixed
      //                     footprint, so only int and float values are
      //                     accepted on the audio path. String / list /
      //                     monostate publishes from T_DSP are dropped silently
      //                     (no allocation, no log) — composers route
      //                     non-trivial payloads through main-thread bridges.
      //                     Names longer than `kNameCapacity` bytes are
      //                     truncated; producers must keep names short.
      //
      // `origin` rides with the value on every path (inline, parked, audio
      // queue — a plain integer in the fixed-footprint entry, so the T_DSP path
      // stays allocation- and lock-free) and is matched at dispatch against
      // each subscription's ignoreOrigin (issue #943). Taps see every value.
      void publish(const std::string& name, const BusValue& value, YSE::THREAD thread,
                   BusOrigin origin = 0);

      // publish()'s T_DSP half, for a caller on an audio thread whose name is
      // not a std::string: one put together on the stack for this message
      // (`.forward`, issue #1435). Same queue, same payload rule, no allocation.
      void publishAudio(std::string_view name, const BusValue& value, BusOrigin origin = 0);

      // Register a subscriber for `name`. A non-zero `ignoreOrigin` makes the
      // subscription skip values published with that same origin (issue #943).
      // The returned handle can be passed to
      // `unsubscribe()`. Like tap handles, subscription handles are unique
      // across every bus instance in the process (the counter is
      // process-global, issue #716), so a handle held by a subscriber that
      // outlives its session — a named channel / sound / synth, or a patcher
      // .receive, whose teardown is guarded only by Global().isActive() — can
      // never alias a registration on the next session's bus. 0 is never
      // issued; callers use it as "not subscribed". `hold`, when given, is held
      // around every delivery (see BusDeliveryHold).
      SubHandle subscribe(const std::string& name, Subscriber callback, BusOrigin ignoreOrigin = 0,
                          BusDeliveryHold* hold = nullptr);

      // Drop the subscription that owns `handle`. No-op if the handle is
      // unknown (e.g. already unsubscribed, never issued, or issued by an
      // earlier session's bus). No delivery to it starts after this returns, not
      // even from a dispatch that has already picked its subscribers (issue
      // #1491). One already running on another thread may outlast the call: a
      // subscriber that can be freed meanwhile passes subscribe() a
      // BusDeliveryHold.
      void unsubscribe(SubHandle handle);

      // Take `address` ("channel.music") for one named object, so that no other
      // gets it. Returns a claim, or 0 when another object has the address. A
      // claim ends with releaseName() or with this bus, and its number is never
      // used again, so one of an earlier session holds nothing here (issue #1641).
      SubHandle claimName(const std::string& address);
      bool holdsName(const std::string& address, SubHandle claim) const;
      // No-op when `claim` does not hold `address`.
      void releaseName(const std::string& address, SubHandle claim);

      // Subscriptions `name` has now. Diagnostics / tests only.
      std::size_t subscriberCount(const std::string& name) const;

      // Register a prefix tap (issue #389): `callback` receives every dispatch
      // whose name starts with `prefix` (plain byte-wise prefix — an empty
      // prefix matches everything), together with the full name. Taps run on
      // the control thread only, from dispatch(), after the exact-match
      // subscribers for the name — the T_DSP publish path is untouched, so a
      // tap adds zero audio-thread cost. Matching is a linear scan over the
      // registered taps; callers register a handful of prefixes, not
      // thousands. Tap handles are unique across every bus instance in the
      // process (the counter is process-global), so a handle that outlives an
      // engine restart can never alias a registration on the next session's
      // bus — unsubscribeTap() on such a stale handle is a safe no-op. This
      // backs the C API contract that host taps are invalidated by
      // System::close() (c_api/yse_bus.cpp).
      TapHandle subscribeTap(const std::string& prefix, TapSubscriber callback);

      // Drop the tap that owns `handle`. No-op if the handle is unknown. Like
      // unsubscribe(): no call to it starts after this returns, not even from a
      // dispatch that has already picked its taps (issue #1514), and it never
      // waits, so a bus callback may drop any tap, its own included.
      void unsubscribeTap(TapHandle handle);

      // Have a queue for each number that a render thread can have with this many
      // workers (issue #1696). A queue that is there stays, with what waits in it.
      // Control thread, and only while nothing renders.
      void provideQueues(Int renderWorkers);

      // Drain the audio-thread queues and dispatch each message. Must run on
      // the same thread that registers subscribers (main / update thread).
      // Called once per `system::update()` tick.
      //
      // After an offline render the messages of all threads come in the order in
      // which one thread would have sent them (renderScheduler::position(), issue
      // #1690), so the last value for a name does not depend on the threads. On a
      // device it is one queue after the other.
      void drainPending();

      // The origin of the value this thread is delivering, for a callback that has
      // to know where it came from (issue #1480). 0 outside a delivery.
      static BusOrigin delivering();

      // Sized to hold a full patcher address, "patcher.<name>.<slot>" at its
      // bounded maximum — asserted in patcherImplementation.cpp (issue #921).
      static constexpr std::size_t kNameCapacity = 127; // null terminator follows
      // Messages one thread can have waiting: what an lfQueue of 2048 slots holds.
      static constexpr std::size_t kQueueCapacity = 2047;

    private:
      struct PooledMessage {
        enum class Kind : std::uint8_t { Int = 1, Float = 2 };
        Kind kind{Kind::Int};
        BusOrigin origin{0};
        std::uint64_t position{0}; // the sender's renderScheduler::position()
        char nameStorage[kNameCapacity + 1]{};
        union {
          int i;
          float f;
        } value{};
      };

      // Shared with the dispatches that have picked it, so one that is running
      // or about to run survives an unsubscribe(). Constant but for `live`.
      struct Subscription {
        SubHandle handle;
        Subscriber callback;
        BusOrigin ignoreOrigin;
        BusDeliveryHold* hold;
        // Cleared by unsubscribe(). Guarded by subsMutex_.
        bool live = true;
      };

      // A T_GUI publish parked off the control thread, with its origin.
      struct PendingControl {
        std::string name;
        BusValue value;
        BusOrigin origin;
      };

      // Shared with the dispatches that have picked it, like Subscription.
      struct TapSubscription {
        TapHandle handle;
        std::string prefix;
        TapSubscriber callback;
        // Cleared by unsubscribeTap(). Guarded by subsMutex_.
        bool live = true;
      };

      void dispatch(const std::string& name, const BusValue& value, BusOrigin origin);

      // The queue of this thread, see publish(). Returns nullptr for a thread
      // that is not one of the engine's render threads once every slot for
      // those is taken — the caller then drops.
      lfQueue<PooledMessage>* producerQueue();

      // The queue whose first message is the next to dispatch, or nullptr when
      // all are empty. Control thread, from drainPending().
      lfQueue<PooledMessage>* nextQueue();

      using QueueList = std::vector<std::unique_ptr<lfQueue<PooledMessage>>>;
      static void grow(QueueList& queues, std::size_t count);

      // An SPSC queue per number of a render thread (issue #1696). Grows only in
      // provideQueues(), while no thread that has a number is in a block, and never
      // shrinks. unique_ptr because lfQueue is non-movable and needs a non-default
      // capacity.
      QueueList renderQueues_;
      // And one per slot, for the other threads. Fixed at construction (never
      // resized) so `producerQueue()` and `drainPending()` touch it without
      // synchronisation.
      QueueList otherQueues_;
      std::atomic<std::size_t> nextSlot_{0};
      // Distinguishes this bus instance from any earlier one a surviving
      // thread may have cached a slot against — engine restart builds a fresh
      // NamedBus that may reuse the same address (issue #187).
      const std::uint64_t generation_;

      // Identity of the control thread: the thread that constructs the bus
      // (System::init runs on it) and that also runs subscribe(), dispatch()
      // and drainPending(). Set once at construction and only ever read
      // thereafter, so no synchronisation is needed — the constructing thread
      // happens-before every other thread that later publishes. A T_GUI
      // publish comparing unequal to this is off the control thread and must be
      // deferred rather than dispatched inline (issue #193).
      //
      // The identity is deliberately frozen at construction rather than derived
      // from the first drainPending() call (issue #290). Construction is the
      // earliest possible signal, and capturing it here lets a control-thread
      // T_GUI publish dispatch inline immediately — before update() has ever
      // run a drain tick (a behaviour the "control-thread T_GUI publish
      // dispatches synchronously" test pins down). Deriving it lazily would
      // force every such publish onto the deferred path until the first
      // update(). The contract this rests on — System::init() and
      // System::update() run on the same control thread — is the engine-wide
      // single-control-thread assumption, documented on system::update(). An
      // app that inits on one thread but updates on another still behaves
      // correctly (all publishes take the deferred path) but loses the inline
      // fast path.
      const std::thread::id controlThread_;

      // T_GUI publishes that arrived on a non-control thread (gMetro timer
      // thread, script thread), parked here and drained on the control thread
      // in drainPending(). Guarded by pendingMutex_. The producers are
      // control-rate threads that may lock; the audio thread never reaches this
      // path (it publishes only on T_DSP, handled lock-free above). Holding a
      // full BusValue keeps every payload kind — bang / int / float / string /
      // list — intact, unlike the fixed-footprint audio-path pool.
      std::mutex pendingMutex_;
      std::vector<PendingControl> pendingControl_;

      mutable std::shared_mutex subsMutex_;
      std::unordered_map<std::string, std::vector<std::shared_ptr<Subscription>>> subs_;
      std::unordered_map<SubHandle, std::string> handleIndex_;
      // Who has each address, see claimName(). Guarded by subsMutex_.
      std::unordered_map<std::string, SubHandle> names_;
      // Prefix taps (issue #389), guarded by subsMutex_ like subs_. Kept in a
      // flat vector: dispatch() scans it linearly, and the registered-tap
      // count is expected to stay tiny (a host subscribes a handful of
      // prefixes).
      std::vector<std::shared_ptr<TapSubscription>> taps_;
    };

    NamedBus& Bus();

  } // namespace INTERNAL
} // namespace YSE

#endif // NAMED_BUS_H_INCLUDED
