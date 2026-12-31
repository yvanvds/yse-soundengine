#pragma once
#include "../../headers/constants.hpp"
#include "messageScheduler.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief Regular ticks on the block clock of a patcher (issue #1479).
     *
     *  In the copy of a patch that a synth voice plays, ``.metro`` in
     *  milliseconds and ``.clocker`` run on this and not on the timer thread:
     *  that has places for a limited number of timers, and it goes on while the
     *  voice is silent. A tick comes in the first block at or after its time.
     *  The time of the next one is counted from the *planned* time of this one,
     *  so the rounding does not add up.
     *
     *  Not thread-safe: the owner calls everything under its own guard. Nothing
     *  allocates or waits. One message on the scheduler at a time, armed for
     *  the owner with ``TAG``.
     */
    class blockTicker {
    public:
      static constexpr int TAG = 1;

      /** @brief The first tick comes @p ms from now. */
      void Start(messageScheduler* scheduler, pObject* owner, int ms) {
        Stop(scheduler);
        if (scheduler == nullptr) return;
        on_ = true;
        last_ = static_cast<double>(scheduler->Now());
        step_ = Blocks(ms);
        Arm(*scheduler, owner);
      }

      void Stop(messageScheduler* scheduler) {
        on_ = false;
        if (pending_ != 0 && scheduler != nullptr) scheduler->Cancel(pending_);
        pending_ = 0;
      }

      /** @brief A new interval: the next tick comes that long after the last
       *         one, or in the next block when that is past. */
      void Retime(messageScheduler* scheduler, pObject* owner, int ms) {
        if (!on_ || scheduler == nullptr || Blocks(ms) == step_) return;
        step_ = Blocks(ms);
        last_ = std::max(last_, static_cast<double>(scheduler->Now()) - step_);
        scheduler->Cancel(pending_);
        Arm(*scheduler, owner);
      }

      /** @brief A message with ``TAG`` came: how many ticks are due, at most
       *         @p most, and the next message is armed. An interval stored
       *         meanwhile counts from here on. */
      int Take(messageScheduler* scheduler, pObject* owner, int ms, int most) {
        // Started again while this message was on its way: the next one is armed.
        if (scheduler == nullptr || scheduler->Pending(pending_)) return 0;
        pending_ = 0;
        if (!on_) return 0;
        const double passed = (static_cast<double>(scheduler->Now()) - last_) / step_;
        const double due = passed > 0.0 ? std::floor(passed + ROUNDING) : 0.0;
        last_ += due * step_;
        step_ = Blocks(ms);
        Arm(*scheduler, owner);
        return due < static_cast<double>(most) ? static_cast<int>(due) : most;
      }

      /** @brief A message with ``TAG`` came that ``Take`` was not called for. It
       *         comes again in the next block. */
      void Again(messageScheduler* scheduler, pObject* owner) {
        if (!on_ || scheduler == nullptr || scheduler->Pending(pending_)) return;
        Arm(*scheduler, owner);
      }

    private:
      // Below what a block can tell apart: keeps 3 * 0.1 from ending up under a
      // whole block and the tick a block late.
      static constexpr double ROUNDING = 1.0e-6;

      static double Blocks(int ms) {
        return static_cast<double>(ms > 0 ? ms : 1) * static_cast<double>(SAMPLERATE) /
               (1000.0 * static_cast<double>(STANDARD_BUFFERSIZE));
      }

      void Arm(messageScheduler& scheduler, pObject* owner) {
        const double due = std::ceil(last_ + step_ - ROUNDING);
        pending_ = scheduler.ScheduleBangAtBlock(owner, TAG, static_cast<std::uint64_t>(due));
      }

      bool on_ = false;
      // The planned time of the last tick, or of the start, and the interval.
      // Both in blocks.
      double last_ = 0.0;
      double step_ = 1.0;
      messageScheduler::Handle pending_ = 0;
    };

  } // namespace PATCHER
} // namespace YSE
