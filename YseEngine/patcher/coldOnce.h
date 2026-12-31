#pragma once

#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    struct storedOnce;

    /**
     *  @brief The number on a cold inlet that is used once, by the next message on the hot
     *         one: the y of `.offer` (issue #1709).
     *
     *  A message on the hot inlet does something else when no number waits. So with two
     *  threads it is not enough that a message finds the number of its own event, as with
     *  ``coldInt``. It may not take that of another one either.
     *
     *  - While an event goes on (``openEvent``), its number is there for that event alone.
     *  - After it, for the next message of any event: two calls from a host are two events.
     *    Only one waits like that, the last one.
     *  - An event that uses its own number stored it for that, so what waited before is
     *    replaced.
     *
     *  A number of an event that goes on is in one of 256 places for the whole process. When
     *  they are all taken it is there for any event at once.
     *
     *  Only with the guard of the owner. Never waits, locks or allocates.
     */
    class coldOnce {
    public:
      coldOnce() = default;
      ~coldOnce();
      coldOnce(const coldOnce&) = delete;
      coldOnce& operator=(const coldOnce&) = delete;
      coldOnce(coldOnce&&) = delete;
      coldOnce& operator=(coldOnce&&) = delete;

      /** @brief Stores @p value. The handler of the inlet calls ``openEvent::Hold`` before it
       *         asks for the guard. */
      void Set(int value);

      /** @brief False when no number waits for this message. */
      bool Take(int& value);

      /** @brief Forgets what waits, but not for another event that goes on. */
      void Clear();

      /** @brief The last one that was stored and not used, for any event. For tests. */
      bool Waits(int& value) const;

    private:
      // Makes the numbers of events that are over the one that waits for any event.
      void Settle();
      // Takes out the number of @p event. Null without.
      storedOnce* Unlink(std::uint64_t event);

      storedOnce* first_ = nullptr; // of events that go on, the oldest first
      int last_ = 0; // of the last event that is over
      bool waits_ = false;
    };

  } // namespace PATCHER
} // namespace YSE
