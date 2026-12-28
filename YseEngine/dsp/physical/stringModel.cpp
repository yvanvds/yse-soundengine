#include "stringModel.hpp"

#include <algorithm>
#include <cmath>

namespace {
  constexpr Dbl PI = 3.14159265358979323846;
  constexpr Dbl NEPERS_60DB = 6.90775527898213705205; // ln(1000)

  // The time constant of the smoothing, in seconds.
  constexpr Dbl SMOOTHING = 0.005;
  // The delay of a line changes by at most this many samples per sample: the wave
  // in it then plays at half to one and a half times its speed, and never stops.
  constexpr Dbl FASTEST_BEND = 0.5;
  // The tuning filter takes over the fraction of the delay at this rate, in
  // samples per sample.
  constexpr Dbl TUNING_RATE = 0.001;

  constexpr Dbl HAND_DECAY = 0.06; // seconds at a damping of 1
  constexpr Dbl STEEPEST_TILT = 0.9; // at 1 a constant offset would never die
  constexpr Dbl MIDDLE_C = 1.0 / 261.6256; // its period in seconds
  constexpr Dbl SHORTEST_PUSH = 4.0; // samples; less would alias
  constexpr Flt SILENT = 3e-5f; // -90 dB
  constexpr Dbl LARGEST_INPUT = 1000.0; // far over what makes a difference
  constexpr Dbl SETTLED = 1e-7; // a part of the value

  // The dispersion filter: SECTIONS equal allpass filters of the second order.
  constexpr Dbl SECTIONS = 2.0;
  // With these two the first ten partials are within 8 cents of the formula up to
  // C6, for every stiffness and at 44.1 kHz and up. A shorter period leaves too few
  // samples of delay to spread: up to 18 cents at C7, for the stiffest strings.
  constexpr Dbl SPREAD_DELAY = 1.7;
  constexpr Dbl SPREAD_PARTIAL = 9.0;

  inline UInt Clamp(UInt length) {
    return length > YSE::STANDARD_BUFFERSIZE ? YSE::STANDARD_BUFFERSIZE : length;
  }

  // Within the capacity set in the constructor: no allocation.
  inline void Fit(YSE::DSP::buffer& b, UInt length) {
    if (b.getLength() != length) b.resize(length);
  }

  // Part of the way to `target`. True when it is there.
  inline bool Approach(Dbl& value, Dbl target, Dbl part) {
    const Dbl distance = target - value;
    if (std::fabs(distance) <= SETTLED * (std::fabs(target) + 1.0)) {
      value = target;
      return true;
    }
    value += distance * part;
    return false;
  }

  // One raised cosine of `width` samples.
  inline Dbl Push(Dbl at, Dbl width) {
    if (at <= 0.0 || at >= width) return 0.0;
    return 0.5 - 0.5 * std::cos(2.0 * PI * at / width);
  }

  // Leaves what a string normally does alone, and never passes LOUDEST.
  inline Flt Hold(Dbl value) {
    constexpr Dbl FREE = YSE::DSP::stringModel::LOUDEST / 2.0;
    const Dbl size = std::fabs(value);
    if (size <= FREE) return static_cast<Flt>(value);
    const Dbl over = size - FREE;
    return static_cast<Flt>(std::copysign(FREE + over / (1.0 + over / FREE), value));
  }

  // One step of an allpass filter of the second order, as a normalized ladder. It
  // keeps the energy of what is in it, also while its coefficients move.
  inline Dbl Allpass(Dbl x, Dbl k1, Dbl c1, Dbl k2, Dbl c2, std::array<Dbl, 2>& state) {
    const Dbl y = k2 * x + c2 * state[1];
    const Dbl inner = c2 * x - k2 * state[1];
    state[1] = k1 * inner + c1 * state[0];
    state[0] = c1 * inner - k1 * state[0];
    return y;
  }

  // The weights of four samples in a row, for a point `t` past the third.
  inline std::array<Dbl, 4> Lagrange(Dbl t) {
    const Dbl a = t + 1.0;
    const Dbl b = t - 1.0;
    const Dbl c = t - 2.0;
    return {a * t * b / 6.0, -a * t * c / 2.0, a * b * c / 2.0, -t * b * c / 6.0};
  }
} // namespace

namespace YSE {
  namespace DSP {

    // ─── one line ───────────────────────────────────────────────────────────────

    void stringModel::line::clear() {
      std::fill(memory.begin(), memory.end(), 0.f);
      low = 0.0;
      spread = {};
    }

