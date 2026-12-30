/*
  ==============================================================================

    drumParts.hpp
    What the drums are made of: an envelope, a sine, a filter and noise.

    Internal to dsp/drums/ (issue #1599).

  ==============================================================================
*/

#ifndef YSE_DSP_DRUMS_DRUMPARTS_HPP
#define YSE_DSP_DRUMS_DRUMPARTS_HPP

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "../../headers/types.hpp"
#include "../generators/whiteSource.hpp"

namespace YSE {
  namespace DSP {
    namespace detail {

      /** @brief A drum is computed in steps of at most this many samples; what a
       *         setting does is computed once in each. */
      constexpr UInt DRUM_STEP = 32;

      /** @brief What is softer than this is over: -100 dB. */
      constexpr Dbl DRUM_FLOOR = 1e-5;

      /** @brief sin(2 pi cycles), for 0 to 1. The error is below 1e-6. */
      inline Flt DrumSine(Flt cycles) {
        // Folded to a quarter to either side of 0, then the series of the sine.
        const Flt x = std::fabs(std::fabs(cycles - 0.25f) - 0.5f) - 0.25f;
        const Flt y = x * x;
        return x * (6.28318531f +
                    y * (-41.3417022f +
                         y * (81.6052493f +
                              y * (-76.7058598f + y * (42.0586940f + y * -15.0946426f)))));
      }

      /** @brief A straight line over a step, from where the last one ended. */
      struct drumLine {
        Flt from = 0.f;
        Flt rise = 0.f; // for each sample
        inline Flt at(UInt i) const {
          return from + rise * static_cast<Flt>(i);
        }
      };

      /** @brief A setting that goes to its value in one step. */
      class drumLevel {
      public:
        // The first value of a hit comes at once.
        void start() {
          fresh = true;
        }
        drumLine to(Flt value, UInt count) {
          if (fresh) now = value;
          fresh = false;
          const drumLine line{now, (value - now) / static_cast<Flt>(count)};
          now = value;
          return line;
        }

      private:
        Flt now = 0.f;
        bool fresh = true;
      };

      /** @brief An envelope that jumps to 1 and falls by 60 dB in a number of seconds. */
      class drumFall {
      public:
        void start() {
          now = 1.0;
        }
        void stop() {
          now = 0.0;
        }
        bool over() const {
          return now < DRUM_FLOOR;
        }
        void length(Dbl seconds, Dbl rate) {
          const Dbl samples = seconds * rate;
          if (samples == lasts) return;
          lasts = samples;
          factor = std::exp(-6.907755278982137 / samples); // the logarithm of 1000
        }
        inline Flt next() {
          const Dbl value = now;
          now *= factor;
          return static_cast<Flt>(value);
        }

      private:
        Dbl now = 0.0;
        Dbl lasts = 0.0;
        Dbl factor = 0.0;
      };

      /** @brief A sine from phase 0 with an envelope of its own. */
      class drumTone {
      public:
        void start() {
          phase = 0.0;
          fall.start();
        }
        void stop() {
          fall.stop();
        }
        bool over() const {
          return fall.over();
        }
        // Adds `count` samples to `out`, while the pitch goes from `hz` to `hzTo`.
        void add(Flt* out, UInt count, Dbl hz, Dbl hzTo, Dbl seconds, drumLine level, Dbl rate) {
          fall.length(seconds, rate);
          const Dbl turn = hz / rate;
          const Dbl faster = (hzTo - hz) / (rate * static_cast<Dbl>(count));
          for (UInt i = 0; i < count; ++i) {
            out[i] += level.at(i) * fall.next() * DrumSine(static_cast<Flt>(phase));
            phase += turn + faster * static_cast<Dbl>(i);
            if (phase >= 1.0) phase -= 1.0;
          }
        }

      private:
        Dbl phase = 0.0;
        drumFall fall;
      };

      /** @brief A filter of the second order: the trapezoidal state variable filter of
       *         ``DSP::stateVariableFilter``, for one sample at a time. */
      class drumFilter {
      public:
        void start() {
          first = 0.f;
          second = 0.f;
        }
        void tune(Dbl hz, Dbl q, Dbl rate) {
          const Dbl place = hz / rate;
          if (place == at && q == sharp) return;
          at = place;
          sharp = q;
          const Dbl g = std::tan(3.14159265358979323846 * std::min(place, 0.45));
          k = static_cast<Flt>(1.0 / q);
          a1 = static_cast<Flt>(1.0 / (1.0 + g * (g + 1.0 / q)));
          a2 = static_cast<Flt>(g) * a1;
          a3 = static_cast<Flt>(g) * a2;
        }
        // At the frequency it was tuned to, the band pass has a gain of 1.
        inline Flt band(Flt in) {
          return k * step(in);
        }
        inline Flt high(Flt in) {
          const Flt middle = step(in);
          return in - k * middle - low;
        }

      private:
        inline Flt step(Flt in) {
          const Flt v3 = in - second;
          const Flt v1 = a1 * first + a2 * v3;
          low = second + a2 * first + a3 * v3;
          first = 2.f * v1 - first;
          second = 2.f * low - second;
          return v1;
        }

        Dbl at = -1.0;
        Dbl sharp = 0.0;
        Flt k = 1.f;
        Flt a1 = 1.f;
        Flt a2 = 0.f;
        Flt a3 = 0.f;
        Flt first = 0.f;
        Flt second = 0.f;
        Flt low = 0.f;
      };

      /** @brief What white noise from -1 to 1 has to be multiplied by, so that the part
       *         that a filter with this bandwidth lets through has an RMS of 1. That
       *         keeps the level of a drum the same at every pitch and sample rate.
       *
       *  Multiply what goes into the filter, not what comes out. When the band gets
       *  narrower during a hit the gain goes up at once, while the filter still holds
       *  sound of the wide band, and that would come out as a loud burst. */
      inline Flt DrumNoiseGain(Dbl bandwidth, Dbl rate) {
        return static_cast<Flt>(std::sqrt(3.0 * std::max(1.0, 0.5 * rate / bandwidth)));
      }

      /** @brief The bandwidth of a band pass, for noise. */
      inline Dbl DrumBandwidth(Dbl hz, Dbl q) {
        return 1.5707963267948966 * hz / q;
      }

    } // namespace detail
  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_DRUMS_DRUMPARTS_HPP
