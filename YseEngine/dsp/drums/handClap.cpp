#include "handClap.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace {
  constexpr Flt LOUDNESS = 0.3f; // RMS at the start
  constexpr Dbl BAND_Q = 1.6;
  constexpr Dbl BURST_DECAY = 2.0; // times the spread

  // In the order of the numbers.
  constexpr std::array<YSE::DSP::drumSetting, YSE::DSP::handClap::SETTINGS> TABLE = {{
      {"pitch", "Hz", 300.f, 5000.f, 1100.f},
      {"decay", "s", 0.03f, 3.f, 0.3f},
      {"dynamics", "", 0.f, 1.f, 0.5f},
      {"variation", "", 0.f, 1.f, 0.f},
      {"spread", "s", 0.002f, 0.04f, 0.011f},
      {"bursts", "", 1.f, 8.f, 4.f, true},
  }};
} // namespace

namespace YSE {
  namespace DSP {

    handClap::handClap() : drum(TABLE) {}

    handClap& handClap::pitch(Flt hz) {
      set(PITCH, hz);
      return *this;
    }

    handClap& handClap::decay(Flt seconds) {
      set(DECAY, seconds);
      return *this;
    }

    handClap& handClap::spread(Flt seconds) {
      set(SPREAD, seconds);
      return *this;
    }

    handClap& handClap::bursts(Flt count) {
      set(BURSTS, count);
      return *this;
    }

    void handClap::start() {
      burst = 1;
      last = static_cast<UInt>(get(BURSTS));
      since = 0.0;
      fall.start();
      band.start();
    }

    bool handClap::render(Flt* out, UInt length) {
      const Dbl spread = static_cast<Dbl>(get(SPREAD)) * rate;
      // A hit that is half as hard is up to half an octave darker.
      const Dbl hz = std::min(hertz() * std::exp2(static_cast<Dbl>(hard - 1.f)), 0.4 * rate);
      band.tune(hz, BAND_Q, rate);
      const Flt gain = LOUDNESS * detail::DrumNoiseGain(detail::DrumBandwidth(hz, BAND_Q), rate);
      const auto shape = [&] {
        fall.length(burst < last ? BURST_DECAY * static_cast<Dbl>(get(SPREAD)) : seconds(), rate);
      };
      shape();
      for (UInt i = 0; i < length; ++i) {
        if (burst < last && since >= spread) {
          ++burst;
          since -= spread;
          fall.start();
          shape();
        }
        since += 1.0;
        // The band pass comes after the envelope: it takes the edge off the bursts.
        out[i] = band.band(gain * fall.next() * white());
      }
      return burst < last || !fall.over();
    }

  } // namespace DSP
} // namespace YSE
