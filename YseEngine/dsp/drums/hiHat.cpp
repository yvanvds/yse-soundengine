#include "hiHat.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace {
  // The squares, as multiples of the pitch. Chosen so that no two are near a simple ratio.
  constexpr std::array<Dbl, 6> RATIOS = {1.0, 1.327, 1.471, 1.786, 2.143, 2.594};
  constexpr Dbl MIDDLE_RATIO = 1.72;
  // Below this pitch the edges of the squares are so far apart that they are heard one by
  // one. The level then stays that of this pitch, or the edges would be far too high.
  constexpr Dbl SPARSE = 180.0; // Hz
  constexpr Flt LOUDNESS = 0.23f; // RMS at the start
  constexpr Dbl DARKEST = 2500.0; // Hz
  constexpr Dbl OCTAVES = 1.8; // from the darkest to the brightest
  constexpr Dbl HIGH_Q = 0.7071;
  constexpr Dbl BAND_Q = 0.8;
  constexpr Dbl BAND_ABOVE = 1.5; // the band pass is so many times the high pass

  // In the order of the numbers.
  constexpr std::array<YSE::DSP::drumSetting, YSE::DSP::hiHat::SETTINGS> TABLE = {{
      {"pitch", "Hz", 100.f, 2000.f, 420.f},
      {"decay", "s", 0.02f, 5.f, 0.08f},
      {"dynamics", "", 0.f, 1.f, 0.5f},
      {"variation", "", 0.f, 1.f, 0.f},
      {"metal", "", 0.f, 1.f, 0.7f},
      {"brightness", "", 0.f, 1.f, 0.5f},
  }};
} // namespace

namespace YSE {
  namespace DSP {

    hiHat::hiHat() : drum(TABLE) {}

    hiHat& hiHat::pitch(Flt hz) {
      set(PITCH, hz);
      return *this;
    }

    hiHat& hiHat::decay(Flt seconds) {
      set(DECAY, seconds);
      return *this;
    }

    hiHat& hiHat::metal(Flt amount) {
      set(METAL, amount);
      return *this;
    }

    hiHat& hiHat::brightness(Flt amount) {
      set(BRIGHTNESS, amount);
      return *this;
    }

    void hiHat::start() {
      for (blRect& square : squares)
        square.phase(0.5f + 0.5f * white());
      fall.start();
      high.start();
      band.start();
      squaresLevel.start();
      noiseLevel.start();
    }

    bool hiHat::render(Flt* out, UInt length) {
      fall.length(seconds(), rate);
      // A hit that is half as hard is up to three quarters of an octave darker.
      const Dbl octaves =
          OCTAVES * static_cast<Dbl>(get(BRIGHTNESS)) - 1.5 * static_cast<Dbl>(1.f - hard);
      const Dbl hz = std::min(DARKEST * std::exp2(octaves), 0.25 * rate);
      high.tune(hz, HIGH_Q, rate);
      band.tune(hz * BAND_ABOVE, BAND_Q, rate);

      // Of a square with frequency f, 4 / pi^2 * f / hz of the power is above hz. These gains
      // go with the pitch and the filter at once: a gain that lags is a burst (see
      // DrumNoiseGain). Only the balance moves in a line.
      const Dbl above = std::min(0.4 * std::max(hertz(), SPARSE) * MIDDLE_RATIO / hz, 1.0);
      const Dbl metal = static_cast<Dbl>(get(METAL));
      const Flt squaresGain = LOUDNESS * static_cast<Flt>(1.0 / std::sqrt(6.0 * above));
      const Flt noiseGain =
          LOUDNESS * detail::DrumNoiseGain(detail::DrumBandwidth(hz * BAND_ABOVE, BAND_Q), rate);

      std::fill(out, out + length, 0.f);
      for (std::size_t s = 0; s < squares.size(); ++s) {
        const Dbl pitch = std::min(hertz() * RATIOS[s], 0.45 * rate);
        const Flt* const wave = squares[s](static_cast<Flt>(pitch), length).getPtr();
        for (UInt i = 0; i < length; ++i)
          out[i] += wave[i];
      }
      const detail::drumLine squaresNow =
          squaresLevel.to(static_cast<Flt>(std::sqrt(metal)), length);
      const detail::drumLine noiseNow =
          noiseLevel.to(static_cast<Flt>(std::sqrt(1.0 - metal)), length);
      for (UInt i = 0; i < length; ++i) {
        const Flt x =
            squaresGain * squaresNow.at(i) * out[i] + noiseGain * noiseNow.at(i) * white();
        out[i] = fall.next() * band.band(high.high(x));
      }
      return !fall.over();
    }

  } // namespace DSP
} // namespace YSE
