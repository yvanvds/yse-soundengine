#include "drum.hpp"

#include <algorithm>
#include <cmath>

#include "drumParts.hpp"

namespace YSE {
  namespace DSP {

    drum::drum(const drumSetting* table, UInt count)
      : table(table), count(count), random(detail::NewWhiteSeed()), output(STANDARD_BUFFERSIZE) {
      for (UInt i = 0; i < count; ++i)
        values[i] = table[i].initial;
      output = 0.f;
    }

    drum::~drum() = default;

    // ─── the settings ───────────────────────────────────────────────────────────

    const drumSetting& drum::setting(UInt index) const {
      return table[std::min(index, count - 1)];
    }

    drum& drum::set(UInt index, Flt value) {
      if (index >= count || !std::isfinite(value)) return *this;
      const drumSetting& range = table[index];
      value = std::clamp(value, range.lowest, range.highest);
      values[index] = range.whole ? std::round(value) : value;
      return *this;
    }

    drum& drum::dynamics(Flt amount) {
      return set(DYNAMICS, amount);
    }

    drum& drum::variation(Flt amount) {
      return set(VARIATION, amount);
    }

    drum& drum::seed(std::uint32_t value) {
      random = value;
      return *this;
    }

    Flt drum::white() {
      return static_cast<Flt>(detail::NextWhite(random));
    }

    Dbl drum::hertz() const {
      return static_cast<Dbl>(values[PITCH]) * tuning;
    }

    Dbl drum::seconds(UInt index) const {
      return static_cast<Dbl>(get(index)) * longer;
    }

    // ─── playing ────────────────────────────────────────────────────────────────

    drum& drum::trigger(Flt velocity) {
      if (!(velocity > 0.f)) return *this;
      velocity = std::min(velocity, 1.f);
      retire();
      const Dbl varied = static_cast<Dbl>(get(VARIATION));
      tuning = std::exp2(varied * static_cast<Dbl>(white()) / 12.0);
      longer = std::exp2(varied * static_cast<Dbl>(white()) * 0.32);
      const Dbl softer = varied * std::fabs(static_cast<Dbl>(white())) * 4.0; // dB
      level = velocity * velocity * static_cast<Flt>(std::pow(10.0, -softer / 20.0));
      hard = 1.f - get(DYNAMICS) * (1.f - velocity);
      sounding = true;
      heard = false;
      start();
      return *this;
    }

    drum& drum::choke() {
      retire();
      return *this;
    }

    drum& drum::clear() {
      sounding = false;
      tailLeft = 0;
      return *this;
    }

    void drum::hit(Flt* out, UInt length) {
      rate = static_cast<Dbl>(std::max<UInt>(SAMPLERATE, 1));
      heard = true;
      UInt done = 0;
      while (done < length && sounding) {
        const UInt step = std::min(length - done, detail::DRUM_STEP);
        sounding = render(out + done, step);
        for (UInt i = done; i < done + step; ++i)
          out[i] *= level;
        done += step;
      }
      std::fill(out + done, out + length, 0.f);
    }

    void drum::retire() {
      if (!sounding) return;
      if (heard) {
        // The rest of the hit is computed now, so that the new one can take its place.
        std::copy(tail.begin() + tailAt, tail.begin() + tailAt + tailLeft, tail.begin());
        tailAt = 0;
        const UInt fade = std::clamp<UInt>(static_cast<UInt>(FADE * static_cast<Flt>(SAMPLERATE)),
                                           1, LONGEST_TAIL);
        if (tailLeft < fade) std::fill(tail.begin() + tailLeft, tail.begin() + fade, 0.f);
        tailLeft = std::max(tailLeft, fade);
        std::array<Flt, detail::DRUM_STEP> rest{};
        for (UInt at = 0; at < fade && sounding; at += detail::DRUM_STEP) {
          const UInt step = std::min(fade - at, detail::DRUM_STEP);
          hit(rest.data(), step);
          for (UInt i = 0; i < step; ++i) {
            const Flt x = (static_cast<Flt>(at + i) + 0.5f) / static_cast<Flt>(fade);
            tail[at + i] += rest[i] * (1.f - x * x * (3.f - 2.f * x));
          }
        }
      }
      sounding = false;
    }

    buffer& drum::process(UInt length) {
      length = std::min(length, STANDARD_BUFFERSIZE);
      // Within the capacity set in the constructor: no allocation.
      if (output.getLength() != length) output.resize(length);
      Flt* const out = output.getPtr();
      if (sounding)
        hit(out, length);
      else
        std::fill(out, out + length, 0.f);
      const UInt rest = std::min(length, tailLeft);
      for (UInt i = 0; i < rest; ++i)
        out[i] += tail[tailAt + i];
      tailAt += rest;
      tailLeft -= rest;
      return output;
    }

  } // namespace DSP
} // namespace YSE
