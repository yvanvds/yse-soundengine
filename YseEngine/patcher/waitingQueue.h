#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief A place for one message that waits for another thread (issue #1713).
     *
     *  The places are shared by the whole process, as those of ``waitingText``. Each voice
     *  of a synth has its own copy of its patch, so places in every object would add up, and
     *  it is seldom that one is needed: only when two threads meet in an object.
     *
     *  There are two sizes, each with places of its own. So long messages never take the
     *  place of a note.
     */
    template <std::size_t BYTES> struct waitingPlace {
      /** @brief How many there are of this size: for eight objects that are full. */
      static constexpr std::size_t COUNT = BYTES <= 64 ? 1024 : 512;

      /** @brief One that is nobody else's until ``Release``. Null when all are taken. */
      static waitingPlace* Take();
      void Release();

      waitingPlace* next;
      alignas(std::uint64_t) unsigned char bytes[BYTES];
    };

    /** @brief For a note or a number, with what is kept of the event it is part of. */
    using smallPlace = waitingPlace<64>;
    /** @brief For a message with bytes, text or a list in it. */
    using largePlace = waitingPlace<640>;

    /**
     *  @brief The queue of ``messageTurns``: messages in places that are linked to one
     *         another. The object itself has 24 bytes for it.
     *
     *  Any thread pushes. A message is taken out by one thread at a time. A second one
     *  that comes for it finds nothing then, and does not wait.
     *
     *  No more than ``limit`` messages of one object wait, or twice that while a thread is
     *  held up in here. So an object leaves places for all others, however much comes in.
     */
    template <typename Item> class waitingQueue {
      static_assert(std::is_trivially_copyable_v<Item>);

      using Place =
          std::conditional_t<sizeof(Item) <= sizeof(smallPlace::bytes), smallPlace, largePlace>;
      static_assert(sizeof(Item) <= sizeof(Place::bytes));

    public:
      explicit waitingQueue(std::size_t limit) : limit_(static_cast<std::uint16_t>(limit)) {}

      /** @brief False when ``limit`` messages wait, or every place of the process is taken. */
      bool try_push(const Item& item) {
        return Push(item, limit_);
      }

      /** @brief The same, but the oldest message gives way to @p item. False when one was
       *         lost, which is in @p item then: the oldest, or @p item itself when none of
       *         this object waits and every place of the process is taken. */
      bool try_push_newest(Item& item) {
        if (try_push(item)) return true;
        if (Place* const place = Unlink()) {
          const Item oldest = Read(*place);
          Link(*place, item);
          item = oldest;
          return false;
        }
        // Another thread is just taking one out. It can be held up there, so for that
        // there is some room above the limit.
        return Push(item, std::uint32_t{limit_} * 2);
      }

      bool try_pop(Item& item) {
        Place* const place = Unlink();
        if (place == nullptr) return false;
        item = Read(*place);
        place->Release();
        count_.fetch_sub(1, std::memory_order_acq_rel);
        return true;
      }

      /** @brief Whether every message that was pushed has been taken out. False while one is
       *         still being written, which ``try_pop`` does not find yet. */
      bool empty() const {
        return count_.load(std::memory_order_acquire) == 0;
      }

      /** @brief Whether ``try_pop`` would find a message. Not while another thread takes one
       *         out: that one comes to ``messageTurns::Settle`` after it. */
      bool ready() const {
        return !empty() && !taking_.load(std::memory_order_acquire) &&
               (oldest_.load(std::memory_order_acquire) != nullptr ||
                newest_.load(std::memory_order_acquire) != nullptr);
      }

    private:
      bool Push(const Item& item, std::uint32_t limit) {
        std::uint32_t count = count_.load(std::memory_order_relaxed);
        do {
          if (count >= limit) return false;
        } while (!count_.compare_exchange_weak(count, count + 1, std::memory_order_acq_rel,
                                               std::memory_order_relaxed));
        Place* const place = Place::Take();
        if (place == nullptr) {
          count_.fetch_sub(1, std::memory_order_acq_rel);
          return false;
        }
        Link(*place, item);
        return true;
      }

      // The newest is in front, so a message is there completely or not at all.
      void Link(Place& place, const Item& item) {
        std::memcpy(place.bytes, &item, sizeof item);
        place.next = newest_.load(std::memory_order_relaxed);
        while (!newest_.compare_exchange_weak(place.next, &place, std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {}
      }

      // Takes out the oldest: everything that was pushed at once, turned around, and then one
      // at a time. Null when there is none, or another thread is in here.
      Place* Unlink() {
        if (taking_.exchange(true, std::memory_order_acquire)) return nullptr;
        Place* first = oldest_.load(std::memory_order_relaxed);
        if (first == nullptr) {
          Place* place = newest_.exchange(nullptr, std::memory_order_acq_rel);
          while (place != nullptr) {
            Place* const older = place->next;
            place->next = first;
            first = place;
            place = older;
          }
        }
        if (first != nullptr) oldest_.store(first->next, std::memory_order_release);
        taking_.store(false, std::memory_order_release);
        return first;
      }

      static Item Read(const Place& place) {
        Item item;
        std::memcpy(static_cast<void*>(&item), place.bytes, sizeof item);
        return item;
      }

      std::atomic<Place*> newest_{nullptr};
      std::atomic<Place*> oldest_{nullptr}; // of whoever has `taking_`
      std::atomic<std::uint32_t> count_{0};
      const std::uint16_t limit_;
      std::atomic<bool> taking_{false};
    };

  } // namespace PATCHER
} // namespace YSE
