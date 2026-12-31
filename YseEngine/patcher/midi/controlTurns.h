#pragma once

#include "../messageTurns.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /** @brief A number that is sent as more than one control change, with all that these
     *         are made of. */
    struct controlNumber {
      int status; ///< the status byte, so also the channel
      int which; ///< the parameter or the controller
      int value;
    };

    /**
     *  @brief Keeps the messages of one number together in `.rpnout`, `.nrpnout`, `.xctlout`
     *         and `.mpeconfig`, also when two threads send to the object (issue #1715).
     *
     *  A device has one parameter selected. When another thread selects its own between the
     *  selection and the value of this one, the value is written to the wrong parameter.
     *
     *  So one thread at a time sends. A number that comes in meanwhile waits in a queue, and
     *  the thread that is busy sends it after its own (`messageTurns`). Never waits, never
     *  allocates.
     *
     *  When more numbers come in than can wait, the oldest gives way: a parameter that got
     *  many values has to end at the last one. That is counted on ``Dropped``. It takes a
     *  host that sends many numbers in a loop. The thread that is busy then sends them for it,
     *  and that takes longer than leaving them. Measured with a loop of 128 numbers and
     *  another thread that sends 3 numbers per millisecond: 64 places were full in 2 of 4000
     *  loops, and 16 places in 133.
     *
     *  A number that comes back from the outlet on the thread that is sending is sent at
     *  once, in the middle of the first one. To let it wait would make an endless loop of a
     *  patch that answers every message.
     */
    class controlTurns {
    public:
      /** @param places How many numbers can wait, a power of two. Each takes 64 bytes in
       *         every object, so in every voice of a synth. */
      explicit controlTurns(std::size_t places) : turns_(places) {}

      /** @brief Has ``Owner::Carry(number, thread)`` send @p number: now, or on the thread
       *         that is busy here. */
      template <typename Owner>
      void Send(Owner& owner, const controlNumber& number, YSE::THREAD thread) {
        if (turns_.Nested()) {
          owner.Carry(number, thread);
          return;
        }
        carrier<Owner> carries{owner};
        if (turns_.Enter()) {
          owner.Carry(number, thread);
          turns_.Leave(carries, thread);
          return;
        }
        if (!turns_.PushNewest(number)) dropped_.fetch_add(1, std::memory_order_relaxed);
        turns_.Settle(carries, thread);
      }

      /** @brief How often a number gave way to a later one. Any thread; diagnostics and
       *         tests only. */
      std::uint64_t Dropped() const {
        return dropped_.load(std::memory_order_relaxed);
      }

    private:
      // So that an object has no more to do than send.
      template <typename Owner> struct carrier {
        Owner& owner;
        void Carry(const controlNumber& number, YSE::THREAD thread) {
          owner.Carry(number, thread);
        }
        void CatchUp(unsigned, YSE::THREAD) {} // nothing is ever owed
      };

      messageTurns<controlNumber> turns_;
      std::atomic<std::uint64_t> dropped_{0};
    };

  } // namespace PATCHER
} // namespace YSE
