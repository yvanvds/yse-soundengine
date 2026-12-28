/*
  ==============================================================================

    componentDrift.hpp
    The small differences between the voices of an analog synth, and their slow
    changes (issue #1593).

  ==============================================================================
*/

#ifndef YSE_SYNTH_COMPONENTDRIFT_HPP
#define YSE_SYNTH_COMPONENTDRIFT_HPP

#include <array>
#include <cstddef>

#include "../headers/defines.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief How far the parts of one voice are from what they should be, as in an
     *         analog synth: no two voices are the same, and none stays the same.
     *
     *  Every part has a fixed deviation, which is drawn when the voice is made, and
     *  a slow movement around it, that goes up and down once in two to five
     *  seconds. Together they stay within the ranges below.
     *
     *  Give each voice one of its own, with a seed of its own, and ask it in each
     *  block. The amount is best a parameter that the voices share:
     *
     *  @code
     *  drift.advance(patch->drift.load(), STANDARD_BUFFERSIZE);
     *  const Flt hz = getFrequency() * std::exp2((detune + drift.pitch(0)) / 12.f);
     *  filter.cutoff(cutoff * std::exp2(drift.cutoff() / 12.f));
     *  @endcode
     *
     *  With an amount of 0 every deviation is exactly 0 and every factor exactly 1,
     *  so the voice sounds as it does without this class. The same seed, amounts and
     *  blocks give the same movement.
     *
     *  Nothing allocates or locks. Use it from one thread at a time.
     */
    class API componentDrift {
    public:
      static constexpr int OSCILLATORS = 4; ///< The most that a voice can have.
      static constexpr int ENVELOPES = 2; ///< Likewise.

      // The ranges, up and down, at an amount of 1: a synth that needs a service.
      static constexpr Flt PITCH = 0.1f; ///< In semitones, for each oscillator.
      static constexpr Flt WIDTH = 0.03f; ///< Of a pulse, in cycles, for each oscillator.
      static constexpr Flt CUTOFF = 1.f; ///< In semitones.
      static constexpr Flt RESONANCE = 0.05f; ///< Where 1 is all of it.
      static constexpr Flt TIME = 0.15f; ///< Of all the times of an envelope, as a part of them.
      static constexpr Flt LEVEL = 0.7f; ///< In dB.

      /** @brief The parts of one voice. Another @p seed is another voice. For one that
       *         ``YSE::RandomSeed()`` repeats, derive it from the seed of the prototype and
       *         the number of the clone, as ``vaVoice`` does. */
      explicit componentDrift(UInt seed);

      /** @brief Move on by one block.
       *
       *  @param amount   From 0, for none, to 1. At 0 everything stands still.
       *  @param samples  The length of the block. */
      void advance(Flt amount, UInt samples);

      /** @brief What to add to the pitch of @p oscillator, from 0, in semitones. */
      Flt pitch(int oscillator) const {
        return pitches[static_cast<std::size_t>(oscillator)].now;
      }
      /** @brief What to add to the pulse width of @p oscillator, in cycles. */
      Flt width(int oscillator) const {
        return widths[static_cast<std::size_t>(oscillator)].now;
      }
      /** @brief What to add to the cutoff, in semitones. */
      Flt cutoff() const {
        return cutoffs.now;
      }
      /** @brief What to add to the resonance. */
      Flt resonance() const {
        return resonances.now;
      }
      /** @brief The factor for the times of @p envelope, from 0. */
      Flt time(int envelope) const {
        return 1.f + times[static_cast<std::size_t>(envelope)].now;
      }
      /** @brief The factor for the level. */
      Flt level() const {
        return gain;
      }

    private:
      struct part {
        Flt fixed = 0.f; // of the range, as the two below
        Flt from = 0.f;
        Flt to = 0.f;
        Flt seconds = 1.f; // from the one to the other
        Flt passed = 0.f; // of those
        Flt now = 0.f; // the deviation, with the amount
      };

      Flt Draw(); // from 0 to 1
      void Set(part& p);
      void Move(part& p, Flt range, Flt seconds);

      U64 state;
      bool still = true; // every deviation is 0
      std::array<part, OSCILLATORS> pitches;
      std::array<part, OSCILLATORS> widths;
      part cutoffs;
      part resonances;
      std::array<part, ENVELOPES> times;
      part levels;
      Flt gain = 1.f;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_COMPONENTDRIFT_HPP
