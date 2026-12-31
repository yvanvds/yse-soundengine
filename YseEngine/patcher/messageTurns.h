#pragma once

#include "../headers/enums.hpp"
#include "coldInt.h"
#include "inlet.h"
#include "waitingQueue.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <type_traits>

namespace YSE {
  namespace PATCHER {

    /** @brief A message in the queue, the event it came in with, and what its thread stored
     *         in cold inlets in that event. */
    template <typename Message> struct waitingMessage {
      Message message;
      std::uint64_t event;
      waitingInts* stored; ///< null for nothing
    };

    /**
     *  @brief One message at a time in an object, with nobody waiting and no
     *         message lost because two threads meet in it (issue #1702).
     *
     *  For an object that sends while it has its guard, so that what belongs
     *  together (a velocity and its pitch) goes out together, and in the order in
     *  which the object took the messages. Messages come in on any thread, the
     *  audio thread too, so a mutex is out. One that finds the guard held is left
     *  in a queue, and the thread that has the guard carries it out on letting go:
     *  with its own THREAD, as part of the event the message came in with, and with what
     *  the thread that left it had stored in cold inlets (``waitingInts``).
     *
     *  In a handler:
     *  - ``Nested()``: this thread has the guard already, so the message comes back
     *    from downstream. The owner decides what it does then.
     *  - ``Enter()``: true when the message can be carried out right away; end with
     *    ``Leave``. Without a collision that is always so.
     *  - otherwise ``Push`` it, or ``Owe`` something, and then always ``Settle``.
     *
     *  ``Owner::Carry(message, thread)`` carries out a message from the queue, and
     *  ``Owner::CatchUp(owed, thread)`` what was owed, once the queue is empty. Both
     *  run with the guard held.
     *
     *  The queue can be full, when the thread with the guard is held up in the
     *  middle. What happens then is up to the owner: see ``Owe`` and ``PushNewest``.
     *
     *  Taking and releasing are both exchanges that acquire and release, as in
     *  ``askGuard``: the thread that releases sees what was left by everyone who
     *  found the guard held. Never waits, never allocates after construction.
     *
     *  ``Queue`` is where the messages wait, in places that the whole process shares:
     *  ``waitingQueue``, or the one of ``textTurns`` for longer texts.
     */
    template <typename Message, typename Queue = waitingQueue<waitingMessage<Message>>>
    class messageTurns {
      static_assert(std::is_trivially_copyable_v<Message>);

      using Item = waitingMessage<Message>;

    public:
      /** @brief For a queue without a limit of its own. */
      messageTurns() = default;

      /** @param limit How many messages of this object can wait. */
      explicit messageTurns(std::size_t limit) : waiting_(limit) {}

      /** @brief Nothing waits by now, unless a send ended with an exception. The places are
       *         not of this object, so they have to go back. */
      ~messageTurns() {
        Item item;
        while (waiting_.try_pop(item))
          Drop(item);
      }
      messageTurns(const messageTurns&) = delete;
      messageTurns& operator=(const messageTurns&) = delete;
      messageTurns(messageTurns&&) = delete;
      messageTurns& operator=(messageTurns&&) = delete;

      bool Nested() const {
        return holder_.load(std::memory_order_relaxed) == std::this_thread::get_id();
      }

      bool Enter() {
        if (!Take()) return false;
        // What waits may be of this same thread, so it comes first.
        if (waiting_.empty() && !Owing()) return true;
        Release();
        return false;
      }

      template <typename Owner> void Leave(Owner& owner, YSE::THREAD thread) {
        Release();
        if (More()) Settle(owner, thread);
      }

      /** @brief False when the queue is full, or every place of the process is taken. */
      bool Push(const Message& message) {
        const Item item = Waiting(message);
        if (waiting_.try_push(item)) return true;
        Drop(item);
        return false;
      }

      /** @brief For messages of which the last one counts: when there is no place, the
       *         oldest gives way. False when one was lost, and never more than one. */
      bool PushNewest(const Message& message) {
        Item item = Waiting(message);
        if (waiting_.try_push_newest(item)) return true;
        Drop(item);
        return false;
      }

      /** @brief Leaves bits of the owner's for ``CatchUp``: for what takes no place
       *         in the queue, or finds none. The same bit twice is one. */
      void Owe(unsigned what) {
        owedEvent_.store(CurrentMessageEvent(), std::memory_order_relaxed);
        owed_.fetch_or(what, std::memory_order_acq_rel);
      }

      /** @brief Whether something is owed. For an owner that counts on it that what
       *         is owed came after what is in the queue: it pushes nothing now. */
      bool Owing() const {
        return owed_.load(std::memory_order_acquire) != 0;
      }

      /** @brief Whether every message left before what the caller just read has been
       *         carried out. For ``CatchUp``. */
      bool Drained() const {
        return waiting_.empty();
      }

      /** @brief Carries out what waits, unless another thread has the guard: that one
       *         does it then. After every ``Push`` and ``Owe``. */
      template <typename Owner> void Settle(Owner& owner, YSE::THREAD thread) {
        do {
          if (!Take()) return;
          CarryOne(owner, thread);
          Release();
          // Released after every message: a thread that comes in now takes over.
        } while (More());
      }

    private:
      static Item Waiting(const Message& message) {
        return {message, CurrentMessageEvent(), waitingInts::Keep()};
      }

      // For one that is not carried out.
      static void Drop(const Item& item) {
        if (item.stored != nullptr) item.stored->Release();
      }

      bool Take() {
        if (busy_.exchange(true, std::memory_order_acq_rel)) return false;
        holder_.store(std::this_thread::get_id(), std::memory_order_relaxed);
        return true;
      }

      void Release() {
        holder_.store(std::thread::id(), std::memory_order_relaxed);
        busy_.exchange(false, std::memory_order_acq_rel);
      }

      // Not for a message that is still being written: the thread that writes it
      // comes to Settle after it.
      bool More() const {
        return waiting_.ready() || (Owing() && waiting_.empty());
      }

      // Guard held.
      template <typename Owner> void CarryOne(Owner& owner, YSE::THREAD thread) {
        Item item;
        if (waiting_.try_pop(item)) {
          const carriedInts stored(item.stored, item.event);
          const messageEventScope event(item.event);
          owner.Carry(item.message, thread);
          return;
        }
        // First what is owed and then the queue: a message left before it is seen now.
        const unsigned owed = owed_.exchange(0, std::memory_order_acq_rel);
        if (owed == 0) return;
        if (!waiting_.empty()) {
          owed_.fetch_or(owed, std::memory_order_acq_rel);
          return;
        }
        const std::uint64_t owedIn = owedEvent_.load(std::memory_order_relaxed);
        const carriedInts stored(nullptr, owedIn);
        const messageEventScope event(owedIn);
        owner.CatchUp(owed, thread);
      }

      Queue waiting_;
      std::atomic<unsigned> owed_{0};
      std::atomic<std::uint64_t> owedEvent_{0};
      std::atomic<std::thread::id> holder_{};
      std::atomic<bool> busy_{false};
    };

  } // namespace PATCHER
} // namespace YSE