    // The loop is in tune when a partial comes back in phase: the phase that the
    // line and the filters add up to at its frequency is a whole number of turns.
    bool stringModel::line::aim(const goal& target, UInt count, bool jump) {
      const Dbl w = 2.0 * PI / target.period; // the first partial, in radians per sample
      moves = true;

      // The loss. A gain g and a one-pole low-pass lose ln(1/g) + ln(1 + K s^2) / 2
      // nepers in each turn, with s the sine of half the frequency. The second part
      // grows with the square of a low frequency. It gets `tilt` of the loss of the
      // first partial, so that g is below 1 and the loop is stable at any frequency.
      const Dbl loss = target.loss * target.period;
      const Dbl half = std::sin(0.5 * w);
      const Dbl root = std::sqrt(1.0 + std::expm1(2.0 * target.tilt * loss) / (half * half));
      const Dbl pole = (root - 1.0) / (root + 1.0);
      to[LOSS_POLE] = pole;
      to[LOSS_GAIN] = std::exp(-(1.0 - target.tilt) * loss) * 2.0 / (root + 1.0);
      const Dbl lossDelay = std::atan2(pole * std::sin(w), 1.0 - pole * std::cos(w)) / w;

      // The dispersion. Partial n of a stiff string is at n sqrt((1 + B n^2) /
      // (1 + B)), so the higher ones have to come back sooner. Two equal allpass
      // filters give the low partials a delay that the high ones do not get. How
      // much follows from the series of the phase around 0: the curve of an allpass
      // filter goes with the third power of its delay, that of the string with B.
      const Dbl b = target.inharmonicity;
      const Dbl least = 2.0 * SECTIONS;
      const Dbl longest = SPREAD_DELAY * target.period;
      const Dbl spreadDelay = std::cbrt(least * least * least + longest * longest * longest * b);

      // The rest is for the line. Reading it between two samples takes away high
      // partials, more for one pitch than for another. The allpass filters do not, but
      // they can not jump. So the line does the moving, and the filters take over the
      // fraction bit by bit.
      const Dbl total = target.period - lossDelay - spreadDelay;
      const Dbl wanted = total - std::floor(total + 0.5); // -0.5 to 0.5
      const Dbl most = jump ? 1.0 : TUNING_RATE * static_cast<Dbl>(count);
      tuning += std::clamp(wanted - tuning, -most, most);
      const Dbl delay = total - tuning;
      to[DELAY] = std::clamp(delay, 2.0, static_cast<Dbl>(size - 3));

      // The phase of the allpass filters is given at two frequencies: w, and that of a
      // partial further up that is well below the Nyquist frequency. That makes two
      // linear equations in their coefficients.
      const Dbl highest = 0.7 * PI / w;
      const Dbl square = (1.0 + b) * highest * highest;
      const Dbl partial = std::min(
          SPREAD_PARTIAL, std::sqrt(2.0 * square / (1.0 + std::sqrt(1.0 + 4.0 * b * square))));
      const Dbl v = w * partial * std::sqrt((1.0 + b * partial * partial) / (1.0 + b));
      const Dbl atW = w - (2.0 * PI - (delay + lossDelay) * w) / least;
      const Dbl atV = v - (2.0 * PI * partial - (delay + lossDelay) * v) / least;
      const Dbl w1 = std::sin(w - atW);
      const Dbl w2 = std::sin(2.0 * w - atW);
      const Dbl v1 = std::sin(v - atV);
      const Dbl v2 = std::sin(2.0 * v - atV);
      const Dbl sw = std::sin(atW);
      const Dbl sv = std::sin(atV);
      const Dbl determinant = w1 * v2 - w2 * v1;
      const Dbl a1 = (sw * v2 - w2 * sv) / determinant;
      const Dbl a2 = (w1 * sv - sw * v1) / determinant;
      const Dbl k2 = a2;
      const Dbl k1 = a1 / (1.0 + a2);
      to[FIRST_K] = k1;
      to[FIRST_C] = std::sqrt((1.0 - k1) * (1.0 + k1));
      to[SECOND_K] = k2;
      to[SECOND_C] = std::sqrt((1.0 - k2) * (1.0 + k2));

      if (jump) {
        now = to;
        moves = false;
      }
      return tuning == wanted;
    }

