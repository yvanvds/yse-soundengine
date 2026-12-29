/*
  ==============================================================================

    saturator.cpp
    A waveshaper with drive and bias that hardly aliases (issue #1589).

    The way to alias less without a higher rate is that of Julian Parker, Vadim
    Zavalishin and Efflam Le Bivic, "Reducing the aliasing of nonlinear waveshaping
    using continuous-time convolution", DAFx 2016. Between two samples the input is a
    straight line, and the output is the average of the curve f along that line:
    (F(v1) - F(v0)) / (v1 - v0), where F is the antiderivative of f. That goes wrong in
    numbers when v0 and v1 are almost equal. Our own are:
      - The averages are written so that they stay exact there. Only tanh needs another
        formula for two samples that are close.
      - Averaging takes treble away and is half a sample late. A filter in front of the
        curve makes up for both.

  ==============================================================================
*/

#include "saturator.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace YSE {
  namespace DSP {

    namespace {

      constexpr UInt LARGEST = 4; // the most oversampling
      constexpr std::size_t FASTEST = static_cast<std::size_t>(STANDARD_BUFFERSIZE) * LARGEST;
      using block = std::array<Flt, STANDARD_BUFFERSIZE>;
      using fastBlock = std::array<Flt, FASTEST + 1>; // with the last sample before it

      // How far a number takes to its new value, in samples.
      constexpr Flt RAMP = static_cast<Flt>(STANDARD_BUFFERSIZE);

      // What goes into the filter in front is held to this. Every curve but the fold is
      // flat long before.
      constexpr Flt LOUDEST = 1000.f;

      // ASYMMETRIC is tanh around this point, where it is 1/3 and has a slope of 8/9.
      constexpr Flt OFF_CENTRE = 0.34657359027997264f; // ln(2) / 2
      constexpr Flt STEEPER = 1.125f;

      // The filter in front: a symmetric FIR filter of 8 taps, from the middle outwards.
      // For a small signal the average of two samples is a gain of cos(w / 2) and half a
      // sample of delay. With this filter the gain is 1, and together they take 4 samples
      // at the inner rate. So that is a whole number at the sample rate too.
      //
      // Calculated for this class: 2 cos(w / 2) times the sum of tap(k) cos((k + 1/2) w) is
      // the best approximation of 1, with exactly 1 at 0 Hz. It is within 0.28 dB up to
      // 15 kHz, and within 0.008 and 0.0001 dB up to 20 kHz, at 44.1 kHz with a factor of 1,
      // 2 and 4.
      constexpr UInt DELAY = 4;
      using taps = std::array<Flt, 4>;
      constexpr taps TAPS_1{0.8257713f, -0.4924951f, 0.2462360f, -0.0795122f};
      constexpr taps TAPS_2{0.7663642f, -0.3664400f, 0.1212908f, -0.0212150f};
      constexpr taps TAPS_4{0.7361805f, -0.3067193f, 0.0805221f, -0.0099833f};

      const taps& TapsFor(UInt factor) {
        if (factor == 1) return TAPS_1;
        return factor == 2 ? TAPS_2 : TAPS_4;
      }

      // The offset is what is left of the output below this, in Hz.
      constexpr Dbl OFFSET_CUTOFF = 2.0;
      // Below this the filter that follows it is at rest.
      constexpr Dbl REST = 1e-9;

      inline Flt Hold(Flt value, Flt low, Flt high) {
        return std::max(low, std::min(high, value));
      }

      inline Flt FromDecibels(Flt decibels) {
        return std::exp(decibels * 0.11512925464970228f); // ln(10) / 20
      }

      void Settle(rampSmooth::state& ramp, Flt value) {
        ramp = rampSmooth::state();
        ramp.current = value;
        ramp.target = value;
      }

      // A block of a number on its way to `target`. True when it does not move.
      bool Fill(rampSmooth::state& ramp, Flt target, Flt* out, UInt length) {
        if (ramp.remaining == 0 && ramp.target == target) {
          std::fill(out, out + length, target);
          return true;
        }
        for (UInt i = 0; i < length; ++i)
          out[i] = rampSmooth::Advance(ramp, target, RAMP, RAMP);
        return false;
      }

      // ---- the average of a curve from v[i] to v[i + 1] ----------------------------------

      // The antiderivative of tanh is |v| + log(1 + e^(-2 |v|)), and a constant. The second
      // part is never more than log(2), so little is lost in the difference of two of them.
      // When the two samples are close, the average is a series around the middle.
      void Soft(const Flt* v, Flt* out, UInt length) {
        constexpr Flt CLOSE = 0.15f;
        const auto bent = [](Flt x) { return std::log1p(std::exp(-2.f * std::fabs(x))); };
        Flt before = bent(v[0]);
        for (UInt i = 0; i < length; ++i) {
          const Flt from = v[i];
          const Flt to = v[i + 1];
          const Flt now = bent(to);
          const Flt half = 0.5f * (to - from);
          if (std::fabs(half) < CLOSE) {
            const Flt y = std::tanh(0.5f * (from + to));
            const Flt slope = 1.f - y * y;
            const Flt squared = half * half;
            out[i] =
                y - (y * slope * squared) * (1.f / 3.f - squared * (2.f / 15.f - 0.2f * y * y));
          } else {
            out[i] = ((std::fabs(to) - std::fabs(from)) + (now - before)) / (to - from);
          }
          before = now;
        }
      }

      // The part of the way that is between -1 and 1, and what is beyond on both sides. None
      // of these is a small difference of large numbers.
      void Hard(const Flt* v, Flt* out, UInt length) {
        for (UInt i = 0; i < length; ++i) {
          const Flt low = std::min(v[i], v[i + 1]);
          const Flt high = std::max(v[i], v[i + 1]);
          const Flt lowInside = Hold(low, -1.f, 1.f);
          const Flt highInside = Hold(high, -1.f, 1.f);
          const Flt middle = 0.5f * (lowInside + highInside);
          if (highInside - lowInside == high - low) { // also when they are equal
            out[i] = middle;
            continue;
          }
          const Flt above = high - std::max(low, 1.f);
          const Flt below = std::min(high, -1.f) - low;
          out[i] =
              ((highInside - lowInside) * middle + std::max(above, 0.f) - std::max(below, 0.f)) /
              (high - low);
        }
      }

      // cos(from) - cos(to) is 2 sin(middle) sin(half).
      void Fold(const Flt* v, Flt* out, UInt length) {
        for (UInt i = 0; i < length; ++i) {
          const Flt half = 0.5f * (v[i + 1] - v[i]);
          const Flt share =
              std::fabs(half) < 1e-3f ? 1.f - half * half * (1.f / 6.f) : std::sin(half) / half;
          out[i] = std::sin(0.5f * (v[i] + v[i + 1])) * share;
        }
      }

      void Average(saturator::SHAPE shape, const Flt* v, Flt* out, UInt length) {
        switch (shape) {
        case saturator::HARD:
          return Hard(v, out, length);
        case saturator::FOLD:
          return Fold(v, out, length);
        default:
          return Soft(v, out, length);
        }
      }

    } // namespace

    // ---- settings ----------------------------------------------------------------------

    saturator::saturator(SHAPE shape) : over(LARGEST), driven(STANDARD_BUFFERSIZE) {
      over.factor(DEFAULT_OVERSAMPLING);
      this->shape(shape);
    }

    saturator::saturator(const saturator& other)
      : curve(other.curve),
        driveDecibels(other.driveDecibels),
        biasAmount(other.biasAmount),
        outputDecibels(other.outputDecibels),
        driveGain(other.driveGain),
        outputGain(other.outputGain),
        over(other.over),
        driven(STANDARD_BUFFERSIZE) {}

    saturator& saturator::shape(SHAPE which) {
      if (which >= SOFT && which <= FOLD) curve = which;
      return *this;
    }

    saturator& saturator::drive(Flt decibels) {
      if (!std::isfinite(decibels) || decibels == driveDecibels) return *this;
      driveDecibels = Hold(decibels, LOWEST_DRIVE, HIGHEST_DRIVE);
      driveGain = FromDecibels(driveDecibels);
      return *this;
    }

    saturator& saturator::bias(Flt amount) {
      if (std::isfinite(amount)) biasAmount = Hold(amount, -HIGHEST_BIAS, HIGHEST_BIAS);
      return *this;
    }

    saturator& saturator::output(Flt decibels) {
      if (!std::isfinite(decibels) || decibels == outputDecibels) return *this;
      outputDecibels = Hold(decibels, LOWEST_OUTPUT, HIGHEST_OUTPUT);
      outputGain = FromDecibels(outputDecibels);
      return *this;
    }

    saturator& saturator::oversampling(UInt times) {
      const UInt before = over.factor();
      over.factor(times);
      return over.factor() == before ? *this : clear();
    }

    saturator& saturator::clear() {
      over.clear();
      past.fill(0.f);
      lastInput = 0.f;
      lastBias = 0.f;
      slow1 = 0.0;
      slow2 = 0.0;
      fresh = true;
      return *this;
    }

    UInt saturator::latency() const {
      return over.latency() + DELAY / over.factor();
    }

    // ---- a block -----------------------------------------------------------------------

    // The curve at the inner rate, in place. `bias` is at the sample rate, and `steady` when
    // all of it is equal to `lastBias`.
    void saturator::Bend(Flt* x, UInt length, const Flt* bias, bool steady) {
      const UInt times = over.factor();
      const Flt centre = curve == ASYMMETRIC ? OFF_CENTRE : 0.f;
      const Flt scale = curve == ASYMMETRIC ? STEEPER : 1.f;

      std::array<Flt, PAST + FASTEST> input;
      std::copy(past.begin(), past.end(), input.begin());
      std::copy(x, x + length, input.begin() + PAST);
      std::copy(input.begin() + length, input.begin() + length + PAST, past.begin());

      const taps& tap = TapsFor(times);
      fastBlock v;
      v[0] = lastInput;
      for (UInt i = 0; i < length; ++i)
        v[i + 1] =
            (tap[0] * (input[i + 3] + input[i + 4]) + tap[1] * (input[i + 2] + input[i + 5])) +
            (tap[2] * (input[i + 1] + input[i + 6]) + tap[3] * (input[i] + input[i + 7]));
      lastInput = v[length];

      // The curve of the bias alone goes through the same code, so that for silence there is
      // nothing left.
      if (steady) {
        const Flt point = lastBias + centre;
        const std::array<Flt, 2> still{point, point};
        Flt offset = 0.f;
        Average(curve, still.data(), &offset, 1);
        for (UInt i = 0; i <= length; ++i)
          v[i] += point;
        Average(curve, v.data(), x, length);
        for (UInt i = 0; i < length; ++i)
          x[i] = scale * (x[i] - offset);
        return;
      }
      fastBlock points;
      points[0] = lastBias + centre;
      for (UInt i = 0; i < length; i += times) {
        const Flt next = bias[i / times];
        const Flt step = (next - lastBias) / static_cast<Flt>(times);
        for (UInt n = 1; n < times; ++n)
          points[i + n] = lastBias + step * static_cast<Flt>(n) + centre;
        points[i + times] = next + centre;
        lastBias = next;
      }
      for (UInt i = 0; i <= length; ++i)
        v[i] += points[i];
      fastBlock offset;
      Average(curve, points.data(), offset.data(), length);
      Average(curve, v.data(), x, length);
      for (UInt i = 0; i < length; ++i)
        x[i] = scale * (x[i] - offset[i]);
    }

    // Takes away what is left after two one-pole low-passes in a row. With two, a tone far
    // above them loses only the square of its distance to them.
    void saturator::TakeOffset(Flt* y, UInt length, const Flt* bias) {
      if (slownessRate != SAMPLERATE) {
        slownessRate = SAMPLERATE;
        slowness = 1.0 - std::exp(-2.0 * 3.14159265358979323846 * OFFSET_CUTOFF / SAMPLERATE);
      }
      for (UInt i = 0; i < length; ++i) {
        // Without a cause for an offset, the filter goes back to 0.
        const Flt heard = curve == ASYMMETRIC || bias[i] != 0.f ? y[i] : 0.f;
        slow1 += slowness * (heard - slow1);
        slow2 += slowness * (slow1 - slow2);
        if (heard == 0.f && std::fabs(slow1) < REST && std::fabs(slow2) < REST) {
          slow1 = 0.0;
          slow2 = 0.0;
        }
        y[i] -= static_cast<Flt>(slow2);
      }
    }

    buffer& saturator::operator()(buffer& in, buffer* driveSignal, buffer* biasSignal) {
      UInt length = std::min(in.getLength(), STANDARD_BUFFERSIZE);
      for (buffer* signal : {driveSignal, biasSignal})
        if (signal != nullptr) length = std::min(length, signal->getLength());
      // Within the capacity set in the constructor: no allocation.
      if (driven.getLength() != length) driven.resize(length);
      if (length == 0) return driven;

      block gains;
      if (fresh) {
        Settle(driveRamp, driveGain);
        Settle(biasRamp, biasAmount);
        Settle(outputRamp, outputGain);
      }

      if (driveSignal != nullptr) {
        const Flt* const decibels = driveSignal->getPtr();
        for (UInt i = 0; i < length; ++i)
          gains[i] = FromDecibels(
              std::isnan(decibels[i]) ? 0.f : Hold(decibels[i], LOWEST_DRIVE, HIGHEST_DRIVE));
        Settle(driveRamp, gains[length - 1]);
      } else {
        Fill(driveRamp, driveGain, gains.data(), length);
      }
      const Flt* const x = in.getPtr();
      Flt* const loud = driven.getPtr();
      for (UInt i = 0; i < length; ++i) {
        const Flt value = x[i] * gains[i];
        loud[i] = std::isnan(value) ? 0.f : Hold(value, -LOUDEST, LOUDEST);
      }

      block biases;
      bool steady = false;
      if (biasSignal != nullptr) {
        const Flt* const amount = biasSignal->getPtr();
        for (UInt i = 0; i < length; ++i)
          biases[i] = std::isnan(amount[i]) ? 0.f : Hold(amount[i], -HIGHEST_BIAS, HIGHEST_BIAS);
        Settle(biasRamp, biases[length - 1]);
      } else {
        steady = Fill(biasRamp, biasAmount, biases.data(), length);
      }
      if (fresh) lastBias = biases[0];
      steady = steady && lastBias == biases[0];
      fresh = false;

      buffer& inner = over.up(driven);
      Bend(inner.getPtr(), inner.getLength(), biases.data(), steady);
      buffer& result = over.down();
      TakeOffset(result.getPtr(), length, biases.data());

      Fill(outputRamp, outputGain, gains.data(), length);
      Flt* const y = result.getPtr();
      for (UInt i = 0; i < length; ++i)
        y[i] *= gains[i];
      return result;
    }

  } // namespace DSP
} // namespace YSE
