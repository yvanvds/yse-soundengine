/*
  ==============================================================================

    vaADSR.cpp
    See vaADSR.hpp.

  ==============================================================================
*/

#include "vaADSR.hpp"

#include <algorithm>

namespace YSE {
  namespace SYNTH {

    void vaADSR::configure(Flt attack, Flt decay, Flt sustain, Flt release, Flt sampleRate) {
      sr = sampleRate > 1.f ? sampleRate : 48000.f;
      sus = std::clamp(sustain, 0.f, 1.f);
      const Flt eps = 1e-4f;
      const Flt a = attack > eps ? attack : eps;
      const Flt d = decay > eps ? decay : eps;
      aInc = 1.f / (a * sr);
      dInc = (1.f - sus) / (d * sr);
      rSec = release > eps ? release : eps;
    }

    void vaADSR::gateOn() {
      stage = ATTACK;
    }

    void vaADSR::gateOff() {
      rInc = lvl / (rSec * sr);
      if (rInc < 1e-9f) rInc = 1e-9f;
      stage = RELEASE;
    }

    Flt vaADSR::tick() {
      switch (stage) {
      case ATTACK:
        lvl += aInc;
        if (lvl >= 1.f) {
          lvl = 1.f;
          stage = DECAY;
        }
        break;
      case DECAY:
        lvl -= dInc;
        if (lvl <= sus) {
          lvl = sus;
          stage = SUSTAIN;
        }
        break;
      case SUSTAIN:
        lvl = sus;
        break;
      case RELEASE:
        lvl -= rInc;
        if (lvl <= 0.f) {
          lvl = 0.f;
          stage = IDLE;
        }
        break;
      case IDLE:
      default:
        lvl = 0.f;
        break;
      }
      return lvl;
    }

    void vaADSR::advance(int n) {
      for (int i = 0; i < n; i++)
        tick();
    }

  } // namespace SYNTH
} // namespace YSE