    template <bool MOVES> Flt stringModel::line::render(const Flt* in, Flt* out, UInt count) {
      coefficients c = now;
      coefficients step{};
      if (MOVES) {
        for (std::size_t i = 0; i < c.size(); ++i)
          step[i] = (to[i] - now[i]) / static_cast<Dbl>(count);
      }
      auto whole = static_cast<std::size_t>(c[DELAY]);
      std::array<Dbl, 4> weights = Lagrange(c[DELAY] - static_cast<Dbl>(whole));
      Dbl lowNow = low;
      std::array<std::array<Dbl, 2>, 2> spreadNow = spread;
      std::size_t write = next;
      Flt peak = 0.f;

      for (UInt i = 0; i < count; ++i) {
        if (MOVES) {
          for (std::size_t j = 0; j < c.size(); ++j)
            c[j] += step[j];
          whole = static_cast<std::size_t>(c[DELAY]);
          weights = Lagrange(c[DELAY] - static_cast<Dbl>(whole));
        }
        // The four samples from whole + 2 to whole - 1 back.
        const std::size_t back = whole + 2;
        const Flt* x = &memory[write >= back ? write - back : write + size - back];
        Dbl y = weights[0] * x[0] + weights[1] * x[1] + weights[2] * x[2] + weights[3] * x[3];
        for (std::array<Dbl, 2>& state : spreadNow)
          y = Allpass(y, c[FIRST_K], c[FIRST_C], c[SECOND_K], c[SECOND_C], state);
        lowNow = c[LOSS_GAIN] * y + c[LOSS_POLE] * lowNow;
        const Flt value = Hold(lowNow + static_cast<Dbl>(in[i]));
        memory[write] = value;
        if (write < 3) memory[write + size] = value;
        if (++write == size) write = 0;
        out[i] = value;
        peak = std::max(peak, std::fabs(value));
      }

      if (MOVES) now = to;
      low = lowNow;
      spread = spreadNow;
      next = write;
      return peak;
    }

    Flt stringModel::line::run(const Flt* in, Flt* out, UInt count) {
      if (!moves) return render<false>(in, out, count);
      moves = false;
      return render<true>(in, out, count);
    }

    // ─── the settings ───────────────────────────────────────────────────────────

    stringModel::stringModel(UInt highestSampleRate) : output(STANDARD_BUFFERSIZE) {
      const UInt highest = std::max<UInt>(highestSampleRate, 8000);
      for (line& l : lines) {
        l.size =
            static_cast<std::size_t>(std::ceil(static_cast<Dbl>(highest) / LOWEST_FREQUENCY)) + 8;
        l.memory.assign(l.size + 3, 0.f);
      }
      output = 0.f;
    }

    void stringModel::set(Flt& setting, Flt value, Flt lowest, Flt highest) {
      if (!std::isfinite(value)) return;
      value = std::clamp(value, lowest, highest);
      if (value == setting) return;
      setting = value;
      changed = true;
    }

    stringModel& stringModel::frequency(Flt hz) {
      set(hertz, hz, LOWEST_FREQUENCY, static_cast<Flt>(HIGHEST_SAMPLERATE) / 8.f);
      return *this;
    }

    stringModel& stringModel::decay(Flt time) {
      set(seconds, time, SHORTEST_DECAY, LONGEST_DECAY);
      return *this;
    }

    stringModel& stringModel::brightness(Flt amount) {
      set(bright, amount, 0.f, 1.f);
      return *this;
    }

    stringModel& stringModel::stiffness(Flt amount) {
      set(stiff, amount, 0.f, 1.f);
      return *this;
    }

    stringModel& stringModel::position(Flt part) {
      if (std::isfinite(part)) place = std::clamp(part, 0.f, 1.f);
      return *this;
    }

    stringModel& stringModel::hardness(Flt amount) {
      if (std::isfinite(amount)) hard = std::clamp(amount, 0.f, 1.f);
      return *this;
    }

    stringModel& stringModel::damping(Flt amount) {
      set(damp, amount, 0.f, 1.f);
      return *this;
    }

    stringModel& stringModel::detune(Flt amount) {
      set(cents, amount, 0.f, LARGEST_DETUNE);
      return *this;
    }

    Flt stringModel::inharmonicity(Flt stiffness) {
      return 0.001f * stiffness * stiffness * stiffness;
    }

    // ─── playing ────────────────────────────────────────────────────────────────

    // The period that belongs to the frequency, in samples.
    Dbl stringModel::wantedPeriod() const {
      const Dbl fs = static_cast<Dbl>(rate);
      return std::clamp(fs / static_cast<Dbl>(hertz), 8.0, static_cast<Dbl>(lines[0].size - 8));
    }

    void stringModel::followRate() {
      if (rate == SAMPLERATE) return;
      rate = std::max<UInt>(SAMPLERATE, 1);
      glide = 1.0 - std::exp(-static_cast<Dbl>(STEP) / (SMOOTHING * static_cast<Dbl>(rate)));
      clear();
    }

