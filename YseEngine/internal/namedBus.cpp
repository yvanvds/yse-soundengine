/*
  ==============================================================================

    namedBus.cpp
    Created: 2026-05-22

  ==============================================================================
*/

#include "../internalHeaders.h"
#include "namedBus.h"
#include "renderScheduler.h"

#include <algorithm>
#include <mutex>
#include <thread>
#include <utility>

namespace YSE {
  namespace INTERNAL {

    namespace {
      // Monotonic across the whole process so every NamedBus instance gets a
      // distinct stamp even when a new one is allocated at the address a freed
      // one used (engine restart). Paired with the thread_local slot cache in
      // producerQueue().
      std::atomic<std::uint64_t> g_busGeneration{0};

      // Tap handles (issue #389) draw from a process-global counter rather
      // than a per-bus one: a host-held tap handle can outlive the bus it was
      // registered on (engine close/re-init), and per-bus numbering would let
      // the next session's bus hand out the same value again — a stale
      // unsubscribeTap() would then silently drop somebody else's live tap.
      // Process-global numbering makes a stale handle permanently unknown, so
      // unsubscribeTap() on it is a guaranteed no-op.
      std::atomic<std::uint64_t> g_tapHandleCounter{0};

      // Subscription handles are process-global for exactly the same reason
      // (issue #716). This counter was a per-bus member until then, so every
      // session restarted it at 1 — and subscribers are not destroyed with the
      // bus. A named channel / sound / synth, or a patcher .receive, that
      // survives close() + init() still holds a handle from the dead bus, and
      // its teardown path is guarded only by Global().isActive(), which is true
      // again in the next session: the unsubscribe landed on whichever fresh
      // subscription happened to be numbered the same. The victim simply
      // stopped receiving, with nothing logged. Never reusing a value makes a
      // stale handle permanently unknown, so unsubscribe() on it is a no-op —
      // the same guarantee taps already had. A uint64 counter incremented once
      // per subscribe() cannot realistically wrap.
      std::atomic<std::uint64_t> g_subHandleCounter{0};

      // Name claims (issue #1641), process-global for the same reason.
      std::atomic<std::uint64_t> g_nameClaimCounter{0};

      // Per-thread slot into the current bus's pool for the threads that are not
      // the engine's render threads (issue #1696). `generation` marks
      // which bus instance `index` was claimed against; a mismatch means this
      // thread has not yet claimed a slot on the live bus.
      struct ProducerSlot {
        std::uint64_t generation = 0;
        std::size_t index = 0;
        bool valid = false;
      };
      thread_local ProducerSlot t_slot;

      // How many of those there can be in a session: as many as run at the same
      // time (hardware_concurrency), with headroom for transient producers. Bounded
      // so a machine reporting a huge core count does not reserve an unreasonable
      // amount of queue memory.
      std::size_t otherQueueCount() {
        unsigned int hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4; // hardware_concurrency() may report 0
        std::size_t count = static_cast<std::size_t>(hw) + 4;
        constexpr std::size_t kMaxQueues = 128;
        return count < kMaxQueues ? count : kMaxQueues;
      }

      thread_local BusOrigin tDelivering = 0;

      // Says what delivering() answers while a callback runs, one inside another
      // too.
      class DeliveringScope {
      public:
        explicit DeliveringScope(BusOrigin origin) : outer_(tDelivering) {
          tDelivering = origin;
        }
        ~DeliveringScope() {
          tDelivering = outer_;
        }
        DeliveringScope(const DeliveringScope&) = delete;
        DeliveringScope& operator=(const DeliveringScope&) = delete;
        DeliveringScope(DeliveringScope&&) = delete;
        DeliveringScope& operator=(DeliveringScope&&) = delete;

      private:
        const BusOrigin outer_;
      };

      // Gives back a hold dispatch() has acquired, also when the callback throws.
      class HoldReleaser {
      public:
        explicit HoldReleaser(BusDeliveryHold* hold) : hold_(hold) {}
        ~HoldReleaser() {
          if (hold_ != nullptr) hold_->release();
        }
        HoldReleaser(const HoldReleaser&) = delete;
        HoldReleaser& operator=(const HoldReleaser&) = delete;
        HoldReleaser(HoldReleaser&&) = delete;
        HoldReleaser& operator=(HoldReleaser&&) = delete;

