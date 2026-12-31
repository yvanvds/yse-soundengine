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
     */
    class waitingTexts {
    public:
      using Item = waitingMessage<waitingText*>;

      bool try_push(const Item& item) {
        waitingText* const text = item.message;
        text->event_ = item.event;
        text->stored_ = item.stored;
        text->cause_ = item.cause;
        text->next_ = newest_.load(std::memory_order_relaxed);
        while (!newest_.compare_exchange_weak(text->next_, text, std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {}
        return true;
      }

      bool try_pop(Item& item) {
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
        return !empty();
      }

    private:
      std::atomic<waitingText*> newest_{nullptr};
      // What was taken from it, the oldest first. Of the thread with the guard.
      std::atomic<waitingText*> oldest_{nullptr};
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
      /** @brief False when @p message was refused. Either it came back from what the
       *         object is sending on this thread, or it had to wait and found no place:
       *         ``PER_OBJECT`` wait here already, or every place of the process is taken
       *         (``waitingText``). */
      template <typename Owner>
      bool Send(Owner& owner, const textMessage& message, YSE::THREAD thread) {
        if (turns_.Nested()) return false;
        carrier<Owner> carries{owner, waiting_};
        if (turns_.Enter()) {
          owner.Carry(message, thread);
          turns_.Leave(carries, thread);
          return true;
        }
        waitingText* const waits = Keep(message);
        if (waits != nullptr) turns_.Push(waits);
        turns_.Settle(carries, thread);
        return waits != nullptr;
      }

      /** @brief ``Send`` for an object that also carries out what comes back from its own
       *         outlet (issue #1710): right away, inside the ``Carry`` that is sending. That
       *         one still needs its text then, so what ``Carry`` sends is in a text of its own
       *         (``textSender``). False only for a message that had to wait and found no
       *         place. */
      template <typename Owner>
      bool SendNested(Owner& owner, const textMessage& message, YSE::THREAD thread) {
        if (!turns_.Nested()) return Send(owner, message, thread);
        owner.Carry(message, thread);
        return true;
      }

    private:
      template <typename Owner> struct carrier {
        Owner& owner;
        std::atomic<std::uint32_t>& waiting;
        void Carry(waitingText* text, YSE::THREAD thread) {
          owner.Carry(text->Message(), thread);
          text->Release();
          waiting.fetch_sub(1, std::memory_order_relaxed);
        }
        void CatchUp(unsigned, YSE::THREAD) {} // nothing is ever owed
      };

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
    };

  } // namespace PATCHER
} // namespace YSE
