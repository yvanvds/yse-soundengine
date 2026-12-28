/*
  ==============================================================================

    componentDrift.cpp
    See componentDrift.hpp and issue #1593.

  ==============================================================================
*/

#include "componentDrift.hpp"

#include <cmath>

#include "../headers/constants.hpp"
#include "../utils/misc.hpp"

namespace YSE {
  namespace SYNTH {

    // How much of a range is for the fixed deviation; the rest is for the movement.
    static constexpr Flt FIXED = 0.7f;
    // The time of a movement one way, in seconds. It is there and back in twice that.
    static constexpr Flt SHORTEST = 1.f;
    static constexpr Flt LONGEST = 2.5f;

    componentDrift::componentDrift(UInt seed) : state(RANDOM::Mix(static_cast<U64>(seed) << 32)) {
      for (part& p : pitches)
        Set(p);
      for (part& p : widths)
        Set(p);
      Set(cutoffs);
      Set(resonances);
      for (part& p : times)
        Set(p);
      Set(levels);
    }

    Flt componentDrift::Draw() {
      const U64 bits = RANDOM::Mix(state++);
      return static_cast<Flt>(bits >> 40) * (1.f / 16777215.f); // 24 bits
    }

    void componentDrift::Set(part& p) {
      p.fixed = 2.f * Draw() - 1.f;
      p.from = 2.f * Draw() - 1.f;
      p.to = 2.f * Draw() - 1.f;
      p.seconds = SHORTEST + (LONGEST - SHORTEST) * Draw();
    }

    void componentDrift::Move(part& p, Flt range, Flt seconds) {
      p.passed += seconds;
      if (p.passed >= p.seconds) {
        p.passed = 0.f;
        p.from = p.to;
        p.to = 2.f * Draw() - 1.f;
        p.seconds = SHORTEST + (LONGEST - SHORTEST) * Draw();
      }
      // It leaves and arrives without a corner.
      const Flt x = p.passed / p.seconds;
      const Flt moved = p.from + (p.to - p.from) * (x * x * (3.f - 2.f * x));
      p.now = range * (FIXED * p.fixed + (1.f - FIXED) * moved);
    }

    void componentDrift::advance(Flt amount, UInt samples) {
      if (!(amount > 0.f)) { // also when it is not a number
        if (still) return;
        for (part& p : pitches)
          p.now = 0.f;
        for (part& p : widths)
          p.now = 0.f;
        for (part& p : times)
          p.now = 0.f;
        cutoffs.now = 0.f;
        resonances.now = 0.f;
        levels.now = 0.f;
        gain = 1.f;
        still = true;
        return;
      }
      if (amount > 1.f) amount = 1.f;
      still = false;
      const Flt seconds = static_cast<Flt>(samples) / static_cast<Flt>(SAMPLERATE);
      for (part& p : pitches)
        Move(p, amount * PITCH, seconds);
      for (part& p : widths)
        Move(p, amount * WIDTH, seconds);
      Move(cutoffs, amount * CUTOFF, seconds);
      Move(resonances, amount * RESONANCE, seconds);
      for (part& p : times)
        Move(p, amount * TIME, seconds);
      Move(levels, amount * LEVEL, seconds);
      gain = std::exp(levels.now * 0.11512925464970228f); // ln(10) / 20
    }

  } // namespace SYNTH
} // namespace YSE
