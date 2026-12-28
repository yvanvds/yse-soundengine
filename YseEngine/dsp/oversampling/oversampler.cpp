/*
  ==============================================================================

    oversampler.cpp
    Runs a nonlinear stage at 2, 4 or 8 times the sample rate (issue #1587).

    Each stage doubles the rate with a half-band filter: a symmetric FIR filter of
    4K - 1 taps, of which every second one is 0, except the one in the middle, which is
    a half. So one half of the samples on the way up is the input itself, later, and
    the other half takes 2K taps, K of them different. The way down is the same
    filter, of which only every second output is computed.

  ==============================================================================
*/

#include "oversampler.hpp"

#include <algorithm>

namespace YSE {
  namespace DSP {

    namespace {

      // The taps beside the middle one, from the middle outwards, times 2.
      //
      // Calculated for this class: the sum of tap(k) * 2 cos((2k + 1) w) is the best
      // approximation of 1 up to the edge of the pass band, with a Remez exchange. The
      // edge is 18 kHz for a sample rate of 44.1 kHz. A half-band filter mirrors its
      // pass band, so the stop band begins at the inner rate minus 18 kHz. In that range
      // at least 86.2, 87.8 and 105.0 dB are taken away. The later stages can be shorter,
      // since there is nothing yet between 18 kHz and what they have to take away.
      constexpr std::array<Flt, 14> TAPS_1{0.633681424f, -0.203533660f, 0.113329359f, -0.072274643f,
                                           0.048207017f, -0.032410108f, 0.021519615f, -0.013910107f,
                                           0.008643119f, -0.005092410f, 0.002795548f, -0.001392582f,
                                           0.000600295f, -0.000211608f};
      constexpr std::array<Flt, 4> TAPS_2{0.606668009f, -0.136027185f, 0.034416761f, -0.005098146f};
      constexpr std::array<Flt, 3> TAPS_3{0.588927139f, -0.102256855f, 0.013335297f};

      constexpr std::size_t STAGES = 3;
      constexpr std::array<UInt, STAGES> HALVES{static_cast<UInt>(TAPS_1.size()),
                                                static_cast<UInt>(TAPS_2.size()),
                                                static_cast<UInt>(TAPS_3.size())};
      static_assert(oversampler::HIGHEST_FACTOR == 1U << STAGES, "a stage for each doubling");

      // The filter always computes this many samples next to each other, also when fewer
      // are needed. So every sample is computed in the same way, whatever the length of
      // the block, and gcc and clang make vector instructions of it. The arrays have
      // room for what it reads too far.
      constexpr std::size_t LANES = 16;

      constexpr UInt Doublings(UInt factor) {
        UInt n = 0;
        while (n < STAGES && (factor >> (n + 1)) != 0)
          ++n;
        return n;
      }

      // Calls `work` with the taps of a stage. They differ in number, so each gets code
      // of its own.
      template <typename WORK> void WithTaps(std::size_t stage, WORK&& work) {
        switch (stage) {
        case 0:
          work(TAPS_1);
          break;
        case 1:
          work(TAPS_2);
          break;
        default:
          work(TAPS_3);
          break;
        }
      }

      // The 2 * HALF taps on x and the samples before it, for x and the next lanes.
      template <std::size_t HALF>
      void Filter(const std::array<Flt, HALF>& taps, const Flt* x, std::array<Flt, LANES>& sum) {
        sum = {};
        for (std::size_t k = 0; k < HALF; ++k) {
          const Flt* const after = x - (HALF - 1 - k);
          const Flt* const before = x - (HALF + k);
          for (std::size_t i = 0; i < LANES; ++i)
            sum[i] += taps[k] * (before[i] + after[i]);
        }
      }

      // The last `kept` samples of a block go to where the next one looks for them.
      void Keep(std::vector<Flt>& x, std::size_t kept, std::size_t length) {
        const Flt* const end = x.data() + length;
        std::copy(end, end + kept, x.data());
      }

      // `low` has the new samples after the first 2 * HALF - 1.
      template <std::size_t HALF>
      void Double(const std::array<Flt, HALF>& taps, std::vector<Flt>& low, std::size_t length,
                  Flt* out) {
        constexpr std::size_t PAST = 2 * HALF - 1;
        const Flt* const x = low.data() + PAST;
        std::array<Flt, LANES> between;
        for (std::size_t at = 0; at < length; at += LANES) {
          Filter(taps, x + at, between);
          const Flt* const middle = x + at - (HALF - 1);
          Flt* const y = out + 2 * at;
          const std::size_t lanes = std::min(LANES, length - at);
          for (std::size_t i = 0; i < lanes; ++i) {
            y[2 * i] = between[i];
            y[2 * i + 1] = middle[i];
          }
        }
        Keep(low, PAST, length);
      }

