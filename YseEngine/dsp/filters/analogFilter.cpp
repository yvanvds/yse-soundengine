/*
  ==============================================================================

    analogFilter.cpp
    Filters that behave like analog circuits (issue #1590).

    Sources. "Zavalishin" is Vadim Zavalishin, "The Art of VA Filter Design", revision
    2.1.2 (2020):
      - the ladder and its modes: 5.1 and 5.5. What saturates in it: 6.9, figure 6.33.
      - the diode ladder: 5.10. What saturates in it: 6.9, figure 6.34.
      - the Sallen-Key filter: 5.8, figures 5.29 and 5.30, with the saturation in the
        feedback of figure 6.10.
      - averaging a saturator between two samples against aliasing: 6.13.
    The rest is our own: the state variable filter with these saturators, the way in
    which the loops are solved, the amplifier, the correction of its treble, and all
    constants.

    Solving a loop. All integrators are trapezoidal and nothing in a loop is delayed.
    A part that saturates turns x into x * Slope(x). With the slopes known a circuit is
    linear, and each step solves that exactly. So each step costs the same. A slope
    lies between 0 and 1, wherever it is taken, so with one that is a little off it is
    the same circuit with another resistor for a moment.
      - The slope that counts most is that of the part that holds the resonance back. A
        ladder takes it where the input of this step and the output of the last one put
        it. The other two take it where the loop comes out with the last slope.
      - For the other parts it is the slope of two steps ago. So a processor can work on
        them while it does the rest. They change slowly next to a step.
    Measured on the transistor ladder at the default factor, next to a loop that is
    solved until nothing changes: it sings within 16 cents of that one from 50 Hz to
    8 kHz, and without resonance the strongest tone that is not in tune is within 1 dB.

  ==============================================================================
*/

