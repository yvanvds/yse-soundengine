#pragma once

#include "../headers/enums.hpp"
#include "coldInt.h"
#include "messageCause.h"
#include "messageTurns.h"
#include "pAtomList.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace YSE {
  namespace PATCHER {

    class pObject;

    /** @brief A message of an object that reads text: a list, a number, a bang. */
    struct textMessage {
      const char* text = nullptr; //!< not terminated
      std::size_t length = 0;
      int inlet = 0;
      int what = 0; //!< which message it is, in numbers of the object
      int number = 0; //!< for a message that is a number and no text
      float real = 0.f; //!< the same, for a float
      //! The string that ``text`` is all of, for an object that sends it on as it is. Null for
      //! a message that waited: what is left of that is a copy.
      const std::string* whole = nullptr;
      int second = 0; //!< the other one, for a message that is two numbers
      int step = 0; //!< how far it came before it had to wait for a store (``textTurns::Again``)
    };

    /**
     *  @brief A message that waits until the object is free, with a copy of its text
     *         (issue #1708).
     *
     *  The places are shared by the whole process. Each voice of a synth has its own
     *  copy of its patch, so places in every object would add up, and it is seldom
     *  that one is needed: only when two threads meet in an object.
     */
    class waitingText {
    public:
      /** @brief How many messages can wait in one object. A host that ends every one of the
       *         128 pitches in a loop needs half of them. An object that gets more than it can
       *         handle, or in which a thread is held up, leaves places for all others. */
      static constexpr std::size_t PER_OBJECT = 256;

      /** @brief And in all objects together: in four that are full at the same moment. */
      static constexpr std::size_t COUNT = 4 * PER_OBJECT;

      /** @brief The longest text that can wait: as much as an ``AtomList`` holds. */
      static constexpr std::size_t CAPACITY = AtomList::RENDER_CAPACITY;

      /** @brief A copy of @p message in a place of its own until ``Release``. Null
       *         when every place is taken, or the text is too long. */
      static waitingText* Keep(const textMessage& message);

      void Release();

      const textMessage& Message() const {
        return message_;
      }

      /** @brief Before it waits once more. */
      void SetStep(int step) {
        message_.step = step;
      }

    private:
      friend class waitingTexts;

      textMessage message_;
      std::uint64_t event_ = 0;
      waitingInts* stored_ = nullptr;
      messageCause cause_;
      waitingText* next_ = nullptr;
      char text_[CAPACITY] = {};
    };

    // A message without its cold values plays with those of another thread.
    static_assert(waitingInts::COUNT >= smallPlace::COUNT + largePlace::COUNT + waitingText::COUNT);

    /**
     *  @brief The queue of ``textTurns``: messages that are linked to one another.
     *
     *  Any thread pushes. Only the one that has the guard pops: it takes everything
     *  that was pushed at once and turns it around, as the newest is in front. So a
     *  message is there completely or not at all, and none is ever waited for.
     *
     *  It can sleep: then the oldest message waits for something else than the guard, and
     *  all others wait behind it (``textTurns::Again``).
     */
    class waitingTexts {
    public:
      using Item = waitingMessage<waitingText*>;

      bool try_push(const Item& item) {
        waitingText* const text = Fill(item);
        text->next_ = newest_.load(std::memory_order_relaxed);
        while (!newest_.compare_exchange_weak(text->next_, text, std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {}
        return true;
      }

      /** @brief In front of all others, and from now on they sleep. With the guard. */
      void PutBack(const Item& item) {
        waitingText* const text = Fill(item);
        text->next_ = oldest_.load(std::memory_order_relaxed);
        oldest_.store(text, std::memory_order_release);
        asleep_.store(true, std::memory_order_release);
      }

      /** @brief False when it did not sleep. Any thread, and ``messageTurns::Settle`` after
       *         it. */
      bool Wake() {
        return asleep_.load(std::memory_order_relaxed) &&
               asleep_.exchange(false, std::memory_order_acq_rel);
      }

      bool try_pop(Item& item) {
        if (asleep_.load(std::memory_order_acquire)) return false;
        waitingText* first = oldest_.load(std::memory_order_relaxed);
        if (first == nullptr) {
          waitingText* text = newest_.exchange(nullptr, std::memory_order_acq_rel);
          while (text != nullptr) {
            waitingText* const older = text->next_;
            text->next_ = first;
            first = text;
            text = older;
          }
        }
        if (first == nullptr) return false;
        oldest_.store(first->next_, std::memory_order_relaxed);
        item = {first, first->event_, first->stored_, first->cause_};
        return true;
      }

      bool empty() const {
        return oldest_.load(std::memory_order_acquire) == nullptr &&
               newest_.load(std::memory_order_acquire) == nullptr;
      }

      bool ready() const {
        return !asleep_.load(std::memory_order_acquire) && !empty();
      }

    private:
      static waitingText* Fill(const Item& item) {
        waitingText* const text = item.message;
        text->event_ = item.event;
        text->stored_ = item.stored;
        text->cause_ = item.cause;
        return text;
      }

      std::atomic<waitingText*> newest_{nullptr};
      // What was taken from it, the oldest first. Of the thread with the guard.
      std::atomic<waitingText*> oldest_{nullptr};
      std::atomic<bool> asleep_{false};
    };

    /**
     *  @brief One message at a time in an object that reads text, and none lost when
     *         two threads meet in it (issue #1708).
     *
     *  ``Send`` calls ``Owner::Carry(message, thread)`` with the guard held: right away,
     *  or, when another thread is busy in the object, on that thread after its own
     *  message (``messageTurns``). The object sends from ``Carry``, so all that it sends
     *  for one message comes out together. Never waits, never allocates.
     */
    class textTurns {
    public:
      textTurns() = default;
      ~textTurns() {
        turns_.Queued().Wake(); // for ~messageTurns, which takes out what waits
      }
      textTurns(const textTurns&) = delete;
      textTurns& operator=(const textTurns&) = delete;
      textTurns(textTurns&&) = delete;
      textTurns& operator=(textTurns&&) = delete;

      /** @brief Whether the object is sending on this thread, so that ``Send`` refuses what comes
       *         in now. */
      bool Nested() const {
        return turns_.Nested();
      }

      /** @brief False when @p message was refused. Either it came back from what the
       *         object is sending on this thread, or it had to wait and found no place:
       *         ``PER_OBJECT`` wait here already, or every place of the process is taken
       *         (``waitingText``). */
      template <typename Owner>
      bool Send(Owner& owner, const textMessage& message, YSE::THREAD thread) {
        if (turns_.Nested()) return false;
        // What waits for a store comes first, and gets another chance now.
        turns_.Queued().Wake();
        carrier<Owner> carries{owner, *this};
        if (turns_.Enter()) {
          CarryOut(owner, message, nullptr, thread);
          turns_.Leave(carries, thread);
          return true;
        }
        const bool waits = Push(message);
        turns_.Settle(carries, thread);
        return waits;
      }

      /** @brief ``Send`` for an object that also carries out what comes back from its own
       *         outlet (issue #1710): right away, inside the ``Carry`` that is sending. That
       *         one still needs its text then, so what ``Carry`` sends is in a text of its own
       *         (``textSender``). False only for a message that had to wait and found no
       *         place. */
      template <typename Owner>
      bool SendNested(Owner& owner, const textMessage& message, YSE::THREAD thread) {
        if (!turns_.Nested()) return Send(owner, message, thread);
        // One that came back before this has to wait for a store, so this one comes after it.
        if (keepsBack_) return Push(message);
        CarryOut(owner, message, nullptr, thread);
        return true;
      }

      /**
       *  @brief For a message that finds a store with a name busy (issue #1717): it is carried
       *         out once more, from the start, at the start of the next block of the patcher.
       *         In a patcher that nothing renders ``System::update()`` does it, and in both
       *         cases a next message to the object is earlier.
       *
       *  Call it in ``Carry``, before anything was sent or changed, and then do nothing more.
       *  All that comes to the object after this waits behind the message, so their order
       *  stays the same. It can meet somebody again, and then it waits again.
       *
       *  @param step What ``Step`` gives then: for a message that has done a part already.
       *  @return False when it can't: the object is in no patcher, or no place is left. The
       *          message is lost then, for the caller to count.
       */
      bool Again(pObject& object, int step = 0);

      /** @brief What the message that is carried out gave to ``Again`` the last time. 0 for one
       *         that did not have to wait for a store. */
      int Step() const {
        return attempt_ == nullptr ? 0 : attempt_->message.step;
      }

      /** @brief Carries out what waits for a store, and what waits behind it. */
      template <typename Owner> void Resume(Owner& owner, YSE::THREAD thread) {
        if (!turns_.Queued().Wake()) return;
        carrier<Owner> carries{owner, *this};
        turns_.Settle(carries, thread);
      }

    private:
      template <typename Owner> struct carrier {
        Owner& owner;
        textTurns& turns;
        void Carry(waitingText* text, YSE::THREAD thread) {
          if (turns.CarryOut(owner, text->Message(), text, thread)) return;
          text->Release();
          turns.waiting_.fetch_sub(1, std::memory_order_relaxed);
        }
        void CatchUp(unsigned, YSE::THREAD) {} // nothing is ever owed
      };

      // A message while it is carried out, on the stack of the thread with the guard.
      struct attempt {
        attempt(textTurns& turns, const textMessage& message, waitingText* place)
          : turns(turns), message(message), place(place), outer(turns.attempt_) {
          turns.attempt_ = this;
          if (outer == nullptr) turns.keepsBack_ = false;
        }
        ~attempt() {
          turns.attempt_ = outer;
        }
        attempt(const attempt&) = delete;
        attempt& operator=(const attempt&) = delete;
        attempt(attempt&&) = delete;
        attempt& operator=(attempt&&) = delete;

        textTurns& turns;
        const textMessage& message;
        waitingText* place; // null when it did not have to wait before
        attempt* outer;
        bool again = false;
      };

      // True when it has to be carried out again, and then its place is still taken.
      template <typename Owner>
      bool CarryOut(Owner& owner, const textMessage& message, waitingText* place,
                    YSE::THREAD thread) {
        const attempt now(*this, message, place);
        owner.Carry(message, thread);
        return now.again;
      }

      // False when no place is left.
      bool Push(const textMessage& message) {
        waitingText* const waits = Keep(message);
        if (waits != nullptr) turns_.Push(waits);
        return waits != nullptr;
      }

      // Null when this object has all that it may have, or no place is left.
      waitingText* Keep(const textMessage& message) {
        if (waiting_.fetch_add(1, std::memory_order_relaxed) < waitingText::PER_OBJECT) {
          if (waitingText* const waits = waitingText::Keep(message)) return waits;
        }
        waiting_.fetch_sub(1, std::memory_order_relaxed);
        return nullptr;
      }

      messageTurns<waitingText*, waitingTexts> turns_;
      std::atomic<std::uint32_t> waiting_{0}; // how many places this object has
      // Of the thread with the guard: a message that came back from the outlet waits for a
      // store, so those that still come back wait too.
      bool keepsBack_ = false;
      attempt* attempt_ = nullptr;
    };

  } // namespace PATCHER
} // namespace YSE
