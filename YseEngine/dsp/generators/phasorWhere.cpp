#include "phasorWhere.hpp"
#include "phaseStep.hpp"

#include <cmath>

namespace {
  using YSE::DSP::buffer;

  inline UInt Clamp(UInt length) {
    return length > YSE::STANDARD_BUFFERSIZE ? YSE::STANDARD_BUFFERSIZE : length;
  }

  // Within the capacity set in the constructor: no allocation.
  inline void Fit(buffer& b, UInt length) {
    if (b.getLength() != length) b.resize(length);
  }

  // Milliseconds per sample at the live sample rate (0 if it is not set).
  inline Dbl MsPerSample() {
    const Dbl rate = static_cast<Dbl>(YSE::SAMPLERATE);
    return rate > 0.0 ? 1000.0 / rate : 0.0;
  }

  // The part of the cycle done at input x, for a ramp moving in `direction`.
  inline Dbl Done(int direction, Flt x) {
    const Dbl xd = static_cast<Dbl>(x);
    return direction > 0 ? xd : 1.0 - xd;
  }

  // A step of `size` cycles is in keeping with a ramp moving `speed` cycles a
  // sample when it is at most twice as far, plus 2^-22 of a cycle (four
  // floats just below 1) for the rounding of float phases: a slow phasor's
  // last sample before the reset is clamped to the float below 1 (#1380),
  // which can make the steps round it nearly three times the one before. A
  // further step is a jump of the phase, or the first step of a speed-up
  // (#1381).
  constexpr Dbl JUMP_RATIO = 2.0;
  constexpr Dbl STEP_ROUNDING = 1.0 / 4194304.0;

  inline bool InKeeping(Dbl size, Dbl speed) {
    return size <= JUMP_RATIO * speed + STEP_ROUNDING;
  }
} // namespace

namespace YSE {
  namespace DSP {

    phasorWhere::phasorWhere()
      : elapsedOutput(STANDARD_BUFFERSIZE), remainingOutput(STANDARD_BUFFERSIZE) {}

    void phasorWhere::Step(Flt in, Dbl& elapsedOut, Dbl& remainingOut) {
      const Flt x = std::isfinite(in) ? static_cast<Flt>(phaseStep::Wrap(in)) : previous;
      if (started) {
        const phaseStep::step s = phaseStep::Of(previous, x);
        if (s.delta != 0.0) {
          const int moved = s.delta > 0.0 ? 1 : -1;
          const Dbl size = std::fabs(s.delta);
          if (speed == 0.0 || InKeeping(size, speed)) {
            // The first step, or one at about the known speed. A wrap or a
            // turn starts a new cycle: from the wrap, the reset lies
            // progress / speed samples back; without one, that is the
            // estimate.
            const bool restart = s.wrap != 0 || moved != direction || speed == 0.0;
            direction = moved;
            speed = size;
            elapsed = restart ? Done(direction, x) / speed : elapsed + 1.0;
            pending = false;
          } else if (pending && moved == pendingDirection && InKeeping(size, pendingSpeed) &&
                     InKeeping(pendingSpeed, size)) {
            // A second fast step like the one before: the ramp did speed up,
            // so take the speed and the elapsed time that step implied.
            direction = moved;
            speed = size;
            elapsed = s.wrap != 0 ? Done(direction, x) / speed : pendingElapsed + 1.0;
            pending = false;
          } else {
            // Far faster than the ramp moves: a jump of the phase until the
            // next step shows otherwise. Keep the speed and direction, and
            // estimate elapsed from where the phase landed.
            pending = true;
            pendingDirection = moved;
            pendingSpeed = size;
            pendingElapsed =
                s.wrap != 0 || moved != direction ? Done(moved, x) / size : elapsed + 1.0;
            elapsed = Done(direction, x) / speed;
          }
        } else if (speed > 0.0) {
          elapsed += 1.0;
          pendingElapsed += 1.0;
        }
      }
      previous = x;
      started = true;

      if (speed == 0.0) {
        elapsedOut = 0.0;
        remainingOut = 0.0;
        return;
      }
      elapsedOut = elapsed;
      remainingOut = (1.0 - Done(direction, x)) / speed;
    }

    Flt phasorWhere::process(Flt phase) {
      const Dbl ms = MsPerSample();
      Dbl e = 0.0;
      Dbl r = 0.0;
      Step(phase, e, r);
      currentRemaining = static_cast<Flt>(r * ms);
      return static_cast<Flt>(e * ms);
    }

    buffer& phasorWhere::operator()(buffer& phase) {
      const UInt length = Clamp(phase.getLength());
      Fit(elapsedOutput, length);
      Fit(remainingOutput, length);
      const Dbl ms = MsPerSample();
      const Flt* in = phase.getPtr();
      Flt* e = elapsedOutput.getPtr();
      Flt* r = remainingOutput.getPtr();
      for (UInt i = 0; i < length; ++i) {
        Dbl elapsedSamples = 0.0;
        Dbl remainingSamples = 0.0;
        Step(in[i], elapsedSamples, remainingSamples);
        e[i] = static_cast<Flt>(elapsedSamples * ms);
        r[i] = static_cast<Flt>(remainingSamples * ms);
      }
      if (length > 0) currentRemaining = r[length - 1];
      return elapsedOutput;
    }

  } // namespace DSP
} // namespace YSE
