/*
  ==============================================================================

    saturator.hpp
    A waveshaper with drive and bias that hardly aliases (issue #1589).

    No code was taken over. See saturator.cpp for the paper behind it.

  ==============================================================================
*/

#ifndef YSE_DSP_OPERATORS_SATURATOR_HPP
#define YSE_DSP_OPERATORS_SATURATOR_HPP

#include <array>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"
#include "../filters/rampSmooth.hpp"
#include "../oversampling/oversampler.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief Bends a signal along a curve, for warmth, distortion or wavefolding, with
     *         hardly any of the tones out of tune that a plain waveshaper makes.
     *
     *  @code
     *  DSP::saturator saturate(DSP::saturator::ASYMMETRIC);  // setup: allocates
     *  saturate.drive(18.f).output(-3.f);
     *  DSP::buffer& output = saturate(input);                // each block
     *  @endcode
     *
     *  **Shapes.** With ``v`` for the input times the drive, plus the bias:
     *
     *  - ``SOFT``: ``tanh(v)``. Goes gradually to -1 and 1, and makes odd harmonics.
     *  - ``HARD``: ``v``, cut off at -1 and 1. Clean until there, and then harsh.
     *  - ``ASYMMETRIC``: ``9/8 (tanh(v + ln(2)/2) - 1/3)``. A soft curve around another
     *    point, which goes to 0.75 above and to -1.5 below. That makes even harmonics too.
     *  - ``FOLD``: ``sin(v)``. A loud signal folds back, again and again as it gets louder.
     *
     *  **Level.** At 0 dB of drive and without bias, a small signal comes out at its own
     *  level, for every shape. ``output()`` sets the level after the curve.
     *
     *  **Bias.** Moves the signal along the curve, in the units of ``v``. It gives even
     *  harmonics to every shape. What the curve makes of the bias alone is taken away, so
     *  silence stays silence. With a bias beyond 1, ``HARD`` does not let a small signal
     *  through at all.
     *
     *  **Offset.** An asymmetric curve gives a tone a constant offset, which grows with its
     *  level. For ``ASYMMETRIC``, and for every shape with a bias, a filter takes it away
     *  that follows the average, below 2 Hz. A tone of 100 Hz or more changes by less than
     *  0.1 % of its level. The other shapes don't have this filter without a bias, so they
     *  bend a very slow signal exactly too.
     *
     *  **Aliasing.** Each sample is the average of the curve on the way from the last input
     *  to this one, and the inside runs at 1, 2 or 4 times the sample rate: see
     *  ``oversampling()``.
     *
     *  **Response.** A small signal keeps its level within 0.1 dB up to 18 kHz at
     *  44.1 kHz. With a factor of 1 that is 0.3 dB up to 15 kHz.
     *
     *  **Changes.** A drive, bias or output level that is set as a number moves there in
     *  128 samples. The drive and the bias can also be a signal, which is read for each
     *  sample. The first block after the constructor or ``clear()`` starts at the values as
     *  they are set.
     *
     *  **Latency.** ``latency()`` samples: 29 at the default factor. All frequencies are
     *  equally late, so a dry signal that is delayed by as much lines up with it.
     *
     *  Only the constructors allocate. A block has at most ``STANDARD_BUFFERSIZE``
     *  samples, and how a signal is cut into blocks makes no difference as long as the
     *  settings stay the same. Each channel needs an object of its own. Use it from one
     *  thread at a time.
     */
    class API saturator {
    public:
      /** @brief The curve; see the class description. */
      enum SHAPE : Int {
        SOFT = 0,
        HARD = 1,
        ASYMMETRIC = 2,
        FOLD = 3,
      };

      static constexpr Flt LOWEST_DRIVE = -24.f; ///< In dB.
      static constexpr Flt HIGHEST_DRIVE = 48.f; ///< In dB.
      static constexpr Flt HIGHEST_BIAS = 2.f; ///< The lowest is the opposite.
      static constexpr Flt LOWEST_OUTPUT = -60.f; ///< In dB.
      static constexpr Flt HIGHEST_OUTPUT = 24.f; ///< In dB.

      /** @brief The oversampling until it is set. */
      static constexpr UInt DEFAULT_OVERSAMPLING = 2;

      /** @brief One with a drive and an output of 0 dB and no bias. Allocates. */
      explicit saturator(SHAPE shape = SOFT);

      /** @brief One with the same settings, but without the signal so far: for a voice that
       *         is cloned. Allocates. */
      saturator(const saturator& other);
      saturator& operator=(const saturator&) = delete;

      /** @brief Another curve. There can be a click if a signal is playing. */
      saturator& shape(SHAPE which);

      /** @brief The drive in dB, held to -24 to 48. A number that is not finite is ignored,
       *         here and below. */
      saturator& drive(Flt decibels);

      /** @brief The bias, held to -2 to 2. */
      saturator& bias(Flt amount);

      /** @brief The level after the curve in dB, held to -60 to 24. */
      saturator& output(Flt decibels);

      /** @brief How many times faster the inside runs: 1, 2 or 4. Another number is brought
       *         down to the nearest of these, and 0 becomes 1.
       *
       *  For a sine of 5 kHz at 24 dB of drive and a sample rate of 44.1 kHz, the strongest
       *  tone that is not in tune is lower than that of the formula alone, by at least 5 dB
       *  with 1, 16 dB with 2 and 39 dB with 4. ``FOLD`` is the worst with 2, and with the
       *  other shapes that is 26 dB.
       *
       *  A new factor clears the state and changes the latency. The same one again does
       *  nothing. */
      saturator& oversampling(UInt times);

      /** @brief Forget the signal so far. The next block starts at the values as set. */
      saturator& clear();

      SHAPE shape() const {
        return curve;
      }
      /** @brief The drive as last set. A signal does not change it, here and below. */
      Flt drive() const {
        return driveDecibels;
      }
      Flt bias() const {
        return biasAmount;
      }
      Flt output() const {
        return outputDecibels;
      }
      UInt oversampling() const {
        return over.factor();
      }

      /** @brief The delay in samples. It depends on the oversampling only. */
      UInt latency() const;

      /** @brief One block.
       *
       *  @param in           Not changed. A sample that is NaN counts as 0, and one that is
       *                      infinite as very loud.
       *  @param driveSignal  The drive in dB for each sample, or null for the number.
       *  @param biasSignal   The bias, likewise.
       *  @return  As many samples as the shortest of these. It belongs to this object, and is
       *           valid until the next call. */
      buffer& operator()(buffer& in, buffer* driveSignal = nullptr, buffer* biasSignal = nullptr);

    private:
      static constexpr std::size_t PAST = 7; // samples that the filter in front looks back

      void Bend(Flt* x, UInt length, const Flt* bias, bool steady);
      void TakeOffset(Flt* y, UInt length, const Flt* bias);

      SHAPE curve = SOFT;
      Flt driveDecibels = 0.f;
      Flt biasAmount = 0.f;
      Flt outputDecibels = 0.f;
      // The same as factors, which is what the ramps go to.
      Flt driveGain = 1.f;
      Flt outputGain = 1.f;
      rampSmooth::state driveRamp;
      rampSmooth::state biasRamp;
      rampSmooth::state outputRamp;
      bool fresh = true; // no block since clear()

      oversampler over;
      buffer driven; // the input at the sample rate, with the drive

      // The end of the last block.
      std::array<Flt, PAST> past{};
      Flt lastInput = 0.f; // what went into the curve, without the bias
      Flt lastBias = 0.f;

      // The filter that follows the offset.
      Dbl slow1 = 0.0;
      Dbl slow2 = 0.0;
      Dbl slowness = 0.0;
      UInt slownessRate = 0; // the sample rate it is for
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_OPERATORS_SATURATOR_HPP
