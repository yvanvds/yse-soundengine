#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief A message event (``CurrentMessageEvent``) of which more messages can still come,
     *         on any thread (issue #1709).
     *
     *  For what one message of an event stores for the next one, and that no other event may
     *  use as long as that one can come (``coldOnce``). An event goes on until its thread is
     *  done with it, and no message of it waits in an object or is carried out by another
     *  thread (``messageTurns``).
     *
     *  Only an event for which ``Hold`` was called has a place here, so an object that needs
     *  this calls it before its own message can wait. The places are shared by the whole
     *  process. Never waits, locks or allocates.
     */
    class openEvent {
    public:
      /** @brief How many events can be held at once: as many as there are messages that can
       *         wait in one object (``waitingText``). */
      static constexpr std::size_t COUNT = 256;

      /** @brief From now on the event that this thread is in counts as going on, until it is
       *         over. Null outside an event, and when every place is taken. */
      static openEvent* Hold();

      /** @brief What ``Hold`` gave in this event, also when another thread did that and this
       *         one carries out what waited. Null for nothing. */
      static openEvent* Current();

      /** @brief False once nothing can come of @p event any more. */
      bool GoesOn(std::uint64_t event) const {
        return event_.load(std::memory_order_acquire) == event;
      }

      /** @brief ``Current`` for a message that waits: held once more, until ``Release`` or
       *         ``carried``. */
      static openEvent* Share();

      void Release();

      /** @brief The thread is out of its event. For ``messageEventScope``. */
      static void Over();

      /** @brief Lives while a thread carries out a message that waited, which came with
       *         @p shared. */
      class carried {
      public:
        /** @param own The message is of the event that the thread is in. */
        carried(openEvent* shared, bool own);
        ~carried();
        carried(const carried&) = delete;
        carried& operator=(const carried&) = delete;
        carried(carried&&) = delete;
        carried& operator=(carried&&) = delete;

      private:
        openEvent* outer_;
        bool own_;
      };

    private:
      std::atomic<std::uint64_t> event_{0}; ///< 0 for a free place
      std::atomic<unsigned> holders_{0};
    };

  } // namespace PATCHER
} // namespace YSE
