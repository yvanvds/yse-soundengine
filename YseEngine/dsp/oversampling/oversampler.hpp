/*
  ==============================================================================

    oversampler.hpp
    Runs a nonlinear stage at 2, 4 or 8 times the sample rate (issue #1587).

    No code was taken over. The filters are our own, see oversampler.cpp.

  ==============================================================================
*/

#ifndef YSE_DSP_OVERSAMPLING_OVERSAMPLER_HPP
#define YSE_DSP_OVERSAMPLING_OVERSAMPLER_HPP

#include <array>
#include <cstddef>
#include <vector>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief Lets a part of your DSP code run at 2, 4 or 8 times the sample rate, so
     *         that it does not alias.
     *
     *  Code that bends a signal, such as a saturator, makes new partials. Those above
     *  half the sample rate fold back as tones that are not in tune with the rest. At a
     *  higher rate there is room for them, and the way back filters them out.
     *
     *  @code
     *  DSP::oversampler over(4);                // setup: allocates
     *
     *  DSP::buffer& fast = over.up(input);      // each block: 4 times as many samples
     *  Flt* x = fast.getPtr();
     *  for (UInt i = 0; i < fast.getLength(); ++i)
     *    x[i] = std::tanh(3.f * x[i]);
     *  DSP::buffer& output = over.down();       // as long as the input
     *  @endcode
     *
     *  **Use.** Call ``up()`` once for each block, change the samples of the buffer it
     *  returns in place, and then call ``down()`` once. Code in between that computes
     *  coefficients from a frequency has to use ``rate()``, not ``SAMPLERATE``.
     *
     *  **Which factor.** A curve of the third order needs no more than 2. The harder the
     *  curve, the more partials there are, and the higher the factor has to be. The cost
     *  goes up with it, mostly that of your own code.
     *
     *  **Latency.** The output is ``latency()`` samples late: 0 for a factor of 1, 27
     *  for 2, 31 for 4 and 32 for 8. All frequencies are equally late, so a dry signal
     *  that is delayed by as much lines up with it.
     *
     *  **Quality.** The filters are fixed relative to the sample rate, and there is
     *  nothing to update when it changes. At 44.1 kHz everything up to 18 kHz passes
     *  within 0.01 dB. A tone in that range leaves an image at the inner rate of at most
     *  -85 dB, and one that would fold back into it is as far down. Between 18 kHz and
     *  half the sample rate the level falls, to -12 dB, and something can fold back
     *  there. At another rate these frequencies move along: 19.6 kHz at 48 kHz.
     *
     *  **Bad input.** A sample that is NaN or infinite spoils the output for about
     *  twice the latency, and is then gone. Nothing feeds back here.
     *
     *  Only the constructor allocates. A block has 1 to ``STANDARD_BUFFERSIZE`` samples,
     *  and how a signal is cut into blocks makes no difference. Each channel needs an
     *  object of its own. Use it from one thread at a time.
     */
    class API oversampler {
    public:
      /** @brief The largest factor there is. */
      static constexpr UInt HIGHEST_FACTOR = 8;

      /** @brief An oversampler that starts at its largest factor.
       *
       *  Allocates.
       *
       *  @param largestFactor  1, 2, 4 or 8. Another number is brought down to the
       *                        nearest of these, and 0 becomes 1. */
      explicit oversampler(UInt largestFactor = 2);

      /** @brief One with the same factors and memory, but without the signal so far: for
       *         a voice that is cloned. Allocates. */
      oversampler(const oversampler& other);
      oversampler& operator=(const oversampler&) = delete;

      /** @brief How many times faster the inside runs: 1, 2, 4 or 8, but not more than
       *         the constructor was given. Another number is brought down as there.
       *
       *  A factor of 1 passes the signal as it is, without latency. Safe on the audio
       *  thread, between ``down()`` and the next ``up()``. A new factor clears the state,
       *  so there can be a click. The same one again does nothing. */
      oversampler& factor(UInt times);

      /** @brief The factor in use. */
      UInt factor() const {
        return times;
      }

      /** @brief The largest factor that was given to the constructor. */
      UInt largestFactor() const {
        return UInt{1} << stages.size();
      }

      /** @brief The delay of ``up()`` and ``down()`` together, in samples at
       *         ``SAMPLERATE``. It is a whole number, and larger for a larger factor. */
      UInt latency() const {
        return delay;
      }

      /** @brief The sample rate on the inside, in Hz: ``factor()`` times
       *         ``SAMPLERATE``. */
      UInt rate() const {
        return SAMPLERATE * times;
      }

      /** @brief Forget the signal so far. */
      oversampler& clear();

      /** @brief Bring a block to the higher rate.
       *
       *  @param in  At most ``STANDARD_BUFFERSIZE`` samples are used. It is not changed.
       *  @return    ``factor()`` times as many samples, to be changed in place. Don't
       *             resize it. It belongs to this object. */
      buffer& up(buffer& in);

      /** @brief Bring what is in the buffer of ``up()`` back to the sample rate.
       *
       *  It uses that buffer as a workspace, so its contents are gone afterwards.
       *
       *  @return  As many samples as the last ``up()`` was given. It belongs to this
       *           object, and is valid until the next call. */
      buffer& down();

    private:
      // From one rate to twice that rate, and back. Each of these arrays starts with the
      // end of the previous block, as far as the filter needs it.
      struct stage {
        std::vector<Flt> low; // on the way up
        std::vector<Flt> even; // on the way down, every second sample
        std::vector<Flt> odd; // and the ones between
        Flt held = 0.f; // the last sample, for `late`
        bool late = false; // the way down waits a sample, see factor()
      };

      std::vector<stage> stages; // the first one is at the sample rate
      buffer inner;
      buffer output;
      UInt times = 1;
      UInt delay = 0;
      UInt count = STANDARD_BUFFERSIZE; // the length of the last block
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_OVERSAMPLING_OVERSAMPLER_HPP
