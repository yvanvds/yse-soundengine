#include "biquadCascade.hpp"

#include <algorithm>
#include <cmath>

namespace YSE {
  namespace DSP {

    namespace {
      // Two values that say how a section filters, before and after a new
      // list: near when they have the same sign and are within a factor of
      // two of each other, or both within NEAR_ABSOLUTE of each other.
      constexpr Dbl NEAR_RELATIVE = 0.5;
      constexpr Dbl NEAR_ABSOLUTE = 1e-5;

      Bool Close(Dbl from, Dbl to, Dbl absolute = NEAR_ABSOLUTE) {
        return std::abs(to - from) <=
               NEAR_RELATIVE * std::max(std::abs(from), std::abs(to)) + absolute;
      }

      // The numerator coefficient largest in size: the section's gain.
      Dbl Peak(const Dbl* a) {
        Dbl peak = a[0];
        for (int i = 1; i < 3; ++i)
          if (std::abs(a[i]) > std::abs(peak)) peak = a[i];
        return peak;
      }

      // Whether a running section can move from `from` to `to` keeping its
      // state (#1354): each value the class description lists stays close.
      Bool Near(const biQuad::coefficientSet& from, const Flt* to) {
        const Dbl old[5] = {from.a0, from.a1, from.a2, from.b1, from.b2};
        Dbl next[5];
        // A non-finite value leaves that coefficient as it is.
        for (int i = 0; i < 5; ++i)
          next[i] = std::isfinite(to[i]) ? static_cast<Dbl>(to[i]) : old[i];
        if (!Close(1.0 + old[3] + old[4], 1.0 + next[3] + next[4])) return false;
        if (!Close(1.0 - old[3] + old[4], 1.0 - next[3] + next[4])) return false;
        if (!Close(1.0 - old[4], 1.0 - next[4])) return false;
        const Dbl g = Peak(old);
        const Dbl h = Peak(next);
        // A silent numerator stays near only to another.
        if (g == 0.0 || h == 0.0) return g == h;
        if (!Close(g, h, 0.0)) return false;
        const Dbl x[3] = {old[0] / g, old[1] / g, old[2] / g};
        const Dbl y[3] = {next[0] / h, next[1] / h, next[2] / h};
        return Close(x[0] + x[1] + x[2], y[0] + y[1] + y[2]) &&
               Close(x[0] - x[1] + x[2], y[0] - y[1] + y[2]) && Close(x[0] - x[2], y[0] - y[2]);
      }
    } // namespace

    biquadCascade::biquadCascade(UInt capacity) : output(STANDARD_BUFFERSIZE) {
      const UInt sections = std::clamp<UInt>(capacity, 1, MAX_CAPACITY);
      stages.reserve(sections);
      for (UInt i = 0; i < sections; ++i) {
        stages.emplace_back();
        // Select the coefficient path (all 0) so a block call never runs a
        // section on the type path.
        stages.back().coefficients(0.f, 0.f, 0.f, 0.f, 0.f);
      }
    }

    void biquadCascade::Set(UInt index, const Flt* values, Bool fresh) {
      biQuad& stage = stages[index];
      if (fresh) {
        // Unsmoothed, so the section starts at these coefficients rather
        // than moving to them from the ones it had when last in use.
        stage.smooth(false);
        stage.clear();
      }
      stage.coefficients(values[0], values[1], values[2], values[3], values[4]);
      if (fresh) stage.smooth(smoothing);
    }

    biquadCascade& biquadCascade::coefficients(const Flt* values, UInt count) {
      if (values == nullptr) return *this;
      const UInt sets = std::min(count / 5, capacity());
      if (sets == 0) return *this;
      // The running sections keep their state only when the list has as
      // many sections and moves each of them near; otherwise every section
      // starts from silence at its new coefficients.
      Bool keep = sets == running;
      for (UInt i = 0; keep && i < sets; ++i)
        keep = Near(stages[i].coefficients(), values + 5 * i);
      for (UInt i = 0; i < sets; ++i)
        Set(i, values + 5 * i, !keep);
      active = running = sets;
      return *this;
    }

    biQuad::coefficientSet biquadCascade::coefficients(UInt section) const {
      if (section >= active) return {};
      return stages[section].coefficients();
    }

    biquadCascade& biquadCascade::smooth(Bool on) {
      if (on == smoothing) return *this;
      smoothing = on;
      for (auto& stage : stages)
        stage.smooth(on);
      return *this;
    }

    biquadCascade& biquadCascade::clear() {
      constexpr Flt none[5] = {0.f, 0.f, 0.f, 0.f, 0.f};
      for (UInt i = 0; i < capacity(); ++i)
        Set(i, none, true);
      // Silent sections have nothing to move from: the next coefficients
      // apply at once.
      running = 0;
      return *this;
    }

    Flt biquadCascade::process(Flt in) {
      Flt y = in;
      for (UInt i = 0; i < active; ++i)
        y = stages[i].process(y);
      if (bypassed) return in;
      if (muted) return 0.f;
      return y;
    }

    buffer& biquadCascade::operator()(buffer& in) {
      buffer* signal = &in;
      for (UInt i = 0; i < active; ++i)
        signal = &stages[i](*signal, nullptr, nullptr, nullptr, nullptr, nullptr);
      if (active > 0 && !bypassed && !muted) return *signal;

      const UInt length = std::min(in.getLength(), STANDARD_BUFFERSIZE);
      // Within the capacity set in the constructor: no allocation.
      if (output.getLength() != length) output.resize(length);
      Flt* y = output.getPtr();
      if (muted && !bypassed) {
        std::fill(y, y + length, 0.f);
      } else {
        const Flt* x = in.getPtr();
        std::copy(x, x + length, y);
      }
      return output;
    }

  } // namespace DSP
} // namespace YSE