    stringModel& stringModel::clear() {
      for (line& l : lines)
        l.clear();
      pushes = {};
      pulled = 0.0;
      offset = 0.0;
      secondRuns = false;
      resting = true;
      jumps = true;
      silentFor = 0;
      return *this;
    }

    stringModel& stringModel::pluck(Flt velocity) {
      play(velocity, true);
      return *this;
    }

    stringModel& stringModel::strike(Flt velocity) {
      play(velocity, false);
      return *this;
    }

    // Both begin with a push of a short time against the string: the edge of what
    // comes off it, or the hammer that touches it. It goes both ways along the
    // string, and what comes back from the nearest end is the same push the other way
    // around. The partials that have a node here are not in the sum of the two. The
    // force of a plucked string on its bridge is a block wave, so a pluck goes through
    // an integrator, which leaks within a few periods.
    void stringModel::play(Flt velocity, bool plucked) {
      if (!(velocity > 0.f)) return;
      const Dbl force = std::min(velocity, 1.f);
      followRate();
      push* free = &pushes[0];
      for (push& p : pushes) {
        if (!p.active) {
          free = &p;
          break;
        }
        if (p.back + p.width - p.at < free->back + free->width - free->at) free = &p;
      }
      const Dbl length = wantedPeriod();
      const Dbl fs = static_cast<Dbl>(rate);
      const Dbl longest = plucked ? 0.002 : 0.004; // seconds, for a middle C
      const Dbl shortest = plucked ? 0.04 : 0.05; // a part of that
      const Dbl width = longest * std::pow(shortest, static_cast<Dbl>(hard)) *
                        std::sqrt(length / (MIDDLE_C * fs)) * std::pow(force, -0.25) * fs;
      free->at = 0.0;
      free->width = std::max(std::min(width, length), SHORTEST_PUSH);
      free->back = length * std::max(std::min(place, 1.f - place), 0.01f);
      free->size = plucked ? force : force * std::min(1.0, 0.4 * std::sqrt(length / free->width));
      free->plucked = plucked;
      free->active = true;
      if (plucked) letGo = std::exp(-2.0 / length);
      resting = false;
      silentFor = 0;
    }

    void stringModel::move(UInt count) {
      if (!changed && !jumps) return;
      const Dbl fs = static_cast<Dbl>(rate);
      Dbl part = glide;
      if (jumps) {
        part = 1.0;
      } else if (count != STEP) {
        part = 1.0 - std::exp(-static_cast<Dbl>(count) / (SMOOTHING * fs));
      }

      // A hand on the string shortens the decay, and more so for the high partials.
      Dbl time = static_cast<Dbl>(seconds);
      if (damp > 0.f && time > HAND_DECAY)
        time *= std::pow(HAND_DECAY / time, static_cast<Dbl>(damp));
      const Dbl shine = static_cast<Dbl>(bright) * (1.0 - 0.5 * static_cast<Dbl>(damp));

      bool there = true;
      const auto go = [&](Dbl& value, Dbl target) {
        if (part == 1.0) {
          value = target;
        } else if (!Approach(value, target, part)) {
          there = false;
        }
      };
      const Dbl before = period;
      go(period, wantedPeriod());
      if (!jumps) {
        const Dbl most = FASTEST_BEND * static_cast<Dbl>(count);
        period = std::clamp(period, before - most, before + most);
      }
      go(lossRate, NEPERS_60DB / (time * fs));
      go(tilt, std::pow(10.0, -4.0 * shine));
      go(stiffNow, static_cast<Dbl>(stiff));
      go(centsNow, static_cast<Dbl>(cents));

      goal target{};
      target.period = period;
      target.loss = lossRate;
      target.tilt = std::min(STEEPEST_TILT, tilt * fs / (220.0 * period));
      target.inharmonicity = static_cast<Dbl>(inharmonicity(static_cast<Flt>(stiffNow)));

      // The second polarization begins at -10 dB, and takes over at about -25 dB.
      const Dbl apart = 1.0 - std::exp(-0.5 * centsNow);
      const Dbl mixed = 0.23 * apart;
      if (jumps) mix = mixed;
      mixTo = mixed;
      if (centsNow > 0.0) {
        const bool starts = !secondRuns;
        if (starts) lines[1].clear();
        secondRuns = true;
        goal other = target;
        other.period = period * std::exp2(-centsNow / 1200.0);
        other.loss = lossRate / (1.0 + 0.21 * apart);
        there = lines[1].aim(other, count, jumps || starts) && there;
        target.loss = lossRate / (1.0 - 0.3 * apart);
      } else if (mix <= 0.0) {
        secondRuns = false;
      }
      there = lines[0].aim(target, count, jumps) && there;
      changed = !there || mix != mixTo;
      jumps = false;
    }