      // `even` has the new samples after the first 2 * HALF - 1, `odd` after HALF.
      template <std::size_t HALF>
      void Halve(const std::array<Flt, HALF>& taps, std::vector<Flt>& even, std::vector<Flt>& odd,
                 std::size_t length, Flt* out) {
        constexpr std::size_t PAST = 2 * HALF - 1;
        std::array<Flt, LANES> sum;
        for (std::size_t at = 0; at < length; at += LANES) {
          Filter(taps, even.data() + PAST + at, sum);
          const Flt* const middle = odd.data() + at;
          const std::size_t lanes = std::min(LANES, length - at);
          for (std::size_t i = 0; i < lanes; ++i)
            out[at + i] = 0.5f * (middle[i] + sum[i]);
        }
        Keep(even, PAST, length);
        Keep(odd, HALF, length);
      }

    } // namespace

    oversampler::oversampler(UInt largestFactor)
      : stages(Doublings(largestFactor)),
        inner(STANDARD_BUFFERSIZE << Doublings(largestFactor)),
        output(STANDARD_BUFFERSIZE) {
      for (std::size_t s = 0; s < stages.size(); ++s) {
        const std::size_t room = (static_cast<std::size_t>(STANDARD_BUFFERSIZE) << s) + LANES;
        stages[s].low.resize(2 * HALVES[s] - 1 + room);
        stages[s].even.resize(2 * HALVES[s] - 1 + room);
        stages[s].odd.resize(HALVES[s] + room);
      }
      factor(largestFactor);
    }

    // Not a copy of the buffers: one with a shorter block in it would have less room.
    oversampler::oversampler(const oversampler& other) : oversampler(other.largestFactor()) {
      factor(other.times);
    }

    oversampler& oversampler::factor(UInt requested) {
      const UInt doublings = std::min(Doublings(requested), static_cast<UInt>(stages.size()));
      if (times == UInt{1} << doublings) return *this;
      times = UInt{1} << doublings;
      // A stage takes 4 * HALF - 2 samples at its higher rate, up and down together. That
      // is an even number. If what is inside it makes an odd one, it waits one more, so
      // that the latency is a whole number at each rate.
      delay = 0;
      for (std::size_t s = doublings; s-- > 0;) {
        stages[s].late = delay % 2 != 0;
        delay = (delay + (stages[s].late ? 1 : 0)) / 2 + 2 * HALVES[s] - 1;
      }
      // Within the capacity set in the constructor: no allocation.
      inner.resize(count * times);
      return clear();
    }

    oversampler& oversampler::clear() {
      for (stage& s : stages) {
        std::fill(s.low.begin(), s.low.end(), 0.f);
        std::fill(s.even.begin(), s.even.end(), 0.f);
        std::fill(s.odd.begin(), s.odd.end(), 0.f);
        s.held = 0.f;
      }
      inner = 0.f;
      return *this;
    }

    buffer& oversampler::up(buffer& in) {
      count = std::min(in.getLength(), STANDARD_BUFFERSIZE);
      // Within the capacity set in the constructor: no allocation.
      if (inner.getLength() != count * times) inner.resize(count * times);
      const std::size_t used = Doublings(times);
      // Each stage writes to where the next one reads.
      const auto target = [&](std::size_t s) {
        return s < used ? stages[s].low.data() + 2 * HALVES[s] - 1 : inner.getPtr();
      };
      std::copy(in.getPtr(), in.getPtr() + count, target(0));
      for (std::size_t s = 0; s < used; ++s)
        WithTaps(s, [&](const auto& taps) {
          Double(taps, stages[s].low, static_cast<std::size_t>(count) << s, target(s + 1));
        });
      return inner;
    }

    buffer& oversampler::down() {
      if (output.getLength() != count) output.resize(count);
      Flt* const x = inner.getPtr();
      for (std::size_t s = Doublings(times); s-- > 0;) {
        stage& now = stages[s];
        const std::size_t length = static_cast<std::size_t>(count) << s;
        // One sample later, the even ones are the odd ones of before.
        Flt* const even = now.even.data() + 2 * HALVES[s] - 1;
        Flt* const odd = now.odd.data() + HALVES[s];
        if (now.late) {
          for (std::size_t i = 0; i < length; ++i) {
            even[i] = now.held;
            odd[i] = x[2 * i];
            now.held = x[2 * i + 1];
          }
        } else {
          for (std::size_t i = 0; i < length; ++i) {
            even[i] = x[2 * i];
            odd[i] = x[2 * i + 1];
          }
        }
        WithTaps(s, [&](const auto& taps) { Halve(taps, now.even, now.odd, length, x); });
      }
      std::copy(x, x + count, output.getPtr());
      return output;
    }

  } // namespace DSP
} // namespace YSE
