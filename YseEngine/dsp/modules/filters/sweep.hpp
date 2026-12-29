/*
  ==============================================================================

    sweep.hpp
    Created: 4 Sep 2015 10:49:34am
    Author:  yvan

  ==============================================================================
*/

#ifndef SWEEP_HPP_INCLUDED
#define SWEEP_HPP_INCLUDED

#include "../../../headers/defines.hpp"
#include "../../dspObject.hpp"
#include "../../filters.hpp"
#include "../../oscillators.hpp"
#include "../../interpolate4.hpp"
#include "../../perChannel.hpp"
#include <memory>

namespace YSE {
  namespace DSP {
    namespace MODULES {

      /**
       *  @brief Auto-wah / sweep filter — LFO-modulated resonant filter as a chainable
       * ``dspObject``.
       *
       *  Internally an oscillator drives a ``vcf`` to sweep its cutoff. The
       *  oscillator shape is selectable at construction. Choose ``SAW`` for a
       *  classic wah ramp, ``TRIANGLE`` for a smoother sweep, ``SQUARE`` for a
       *  step.
       *
       *  All sweep filters of one shape share the table of that shape, which
       *  the first one that is prepared builds.
       */
      class API sweepFilter : public dspObject {
      public:
        /** @brief LFO shape that drives the filter sweep. */
        enum SHAPE {
          TRIANGLE,
          SAW,
          SQUARE,
          SHAPE_COUNT_, // sentinel: number of shapes, not a valid value; keep last
        };

        /** @brief Construct with the chosen sweep shape. */
        sweepFilter(SHAPE shape = SAW);
        ~sweepFilter() override {};

        /** @brief Set the LFO speed in Hz. */
        sweepFilter& speed(Flt value);

        /** @brief Current LFO speed. */
        Flt speed();

        /** @brief Set the sweep depth as 0–100. */
        sweepFilter& depth(Int value);

        /** @brief Current sweep depth. */
        Int depth();

        /** @brief Set the centre frequency as 0–100. */
        sweepFilter& frequency(Int value);

        /** @brief Current centre frequency value. */
        Int frequency();

        /** @brief dspObject lifecycle hook — sets up the sweep. */
        void create() override;

        /** @brief dspObject lifecycle hook — makes a filter for each channel. */
        void prepare(UInt channels) override;

        /** @brief dspObject audio-thread entry point. */
        void process(MULTICHANNELBUFFER& buffer) override;

      private:
        aFlt parmSpeed;
        aInt parmDepth;
        aInt parmFrequency;

        SHAPE shape;
        // Shared modulation path: the sweep LFO and its frequency mapping are
        // identical for every channel, so they run once per block.
        std::shared_ptr<oscillator> osc;
        std::shared_ptr<interpolate4> interpolator;
        DSP::buffer control; // per-block scratch: the cutoff control signal
        DSP::buffer result; // per-block scratch: one channel's filtered output
        // Per-channel filter state — each channel keeps its own vcf memory.
        perChannel<vcf> filter;
      };

    } // namespace MODULES

  } // namespace DSP

} // namespace YSE

#endif // SWEEP_HPP_INCLUDED