    bool stringModel::excite(const Flt* in, UInt count) {
      bool plays = false;
      std::array<Dbl, STEP> pull{};
      std::array<Dbl, STEP> sum{};
      for (push& p : pushes) {
        if (!p.active) continue;
        plays = true;
        std::array<Dbl, STEP>& to = p.plucked ? pull : sum;
        const Dbl size = p.plucked ? 2.0 * p.size / p.width : p.size;
        for (UInt i = 0; i < count; ++i, p.at += 1.0)
          to[i] += size * (Push(p.at, p.width) - Push(p.at - p.back, p.width));
        p.active = p.at < p.back + p.width;
      }
      if (plays || pulled != 0.0) {
        for (UInt i = 0; i < count; ++i) {
          pulled = pulled * letGo + pull[i];
          sum[i] += pulled;
        }
        if (!plays && std::fabs(pulled) < 0.1 * static_cast<Dbl>(SILENT)) pulled = 0.0;
        plays = true;
      }
      if (in != nullptr) {
        // Without the part below 10 Hz: the string would add up an offset.
        const Dbl part = 2.0 * PI * 10.0 / static_cast<Dbl>(rate);
        for (UInt i = 0; i < count; ++i) {
          const Dbl x = std::isfinite(in[i])
                            ? std::clamp(static_cast<Dbl>(in[i]), -LARGEST_INPUT, LARGEST_INPUT)
                            : 0.0;
          offset += (x - offset) * part;
          sum[i] += x - offset;
        }
      } else {
        offset = 0.0;
      }
      for (UInt i = 0; i < count; ++i)
        excitation[i] = static_cast<Flt>(sum[i]);
      return plays;
    }

    buffer& stringModel::run(buffer* in, buffer* frequencySignal, buffer* dampingSignal,
                             UInt length) {
      Fit(output, length);
      followRate();
      const Flt* x = in != nullptr ? in->getPtr() : nullptr;
      const Flt* hz = frequencySignal != nullptr ? frequencySignal->getPtr() : nullptr;
      const Flt* hand = dampingSignal != nullptr ? dampingSignal->getPtr() : nullptr;
      Flt* y = output.getPtr();

      if (resting && x != nullptr &&
          std::any_of(x, x + length, [](Flt sample) { return sample != 0.f; }))
        resting = false;
      if (resting) {
        if (length > 0 && hz != nullptr) frequency(hz[length - 1]);
        if (length > 0 && hand != nullptr) damping(hand[length - 1]);
        std::fill(y, y + length, 0.f);
        return output;
      }

      for (UInt done = 0; done < length; done += STEP) {
        const UInt count = std::min(STEP, length - done);
        if (hz != nullptr) frequency(hz[done + count - 1]);
        if (hand != nullptr) damping(hand[done + count - 1]);
        move(count);
        const bool plays = excite(x != nullptr ? x + done : nullptr, count);
        Flt peak = lines[0].run(excitation.data(), y + done, count);
        if (secondRuns) {
          peak = std::max(peak, lines[1].run(excitation.data(), second.data(), count));
          const Dbl step = (mixTo - mix) / static_cast<Dbl>(count);
          for (UInt i = 0; i < count; ++i) {
            const auto part = static_cast<Flt>(mix + step * static_cast<Dbl>(i + 1));
            y[done + i] += part * (second[i] - y[done + i]);
          }
        }
        mix = mixTo;
        silentFor = plays || peak > SILENT ? 0 : silentFor + count;
      }
      // Silent for a whole turn: nothing is left in the lines.
      if (static_cast<Dbl>(silentFor) > period + static_cast<Dbl>(STEP)) clear();
      return output;
    }

    buffer& stringModel::operator()() {
      return run(nullptr, nullptr, nullptr, STANDARD_BUFFERSIZE);
    }

    buffer& stringModel::operator()(buffer& in) {
      return run(&in, nullptr, nullptr, Clamp(in.getLength()));
    }

    buffer& stringModel::operator()(buffer& in, buffer& frequencySignal, buffer& dampingSignal) {
      return run(&in, &frequencySignal, &dampingSignal,
                 std::min({Clamp(in.getLength()), frequencySignal.getLength(),
                           dampingSignal.getLength()}));
    }

  } // namespace DSP
} // namespace YSE
