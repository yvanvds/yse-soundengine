/*
  ==============================================================================

    granulator.cpp
    Created: 6 Sep 2015 4:51:57pm
    Author:  yvan

  ==============================================================================
*/

#include "granulator.hpp"
#include "../../utils/misc.hpp"
#include "../math_functions.h"
#include <cmath>
#include <iostream>

namespace YSE {
  namespace DSP {
    namespace MODULES {
      enum GRAIN_STATE {
        GS_START,
        GS_FADE_IN,
        GS_FADE_OUT,
        GS_SUSTAIN,
        GS_STOPPED,
      };

      class grain {
      public:
        grain(bool value) : needsInfo(value), state(GS_STOPPED) {}

        void start(UInt grainLength, UInt waitTime, Flt pitch, UInt poolLength, UInt poolPosition) {
          state = GS_START;
          this->grainLength = grainLength;
          this->waitTime = waitTime;

          // advance() wraps once, so a step stays shorter than the pool. Whole
          // rounds do not change where it lands (#1639).
          this->pitch = std::fmod(pitch, static_cast<Flt>(poolLength));
          if (!std::isfinite(this->pitch)) this->pitch = 1.f;

          // determine start position (#640): the random range is the pool
          // length minus the grain length, computed in signed arithmetic and
          // clamped so a grain longer than the pool never hands BigRandom a
          // negative range. The wrap below must use >= like the three in-loop
          // wraps in process() — with a strict > the position could come to
          // rest at exactly poolLength, one past the last sample.
          int min = static_cast<int>(poolPosition) + this->waitTime;
          int range = static_cast<int>(poolLength) - static_cast<int>(grainLength);
          if (range < 0) range = 0;
          poolPos = min + BigRandom(range);
          while (poolPos >= poolLength)
            poolPos -= poolLength;

          this->currentGain = 0;
        }

        // One step through the recording, in either direction (#1639).
        void advance(Flt length) {
          poolPos += pitch;
          if (poolPos >= length) {
            poolPos -= length;
          } else if (poolPos < 0) {
            poolPos += length;
            // just below 0 rounds to the length itself
            if (poolPos >= length) poolPos = 0;
          }
        }

        void process(DSP::buffer* pool, DSP::buffer* output) {
          if (state == GS_STOPPED) return;
          Flt* poolPtr = pool->getPtr();

          Flt* outPtr = output->getPtr();
          UInt n = output->getLength();
          const auto length = static_cast<Flt>(pool->getLength());

          if (state == GS_START) {
            while (n-- && --waitTime)
              outPtr++;
            if (waitTime <= 0) {
              state = GS_FADE_IN;
              n++;
            } else
              return;
          }

          if (state == GS_FADE_IN) {
            // The fade out takes 100 samples from full gain. A grain too short for
            // both fades turns around before that, so that it always ends and
            // gives its place back (#1635).
            while (n-- && currentGain < 1 && grainLength > currentGain * 100) {
              *outPtr++ += poolPtr[(UInt)poolPos] * currentGain;
              currentGain += 0.005;
              advance(length);
              grainLength--;
            }
            if (grainLength <= currentGain * 100) {
              state = GS_FADE_OUT;
              n++;
            } else if (currentGain >= 1) {
              state = GS_SUSTAIN;
              n++;
            }
          }

          if (state == GS_SUSTAIN) {
            while (n-- && (grainLength - 100) > 0) {
              *outPtr++ += poolPtr[(UInt)poolPos];
              advance(length);
              grainLength--;
            }
            if (grainLength <= 100) {
              state = GS_FADE_OUT;
              n++;
            }
          }

          if (state == GS_FADE_OUT) {
            while (n-- && currentGain > 0) {
              *outPtr++ += poolPtr[(UInt)poolPos] * currentGain;
              currentGain -= 0.01;
              advance(length);
              grainLength--;
            }
            if (currentGain <= 0) {
              state = GS_STOPPED;
            }
          }
        }

        bool needsInfo;
        UInt grainLength;
        Int waitTime;
        Flt pitch;
        Flt poolPos;
        Flt currentGain;
        GRAIN_STATE state;
      };
    } // namespace MODULES
  } // namespace DSP
} // namespace YSE

