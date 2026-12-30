#include "tomDrum.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace {
  constexpr Dbl DROP_SECONDS = 0.1;
  constexpr Dbl UPPER_MODE = 1.5933; // times the pitch: the second mode of a round skin
  constexpr Dbl UPPER_DECAY = 0.45; // times the decay
  constexpr Flt LOWER = 0.72f; // peaks
  constexpr Flt UPPER = 0.2f;
  constexpr Flt STICK = 0.2f; // RMS at the start
  constexpr Dbl STICK_Q = 0.7;

  // In the order of the numbers.
  constexpr std::array<YSE::DSP::drumSetting, YSE::DSP::tomDrum::SETTINGS> TABLE = {{
      {"pitch", "Hz", 40.f, 1000.f, 110.f},
      {"decay", "s", 0.05f, 5.f, 0.6f},
      {"dynamics", "", 0.f, 1.f, 0.5f},
      {"variation", "", 0.f, 1.f, 0.f},
      {"drop", "semitones", 0.f, 24.f, 5.f},
      {"noise", "", 0.f, 1.f, 0.3f},
  }};
} // namespace

namespace YSE {
  namespace DSP {

    tomDrum::tomDrum() : drum(TABLE) {}

    tomDrum& tomDrum::pitch(Flt hz) {
      set(PITCH, hz);
      return *this;
    }

    tomDrum& tomDrum::decay(Flt seconds) {
      set(DECAY, seconds);
      return *this;
    }

    tomDrum& tomDrum::drop(Flt semitones) {
      set(DROP, semitones);
      return *this;
    }

    tomDrum& tomDrum::noise(Flt amount) {
      set(NOISE, amount);
      return *this;
    }

    Dbl tomDrum::fallen(Dbl at) const {
      const Dbl left = 1.0 - at / DROP_SECONDS;
      const Dbl drop = left > 0.0 ? static_cast<Dbl>(get(DROP)) * left * left * left * left : 0.0;
      return hertz() * std::exp2(drop / 12.0);
    }

    void tomDrum::start() {
      time = 0.0;
      for (detail::drumTone& mode : skin)
        mode.start();
      upperLevel.start();
      stick.start();
      stickLevel.start();
      band.start();
    }

    bool tomDrum::render(Flt* out, UInt length) {
      std::fill(out, out + length, 0.f);
      const Dbl from = fallen(time);
      time += static_cast<Dbl>(length) / rate;
      const Dbl to = fallen(time);
      skin[0].add(out, length, from, to, seconds(), {LOWER, 0.f}, rate);
      const detail::drumLine upper = upperLevel.to(UPPER * hard * hard, length);
      if (!skin[1].over())
        skin[1].add(out, length, from * UPPER_MODE, to * UPPER_MODE, seconds() * UPPER_DECAY, upper,
                    rate);

      if (!stick.over()) {
        const Dbl hz = std::clamp(8.0 * hertz(), 800.0, 5000.0);
        band.tune(hz, STICK_Q, rate);
        stick.length(std::min(0.3 * seconds(), 0.12), rate);
        const Flt gain = detail::DrumNoiseGain(detail::DrumBandwidth(hz, STICK_Q), rate);
        const detail::drumLine level =
            stickLevel.to(STICK * get(NOISE) * hard * hard * gain, length);
        for (UInt i = 0; i < length; ++i)
          out[i] += level.at(i) * stick.next() * band.band(white());
      }
      return !skin[0].over();
    }

  } // namespace DSP
} // namespace YSE
