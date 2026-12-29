/*
  ==============================================================================

    vaADSR.hpp
    The envelope of vaVoice (issue #175) and wavetableVoice (issue #1598).

  ==============================================================================
*/

#ifndef YSE_SYNTH_VAADSR_HPP
#define YSE_SYNTH_VAADSR_HPP

#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief Lightweight real-time linear ADSR.
     *
     *  A minimal segment-based envelope used for both the amplitude and filter
     *  contours. Unlike ``DSP::ADSRenvelope`` (breakpoint list + an allocating
     *  ``generate()``), this recomputes its per-sample slopes from the current
     *  patch times every block, so envelope times are live-settable with no
     *  allocation — exactly what the shared ``vaParams`` requires. Internal to
     *  ``vaVoice`` and ``wavetableVoice``.
     */
    class vaADSR {
    public:
      /** @brief (Re)compute per-sample slopes from times (seconds) + sustain. */
      void configure(Flt attack, Flt decay, Flt sustain, Flt release, Flt sampleRate);

      /** @brief Begin the attack segment (from the current level — no click). */
      void gateOn();

      /** @brief Begin the release segment from the current level. */
      void gateOff();

      /** @brief Advance one sample and return the new level. */
      Flt tick();

      /** @brief Advance ``n`` samples (block-rate use). */
      void advance(int n);

      /** @brief Current level in [0, 1]. */
      Flt level() const {
        return lvl;
      }

      /** @brief Whether the envelope has returned to rest after a release. */
      bool idle() const {
        return stage == IDLE;
      }

      /** @brief Reset to rest (level 0). */
      void reset() {
        stage = IDLE;
        lvl = 0.f;
      }

    private:
      enum Stage { IDLE, ATTACK, DECAY, SUSTAIN, RELEASE };
      Stage stage = IDLE;
      Flt lvl = 0.f;
      Flt sus = 0.7f;
      Flt aInc = 1.f; // per-sample attack slope (toward 1)
      Flt dInc = 1.f; // per-sample decay slope (toward sustain)
      Flt rSec = 0.1f; // release time in seconds (rate resolved at gateOff)
      Flt rInc = 1.f; // per-sample release slope (toward 0)
      Flt sr = 48000.f;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_VAADSR_HPP