      private:
        BusDeliveryHold* hold_;
      };
    } // namespace

    NamedBus::NamedBus(Int renderWorkers)
      : generation_(g_busGeneration.fetch_add(1, std::memory_order_relaxed) + 1),
        controlThread_(std::this_thread::get_id()) {
      grow(otherQueues_, otherQueueCount());
      provideQueues(renderWorkers);
    }

    NamedBus::~NamedBus() = default;

    void NamedBus::grow(QueueList& queues, std::size_t count) {
      while (queues.size() < count)
        queues.push_back(std::make_unique<lfQueue<PooledMessage>>(kQueueCapacity));
    }

    void NamedBus::provideQueues(Int renderWorkers) {
      grow(renderQueues_, static_cast<std::size_t>(renderWorkers) + 1);
    }

    lfQueue<NamedBus::PooledMessage>* NamedBus::producerQueue() {
      const Int index = renderScheduler::threadIndex();
      if (index >= 0 && static_cast<std::size_t>(index) < renderQueues_.size())
        return renderQueues_[static_cast<std::size_t>(index)].get();
      // Claim a slot the first time this thread publishes on the live bus. The
      // fetch_add runs at most once per thread per session — steady-state
      // publishing hits neither an atomic nor a lock here.
      if (t_slot.generation != generation_) {
        const std::size_t slot = nextSlot_.fetch_add(1, std::memory_order_relaxed);
        t_slot.generation = generation_;
        t_slot.index = slot;
        t_slot.valid = slot < otherQueues_.size();
      }
      if (!t_slot.valid) return nullptr; // more producers than provisioned
      return otherQueues_[t_slot.index].get();
    }

    NamedBus& Bus() {
      return Global().namedBus();
    }

    void NamedBus::publish(const std::string& name, const BusValue& value, YSE::THREAD thread,
                           BusOrigin origin) {
      if (thread == T_DSP) {
        publishAudio(name, value, origin);
        return;
      }

      // Control-thread / GUI path. Only the control thread may dispatch
      // synchronously: a subscriber callback runs an interface setter, which
      // pushes into a per-implementation single-producer message queue, and
      // that queue tolerates exactly one producer. A T_GUI publish arriving on
      // another thread (the gMetro timer thread propagating a bang, a script
      // thread) must therefore NOT dispatch inline — doing so would race the
      // control thread on those SPSC queues and cross-link their block lists
      // (issue #193). Park it for the next drainPending() instead.
      if (std::this_thread::get_id() == controlThread_) {
        dispatch(name, value, origin);
        return;
      }

      // Off-control-thread publish. These producers are control-rate threads
      // (never the audio callback, which only ever publishes on T_DSP above),
      // so taking a mutex here does not touch the real-time path.
      {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        pendingControl_.push_back(PendingControl{name, value, origin});
      }
    }

    void NamedBus::publishAudio(std::string_view name, const BusValue& value, BusOrigin origin) {
      // Audio-thread path: must not allocate, must not lock. The queue entry
      // has a fixed footprint, so we accept only int and float.
      PooledMessage msg;
      msg.origin = origin;
      msg.position = renderScheduler::position();
      if (const int* ip = std::get_if<int>(&value)) {
        msg.kind = PooledMessage::Kind::Int;
        msg.value.i = *ip;
      } else if (const float* fp = std::get_if<float>(&value)) {
        msg.kind = PooledMessage::Kind::Float;
        msg.value.f = *fp;
      } else {
        // Unsupported payload on the audio path. Drop silently — callers
        // route strings and lists through the main-thread publish path.
        return;
      }

      // Route to this thread's own SPSC queue. producerQueue() returns null
      // only if more threads that are not the engine's publish than were
      // provisioned — drop rather than share a queue and break the
      // single-producer contract.
      lfQueue<PooledMessage>* queue = producerQueue();
      if (queue == nullptr) return;

      const std::size_t n = name.size() < kNameCapacity ? name.size() : kNameCapacity;
      std::memcpy(msg.nameStorage, name.data(), n);
      msg.nameStorage[n] = '\0';

      // try_push never allocates; if the queue is saturated the message is
      // dropped rather than blocking the audio callback.
      queue->try_push(msg);
    }