#include "analogFilter.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace YSE {
  namespace DSP {

    namespace {

      constexpr Flt PI = 3.14159265358979323846f;
      constexpr Flt SQRT_2 = 1.41421356237309504880f;

      constexpr UInt LARGEST = 4; // the most oversampling
      constexpr std::size_t FASTEST = static_cast<std::size_t>(STANDARD_BUFFERSIZE) * LARGEST;
      using block = std::array<Flt, STANDARD_BUFFERSIZE>;

      // The amplifier in front of the filter gives at most this. With it, it bends about
      // as much as tanh(x / 1.2).
      constexpr Flt LIMIT = 1.5f;
      // What goes in before that: beyond it, a number could become infinite.
      constexpr Flt LOUDEST = 1e6f;

      // By how much the feedback at a resonance of 1 is more than what the circuit needs
      // to oscillate. More is louder, and flatter.
      constexpr Flt SINGS = 1.03f;

      struct design {
        Flt feedback; // at a resonance of 1
        Flt headroom; // the level at which its parts saturate
        Flt tune; // the frequency of its stages, relative to where it oscillates
      };
      // The feedback at which a circuit begins to oscillate is 4, 17, 2 and 2. The diode
      // ladder does that below the frequency of its stages, by the square root of 2: both
      // numbers follow from its transfer function, Zavalishin (5.29). The headroom
      // sets how loud a sound has to be to bend, and how loud each of them sings: with
      // peaks of about 0.16, 0.08, 0.25 and 0.34.
      constexpr std::array<design, 4> DESIGNS{{{4.f * SINGS, 2.f, 1.f},
                                               {17.f * SINGS, 4.f, SQRT_2},
                                               {2.f * SINGS, 1.5f, 1.f},
                                               {2.f * SINGS, 1.f, 1.f}}};

      // How much more headroom the integrators of the state variable filter have than its
      // resonance. With as much as that, it would sing half a semitone flat.
      constexpr Flt WIDER = 1.f / 2.5f;

      // The curve of everything that saturates in a circuit is
      // x (15 + x^2) / (15 + 6 x^2): the continued fraction of tanh, cut off. Up to 2 it is
      // within 1.1 % of tanh. Beyond that it goes on rising, by a sixth of x. These are
      // the two halves of Slope().
      inline Flt Above(Flt squared) {
        return 15.f + squared;
      }
      inline Flt Below(Flt squared) {
        return 15.f + 6.f * squared;
      }
      inline Flt Slope(Flt squared) {
        return Above(squared) / Below(squared);
      }
      inline Flt Squared(Flt x) {
        return x * x;
      }

      // At the input of a ladder the curve bends back beyond 12, where it is at 1.27. Without that,
      // the feedback would win from the stages when all of them are very loud, and there would be
      // no way back.
      constexpr Flt BENDS = 0.03f;
      inline Flt BelowInput(Flt squared) {
        return Below(squared) + (BENDS * squared) * squared;
      }
      // 1 / (BelowInput + c Above), in the order that is ready first.
      inline Flt Part(Flt squared, Flt c) {
        return 1.f / (((15.f + 15.f * c) + (6.f + c) * squared) + (BENDS * squared) * squared);
      }

      // The averaging in the amplifier takes some treble away, and so does each integrator
      // that a high tone goes through. A little more treble in front of the amplifier
      // makes up for the first, and for half of the second. All of it would be too much
      // with a high cutoff. With these numbers the response is as close as it gets to
      // that of the circuit, up to 10 kHz with a factor of 2.
      Flt Treble(analogFilter::MODEL model, analogFilter::MODE mode) {
        switch (mode) {
        case analogFilter::LOWPASS_24:
          return 0.47f;
        case analogFilter::LOWPASS_12:
          return 0.36f;
        case analogFilter::BANDPASS:
          return model == analogFilter::TRANSISTOR_LADDER ? 0.36f : 0.28f;
        default:
          return 0.207f;
        }
      }

      // A value that is not a number gives the lowest.
      inline Flt Hold(Flt value, Flt low, Flt high) {
        const Flt x = value > low ? value : low;
        return x < high ? x : high;
      }

      inline Flt FromDecibels(Flt decibels) {
        return std::exp(decibels * 0.11512925464970228f); // ln(10) / 20
      }

      void Read(buffer& signal, Flt low, Flt high, Flt* out, UInt length) {
        const Flt* const x = signal.getPtr();
        for (UInt i = 0; i < length; ++i)
          out[i] = Hold(x[i], low, high);
      }

      // The state is copied, so that the compiler can keep it in registers.
      template <typename CIRCUIT, typename OUTPUT>
      void Run(CIRCUIT& kept, const Flt* g, const Flt* k, Flt* x, UInt length, UInt times,
               OUTPUT output) {
        CIRCUIT now = kept;
        for (UInt i = 0; i < length; ++i)
          for (UInt n = 0; n < times; ++n) {
            now.Step(*x, g[i], k[i]);
            *x++ = output(now);
          }
        kept = now;
      }

    } // namespace

    // ---- settings ----------------------------------------------------------------------

    void analogFilter::control::Set(Flt value) {
      if (value == target) return;
      target = value;
      StartFrom(now);
    }

    void analogFilter::control::Settle() {
      now = target;
      left = 0;
    }

    void analogFilter::control::StartFrom(Flt value) {
      now = value;
      left = STANDARD_BUFFERSIZE;
      step = (target - now) / static_cast<Flt>(left);
    }

    void analogFilter::control::Fill(Flt* out, UInt length) {
      UInt i = 0;
      for (; i < length && left > 0; ++i) {
        --left;
        now = left > 0 ? now + step : target;
        out[i] = now;
      }
      std::fill(out + i, out + length, now);
    }

    analogFilter::analogFilter(MODEL model)
      : hertz(1000.f),
        amount(0.f),
        gain(1.f),
        lift(0.f),
        over(LARGEST),
        driven(STANDARD_BUFFERSIZE) {
      over.factor(DEFAULT_OVERSAMPLING);
      this->model(model);
    }

    analogFilter::analogFilter(const analogFilter& other)
      : circuit(other.circuit),
        response(other.response),
        decibels(other.decibels),
        hertz(other.hertz.target),
        amount(other.amount.target),
        gain(other.gain.target),
        lift(other.lift.target),
        over(other.over),
        driven(STANDARD_BUFFERSIZE) {}

    bool analogFilter::Has(MODEL model, MODE mode) {
      switch (model) {
      case TRANSISTOR_LADDER:
        return mode == LOWPASS_24 || mode == LOWPASS_12 || mode == BANDPASS || mode == HIGHPASS;
      case DIODE_LADDER:
        return mode == LOWPASS_24;
      case SALLEN_KEY:
        return mode == LOWPASS_12 || mode == HIGHPASS;
      case STATE_VARIABLE:
        return mode == LOWPASS_12 || mode == BANDPASS || mode == HIGHPASS || mode == NOTCH;
      }
      return false;
    }

    analogFilter& analogFilter::model(MODEL which) {
      if (which == circuit || !(Has(which, LOWPASS_24) || Has(which, LOWPASS_12))) return *this;
      circuit = which;
      if (!Has(circuit, response)) response = Has(circuit, LOWPASS_24) ? LOWPASS_24 : LOWPASS_12;
      return clear();
    }

    analogFilter& analogFilter::mode(MODE which) {
      if (which == response || !Has(circuit, which)) return *this;
      response = which;
      return clear();
    }

    analogFilter& analogFilter::cutoff(Flt hz) {
      if (std::isfinite(hz)) hertz.Set(Hold(hz, LOWEST_CUTOFF, HIGHEST_CUTOFF));
      return *this;
    }

    analogFilter& analogFilter::resonance(Flt value) {
      if (std::isfinite(value)) amount.Set(Hold(value, 0.f, 1.f));
      return *this;
    }

    analogFilter& analogFilter::drive(Flt value) {
      if (!std::isfinite(value) || value == decibels) return *this;
      decibels = Hold(value, LOWEST_DRIVE, HIGHEST_DRIVE);
      gain.Set(FromDecibels(decibels));
      return *this;
    }

    analogFilter& analogFilter::makeup(bool on) {
      lift.Set(on ? 1.f : 0.f);
      return *this;
    }

    analogFilter& analogFilter::oversampling(UInt times) {
      const UInt before = over.factor();
      over.factor(times);
      return over.factor() == before ? *this : clear();
    }

    analogFilter& analogFilter::clear() {
      over.clear();
      fed = 0.f;
      bent = 0.f;
      root = 1.f;
      ladder = transistor();
      loaded = diode();
      pair = sallenKey();
      loop = stateVariable();
      fresh = true;
      return *this;
    }

    // ---- the circuits ------------------------------------------------------------------
    //
    // For each: x is the input, g the tangent of half the angle of the cutoff at the inner
    // rate, and k the feedback. An integrator with state s gives y = s + g * in, and then
    // s = 2 y - s. All signals are in units of the headroom.

    // u = x - k y4
    // dy1/dt = tanh(u)  - tanh(y1)
    // dyn/dt = tanh(yn-1) - tanh(yn)
    //
    // With t0 = g tanh(u) and tn = g tanh(yn), stage n gives yn = sn + tn-1 - tn. With the
    // slopes known, that is tn = Gn (sn + tn-1), where Gn = g Slope / (1 + g Slope). So
    // each of them is tn = own_n + Wn t0, and u = rest - c t0. That is solved for t0 with
    // one division. All the rest is known before it, so it can be calculated beside it.
    void analogFilter::transistor::Start(Flt g) {
      gain.fill(g / (1.f + g));
    }

    inline void analogFilter::transistor::Step(Flt x, Flt g, Flt k) {
      const Flt G1 = gain[0];
      const Flt G2 = gain[1];
      const Flt G3 = gain[2];
      const Flt G4 = gain[3];
      const Flt squared = Squared(x - k * y[3]);
      for (std::size_t i = 0; i < 4; ++i) {
        const Flt above = g * Above(y[i] * y[i]);
        gain[i] = above / (above + Below(y[i] * y[i]));
      }

      const Flt c4 = k - k * G4;
      const Flt c3 = c4 * G3;
      const Flt c2 = c3 * G2;
      const Flt c1 = c2 * G1;
      const Flt rest = x - ((c4 * s[3] + c3 * s[2]) + (c2 * s[1] + c1 * s[0]));
      const Flt part = rest * Part(squared, g * c1);
      const Flt t0 = (g * Above(squared)) * part;
      u = BelowInput(squared) * part;

      const Flt own1 = G1 * s[0];
      const Flt own2 = G2 * (s[1] + own1);
      const Flt own3 = G3 * (s[2] + own2);
      const Flt own4 = G4 * (s[3] + own3);
      const Flt W2 = G1 * G2;
      const Flt W3 = W2 * G3;
      const Flt W4 = W3 * G4;
      const Flt s1 = (s[0] - 2.f * own1) + (2.f - 2.f * G1) * t0;
      const Flt s2 = (s[1] + 2.f * (own1 - own2)) + (2.f * (G1 - W2)) * t0;
      const Flt s3 = (s[2] + 2.f * (own2 - own3)) + (2.f * (W2 - W3)) * t0;
      const Flt s4 = (s[3] + 2.f * (own3 - own4)) + (2.f * (W3 - W4)) * t0;
      y = {0.5f * (s[0] + s1), 0.5f * (s[1] + s2), 0.5f * (s[2] + s3), 0.5f * (s[3] + s4)};
      s = {s1, s2, s3, s4};
    }

    // u = x - k y4
    // dy1/dt = tanh(u) - tanh(y1 - y2)
    // dyn/dt = (tanh(yn-1 - yn) - tanh(yn - yn+1)) / 2, where y5 = 0
    //
    // With h = g / 2, t0 = h tanh(u) and tn = h tanh(yn - yn+1), and with the slopes known,
    // tn follows from its two neighbours: tn = bn (sn - sn+1 + tn+1 + tn-1). The first
    // stage has 2 t0 in place of t0. Putting t4 into t3 and so on leaves
    // bn = 1 / (1 / (h Slope) + 2 - bn+1), with 1 in place of 2 at the last stage and 3 at
    // the first, and again tn = own_n + Wn t0.
    void analogFilter::diode::Start(Flt g) {
      const Flt h = 0.5f * g;
      std::array<Flt, 4> above;
      std::array<Flt, 4> below;
      for (std::size_t i = 0; i < 4; ++i) {
        above[i] = h * Above(across[i] * across[i]);
        below[i] = Below(across[i] * across[i]);
      }
      // Written so that no division waits for another one.
      const Flt d4 = below[3] + above[3];
      const Flt d3 = (below[2] + 2.f * above[2]) * d4 - above[2] * above[3];
      const Flt d2 = (below[1] + 2.f * above[1]) * d3 - (above[1] * above[2]) * d4;
      const Flt d1 = (below[0] + 3.f * above[0]) * d2 - (above[0] * above[1]) * d3;
      const std::array<Flt, 4> over{above[0] * d2, above[1] * d3, above[2] * d4, above[3]};
      const std::array<Flt, 4> under{d1, d2, d3, d4};
      for (std::size_t i = 0; i < 4; ++i)
        gain[i] = over[i] / under[i];
    }

    inline void analogFilter::diode::Step(Flt x, Flt g, Flt k) {
      const Flt b1 = gain[0];
      const Flt b2 = gain[1];
      const Flt b3 = gain[2];
      const Flt b4 = gain[3];
      const Flt squared = Squared(x - k * y);
      Start(g);

      const Flt o1 = b1 * (s[0] - s[1]);
      const Flt o2 = b2 * (s[1] - s[2]);
      const Flt o3 = b3 * (s[2] - s[3]);
      const Flt o4 = b4 * s[3];
      // y4 = (1 - b4) (s4 + t3), so u = rest - c0 t0.
      const Flt c4 = k - k * b4;
      const Flt c1 = (c4 * b3) * b2;
      const Flt c2 = c4 * b3 + c1 * b1;
      const Flt c3 = c4 + c2 * b2;
      const Flt c0 = (2.f * c1) * b1;
      const Flt h = 0.5f * g;
      const Flt rest = x - ((c4 * s[3] + (c3 * b3) * o4) + (c3 * o3 + (c2 * o2 + c1 * o1)));
      const Flt t0 = (h * Above(squared)) * (rest * Part(squared, h * c0));

      const Flt own3 = o3 + b3 * o4;
      const Flt own2 = o2 + b2 * own3;
      const Flt own1 = o1 + b1 * own2;
      const Flt all2 = own2 + b2 * own1;
      const Flt all3 = own3 + b3 * all2;
      const Flt all4 = o4 + b4 * all3;
      const Flt W1 = 2.f * b1;
      const Flt W2 = b2 * W1;
      const Flt W3 = b3 * W2;
      const Flt W4 = b4 * W3;
      const Flt s1 = (s[0] - 4.f * own1) + (4.f - 4.f * W1) * t0;
      const Flt s2 = (s[1] + 2.f * (own1 - all2)) + (2.f * (W1 - W2)) * t0;
      const Flt s3 = (s[2] + 2.f * (all2 - all3)) + (2.f * (W2 - W3)) * t0;
      const Flt s4 = (s[3] + 2.f * (all3 - all4)) + (2.f * (W3 - W4)) * t0;
      const Flt y1 = 0.5f * (s[0] + s1);
      const Flt y2 = 0.5f * (s[1] + s2);
      const Flt y3 = 0.5f * (s[2] + s3);
      y = 0.5f * (s[3] + s4);
      across = {y1 - y2, y2 - y3, y3 - y, y};
      s = {s1, s2, s3, s4};
    }

    // The feedback is w = tanh(k y). The low-pass has it on the high-pass input of its first
    // stage and the high-pass on the low-pass input:
    //   low:  y = LP(LP(x) + HP(w)),  high:  y = HP(HP(x) + LP(w))
    // In both, y = rest + G H w, where G = g / (1 + g) and H = 1 - G.
    inline void analogFilter::sallenKey::Step(Flt x, Flt g, Flt k) {
      const Flt H = 1.f / (1.f + g);
      const Flt G = g * H;
      const Flt rest = isHigh ? H * (H * (x + s[0]) - s[1]) : G * (G * x + H * s[0]) + H * s[1];
      const Flt guess = k * (rest * share);
      const Flt above = k * Above(guess * guess);
      const Flt below = Below(guess * guess);
      const Flt part = 1.f / (below - (G * H) * above);
      share = below * part;
      y = rest * share;
      const Flt w = above * (rest * part);
      const Flt first = G * (isHigh ? w - x : x - w) + H * s[0];
      const Flt second = isHigh ? x + first - y : y;
      s[0] = 2.f * first - s[0];
      s[1] = 2.f * second - s[1];
    }

    // high = x - low - 2 band + k tanh(band)
    // dband/dt = tanh(high), dlow/dt = tanh(band), both with more headroom
    void analogFilter::stateVariable::Start(Flt g) {
      gHigh = g;
      gBand = g;
    }

    inline void analogFilter::stateVariable::Step(Flt x, Flt g, Flt k) {
      const Flt h = gHigh;
      const Flt b = gBand;
      gHigh = g * Slope((WIDER * WIDER) * (high * high));
      gBand = g * Slope((WIDER * WIDER) * (band * band));
      const Flt rest = s[0] + h * (x - s[1]);
      const Flt guess = rest * share;
      const Flt above = Above(guess * guess);
      const Flt below = Below(guess * guess);
      const Flt part = 1.f / (below * (1.f + h * (2.f + b)) - (h * k) * above);
      share = below * part;
      band = rest * share;
      low = s[1] + b * band;
      high = (x - low) - (2.f * band - (k * above) * (rest * part));
      s[0] = 2.f * band - s[0];
      s[1] = 2.f * low - s[1];
    }

    // ---- a block -----------------------------------------------------------------------

    // x / sqrt(1 + x^2), up to LIMIT, averaged between each sample and the one before as in
    // Zavalishin (6.38). What that averages is sqrt(1 + x^2). The difference of two roots
    // over the difference of the two x is their sum over the sum of the roots, so nothing
    // is lost when two samples are almost equal. It gives half a sample of latency at the
    // inner rate.
    void analogFilter::Amplify(Flt* x, UInt length) {
      if (length == 0) return;
      std::array<Flt, FASTEST + 1> input;
      std::array<Flt, FASTEST + 1> value;
      std::array<Flt, FASTEST + 1> roots;
      const Flt more = Treble(circuit, response);
      const Flt out = LIMIT / DESIGNS[circuit].headroom;
      input[0] = fed;
      value[0] = bent;
      roots[0] = root;
      for (UInt i = 0; i < length; ++i)
        input[i + 1] = x[i] * (1.f / LIMIT);
      for (UInt i = 0; i < length; ++i)
        value[i + 1] = input[i + 1] + more * (input[i + 1] - input[i]);
      for (UInt i = 0; i < length; ++i)
        roots[i + 1] = std::sqrt(1.f + value[i + 1] * value[i + 1]);
      for (UInt i = 0; i < length; ++i)
        x[i] = out * (value[i + 1] + value[i]) / (roots[i + 1] + roots[i]);
      fed = input[length];
      bent = value[length];
      root = roots[length];
    }

    void analogFilter::Filter(const Flt* g, const Flt* k, Flt* x, UInt length) {
      const UInt times = over.factor();
      switch (circuit) {
      case TRANSISTOR_LADDER:
        // The mixes of Zavalishin 5.5. The band-pass is 4 times that one, so that it
        // passes the cutoff as it is without resonance.
        switch (response) {
        case LOWPASS_12:
          return Run(ladder, g, k, x, length, times, [](const transistor& c) { return c.y[1]; });
        case BANDPASS:
          return Run(ladder, g, k, x, length, times,
                     [](const transistor& c) { return 4.f * (c.y[1] - 2.f * c.y[2] + c.y[3]); });
        case HIGHPASS:
          return Run(ladder, g, k, x, length, times, [](const transistor& c) {
            return c.u - 4.f * (c.y[0] + c.y[2]) + 6.f * c.y[1] + c.y[3];
          });
        default:
          return Run(ladder, g, k, x, length, times, [](const transistor& c) { return c.y[3]; });
        }
      case DIODE_LADDER:
        return Run(loaded, g, k, x, length, times, [](const diode& c) { return c.y; });
      case SALLEN_KEY:
        pair.isHigh = response == HIGHPASS;
        return Run(pair, g, k, x, length, times, [](const sallenKey& c) { return c.y; });
      case STATE_VARIABLE:
        switch (response) {
        case BANDPASS:
          return Run(loop, g, k, x, length, times,
                     [](const stateVariable& c) { return 2.f * c.band; });
        case HIGHPASS:
          return Run(loop, g, k, x, length, times, [](const stateVariable& c) { return c.high; });
        case NOTCH:
          return Run(loop, g, k, x, length, times,
                     [](const stateVariable& c) { return c.high + c.low; });
        default:
          return Run(loop, g, k, x, length, times, [](const stateVariable& c) { return c.low; });
        }
      }
    }

    buffer& analogFilter::operator()(buffer& in, buffer* cutoffSignal, buffer* resonanceSignal,
                                     buffer* driveSignal) {
      UInt length = std::min(in.getLength(), STANDARD_BUFFERSIZE);
      for (buffer* signal : {cutoffSignal, resonanceSignal, driveSignal})
        if (signal != nullptr) length = std::min(length, signal->getLength());
      // Within the capacity set in the constructor: no allocation.
      if (driven.getLength() != length) driven.resize(length);
      if (length == 0) return driven;

      const bool first = fresh;
      if (fresh) {
        for (control* c : {&hertz, &amount, &gain, &lift})
          c->Settle();
        fresh = false;
      }

      block values;
      block g;
      block k;
      const design& now = DESIGNS[circuit];

      if (driveSignal != nullptr) {
        Read(*driveSignal, LOWEST_DRIVE, HIGHEST_DRIVE, values.data(), length);
        for (UInt i = 0; i < length; ++i)
          values[i] = FromDecibels(values[i]);
        gain.StartFrom(values[length - 1]);
      } else {
        gain.Fill(values.data(), length);
      }
      const Flt* const x = in.getPtr();
      Flt* const loud = driven.getPtr();
      for (UInt i = 0; i < length; ++i) {
        const Flt value = x[i] * values[i];
        loud[i] = std::isnan(value) ? 0.f : std::max(-LOUDEST, std::min(LOUDEST, value));
      }

      if (cutoffSignal != nullptr) {
        Read(*cutoffSignal, LOWEST_CUTOFF, HIGHEST_CUTOFF, g.data(), length);
        hertz.StartFrom(g[length - 1]);
      } else {
        hertz.Fill(g.data(), length);
      }
      // The tangent of half the angle, as a continued fraction. At the highest cutoff it
      // is a cent off, without oversampling.
      const Flt rate = static_cast<Flt>(over.rate());
      const Flt highest = 0.46f * rate;
      for (UInt i = 0; i < length; ++i) {
        const Flt angle = std::min(g[i], highest) * (PI / rate);
        const Flt squared = angle * angle;
        g[i] = now.tune * angle * (945.f + squared * (squared - 105.f)) /
               (945.f + squared * (15.f * squared - 420.f));
      }

      if (resonanceSignal != nullptr) {
        Read(*resonanceSignal, 0.f, 1.f, k.data(), length);
        amount.StartFrom(k[length - 1]);
      } else {
        amount.Fill(k.data(), length);
      }
      for (UInt i = 0; i < length; ++i)
        k[i] *= now.feedback;

      if (first) {
        ladder.Start(g[0]);
        loaded.Start(g[0]);
        loop.Start(g[0]);
      }
      buffer& inner = over.up(driven);
      Amplify(inner.getPtr(), inner.getLength());
      Filter(g.data(), k.data(), inner.getPtr(), length);
      buffer& output = over.down();
      Flt* const y = output.getPtr();
      const bool loses =
          circuit == DIODE_LADDER || (circuit == TRANSISTOR_LADDER && response <= LOWPASS_12);
      lift.Fill(values.data(), length);
      for (UInt i = 0; i < length; ++i)
        y[i] *= loses ? now.headroom * (1.f + values[i] * k[i]) : now.headroom;
      return output;
    }

  } // namespace DSP
} // namespace YSE
