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

    class NamedBus {
    public:
      NamedBus();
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
      //                     audio callback thread plus every fast-pool worker
      //                     that renders a child channel), so each producing
      //                     thread owns its own queue — claimed on first use
      //                     and drained from `drainPending()`. This keeps every
      //                     queue genuinely single-producer/single-consumer
      //                     (issue #187). The queue entry has a fixed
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
      // issued; callers use it as "not subscribed".
      SubHandle subscribe(const std::string& name, Subscriber callback, BusOrigin ignoreOrigin = 0);

      // Drop the subscription that owns `handle`. No-op if the handle is
      // unknown (e.g. already unsubscribed, never issued, or issued by an
      // earlier session's bus).
      void unsubscribe(SubHandle handle);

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

      // Drop the tap that owns `handle`. No-op if the handle is unknown.
      void unsubscribeTap(TapHandle handle);

      // Drain the audio-thread queue and dispatch each message. Must run on
      // the same thread that registers subscribers (main / update thread).
      // Called once per `system::update()` tick.
      void drainPending();

      // Sized to hold a full patcher address, "patcher.<name>.<slot>" at its
      // bounded maximum — asserted in patcherImplementation.cpp (issue #921).
      static constexpr std::size_t kNameCapacity = 127; // null terminator follows
      static constexpr std::size_t kQueueCapacity = 1024;

    private:
      struct PooledMessage {
        enum class Kind : std::uint8_t { Int = 1, Float = 2 };
        Kind kind{Kind::Int};
        BusOrigin origin{0};
        char nameStorage[kNameCapacity + 1]{};
        union {
          int i;
          float f;
        } value{};
      };

      struct Subscription {
        SubHandle handle;
        Subscriber callback;
        BusOrigin ignoreOrigin;
      };

      // A T_GUI publish parked off the control thread, with its origin.
      struct PendingControl {
        std::string name;
        BusValue value;
        BusOrigin origin;
      };

      struct TapSubscription {
        TapHandle handle;
        std::string prefix;
        TapSubscriber callback;
      };

      void dispatch(const std::string& name, const BusValue& value, BusOrigin origin);

      // Route this thread's T_DSP publish to its own SPSC queue, claiming a
      // slot on first use. Returns nullptr once every provisioned slot is
      // taken (more render threads than expected) — the caller then drops.
      lfQueue<PooledMessage>* producerQueue();

      // One SPSC queue per potential render-thread producer. Fixed at
      // construction (never resized) so `producerQueue()` and `drainPending()`
      // touch it without synchronisation. unique_ptr because lfQueue is
      // non-movable and needs a non-default capacity.
      std::vector<std::unique_ptr<lfQueue<PooledMessage>>> audioQueues_;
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
      std::unordered_map<std::string, std::vector<Subscription>> subs_;
      std::unordered_map<SubHandle, std::string> handleIndex_;
      // Prefix taps (issue #389), guarded by subsMutex_ like subs_. Kept in a
      // flat vector: dispatch() scans it linearly, and the registered-tap
      // count is expected to stay tiny (a host subscribes a handful of
      // prefixes).
      std::vector<TapSubscription> taps_;
    };

    NamedBus& Bus();

  } // namespace INTERNAL
} // namespace YSE

#endif // NAMED_BUS_H_INCLUDED
