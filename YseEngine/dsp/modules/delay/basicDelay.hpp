/*
  ==============================================================================

    basicDelay.hpp
    Created: 30 Sep 2015 4:40:17pm
    Author:  yvan

  ==============================================================================
*/

#ifndef BASICDELAY_HPP_INCLUDED
#define BASICDELAY_HPP_INCLUDED

#include "../../../headers/defines.hpp"
#include "../../dspObject.hpp"
#include "../../delay.hpp"
#include "../../perChannel.hpp"
#include <cstddef>

namespace YSE {
  namespace DSP {
    namespace MODULES {

      /**
       *  @brief Three-tap delay packaged as a chainable ``dspObject``.
       *
       *  Reads the same delay line at up to three offsets, each with its own
       *  time and gain. Use ``highPassDelay`` / ``lowPassDelay`` for the same
       *  effect with a filter in the feedback path.
       *
       *  Processes every channel of the multichannel buffer independently, each
       *  with its own delay line (see the N-channel contract on
       *  ``dspObject::process``).
       *
       *  Tap times are limited to ``MAX_DELAY_MS``. ``prepare`` allocates the
       *  lines, for that time at ``DSP::delay::HIGHEST_SAMPLERATE``, so
       *  ``process`` allocates nothing when the sample rate changes.
       */
      class API basicDelay : public dspObject {
      public:
        /** @brief Longest tap time in milliseconds; ``set`` clamps to it. */
        static constexpr Flt MAX_DELAY_MS = 2000.f;

        /** @brief Which of the three delay taps to address. */
        enum DELAY_NR {
          FIRST,
          SECOND,
          THIRD,
          DELAY_NR_COUNT_, // sentinel: number of taps, not a valid value; keep last
        };

        basicDelay();
        ~basicDelay() override {};

        /** @brief Configure one of the three taps.
         *  @param nr   Tap to configure.
         *  @param time Delay time in milliseconds, clamped to
         *              [0, ``MAX_DELAY_MS``].
         *  @param gain Gain for this tap.
         */
        basicDelay& set(DELAY_NR nr, Flt time, Flt gain);

        /** @brief Current delay time of tap ``nr``. */
        Flt time(DELAY_NR nr);

        /** @brief Current gain of tap ``nr``. */
        Flt gain(DELAY_NR nr);

        /** @brief dspObject lifecycle hook. Nothing to do: see ``prepare``. */
        void create() override;

        /** @brief dspObject lifecycle hook — allocates a line for each channel. */
        void prepare(UInt channels) override;

        /** @brief dspObject audio-thread entry point. */
        void process(MULTICHANNELBUFFER& buffer) override;

      protected:
        /** @brief Hook for subclasses to use ``count`` channels of their
         *  pre-filter state, which they reserve in ``prepare``. Called from
         *  ``process``. Base implementation does nothing. */
        virtual void ensurePreFilter(std::size_t count);

        /** @brief Hook for subclasses to apply their pre-filter for channel
         *  ``ch`` to ``buffer`` before it enters the delay line. Base
         *  implementation does nothing. */
        virtual void applyPreFilter(DSP::buffer& buffer, std::size_t ch);

        aFlt time0, time1, time2;
        aFlt gain0, gain1, gain2;

        /** @brief One channel's delay line. */
        struct delayChannel {
          DSP::delay line;
          delayChannel();
          void clear() {
            line.clear();
          }
        };

        // Per-block scratch, shared across channels. Constructed at
        // STANDARD_BUFFERSIZE, the block length the engine renders; following
        // a shorter block, or growing back, stays within that capacity.
        DSP::buffer result;
        DSP::buffer reader;
        perChannel<delayChannel> channels;
      };

    } // namespace MODULES
  } // namespace DSP
} // namespace YSE

#endif // BASICDELAY_HPP_INCLUDED