    SubHandle NamedBus::subscribe(const std::string& name, Subscriber callback,
                                  BusOrigin ignoreOrigin, BusDeliveryHold* hold) {
      // Process-global (issue #716), so a handle is never reused by a later
      // bus. 0 is reserved as "not subscribed" by every caller, so the first
      // handle issued in the process is 1.
      const SubHandle handle = g_subHandleCounter.fetch_add(1, std::memory_order_relaxed) + 1;
      auto sub = std::make_shared<Subscription>(
          Subscription{handle, std::move(callback), ignoreOrigin, hold});
      std::unique_lock lock(subsMutex_);
      subs_[name].push_back(std::move(sub));
      handleIndex_.emplace(handle, name);
      return handle;
    }

    void NamedBus::unsubscribe(SubHandle handle) {
      std::unique_lock lock(subsMutex_);
      auto idxIt = handleIndex_.find(handle);
      if (idxIt == handleIndex_.end()) return;
      auto subsIt = subs_.find(idxIt->second);
      if (subsIt != subs_.end()) {
        auto& list = subsIt->second;
        auto it = std::find_if(list.begin(), list.end(),
                               [handle](const auto& sub) { return sub->handle == handle; });
        if (it != list.end()) {
          // For a dispatch that has picked this one but not reached it.
          (*it)->live = false;
          list.erase(it);
        }
        if (list.empty()) {
          subs_.erase(subsIt);
        }
      }
      handleIndex_.erase(idxIt);
    }

    SubHandle NamedBus::claimName(const std::string& address) {
      const SubHandle claim = g_nameClaimCounter.fetch_add(1, std::memory_order_relaxed) + 1;
      std::unique_lock lock(subsMutex_);
      return names_.emplace(address, claim).second ? claim : 0;
    }

    bool NamedBus::holdsName(const std::string& address, SubHandle claim) const {
      std::shared_lock lock(subsMutex_);
      auto it = names_.find(address);
      return it != names_.end() && it->second == claim;
    }

    void NamedBus::releaseName(const std::string& address, SubHandle claim) {
      std::unique_lock lock(subsMutex_);
      auto it = names_.find(address);
      if (it != names_.end() && it->second == claim) names_.erase(it);
    }

    std::size_t NamedBus::subscriberCount(const std::string& name) const {
      std::shared_lock lock(subsMutex_);
      auto it = subs_.find(name);
      return it == subs_.end() ? 0 : it->second.size();
    }

    TapHandle NamedBus::subscribeTap(const std::string& prefix, TapSubscriber callback) {
      const TapHandle handle = g_tapHandleCounter.fetch_add(1, std::memory_order_relaxed) + 1;
      auto tap =
          std::make_shared<TapSubscription>(TapSubscription{handle, prefix, std::move(callback)});
      std::unique_lock lock(subsMutex_);
      taps_.push_back(std::move(tap));
      return handle;
    }

    void NamedBus::unsubscribeTap(TapHandle handle) {
      std::unique_lock lock(subsMutex_);
      auto it = std::find_if(taps_.begin(), taps_.end(),
                             [handle](const auto& tap) { return tap->handle == handle; });
      if (it == taps_.end()) return;
      // For a dispatch that has picked this one but not reached it.
      (*it)->live = false;
      taps_.erase(it);
    }

    BusOrigin NamedBus::delivering() {
      return tDelivering;
    }

    lfQueue<NamedBus::PooledMessage>* NamedBus::nextQueue() {
      // Within one queue the positions never go down, so the first message of
      // each is all there is to compare: also when another thread goes on with it,
      // see renderScheduler::continueOrder(). On a device they are all 0, which
      // leaves the queues in the order of the threads. Slots past nextSlot_ are
      // not claimed.
      lfQueue<PooledMessage>* next = nullptr;
      std::uint64_t first = 0;
      const auto look = [&next, &first](lfQueue<PooledMessage>& queue) {
        const PooledMessage* const msg = queue.peek();
        if (msg == nullptr || (next != nullptr && msg->position >= first)) return;
        next = &queue;
        first = msg->position;
      };
      for (const auto& queue : renderQueues_)
        look(*queue);
      const std::size_t claimed =
          std::min(nextSlot_.load(std::memory_order_relaxed), otherQueues_.size());
      for (std::size_t i = 0; i < claimed; ++i)
        look(*otherQueues_[i]);
      return next;
    }