YSE::DSP::MODULES::granulator::granulator(UInt poolSize, UInt maxGrains)
  : poolSize(poolSize),
    parmTranspose(0),
    parmTransposeRandom(0),
    parmGain(1.0f),
    leftOverStarts(0.f),
    maxGrains(maxGrains) {
  limiter.set(-0.97, 0.97);
}

void YSE::DSP::MODULES::granulator::create() {
  poolPosition = 0;
  readPos = 4000;

  grainPool.reset(new std::vector<grain>);
  for (unsigned int i = 0; i < maxGrains; i++) {
    grainPool->emplace_back(true);
  }
}

void YSE::DSP::MODULES::granulator::prepare(UInt channels) {
  dspObject::prepare(channels);
  recordings.reserve(channels, [this](recording& r) { r.pool.resize(poolSize); });
}

void YSE::DSP::MODULES::granulator::process(MULTICHANNELBUFFER& buffer) {
  createIfNeeded();

  if (buffer.empty()) return;
  recordings.ensure(buffer.size(), [this](recording& r) { r.pool.resize(poolSize); });

  // add current buffer to the recordings, at the same place in each
  const UInt blockLength = buffer[0].getLength();
  const UInt untilEnd = poolSize - poolPosition;
  const bool wraps = untilEnd < blockLength;
  for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
    DSP::buffer& pool = recordings[ch].pool;
    if (wraps) {
      pool.copyFrom(buffer[ch], 0, poolPosition, untilEnd);
      pool.copyFrom(buffer[ch], untilEnd, 0, blockLength - untilEnd);
    } else {
      pool.copyFrom(buffer[ch], 0, poolPosition, blockLength);
    }
  }
  if (wraps) {
    poolPosition = blockLength - untilEnd;
  } else {
    poolPosition += blockLength;
    if (poolPosition == poolSize) poolPosition = 0;
  }

  // see how many grains should be started during this buffer
  Flt newGrains = parmFrequency / (SAMPLERATE / static_cast<Flt>(blockLength));
  leftOverStarts += newGrains - static_cast<Int>(newGrains);
  if (leftOverStarts > 1) {
    newGrains++;
    leftOverStarts--;
  }

  // Start them in the free places. Without one a grain is left out: a new place
  // would allocate here, and ending a grain that plays can click (#1635).
  UInt num = static_cast<Int>(newGrains);
  for (UInt i = 0; num > 0 && i < grainPool->size(); i++) {
    if (grainPool->at(i).state != GS_STOPPED) continue;
    I64 length = parmLength;
    if (parmLengthRandom) length += Random(-(int)parmLengthRandom, parmLengthRandom);
    if (length < 0) length = 0;
    Int wait = YSE::BigRandom(poolSize);
    Flt pitch = 1 + parmTranspose;
    if (parmTransposeRandom > 0) pitch += RandomF(-parmTransposeRandom, parmTransposeRandom);
    grainPool->at(i).start(static_cast<UInt>(length), wait, pitch, poolSize, poolPosition);
    num--;
  }

  for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
    DSP::buffer& wet = recordings[ch].wet;
    if (wet.getLength() != buffer[ch].getLength()) wet.resize(buffer[ch].getLength());
    wet = 0;
  }

  // The channels share the grains: each hears the same part of its own recording
  // at the same moment, so the stereo image stays (#1640). A grain moves on while
  // it plays, so every channel starts from where it was.
  for (grain& g : *grainPool) {
    if (g.state == GS_STOPPED) continue;
    const grain before = g;
    for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
      g = before;
      g.process(&recordings[ch].pool, &recordings[ch].wet);
    }
  }

  for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
    recordings[ch].wet *= parmGain;
    calculateImpact(buffer[ch], recordings[ch].wet, ch);
  }
}

YSE::DSP::MODULES::granulator& YSE::DSP::MODULES::granulator::grainLength(UInt samples,
                                                                          UInt random) {
  parmLength = samples;
  parmLengthRandom = random;
  return *this;
}

YSE::DSP::MODULES::granulator& YSE::DSP::MODULES::granulator::grainFrequency(UInt value) {
  parmFrequency = value;
  return *this;
}

YSE::DSP::MODULES::granulator& YSE::DSP::MODULES::granulator::grainTranspose(Flt pitch,
                                                                             Flt random) {
  parmTranspose = pitch;
  parmTransposeRandom = random;
  return *this;
}

YSE::DSP::MODULES::granulator& YSE::DSP::MODULES::granulator::gain(Flt value) {
  parmGain = value;
  return *this;
}