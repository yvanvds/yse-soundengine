#pragma once

#include "../pObject.h"
#include <atomic>

namespace YSE {
  namespace PATCHER {

    /** @brief What a message or a wakeup asks of an ``askGuard``. */
    namespace asked {
      constexpr unsigned START = 1u << 0;
      constexpr unsigned STOP = 1u << 1;
      constexpr unsigned RETIME = 1u << 2; ///< there is a new interval
      constexpr unsigned CLOCK = 1u << 3; ///< there is another clock
      constexpr unsigned WAKEUP = 1u << 4; ///< a wakeup came and found the guard held
      constexpr unsigned TICK = 1u << 5; ///< a `tick` message, for `.seq`
      constexpr unsigned CLEAR = 1u << 6; ///< a `clear` message, for the objects with a tape
      constexpr unsigned REWIND = 1u << 7; ///< a `rewind` message, for `.mtr` and `.qlist`
    } // namespace asked

    /** @brief For the ``hold`` of a DumpState, which waits for the guard as ``saveGuard``
     *         does. Control thread only. */
    struct forSave {};

    /**
     *  @brief Exclusive access to the state of a run, for which nobody waits and
     *         at which no message gets lost (issue #1700).
     *
     *  Messages come in on any thread, a wakeup on the audio thread, and a message
     *  can be on the audio thread too. So a mutex is out. One that finds the guard
     *  held says what it came for and returns; the thread that has the guard does
     *  it on letting go.
     *
     *  For a message: store what it wants in atomics of the owner, then ``Ask``.
     *  ``Owner::Arrange(what)`` runs with the guard held, here or on the other
     *  thread, and brings the guarded state in line with those atomics. It gets
     *  everything that was asked for since the last time in one go, so it cannot
     *  tell which came last: the atomics have to say that. It may not send.
     *
     *  For what has more to do, such as a wakeup: a ``hold``.
     *
     *  Taking and releasing are both exchanges that acquire and release. So the
     *  thread that releases has seen what was asked by everyone who found the guard
     *  held. Never waits, never allocates.
     */
    template <typename Owner> class askGuard {
    public:
      explicit askGuard(Owner& owner) : owner_(owner) {}

      void Ask(unsigned what) {
        asked_.fetch_or(what, std::memory_order_acq_rel);
        Settle();
      }

      /** @brief The guard, for as long as this lives. ``Held()`` is false when
       *         another thread has it: @p what is then asked for, and the caller has
       *         nothing more to do. What was asked for before comes first. */
      class hold {
      public:
        explicit hold(askGuard& guard, unsigned what = 0)
          : guard_(guard), held_(!guard.busy_.exchange(true, std::memory_order_acq_rel)) {
          if (held_)
            guard_.Arrange();
          else if (what != 0)
            guard_.Ask(what);
        }
        hold(askGuard& guard, forSave) : guard_(guard), held_(saveGuard::Acquire(guard.busy_)) {
          if (held_) guard_.Arrange();
        }
        ~hold() {
          if (!held_) return;
          guard_.busy_.exchange(false, std::memory_order_acq_rel);
          guard_.Settle();
        }
        hold(const hold&) = delete;
        hold& operator=(const hold&) = delete;
        hold(hold&&) = delete;
        hold& operator=(hold&&) = delete;

        bool Held() const {
          return held_;
        }

      private:
        askGuard& guard_;
        bool held_;
      };

    private:
      // Guard held.
      void Arrange() {
        if (asked_.load(std::memory_order_relaxed) == 0) return;
        owner_.Arrange(asked_.exchange(0, std::memory_order_acq_rel));
      }

      void Settle() {
        // Goes round again only when something was asked for meanwhile.
        while (asked_.load(std::memory_order_relaxed) != 0) {
          // Held by another thread again, which then comes here itself.
          if (busy_.exchange(true, std::memory_order_acq_rel)) return;
          Arrange();
          busy_.exchange(false, std::memory_order_acq_rel);
        }
      }

      Owner& owner_;
      std::atomic<bool> busy_{false};
      std::atomic<unsigned> asked_{0};
    };

  } // namespace PATCHER
} // namespace YSE
