/*
  ==============================================================================

    saturation.hpp
    Saturation, distortion and wavefolding as an insert (issue #1589).

  ==============================================================================
*/

#ifndef YSE_DSP_MODULES_SATURATION_HPP
#define YSE_DSP_MODULES_SATURATION_HPP

#include <array>
#include <cstddef>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"
#include "../dspObject.hpp"
#include "../operators/saturator.hpp"
#include "../perChannel.hpp"

namespace YSE {
  namespace DSP {
    namespace MODULES {

      /**
       *  @brief Saturation, distortion or wavefolding as a chainable ``dspObject``.
       *
       *  @code
       *  DSP::MODULES::saturation warmth;
       *  warmth.shape(DSP::saturator::ASYMMETRIC).drive(12.f).output(-3.f);
       *  warmth.impact(0.5f);
       *  drums.setDSP(&warmth);
       *  @endcode
       *
       *  It has a ``DSP::saturator`` for each channel, and that class describes the shapes
       *  and the settings. Set them from one thread; a drive, bias or output level moves to
       *  its new value in 128 samples.
       *
       *  The inherited ``impact()`` mixes the dry signal with the saturated one, and 1 (the
       *  default) is only the saturated one. The dry signal is delayed by ``latency()``, so
       *  that the two line up. So the output is that late at each ``impact()``.
       *
       *  It allocates in ``prepare()``. A block longer than ``STANDARD_BUFFERSIZE`` is processed
       *  in pieces.
       */
      class API saturation : public dspObject {
      public:
        saturation();
        ~saturation() override = default;

        /** @brief The curve; ``DSP::saturator::SOFT`` until it is set. */
        saturation& shape(saturator::SHAPE which);
        saturator::SHAPE shape() const;

        /** @brief How hard the signal is pushed into the curve, in dB, held to -24 to 48. A
         *         number that is not finite is ignored, here and below. */
        saturation& drive(Flt decibels);
        Flt drive() const;

        /** @brief Where on the curve silence is, held to -2 to 2. It gives even harmonics. */
        saturation& bias(Flt amount);
        Flt bias() const;

        /** @brief The level after the curve in dB, held to -60 to 24. */
        saturation& output(Flt decibels);
        Flt output() const;

        /** @brief How many times faster the inside runs, against tones that are not in tune:
         *         1, 2 or 4, and 2 until it is set. Another number is brought down to the
         *         nearest of these, and 0 becomes 1.
         *
         *  A new factor changes the latency and clears the state, so there can be a click. */
        saturation& oversampling(UInt times);
        UInt oversampling() const;

        /** @brief How much later than its input the output is, in samples, at the oversampling
         *         as set. */
        UInt latency() const;

        /** @brief dspObject lifecycle hook. Nothing to do: see ``prepare``. */
        void create() override;

        /** @brief dspObject lifecycle hook — makes a saturator for each channel. */
        void prepare(UInt channels) override;

        /** @brief dspObject audio-thread entry point. */
        void process(MULTICHANNELBUFFER& buffer) override;

      private:
        // As long as a power of 2 that is more than the longest latency.
        static constexpr std::size_t LINE = 64;

        struct channelState {
          saturator saturate;
          std::array<Flt, LINE> line{}; // the dry signal
          std::size_t at = 0;
          void clear();
        };

        void piece(channelState& state, DSP::buffer& x);

        aInt parmShape;
        aFlt parmDrive; // dB
        aFlt parmBias;
        aFlt parmOutput; // dB
        aUInt parmOversampling;

        std::array<UInt, 3> latencies; // for a factor of 1, 2 and 4
        perChannel<channelState> channels;
        DSP::buffer part; // a piece of a longer block
      };

    } // namespace MODULES
  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_MODULES_SATURATION_HPP
