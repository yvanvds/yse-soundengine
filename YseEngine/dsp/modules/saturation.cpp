/*
  ==============================================================================

    saturation.cpp
    Saturation, distortion and wavefolding as an insert (issue #1589).

  ==============================================================================
*/

#include "saturation.hpp"

#include <algorithm>
#include <cmath>

namespace YSE {
  namespace DSP {
    namespace MODULES {

      saturation::saturation()
        : parmShape(saturator::SOFT),
          parmDrive(0.f),
          parmBias(0.f),
          parmOutput(0.f),
          parmOversampling(saturator::DEFAULT_OVERSAMPLING),
          latencies{},
          part(STANDARD_BUFFERSIZE) {
        saturator any;
        for (std::size_t i = 0; i < latencies.size(); ++i)
          latencies[i] = any.oversampling(1U << i).latency();
      }

      saturation& saturation::shape(saturator::SHAPE which) {
        if (which >= saturator::SOFT && which <= saturator::FOLD) parmShape.store(which);
        return *this;
      }

      saturator::SHAPE saturation::shape() const {
        return static_cast<saturator::SHAPE>(parmShape.load());
      }

      saturation& saturation::drive(Flt decibels) {
        if (std::isfinite(decibels))
          parmDrive.store(std::clamp(decibels, saturator::LOWEST_DRIVE, saturator::HIGHEST_DRIVE));
        return *this;
      }

      Flt saturation::drive() const {
        return parmDrive.load();
      }

      saturation& saturation::bias(Flt amount) {
        if (std::isfinite(amount))
          parmBias.store(std::clamp(amount, -saturator::HIGHEST_BIAS, saturator::HIGHEST_BIAS));
        return *this;
      }

      Flt saturation::bias() const {
        return parmBias.load();
      }

      saturation& saturation::output(Flt decibels) {
        if (std::isfinite(decibels))
          parmOutput.store(
              std::clamp(decibels, saturator::LOWEST_OUTPUT, saturator::HIGHEST_OUTPUT));
        return *this;
      }

      Flt saturation::output() const {
        return parmOutput.load();
      }

      saturation& saturation::oversampling(UInt times) {
        parmOversampling.store(times >= 4 ? 4 : (times >= 2 ? 2 : 1));
        return *this;
      }

      UInt saturation::oversampling() const {
        return parmOversampling.load();
      }

      UInt saturation::latency() const {
        return latencies[parmOversampling.load() / 2];
      }

      void saturation::create() {}

      void saturation::prepare(UInt count) {
        dspObject::prepare(count);
        channels.reserve(count);
      }

      void saturation::channelState::clear() {
        saturate.clear();
        line.fill(0.f);
        at = 0;
      }

      void saturation::process(MULTICHANNELBUFFER& buffer) {
        createIfNeeded();
        if (buffer.empty()) return;
        channels.ensure(buffer.size());

        const auto shapeNow = static_cast<saturator::SHAPE>(parmShape.load());
        const Flt driveNow = parmDrive.load();
        const Flt biasNow = parmBias.load();
        const Flt outputNow = parmOutput.load();
        const UInt factorNow = parmOversampling.load();
        for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
          channelState& state = channels[ch];
          state.saturate.shape(shapeNow).drive(driveNow).bias(biasNow).output(outputNow);
          state.saturate.oversampling(factorNow);
        }

        const UInt length = buffer[0].getLength();
        if (length <= STANDARD_BUFFERSIZE) {
          for (std::size_t ch = 0; ch < buffer.size(); ++ch)
            piece(ch, buffer[ch]);
          return;
        }
        // All channels of a piece before the next piece, for the LFO (#1642).
        for (UInt offset = 0; offset < length;) {
          const UInt count = std::min(length - offset, STANDARD_BUFFERSIZE);
          // Within the capacity set in the constructor: no allocation.
          if (part.getLength() != count) part.resize(count);
          for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
            Flt* const x = buffer[ch].getPtr() + offset;
            std::copy(x, x + count, part.getPtr());
            piece(ch, part);
            std::copy(part.getPtr(), part.getPtr() + count, x);
          }
          offset += count;
        }
      }

      void saturation::piece(std::size_t channel, DSP::buffer& x) {
        channelState& state = channels[channel];
        DSP::buffer& wet = state.saturate(x);
        const std::size_t delay = state.saturate.latency();
        Flt* const dry = x.getPtr();
        for (UInt i = 0; i < x.getLength(); ++i) {
          state.line[state.at] = dry[i];
          dry[i] = state.line[(state.at + LINE - delay) % LINE];
          state.at = (state.at + 1) % LINE;
        }
        calculateImpact(x, wet, channel);
      }

    } // namespace MODULES
  } // namespace DSP
} // namespace YSE