    void NamedBus::drainPending() {
      // Drain every producer queue. Each is single-consumer (only this call
      // pops), so touching them all from the update thread is race-free.
      PooledMessage msg;
      std::size_t ordered = 0;
      while (lfQueue<PooledMessage>* const queue = nextQueue()) {
        if (!queue->try_pop(msg)) break;
        // One thread would have had one queue for all of these, and no room for
        // the rest (issue #1690). What more threads kept of it goes too, or a
        // subscriber would get more of a burst the more threads there are.
        if (msg.position != 0 && ++ordered > kQueueCapacity) continue;
        BusValue value;
        switch (msg.kind) {
        case PooledMessage::Kind::Int:
          value = msg.value.i;
          break;
        case PooledMessage::Kind::Float:
          value = msg.value.f;
          break;
        }
        dispatch(std::string(msg.nameStorage), value, msg.origin);
      }

      // Drain T_GUI publishes that were deferred from a non-control thread
      // (issue #193): the gMetro timer thread or a script thread parked them
      // here instead of dispatching inline, which would have raced the control
      // thread on the per-implementation SPSC message queues. Swap the inbox
      // out under the lock, then dispatch with the lock released so a
      // subscriber may re-enter publish() / subscribe() without deadlocking.
      std::vector<PendingControl> deferred;
      {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        deferred.swap(pendingControl_);
      }
      for (auto& entry : deferred) {
        dispatch(entry.name, entry.value, entry.origin);
      }
    }

    void NamedBus::dispatch(const std::string& name, const BusValue& value, BusOrigin origin) {
      // Pick the matching subscribers under the shared lock, then invoke them
      // with the lock released. This lets a subscriber call back into
      // subscribe()/unsubscribe() without self-deadlock. When nothing matches
      // (the common case for an unsubscribed name with no taps registered)
      // neither vector allocates — the no-subscriber publish path stays
      // allocation-free (pinned by the alloc-probe test).
      std::vector<std::shared_ptr<Subscription>> picked;
      std::vector<std::shared_ptr<TapSubscription>> pickedTaps;
      {
        std::shared_lock lock(subsMutex_);
        auto it = subs_.find(name);
        if (it != subs_.end()) {
          picked.reserve(it->second.size());
          for (const auto& sub : it->second) {
            // The publisher's own echo (issue #943): skipped, not delivered.
            if (origin != 0 && sub->ignoreOrigin == origin) continue;
            picked.push_back(sub);
          }
        }
        // Prefix taps (issue #389). Linear scan — the tap count is a handful
        // of host-registered prefixes. dispatch() only ever runs on the
        // control thread, so this costs the audio path nothing.
        for (const auto& tap : taps_) {
          if (name.size() >= tap->prefix.size() &&
              name.compare(0, tap->prefix.size(), tap->prefix) == 0) {
            pickedTaps.push_back(tap);
          }
        }
      }
      const DeliveringScope scope(origin);
      for (const auto& sub : picked) {
        // One at a time, and only just before its own callback (issue #1491): a
        // callback may unsubscribe or destroy a subscriber further down the
        // list, and would wait for itself if that one were held already.
        {
          std::shared_lock lock(subsMutex_);
          if (!sub->live) continue;
          if (sub->hold != nullptr) sub->hold->acquire();
        }
        const HoldReleaser releaser(sub->hold);
        sub->callback(value);
      }
      for (const auto& tap : pickedTaps) {
        // Checked just before its own call too (issue #1514): any callback that
        // ran before this one may have dropped it.
        {
          std::shared_lock lock(subsMutex_);
          if (!tap->live) continue;
        }
        tap->callback(name, value);
      }
    }

  } // namespace INTERNAL
} // namespace YSE
