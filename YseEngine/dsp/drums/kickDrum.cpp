#include "kickDrum.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace {
  constexpr Dbl BODY = 0.85; // its peak
  constexpr Dbl MOST_DRIVE = 8.0;

  // The click: two short tones.
  struct tick {
    Dbl hertz;
    Dbl seconds;
    Flt level;
  };
  constexpr std::array<tick, 2> CLICKS = {{{1900.0, 0.014, 0.35f}, {5300.0, 0.007, 0.35f}}};

  // The most drive for which the partials above half the sample rate are more than 60 dB
  // down. With x / sqrt(1 + x^2) as the curve, partial n of a sine with drive d goes as
  // exp(-n * asinh(1 / d)).
  Dbl DriveLimit(Dbl hz, Dbl rate) {
    return 1.0 / std::sinh(14.0 * hz / rate);
  }

  // In the order of the numbers.
  constexpr std::array<YSE::DSP::drumSetting, YSE::DSP::kickDrum::SETTINGS> TABLE = {{
      {"pitch", "Hz", 20.f, 400.f, 50.f},
      {"decay", "s", 0.05f, 5.f, 0.5f},
      {"dynamics", "", 0.f, 1.f, 0.5f},
      {"variation", "", 0.f, 1.f, 0.f},
      {"drop", "semitones", 0.f, 60.f, 30.f},
      {"drop_time", "s", 0.005f, 0.5f, 0.08f},
      {"click", "", 0.f, 1.f, 0.5f},
      {"drive", "", 0.f, 1.f, 0.3f},
  }};
} // namespace

namespace YSE {
  namespace DSP {

    kickDrum::kickDrum() : drum(TABLE) {}

    kickDrum& kickDrum::pitch(Flt hz) {
      set(PITCH, hz);
      return *this;
    }

    kickDrum& kickDrum::decay(Flt seconds) {
      set(DECAY, seconds);
      return *this;
    }

    kickDrum& kickDrum::drop(Flt semitones) {
      set(DROP, semitones);
      return *this;
    }

    kickDrum& kickDrum::dropTime(Flt seconds) {
      set(DROP_TIME, seconds);
      return *this;
    }

    kickDrum& kickDrum::click(Flt amount) {
      set(CLICK, amount);
      return *this;
    }

    kickDrum& kickDrum::drive(Flt amount) {
      set(DRIVE, amount);
      return *this;
    }

    Dbl kickDrum::fallen(Dbl at) const {
      const Dbl left = 1.0 - at / static_cast<Dbl>(get(DROP_TIME));
      const Dbl drop = left > 0.0 ? static_cast<Dbl>(get(DROP)) * left * left * left * left : 0.0;
      return std::min(hertz() * std::exp2(drop / 12.0), 0.4 * rate);
    }

    void kickDrum::start() {
      time = 0.0;
      phase = 0.0;
      fall.start();
      driven.start();
      for (std::size_t i = 0; i < beater.size(); ++i) {
        beater[i].start();
        beaterLevel[i].start();
      }
    }

    bool kickDrum::render(Flt* out, UInt length) {
      fall.length(seconds(), rate);
      const Dbl hz = fallen(time);
      time += static_cast<Dbl>(length) / rate;
      const Dbl hzTo = fallen(time);
      const Dbl turn = hz / rate;
      const Dbl faster = (hzTo - hz) / (rate * static_cast<Dbl>(length));

      const Dbl wanted = MOST_DRIVE * static_cast<Dbl>(get(DRIVE) * hard);
      const detail::drumLine drive = driven.to(
          static_cast<Flt>(std::min(wanted, DriveLimit(std::max(hz, hzTo), rate))), length);
      for (UInt i = 0; i < length; ++i) {
        // The curve is x / sqrt(1 + x^2) with x = drive * envelope * sine, divided by what
        // it makes of the peak of x, so that the peak follows the envelope.
        const Flt envelope = fall.next();
        const Flt sine = detail::DrumSine(static_cast<Flt>(phase));
        const Flt most = drive.at(i) * envelope;
        const Flt x = most * sine;
        out[i] = static_cast<Flt>(BODY) * envelope * sine *
                 std::sqrt((1.f + most * most) / (1.f + x * x));
        phase += turn + faster * static_cast<Dbl>(i);
        if (phase >= 1.0) phase -= 1.0;
      }

      for (std::size_t i = 0; i < beater.size(); ++i) {
        const detail::drumLine level =
            beaterLevel[i].to(CLICKS[i].level * get(CLICK) * hard * hard, length);
        if (!beater[i].over())
          beater[i].add(out, length, CLICKS[i].hertz, CLICKS[i].hertz, CLICKS[i].seconds, level,
                        rate);
      }
      return !fall.over();
    }

  } // namespace DSP
} // namespace YSE
