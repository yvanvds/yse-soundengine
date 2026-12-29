/*
  ==============================================================================

    granulator.hpp
    Created: 6 Sep 2015 4:51:57pm
    Author:  yvan

  ==============================================================================
*/

#ifndef GRANULATOR_HPP_INCLUDED
#define GRANULATOR_HPP_INCLUDED

#include "../../headers/defines.hpp"
#include "../dspObject.hpp"
#include "../math.hpp"
#include "../fileBuffer.hpp"
#include "../perChannel.hpp"
#include <cstddef>
#include <memory>
#include <vector>

namespace YSE {
  namespace DSP {
    namespace MODULES {
      /// @cond INTERNAL
      class grain;
      /// @endcond

      /**
       *  @brief Granular synthesis effect as a chainable ``dspObject``.
       *
       *  Maintains a circular pool of recent input audio, then spawns short
       *  "grains" sampled from random positions in that pool. The grain rate,
       *  length, and pitch are configurable, each with a random component for
       *  natural variation. Use for clouds, textures, time-stretch, and
       *  pitch-shifting effects.
       *
       *  Every channel has its own recording, and the channels share the
       *  grains: a grain has the same start, length and pitch in each of them,
       *  so a stereo image stays as it is. ``impact`` mixes the grains with the
       *  input.
       */
      class API granulator : public dspObject {
      public:
        /**
         *  @brief Construct the granulator.
         *
         *  @param poolSize  Size of the circular input buffer in samples,
         *                   one for each channel.
         *                   Limits how far back into the input the granulator
         *                   can reach. Default is 5 seconds at the engine's
         *                   current sample rate.
         *  @param maxGrains Maximum number of grains alive simultaneously. A
         *                   grain that would start when this many are alive is
         *                   left out. A grain counts from the moment it is
         *                   spawned, so also while it waits for its random start,
         *                   which takes a quarter of ``poolSize`` on average. So
         *                   there are about ``grainFrequency * (poolSize / 4 +
         *                   grainLength) / SAMPLERATE`` of them; allow half as
         *                   much again for the peaks. The default is enough for
         *                   100 grains of one second each second.
         */
        granulator(UInt poolSize = SAMPLERATE * 5, UInt maxGrains = 256);
        ~granulator() override {};

        /** @brief dspObject lifecycle hook — allocates the grains. */
        void create() override;

        /** @brief dspObject lifecycle hook — allocates a recording for each channel. */
        void prepare(UInt channels) override;

        /** @brief dspObject audio-thread entry point. */
        void process(MULTICHANNELBUFFER& buffer) override;

        /** @brief Set the spawn rate in grains per second. */
        granulator& grainFrequency(UInt value);

        /** @brief Current spawn rate. */
        UInt grainFrequency() {
          return parmFrequency;
        }

        /**
         *  @brief Set the grain length.
         *
         *  @param samples Length in samples, the fades included: 200 in and 100
         *                 out, or less of both in a grain shorter than 300. A
         *                 grain of length 0, the initial value, is silent.
         *  @param random  Random variation around ``samples``, in samples.
         */
        granulator& grainLength(UInt samples, UInt random = 0);

        /** @brief Current grain length. */
        UInt grainLength() {
          return parmLength;
        }

        /**
         *  @brief Set the grain pitch shift.
         *
         *  A grain plays its part of the recording at ``1 + pitch`` times the
         *  normal speed, plus its own random amount.
         *
         *  @param pitch  Change of the playback speed: 0, the initial value, is
         *                unchanged, 1 is an octave up and -0.5 an octave down.
         *                Below -1 the grain plays backwards: -2 is backwards at
         *                normal speed. At -1 it holds a single sample.
         *  @param random Every grain adds a random value between ``-random`` and
         *                ``random`` to ``pitch``. More than ``1 + pitch`` makes
         *                some grains play backwards. 0 or less adds nothing.
         */
        granulator& grainTranspose(Flt pitch, Flt random = 0);

        /** @brief Current grain pitch shift, without the random part; 0 is unchanged. */
        Flt grainTranspose() {
          return parmTranspose;
        }

        /** @brief Set the output gain. */
        granulator& gain(Flt value);

        /** @brief Current output gain. */
        Flt gain() {
          return parmGain;
        }

      private:
        // What one channel has: its recording, and the grains of this block.
        struct recording {
          DSP::buffer pool;
          DSP::buffer wet;
          void clear() {
            pool = 0.f;
          }
        };

        UInt poolSize;
        UInt poolPosition;
        perChannel<recording> recordings;
        clip limiter;

        aUInt parmFrequency;
        aUInt parmLength;
        aUInt parmLengthRandom;
        aFlt parmTranspose;
        aFlt parmTransposeRandom;
        aFlt parmGain;

        Flt leftOverStarts;
        UInt maxGrains;
        std::shared_ptr<std::vector<grain>> grainPool;

        UInt readPos;
      };

    } // namespace MODULES
  } // namespace DSP
} // namespace YSE

#endif // GRANULATOR_HPP_INCLUDED
