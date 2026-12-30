#include "snareDrum.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace {
  constexpr Dbl UPPER_MODE = 1.72; // times the pitch
  constexpr Flt SKIN = 0.7f; // the peak of the two modes together
  constexpr Flt SNARES = 0.24f; // RMS at the start
  constexpr Dbl DARKEST = 1200.0; // Hz
  constexpr Dbl OCTAVES = 3.0; // from the darkest to the brightest
  constexpr Dbl BAND_Q = 0.6;

  // In the order of the numbers.
  constexpr std::array<YSE::DSP::drumSetting, YSE::DSP::snareDrum::SETTINGS> TABLE = {{
      {"pitch", "Hz", 80.f, 600.f, 185.f},
      {"decay", "s", 0.03f, 3.f, 0.18f},
      {"dynamics", "", 0.f, 1.f, 0.5f},
      {"variation", "", 0.f, 1.f, 0.f},
      {"tone", "", 0.f, 1.f, 0.4f},
      {"snap", "", 0.f, 1.f, 0.6f},
      {"snap_decay", "s", 0.03f, 3.f, 0.25f},
      {"brightness", "", 0.f, 1.f, 0.5f},
  }};
} // namespace

namespace YSE {
  namespace DSP {

    snareDrum::snareDrum() : drum(TABLE) {}

    snareDrum& snareDrum::pitch(Flt hz) {
      set(PITCH, hz);
      return *this;
    }

    snareDrum& snareDrum::decay(Flt seconds) {
      set(DECAY, seconds);
      return *this;
    }

    snareDrum& snareDrum::tone(Flt amount) {
      set(TONE, amount);
      return *this;
    }

    snareDrum& snareDrum::snap(Flt amount) {
      set(SNAP, amount);
      return *this;
    }

    snareDrum& snareDrum::snapDecay(Flt seconds) {
      set(SNAP_DECAY, seconds);
      return *this;
    }

    snareDrum& snareDrum::brightness(Flt amount) {
      set(BRIGHTNESS, amount);
      return *this;
    }

    void snareDrum::start() {
      for (std::size_t i = 0; i < skin.size(); ++i) {
        skin[i].start();
        skinLevel[i].start();
      }
      rattle.start();
      rattleLevel.start();
      band.start();
    }

    bool snareDrum::render(Flt* out, UInt length) {
      std::fill(out, out + length, 0.f);
      const Flt tone = get(TONE);
      const std::array<Flt, 2> levels = {SKIN * (1.f - tone), SKIN * tone * hard};
      const std::array<Dbl, 2> pitches = {hertz(), hertz() * UPPER_MODE};
      for (std::size_t i = 0; i < skin.size(); ++i) {
        const detail::drumLine level = skinLevel[i].to(levels[i], length);
        if (!skin[i].over())
          skin[i].add(out, length, pitches[i], pitches[i], seconds(), level, rate);
      }

      if (!rattle.over()) {
        // A hit that is half as hard is up to three quarters of an octave darker.
        const Dbl octaves =
            OCTAVES * static_cast<Dbl>(get(BRIGHTNESS)) - 1.5 * static_cast<Dbl>(1.f - hard);
        const Dbl hz = std::min(DARKEST * std::exp2(octaves), 0.4 * rate);
        band.tune(hz, BAND_Q, rate);
        rattle.length(seconds(SNAP_DECAY), rate);
        const Flt gain = detail::DrumNoiseGain(detail::DrumBandwidth(hz, BAND_Q), rate);
        const detail::drumLine level =
            rattleLevel.to(SNARES * get(SNAP) * hard * hard * gain, length);
        for (UInt i = 0; i < length; ++i)
          out[i] += level.at(i) * rattle.next() * band.band(white());
      }
      return !skin[0].over() || (!rattle.over() && get(SNAP) > 0.f);
    }

  } // namespace DSP
} // namespace YSE
