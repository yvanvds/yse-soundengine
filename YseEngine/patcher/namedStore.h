#pragma once
#include "storeLock.h"
#include "storeUsers.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace YSE {
  namespace PATCHER {

    class pObject;

    /**
     *  @brief The patcher's shared-name registry — "give me the store called X"
     *         (issue #684).
     *
     *  ### The thing four objects deferred
     *
     *  Max shares data by name: "all ``coll`` objects that share the same name
     *  share their contents", "if two or more ``table`` objects share the same
     *  names, they also share the same values". Four objects in this patcher hit
     *  that requirement and each deferred it in turn — ``.coll`` (#494),
     *  ``.bag`` (#495), ``.funbuff`` (#497) and ``.table`` (#498) — and #498
     *  wrote down why the obvious candidate does not work:
     *  ``INTERNAL::NamedBus`` is a publish/subscribe **value** bus. It hands a
     *  copy of a published value to every subscriber; it holds no storage, it
     *  owns no lifetime, and it cannot answer "give me the object called X".
     *  Sharing *contents* needs a registry that keys real storage by name, which
     *  is this file.
     *
     *  ### It is ``.value``'s registry, generalised
     *
     *  ``AcquireValueSlot`` (``gValue.cpp``, #486) already does exactly this for
     *  one cell: a ``std::unordered_map`` from address to
     *  ``std::weak_ptr<valueSlot>`` behind a mutex, taken only on the control
     *  thread. Nothing about it was specific to a cell except the type, so this
     *  is that code with the type lifted out — and every rule it established is
     *  kept:
     *
     *  - **Control thread only.** ``AcquireNamedStore`` takes a mutex and may
     *    allocate, so it is reachable only from ``SetParams`` / ``SetParent`` /
     *    ``patcherImplementation::SetName`` and never from a message handler.
     *    That is not a stylistic preference: a patcher message handler runs on
     *    whichever thread dispatched the message and in-patcher delivery
     *    dispatches on ``T_DSP``, so a name resolved on a message path would be
     *    a mutex and an allocation on the audio callback. It is also why Max's
     *    ``refer`` — re-point this object at another name, at run time, from a
     *    message — is not portable to any object built on this registry.
     *  - **The registry holds stores weakly.** A name lives exactly as long as
     *    some object addresses it. Strong ownership would make every name a
     *    patch has ever spelled immortal for the life of the process — an
     *    unbounded leak for a headless engine that opens and closes patchers —
     *    and would leave one test's contents visible to the next. The memory
     *    may outlive the name for a moment: see ``storeLease``.
     *  - **One namespace per store type.** ``Store`` selects the map, so a
     *    ``.coll`` called ``notes`` and a ``.table`` called ``notes`` are
     *    different things, which is Max's arrangement too.
     *  - **The address is ``"patcher.<patcherName>.<name>"``** (#894) — the
     *    ``INTERNAL::NamedBus`` address form, so a shared store, a ``.s`` and a
     *    ``.r`` in one patcher all speak about one word. Every caller builds it
     *    with ``patcherImplementation::ScopedAddress``; this file only maps
     *    strings to storage.
     *
     *  What ``Store`` itself must provide is a default constructor and a
     *  ``storeUsers users``, which says whether other patches use it (issue #1689).
     *  The real-time discipline lives there rather than here: a store reached from a
     *  message path is expected to be a table allocated whole in its constructor
     *  plus a ``storeLock lock``, so that a registry lookup happens once on the
     *  control thread and every later access is a pointer hop and the lock.
     *  ``collStore`` in ``gColl.h`` is the worked example.
     *
     *  ``gValue`` keeps its own copy of this map rather than being ported onto
     *  this template: it works, it is on nobody's critical path, and rewriting a
     *  shipped object is not what #684 is. ``.table``, ``.bag`` and ``.funbuff``
     *  adopt this one when their deferrals are picked up.
     */
    namespace NAMED_STORE {

      // One map per Store type. A struct rather than two statics so the mutex
      // and the map it guards cannot be initialised in the wrong order.
      template <class Store> struct registry {
        std::mutex mutex;
        std::unordered_map<std::string, std::weak_ptr<Store>> stores;
        // One for each storeFinder: how the addresses it can ask for begin, and for
        // which patch.
        std::vector<std::pair<std::string, const storeUser*>> finders;
      };

      inline bool BeginsWith(const std::string& address, const std::string& prefix) {
        return address.compare(0, prefix.size(), prefix) == 0;
      }

      // Function-local so the map is built on first use rather than during
      // static initialisation, and so one instance exists per Store across every
      // translation unit that names it. Never destroyed, so a storeFinder that goes
      // during static destruction still finds it.
      template <class Store> registry<Store>& Registry() {
        static registry<Store>* const instance =
            new registry<Store>(); // NOLINT(cppcoreguidelines-owning-memory): leaked on purpose
        return *instance;
      }

      // Expired entries are cheap to leave and cheap to sweep, so they are swept
      // when the map has grown past a size no realistic patch reaches by itself.
      // Without this a long live-coding session — every patcher a fresh
      // "patcher_<N>" prefix — would accumulate one dead key per name it ever
      // spelled. `.value`'s threshold, for `.value`'s reason.
      constexpr std::size_t kPruneThreshold = 64;

      template <class Store> void PruneExpired(registry<Store>& reg) {
        for (auto it = reg.stores.begin(); it != reg.stores.end();) {
          if (it->second.expired()) {
            it = reg.stores.erase(it);
          } else {
            ++it;
          }
        }
      }

    } // namespace NAMED_STORE

    /**
     *  @brief What a registry hands out: a pointer that keeps the *name* alive,
     *         over a second one that keeps the memory alive (issue #1427).
     *
     *  A patcher renamed while it renders lets go of its stores at once, so a
     *  new patcher under the old name does not join them, but a message may
     *  still be using the memory. So the ``shared_ptr`` the registry knows is a
     *  lease: when its last holder lets go the name is free, and the memory
     *  stays for as long as ``StoreMemory``'s pointer is kept as well.
     */
    template <class Store> struct storeLease {
      std::shared_ptr<Store> memory;
      void operator()(Store*) {
        memory.reset();
      }
    };

    template <class Store> std::shared_ptr<Store> LeaseStore(std::shared_ptr<Store> memory) {
      Store* const store = memory.get();
      return std::shared_ptr<Store>(store, storeLease<Store>{std::move(memory)});
    }

    /** @brief The memory behind @p store without its name; @p store itself when
     *         it is a private one that never had a name. */
    template <class Store> std::shared_ptr<Store> StoreMemory(const std::shared_ptr<Store>& store) {
      const auto* lease = std::get_deleter<storeLease<Store>>(store);
      return lease != nullptr ? lease->memory : store;
    }

    /**
     *  @brief The ``Store`` addressed by @p address, created if no object holds
     *         it yet; @p created reports which of the two happened.
     *
     *  Control thread only — it takes a mutex and may allocate.
     *
     *  @p created is the hook for "whoever brings the store into existence gets
     *  to say what is in it": ``.value``'s ``initial`` argument is applied only
     *  by the object that created the cell, and ``.coll``'s saved contents are
     *  restored only by the object that created the store. An object joining an
     *  established name **adopts what is already there**, because the
     *  alternative is that adding a second object to a patch silently rewinds
     *  the data every other object is reading.
     */
    template <class Store>
    std::shared_ptr<Store> AcquireNamedStore(const std::string& address, bool& created) {
      created = false;
      NAMED_STORE::registry<Store>& reg = NAMED_STORE::Registry<Store>();
      const std::lock_guard<std::mutex> lock(reg.mutex);

      auto it = reg.stores.find(address);
      if (it != reg.stores.end()) {
        if (std::shared_ptr<Store> existing = it->second.lock()) return existing;
        // The name outlived the last object that held it; the key is stale.
        reg.stores.erase(it);
      }

      if (reg.stores.size() >= NAMED_STORE::kPruneThreshold) NAMED_STORE::PruneExpired(reg);

      std::shared_ptr<Store> store = LeaseStore(std::make_shared<Store>());
      for (const auto& finder : reg.finders) {
        if (NAMED_STORE::BeginsWith(address, finder.first)) store->users.Add(finder.second);
      }
      reg.stores[address] = store;
      created = true;
      return store;
    }

    /**
     *  @brief The ``Store`` addressed by @p address if some object holds it,
     *         else null. Never creates one.
     *
     *  Takes the registry's mutex, so never the audio thread: the control
     *  thread, or a background task that resolves a name it was handed
     *  (``~stretch``'s ``dictionary``, #1285). A task that finds a store
     *  holds it for as long as it reads, so the store outlives the objects
     *  that named it until the task lets go. The object that asks for such a
     *  task has a ``storeFinder``.
     */
    template <class Store> std::shared_ptr<Store> FindNamedStore(const std::string& address) {
      NAMED_STORE::registry<Store>& reg = NAMED_STORE::Registry<Store>();
      const std::lock_guard<std::mutex> lock(reg.mutex);
      auto it = reg.stores.find(address);
      return it == reg.stores.end() ? nullptr : it->second.lock();
    }

    /**
     *  @brief How many names of this store type are currently held, expired keys
     *         excluded. Diagnostics and tests; control thread only.
     */
    template <class Store> std::size_t NamedStoreCount() {
      NAMED_STORE::registry<Store>& reg = NAMED_STORE::Registry<Store>();
      const std::lock_guard<std::mutex> lock(reg.mutex);
      std::size_t live = 0;
      for (const auto& entry : reg.stores) {
        if (!entry.second.expired()) live++;
      }
      return live;
    }

    /**
     *  @brief Hand a store an object let go of to the reclaimer of the patcher
     *         @p parent, which frees it once no block and no control-side pin
     *         can still reach it (issue #1427). Freed at once for a standalone
     *         object, which nothing else can be using.
     */
    void RetireStore(pObject* parent, std::shared_ptr<const void> memory);

    /** @brief Who uses a store when an object of the patcher @p parent does (issue
     *         #1689): the patch and its synth voices are one. Null without a patcher. */
    const storeUser* UserOf(pObject* parent);

    /** @brief ``renderScheduler::awaitTurn()``: in an offline render, wait until the
     *         sounds that come before this one are done. Does nothing on a device. */
    void AwaitStoreTurn();

    /**
     *  @brief For an object that has no store of its own but has a task look one up
     *         by a name that a message gives (``FindNamedStore``): its patch counts
     *         as a user of every store that it could find (issue #1689).
     */
    template <class Store> class storeFinder {
    public:
      storeFinder() = default;
      ~storeFinder() {
        Bind(std::string(), nullptr);
      }
      storeFinder(const storeFinder&) = delete;
      storeFinder& operator=(const storeFinder&) = delete;
      storeFinder(storeFinder&&) = delete;
      storeFinder& operator=(storeFinder&&) = delete;

      // It asks for addresses that begin with `prefix` from here on; for none when
      // that is empty. Control thread.
      void Bind(std::string prefix, pObject* parent) {
        NAMED_STORE::registry<Store>& reg = NAMED_STORE::Registry<Store>();
        const std::scoped_lock lock(reg.mutex);
        if (!prefix_.empty()) {
          ForEach(reg, [this](Store& store) { store.users.Remove(user_); });
          reg.finders.erase(
              std::find(reg.finders.begin(), reg.finders.end(), std::make_pair(prefix_, user_)));
        }
        prefix_ = std::move(prefix);
        user_ = UserOf(parent);
        if (prefix_.empty()) return;
        ForEach(reg, [this](Store& store) { store.users.Add(user_); });
        reg.finders.emplace_back(prefix_, user_);
      }

    private:
      template <class Do> void ForEach(NAMED_STORE::registry<Store>& reg, Do&& action) {
        for (const auto& entry : reg.stores) {
          if (!NAMED_STORE::BeginsWith(entry.first, prefix_)) continue;
          if (const std::shared_ptr<Store> store = entry.second.lock()) action(*store);
        }
      }

      // Control thread only.
      std::string prefix_;
      const storeUser* user_ = nullptr;
    };

    /**
     *  @brief An object's store, replaceable while messages use it
     *         (issue #1427).
     *
     *  ``patcherImplementation::SetName`` re-anchors every named store of a
     *  patcher that may be rendering, and the render takes no lock. Two things
     *  keep a message whole across that:
     *
     *  - **The store does not change under a guard.** ``Bind`` takes the old
     *    store's ``lock`` before it swaps the pointer, and ``TryHold`` and
     *    ``TryRead`` check the pointer again once they have it. So every read of
     *    the binding made while the guard is held gives the one store, and the
     *    object's own state that the guard covers does not change under it. A
     *    message that meets the swap finds the store busy, the ordinary contention
     *    case. Only the control thread waits, never a message.
     *  - **The old store outlives its readers.** A message that loaded the
     *    pointer before the swap still touches the old store's lock, so the
     *    memory goes through the patcher's reclaimer. Its argument needs the
     *    load here to be seq_cst, made inside a block or under a control-side
     *    pin, which every message is.
     *
     *  What a message does that finds the store busy is in ``storeLock``: a change that
     *  needs no answer goes through ``Change`` and is never lost, and for anything else there
     *  is ``textTurns::Again``. Objects that only read are never busy for one another.
     *
     *  Reading through it without the guard is for the control thread.
     *
     *  In an offline render, whoever takes the guard first waits for its turn when
     *  other sounds use the store too (issue #1689, ``AwaitTurn``), so what one patch
     *  writes in a block is there for the same others in every render, and no message
     *  is lost because two of them meet.
     */
    template <class Store> class storeBinding {
    public:
      storeBinding() = default;
      ~storeBinding() {
        if (Shared()) owned_->users.Remove(user_.load(std::memory_order_relaxed));
      }
      storeBinding(const storeBinding&) = delete;
      storeBinding& operator=(const storeBinding&) = delete;
      storeBinding(storeBinding&&) = delete;
      storeBinding& operator=(storeBinding&&) = delete;

      Store* get() const {
        return live_.load(std::memory_order_seq_cst);
      }
      // Whether the bound store has a name, so that others may use it. Any
      // thread.
      bool Shared() const {
        return shared_.load(std::memory_order_relaxed);
      }
      // The store and its name, or null for a private one: whoever holds this
      // keeps the contents for objects still to come. Control thread.
      std::shared_ptr<const void> SharedContent() const {
        return Shared() ? owned_ : nullptr;
      }
      Store* operator->() const {
        return get();
      }
      Store& operator*() const {
        return *get();
      }
      bool operator==(std::nullptr_t) const {
        return get() == nullptr;
      }
      bool operator!=(std::nullptr_t) const {
        return get() != nullptr;
      }

      // For a message that is about to use the store: in an offline render, wait
      // until every sound before this one is done, unless this is the only sound that
      // uses it (issue #1689). TryHold() does it, so only what reads the store without
      // the guard calls this. Any thread, on the terms of get(); never waits on a
      // device.
      void AwaitTurn() const {
        if (!Shared()) return;
        const storeUser* const user = user_.load(std::memory_order_relaxed);
        if (get()->users.Several() ||
            (user != nullptr && user->players.load(std::memory_order_relaxed) > 1))
          AwaitStoreTurn();
      }

      // The bound store, for this thread alone, or null when another thread has it.
      // Any thread; never waits but for AwaitTurn(). The caller ends with
      // `lock.DoneWriting()`: storeWriter.
      Store* TryHold() const {
        AwaitTurn();
        Store* const store = get();
        if (!store->lock.TryWrite()) return nullptr;
        if (get() == store) return store;
        store->lock.DoneWriting();
        return nullptr;
      }

      // The bound store to read, next to any others that read it, or null when a
      // thread changes it. As TryHold(). The caller ends with `lock.DoneReading()`:
      // storeReader.
      Store* TryRead() const {
        AwaitTurn();
        Store* const store = get();
        if (!store->lock.TryRead()) return nullptr;
        if (get() == store) return store;
        store->lock.DoneReading();
        return nullptr;
      }

      // Make a change in the bound store, or leave it for the thread that has the
      // store (issue #1717). Whoever reads the store after this finds it. Any
      // thread; never waits but for AwaitTurn(). Returns how much of it was refused:
      // of a change that was left only whether there was a place for it, and the
      // rest is in `lock.Refused()`.
      std::size_t Change(const textMessage& change) const {
        if (Store* const store = TryHold()) {
          const std::size_t refused = Store::Make(store, change);
          store->lock.DoneWriting();
          return refused;
        }
        // After a rename just now this can be the old store. Then the change came
        // before the rename.
        return get()->lock.Leave(change) ? 0 : 1;
      }

      // TryHold(), waiting for a message that has the store. Control thread only,
      // under the patcher's mtx once the object is in one. A holder only
      // copies, and never sends, waits or takes mtx, so the wait is short.
      Store* Hold() const {
        Store* store = TryHold();
        while (store == nullptr) {
          std::this_thread::yield();
          store = TryHold();
        }
        return store;
      }

      // TryRead() for DumpState, on the terms of saveGuard: tried again for a short
      // time, and then given up. Not in turns: the control thread is not in a render.
      Store* ReadForSave() const {
        Store* const store = get();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
        while (!store->lock.TryRead()) {
          if (std::chrono::steady_clock::now() >= deadline) return nullptr;
          std::this_thread::yield();
        }
        return store;
      }

      // Point at `next` and retire the store bound before. Control thread, as
      // Hold(), which it uses on the old store.
      void Bind(std::shared_ptr<Store> next, pObject* parent) {
        const bool shared = std::get_deleter<storeLease<Store>>(next) != nullptr;
        const bool wasShared = Shared();
        const storeUser* const user = UserOf(parent);
        const storeUser* const wasUser = user_.exchange(user, std::memory_order_relaxed);
        if (shared) next->users.Add(user);
        if (owned_ != nullptr) {
          Store* const old = Hold();
          shared_.store(shared, std::memory_order_relaxed);
          live_.store(next.get(), std::memory_order_seq_cst);
          old->lock.DoneWriting();
          if (wasShared) old->users.Remove(wasUser);
          RetireStore(parent, StoreMemory(owned_));
        } else {
          shared_.store(shared, std::memory_order_relaxed);
          live_.store(next.get(), std::memory_order_seq_cst);
        }
        // Drops the lease on the old name.
        owned_ = std::move(next);
      }

      // Let go of the store and hold none. Control thread, and only for a
      // binding no message reads any more.
      void Reset(pObject* parent) {
        if (owned_ != nullptr) Bind(nullptr, parent);
      }

    private:
      std::atomic<Store*> live_{nullptr};
      std::atomic<bool> shared_{false};
      // Who this is in the `users` of the store. Outlives this: it is the patcher's.
      std::atomic<const storeUser*> user_{nullptr};
      // Control thread only.
      std::shared_ptr<Store> owned_;
    };

    /** @brief For a guard of the control thread, which may wait for a message. */
    struct storeWait {};
    /** @brief For the guard of a DumpState, which waits for a short time (``saveGuard``). */
    struct storeSave {};

    /**
     *  @brief The guard of an object that changes a store, or reads and changes it in one go.
     *         ``Held()`` is false when another thread has the store.
     *
     *  It also covers the state of the object itself that it shares with the control thread, so
     *  a function that reads that from outside a message takes this one too, and not a
     *  ``storeReader``.
     */
    template <class Store> class storeWriter {
    public:
      explicit storeWriter(const storeBinding<Store>& binding) : held_(binding.TryHold()) {}
      storeWriter(const storeBinding<Store>& binding, storeWait) : held_(binding.Hold()) {}
      ~storeWriter() {
        if (held_ != nullptr) held_->lock.DoneWriting();
      }
      storeWriter(const storeWriter&) = delete;
      storeWriter& operator=(const storeWriter&) = delete;
      storeWriter(storeWriter&&) = delete;
      storeWriter& operator=(storeWriter&&) = delete;

      bool Held() const {
        return held_ != nullptr;
      }

    private:
      Store* held_;
    };

    /** @brief The guard of an object that only reads a store. Any number of these at once. */
    template <class Store> class storeReader {
    public:
      explicit storeReader(const storeBinding<Store>& binding) : held_(binding.TryRead()) {}
      storeReader(const storeBinding<Store>& binding, storeSave) : held_(binding.ReadForSave()) {}
      /** @brief For a store that was found by its name (`~stretch`). The caller keeps it. */
      explicit storeReader(Store& store) : held_(store.lock.TryRead() ? &store : nullptr) {}
      ~storeReader() {
        if (held_ != nullptr) held_->lock.DoneReading();
      }
      storeReader(const storeReader&) = delete;
      storeReader& operator=(const storeReader&) = delete;
      storeReader(storeReader&&) = delete;
      storeReader& operator=(storeReader&&) = delete;

      bool Held() const {
        return held_ != nullptr;
      }

    private:
      Store* held_;
    };

    /**
     *  @brief The scoped address or address prefix an object caches,
     *         replaceable while messages read it (issue #1435).
     *
     *  ``storeBinding`` for text that is never written once published, so a
     *  reader needs no guard: a message that meets a rename uses the old text
     *  or the new one, whole, and nobody waits. The old text goes through the
     *  patcher's reclaimer, on the terms ``storeBinding`` gives: ``Get`` is
     *  called inside a block or under a control-side pin, and the reference is
     *  not kept past it.
     */
    class addressBinding {
    public:
      addressBinding() = default;
      addressBinding(const addressBinding&) = delete;
      addressBinding& operator=(const addressBinding&) = delete;
      addressBinding(addressBinding&&) = delete;
      addressBinding& operator=(addressBinding&&) = delete;

      // Empty until the first Bind. Any thread; wait-free. Two calls may give
      // two texts, so a message that needs one text throughout calls it once.
      const std::string& Get() const {
        return *live_.load(std::memory_order_seq_cst);
      }

      // Publish `next` and retire the text bound before. Control thread only,
      // under the patcher's mtx once the object is in one.
      void Bind(std::string next, pObject* parent) {
        auto fresh = std::make_shared<const std::string>(std::move(next));
        live_.store(fresh.get(), std::memory_order_seq_cst);
        if (owned_ != nullptr) RetireStore(parent, std::move(owned_));
        owned_ = std::move(fresh);
      }

    private:
      const std::string unbound_;
      std::atomic<const std::string*> live_{&unbound_};
      // Control thread only.
      std::shared_ptr<const std::string> owned_;
    };

  } // namespace PATCHER
} // namespace YSE
