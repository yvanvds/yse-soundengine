#include "reedModel.hpp"

#include <algorithm>
#include <cmath>

#include "../generators/whiteSource.hpp"

// How it works
//
// All pressures are in units of the one that presses the reed shut. Of the air in the
// tube one wave goes to the bell and one comes back; the pressure at the reed is their
// sum, and the flow into the tube their difference (J. Smith, "Physical Audio Signal
// Processing", single-reed theory). With h = mouth - 2 * back, the drop d over the reed
// and the flow u(d) through it:
//
//     d + u(d) = h        and what goes in = back + u
//
// The flow follows from h alone, and a table has it: Curves below. The reed has no mass,
// so it adds no delay. One that lagged, with a resonance of its own, was 70 to 130 cents
// flat at C6 when we tried it, by an amount that changed with the breath.
//
// The tuning. There and back is half a period, for a wave that comes back upside down.
// The delay of the bell filter is taken off the line, for the first partial. The reed
// holds the others to it, and when their delay differs they pull the pitch, the more so
// the stronger they are. So the pitch would move with the breath. How the delay of the
// bell filter goes with the frequency depends on its damping, and with BELL_Q the pulls
// cancel. That leaves nothing for a table of corrections. How BELL_Q was found: render
// D3, C4, C5 and C6 for a second and a half, at a breath of 0.3 to 1, and look for the
// first partial in the spectrum of the end. With 0.577 it is up to 7 cents sharp, with
// 0.707 up to 8 cents flat, and with 0.64 within 5. The test "reed: it is in tune from D3
// to C6" does it for every note.
//
// The register. The tube can also sound at three, five or more times the pitch, and a tone
// that does goes on doing it. It never starts there without noise. With it, the noise that
// is in the tube when the breath gets strong enough decides which partial grows first. From
// C2 to C6 1 in 100 notes started too high with the default settings, and 1 in 3 with a
// bright bell and much noise (issue #1682). A slur or a glide only keeps the register that
// is there. keepRegister() looks at how much of the power of the odd partials is in the
// first one. That is 0.80 or more in a right tone, with all settings, and less in a wrong
// one, by default less than 0.40. A wrong tone gets all of that power in its first partial,
// mostly while it still comes up. Of 12000 notes above C6 none was wrong.

namespace {
  constexpr Dbl PI = 3.14159265358979323846;

  // The time constants of the smoothing, in seconds.
  constexpr Dbl SMOOTHING = 0.005; // of the settings
  constexpr Dbl AIR_SMOOTHING = 0.004; // of the breath
  constexpr Dbl TONE_SMOOTHING = 0.015; // of what the breath does to the bell

  // The rates below this one are too low for the partials that the reed makes.
  constexpr UInt HIGH_RATE = 80000;
  // The tube changes by at most this many samples per sample: the wave in it then plays
  // at half to one and a half times its speed, and never stops.
  constexpr Dbl FASTEST_BEND = 0.5;
  constexpr Dbl SETTLED = 1e-5;
  constexpr Flt SILENT = 3e-5f; // -90 dB

  // ─── numbers of the instrument, ours unless it says so, found by measuring ─────────

  // The flow through the reed is OPENING * opening * speed, with a drop in pressure of
  // speed^2 + STICKY * speed. The second part is what the air loses to the walls of a
  // narrow slit; without it the tube would ring on for long when the breath stops.
  constexpr Dbl OPENING = 0.4;
  constexpr Dbl STICKY = 0.05;
  // The reed bends round the edge it closes on: the opening goes to 0 in a bend this
  // wide, not in a corner.
  constexpr Dbl ROUND = 0.1;

  // The bell turns over at DARKEST to BRIGHTEST Hz, and at TRACKING times the frequency
  // for high notes: a real one has short tubes open to the side there. It moves with
  // the breath, from half to one and a half times that. Without this the tone would get
  // brighter only up to a breath of a half.
  constexpr Dbl DARKEST = 800.0;
  constexpr Dbl BRIGHTEST = 3000.0;
  constexpr Dbl TRACKING = 2.0;
  constexpr Dbl BELL_Q = 0.64;
  // What the wall takes, in nepers there and back: this over the root of the frequency.
  // For a tube of 15 mm wide, from memory of the formula for such losses.
  constexpr Dbl WALL = 0.69;

  constexpr Dbl LOUDNESS = 0.45;
  constexpr Dbl LOW = 130.0; // Hz; below it a note does not get louder
  constexpr Dbl LOUDEST_NOISE = 0.5; // a part of the flow
  constexpr Dbl NOISE_CUTOFF = 5000.0; // Hz

  // ─── the register, see above ───────────────────────────────────────────────────────

  constexpr Flt IN_REGISTER = 0.77f; // the part of the power, with some room for the noise
  // What a tone lacks of that is added up each time we look, and from this on it is mended.
  // With less, a slur to a far note would be too: the old wave is in the tube for a while.
  constexpr Flt PATIENCE = 1.f;
  constexpr Flt FAINT = 0.04f; // the level of the tone from which we look
  constexpr UInt LOOK = 256; // samples, at least from one look to the next
  constexpr std::size_t POINTS = 32; // of half a period
  constexpr Flt EDGE = 0.125f; // of half a period, in which a change fades in and out

  // ─── the reed ──────────────────────────────────────────────────────────────────────

  // The flow for each h, for reeds that let in little to much. In each cell a polynomial
  // of the third degree, so that there is no corner between two cells.
  class Curves {
  public:
    static constexpr int COUNT = 9;
    static constexpr int CELLS_PER_UNIT = 32;
    static constexpr Flt LOWEST = -2.f; // h; the flow stays as it is outside these
    static constexpr Flt HIGHEST = 4.f;
    static constexpr int CELLS = 6 * CELLS_PER_UNIT;

    Curves() {
      for (int curve = 0; curve < COUNT; ++curve) {
        const Dbl width = OPENING * std::exp2(static_cast<Dbl>(curve) / (COUNT - 1) - 0.5);
        std::array<Dbl, 2> left = Solve(static_cast<Dbl>(LOWEST), width);
        for (int cell = 0; cell < CELLS; ++cell) {
          const Dbl h = static_cast<Dbl>(LOWEST) + static_cast<Dbl>(cell + 1) / CELLS_PER_UNIT;
          const std::array<Dbl, 2> right = Solve(h, width);
          const Dbl rise = right[0] - left[0];
          const Dbl in = left[1] / CELLS_PER_UNIT;
          const Dbl out = right[1] / CELLS_PER_UNIT;
          cells[static_cast<std::size_t>(curve) * CELLS + static_cast<std::size_t>(cell)] = {
              static_cast<Flt>(left[0]), static_cast<Flt>(in),
              static_cast<Flt>(3.0 * rise - 2.0 * in - out),
              static_cast<Flt>(in + out - 2.0 * rise)};
          left = right;
        }
      }
    }

    // `curve` is from 0 to COUNT - 1, and between two of them it is a mix.
    inline Flt operator()(Flt h, Flt curve) const {
      const int row = std::min(static_cast<int>(curve), COUNT - 2);
      const Flt mix = curve - static_cast<Flt>(row);
      const Flt place = (std::clamp(h, LOWEST, HIGHEST) - LOWEST) * CELLS_PER_UNIT;
      const int cell = std::min(static_cast<int>(place), CELLS - 1);
      const Flt t = place - static_cast<Flt>(cell);
      const std::array<Flt, 4>* const at =
          &cells[static_cast<std::size_t>(row) * CELLS + static_cast<std::size_t>(cell)];
      const std::array<Flt, 4>& a = at[0];
      const std::array<Flt, 4>& b = at[CELLS];
      const Flt low = a[0] + t * (a[1] + t * (a[2] + t * a[3]));
      const Flt high = b[0] + t * (b[1] + t * (b[2] + t * b[3]));
      return low + mix * (high - low);
    }

  private:
    // The flow at h, and how fast it changes there.
    static std::array<Dbl, 2> Solve(Dbl h, Dbl width) {
      Dbl speed = 0.0;
      Dbl flow = 0.0;
      Dbl slope = 0.0;
      // Newton's method: h only goes up with the speed. It halves the error at least.
      for (int i = 0; i < 60; ++i) {
        const Dbl drop = speed * std::fabs(speed) + STICKY * speed;
        const Dbl dropSlope = 2.0 * std::fabs(speed) + STICKY;
        const Dbl free = 1.0 - drop;
        const Dbl root = std::sqrt(free * free + ROUND * ROUND);
        const Dbl opening = 0.5 * (free + root);
        const Dbl openingSlope = -0.5 * (1.0 + free / root) * dropSlope;
        flow = width * opening * speed;
        const Dbl flowSlope = width * (opening + openingSlope * speed);
        slope = flowSlope / (dropSlope + flowSlope);
        speed -= (drop + flow - h) / (dropSlope + flowSlope);
      }
      return {flow, slope};
    }

    std::array<std::array<Flt, 4>, static_cast<std::size_t>(COUNT) * CELLS> cells{};
  };

  const Curves& TheCurves() {
    static const Curves curves;
    return curves;
  }

  // ─── the first partial ─────────────────────────────────────────────────────────────

  struct halfTurn {
    std::array<Flt, POINTS> cosine{};
    std::array<Flt, POINTS> sine{};
    halfTurn() {
      for (std::size_t i = 0; i < POINTS; ++i) {
        const Dbl at = PI * (static_cast<Dbl>(i) + 0.5) / static_cast<Dbl>(POINTS);
        cosine[i] = static_cast<Flt>(std::cos(at));
        sine[i] = static_cast<Flt>(std::sin(at));
      }
    }
  };

  const halfTurn& TheHalfTurn() {
    static const halfTurn turn;
    return turn;
  }

  // ─── back to the output rate ───────────────────────────────────────────────────────

  // The coefficients of a half-band filter next to the middle one, which is a half; every
  // second one is 0. A sinc in a Blackman window.
  template <std::size_t TAPS> std::array<Flt, TAPS> HalfBand() {
    std::array<Flt, TAPS> taps{};
    Dbl sum = 0.0;
    std::array<Dbl, TAPS> exact{};
    for (std::size_t i = 0; i < TAPS; ++i) {
      const Dbl at = static_cast<Dbl>(2 * i + 1);
      const Dbl turn = PI * at / static_cast<Dbl>(2 * TAPS + 1);
      const Dbl window = 0.42 + 0.5 * std::cos(turn) + 0.08 * std::cos(2.0 * turn);
      exact[i] = window * std::sin(0.5 * PI * at) / (PI * at);
      sum += 2.0 * exact[i];
    }
    for (std::size_t i = 0; i < TAPS; ++i)
      taps[i] = static_cast<Flt>(exact[i] * 0.5 / sum);
    return taps;
  }

  template <std::size_t TAPS> const std::array<Flt, TAPS>& TheTaps() {
    static const std::array<Flt, TAPS> taps = HalfBand<TAPS>();
    return taps;
  }

  inline UInt Clamp(UInt length) {
    return length > YSE::STANDARD_BUFFERSIZE ? YSE::STANDARD_BUFFERSIZE : length;
  }

  // Within the capacity set in the constructor: no allocation.
  inline void Fit(YSE::DSP::buffer& b, UInt length) {
    if (b.getLength() != length) b.resize(length);
  }

  // The part of the way that something goes in `count` samples.
  inline Dbl Part(UInt count, Dbl seconds, Dbl rate) {
    return 1.0 - std::exp(-static_cast<Dbl>(count) / (seconds * rate));
  }

  // Part of the way to `target`.
  inline void Approach(Dbl& value, Dbl target, Dbl part) {
    const Dbl distance = target - value;
    const bool there = std::fabs(distance) <= SETTLED * std::max(std::fabs(target), 1.0);
    value = there || part >= 1.0 ? target : value + distance * part;
  }

  inline Flt Breath(Flt value) {
    return value > 0.f ? std::min(value, 1.f) : 0.f; // 0 for what is not a number
  }

  // The weights of four samples in a row, for a point `t` past the third.
  inline std::array<Flt, 4> Lagrange(Flt t) {
    const Flt a = t + 1.f;
    const Flt b = t - 1.f;
    const Flt c = t - 2.f;
    return {a * t * b * (1.f / 6.f), a * t * c * -0.5f, a * b * c * 0.5f, t * b * c * (-1.f / 6.f)};
  }
} // namespace

namespace YSE {
  namespace DSP {

    // ─── the tube ───────────────────────────────────────────────────────────────

    void reedModel::cylinder::clear() {
      std::fill(memory.begin(), memory.end(), 0.f);
      low = {};
    }

    void reedModel::cylinder::aim(Dbl turn, Dbl bell, Dbl loss) {
      const Dbl g = std::tan(0.5 * bell);
      const Dbl first = 1.0 / (1.0 + g * (g + 1.0 / BELL_Q));
      to[BELL_1] = static_cast<Flt>(first);
      to[BELL_2] = static_cast<Flt>(g * first);
      to[BELL_3] = static_cast<Flt>(g * g * first);
      to[LOSS] = static_cast<Flt>(std::exp(-loss));
      half = static_cast<Flt>(PI / turn);
      // Half a turn, less what the bell filter turns.
      const Dbl w = std::tan(0.5 * turn) / g;
      const Dbl turned = std::atan2(w / BELL_Q, 1.0 - w * w);
      to[DELAY] =
          static_cast<Flt>(std::clamp((PI - turned) / turn, 2.0, static_cast<Dbl>(size) - 3.0));
    }

    // Half a period later the odd partials are upside down, and the even ones and an offset
    // are not. So half the difference has the odd ones alone.
    reedModel::cylinder::tone reedModel::cylinder::listen() const {
      const auto shift = static_cast<std::size_t>(std::lround(half));
      if (shift < POINTS || 2 * shift > size) return {};
      const halfTurn& turn = TheHalfTurn();
      const Flt stride = half / static_cast<Flt>(POINTS);
      tone heard;
      Flt power = 0.f;
      for (std::size_t i = 0; i < POINTS; ++i) {
        const auto back = static_cast<std::size_t>(stride * (static_cast<Flt>(i) + 0.5f)) + 1;
        const std::size_t here = next >= back ? next - back : next + size - back;
        const std::size_t before = here >= shift ? here - shift : here + size - shift;
        const Flt odd = 0.5f * (memory[here] - memory[before]);
        heard.cosine += odd * turn.cosine[i];
        heard.sine += odd * turn.sine[i];
        power += odd * odd;
      }
      heard.cosine *= 2.f / static_cast<Flt>(POINTS);
      heard.sine *= 2.f / static_cast<Flt>(POINTS);
      heard.level = std::sqrt(power / static_cast<Flt>(POINTS));
      return heard;
    }

    // Only in what the reed has still to get. It fades at both ends, so that there is no
    // click where the wave is read and written.
    void reedModel::cylinder::mend(const tone& heard) {
      const auto shift = static_cast<std::size_t>(std::lround(half));
      const Flt first = std::hypot(heard.cosine, heard.sine);
      const Flt gain = first > 0.f ? heard.level * std::sqrt(2.f) / first : 0.f;
      const Dbl turn = PI / static_cast<Dbl>(half);
      const Dbl turnCosine = std::cos(turn);
      const Dbl turnSine = std::sin(turn);
      Dbl cosine = std::cos(0.5 * turn);
      Dbl sine = std::sin(0.5 * turn);
      const Flt edge = EDGE * half;
      const Flt end = now[DELAY] - 1.f;
      for (std::size_t back = 1; static_cast<Flt>(back) < end; ++back) {
        const std::size_t here = next >= back ? next - back : next + size - back;
        const std::size_t before = here >= shift ? here - shift : here + size - shift;
        const Flt at = static_cast<Flt>(back) - 0.5f;
        const Flt in = std::min(std::min(at, end - at) / edge, 1.f);
        const Flt wanted =
            gain * (heard.cosine * static_cast<Flt>(cosine) + heard.sine * static_cast<Flt>(sine));
        const Flt odd = 0.5f * (memory[here] - memory[before]);
        memory[here] += in * in * (3.f - 2.f * in) * (wanted - odd);
        if (here < 3) memory[here + size] = memory[here];
        const Dbl was = cosine;
        cosine = was * turnCosine - sine * turnSine;
        sine = sine * turnCosine + was * turnSine;
      }
    }

    // Holds what changes for each sample, so that it can stay in registers.
    class reedModel::cylinder::walk {
    public:
      walk(cylinder& tube, UInt count)
        : tube(tube),
          memory(tube.memory.data()),
          size(tube.size),
          write(tube.next),
          c(tube.now),
          low(tube.low) {
        for (std::size_t i = 0; i < c.size(); ++i)
          step[i] = (tube.to[i] - tube.now[i]) / static_cast<Flt>(count);
        place();
      }

      // What comes back to the reed.
      template <bool MOVES> inline Flt back() {
        if (MOVES) {
          for (std::size_t i = 0; i < c.size(); ++i)
            c[i] += step[i];
          place();
        }
        // The four samples from whole + 2 to whole - 1 back.
        const std::size_t from = whole + 2;
        const Flt* const x = memory + (write >= from ? write - from : write + size - from);
        return weights[0] * x[0] + weights[1] * x[1] + weights[2] * x[2] + weights[3] * x[3];
      }

      // Sends a wave into the tube. Returns what the bell gives off.
      inline Flt send(Flt wave) {
        const Flt x = c[LOSS] * wave;
        const Flt a = x - low[1];
        const Flt b = c[BELL_1] * low[0] + c[BELL_2] * a;
        const Flt y = low[1] + c[BELL_2] * low[0] + c[BELL_3] * a;
        low[0] = 2.f * b - low[0];
        low[1] = 2.f * y - low[1];
        memory[write] = -y;
        if (write < 3) memory[write + size] = -y;
        if (++write == size) write = 0;
        return x - y;
      }

      void end() {
        tube.now = tube.to;
        tube.low = low;
        tube.next = write;
      }

    private:
      inline void place() {
        whole = static_cast<std::size_t>(static_cast<int>(c[DELAY]));
        weights = Lagrange(c[DELAY] - static_cast<Flt>(static_cast<int>(c[DELAY])));
      }

      cylinder& tube;
      Flt* const memory;
      const std::size_t size;
      std::size_t write;
      std::size_t whole = 0;
      coefficients c;
      coefficients step{};
      std::array<Flt, 4> weights{};
      std::array<Flt, 2> low;
    };

    // ─── the settings ───────────────────────────────────────────────────────────

    reedModel::reedModel(UInt highestSampleRate)
      : random(detail::NewWhiteSeed()), output(STANDARD_BUFFERSIZE) {
      const UInt highest = std::max(highestSampleRate, FASTER * HIGH_RATE);
      tube.size =
          static_cast<std::size_t>(std::ceil(static_cast<Dbl>(highest) / LOWEST_FREQUENCY)) + 8;
      tube.memory.assign(tube.size + 3, 0.f);
      // So that they are not made on the audio thread.
      TheCurves();
      TheHalfTurn();
      TheTaps<HALF_TAPS>();
      output = 0.f;
    }

    void reedModel::set(Flt& setting, Flt value, Flt lowest, Flt highest) {
      if (std::isfinite(value)) setting = std::clamp(value, lowest, highest);
    }

    reedModel& reedModel::frequency(Flt hz) {
      set(hertz, hz, LOWEST_FREQUENCY, HIGHEST_FREQUENCY);
      return *this;
    }

    reedModel& reedModel::breath(Flt amount) {
      set(blown, amount, 0.f, 1.f);
      return *this;
    }

    reedModel& reedModel::stiffness(Flt amount) {
      set(stiff, amount, 0.f, 1.f);
      return *this;
    }

    reedModel& reedModel::embouchure(Flt amount) {
      set(open, amount, 0.f, 1.f);
      return *this;
    }

    reedModel& reedModel::noise(Flt amount) {
      set(rustle, amount, 0.f, 1.f);
      return *this;
    }

    reedModel& reedModel::bell(Flt amount) {
      set(bright, amount, 0.f, 1.f);
      return *this;
    }

    reedModel& reedModel::vibratoDepth(Flt cents) {
      set(depth, cents, 0.f, DEEPEST_VIBRATO);
      return *this;
    }

    reedModel& reedModel::vibratoRate(Flt hz) {
      set(speed, hz, 0.f, FASTEST_VIBRATO);
      return *this;
    }

    // ─── playing ────────────────────────────────────────────────────────────────

    void reedModel::followRate() {
      if (rate == SAMPLERATE) return;
      rate = std::max<UInt>(SAMPLERATE, 1);
      times = rate < HIGH_RATE ? FASTER : 1;
      clear();
    }

    reedModel& reedModel::clear() {
      tube.clear();
      radiated = {};
      air = 0.f;
      pressure = 0.f;
      gust = 0.f;
      soft = 0.f;
      toneNow = 0.0;
      vibrato = 0.0;
      resting = true;
      jumps = true;
      silentFor = 0;
      unheard = 0;
      astray = 0.f;
      return *this;
    }

    void reedModel::move(UInt count) {
      const Dbl fs = static_cast<Dbl>(rate);
      const Dbl part = jumps ? 1.0 : Part(count, SMOOTHING, fs);
      Approach(hertzNow, static_cast<Dbl>(hertz), part);
      Approach(stiffNow, static_cast<Dbl>(stiff), part);
      Approach(openNow, static_cast<Dbl>(open), part);
      Approach(rustleNow, static_cast<Dbl>(rustle), part);
      Approach(brightNow, static_cast<Dbl>(bright), part);
      Approach(depthNow, static_cast<Dbl>(depth), part);
      Approach(toneNow, static_cast<Dbl>(air), Part(count, TONE_SMOOTHING, fs));

      // While nothing changes there is nothing to compute.
      const std::array<Dbl, 6> state{hertzNow, stiffNow, openNow, rustleNow, brightNow, toneNow};
      const bool rests = !jumps && !moves && depthNow <= 0.0 && state == last;
      last = state;
      if (rests) return;

      // The tube.
      const Dbl fast = fs * static_cast<Dbl>(times);
      vibrato += static_cast<Dbl>(speed) * static_cast<Dbl>(count) / fs;
      vibrato -= std::floor(vibrato);
      const Dbl bend = depthNow > 0.0 ? depthNow * std::sin(2.0 * PI * vibrato) : 0.0;
      const Dbl hz = std::min(hertzNow * std::exp2(bend / 1200.0), fast / 16.0);
      const Dbl bell =
          std::hypot(DARKEST * std::pow(BRIGHTEST / DARKEST, brightNow), TRACKING * hz) *
          (0.5 + toneNow);
      const Dbl turn = 2.0 * PI / fast;
      tube.aim(turn * hz, turn * std::min(bell, 0.4 * fast), WALL / std::sqrt(hz));

      // The reed. Its curve goes with the root of the opening at rest over the stiffness,
      // and the pressure that shuts it with their product. Each makes them half to twice
      // as large. The breath goes to a pressure in the mouth that rises fast at first, so
      // that it reaches the threshold at a breath of about a quarter, and that at a full
      // breath does not get far over what shuts the reed: that would end the tone.
      mouthTo.curve = static_cast<Flt>(0.5 * (openNow - stiffNow + 1.0) * (Curves::COUNT - 1));
      const Dbl weak = std::exp2(1.0 - openNow - stiffNow);
      const Dbl full = 1.15 * weak / (weak + 0.15);
      const Dbl bends = full / (2.0 * weak - full);
      mouthTo.most = static_cast<Flt>(full * (1.0 + bends));
      mouthTo.bend = static_cast<Flt>(bends);
      mouthTo.rough = static_cast<Flt>(LOUDEST_NOISE * rustleNow * rustleNow);
      // The bell gives off less of a low note, and of a tone with a brighter bell.
      mouthTo.level = static_cast<Flt>(LOUDNESS * toneNow * std::sqrt(bell / std::hypot(hz, LOW)));

      if (jumps) {
        tube.now = tube.to;
        mouth = mouthTo;
        jumps = false;
      }
      const Flt was = tube.now[cylinder::DELAY];
      const auto most = static_cast<Flt>(FASTEST_BEND * static_cast<Dbl>(count * times));
      tube.to[cylinder::DELAY] = std::clamp(tube.to[cylinder::DELAY], was - most, was + most);
      moves = tube.to != tube.now || mouthTo.curve != mouth.curve;
    }

    void reedModel::blow(const Flt* signal, UInt count) {
      const Dbl fs = static_cast<Dbl>(rate);
      const auto part = static_cast<Flt>(Part(1, AIR_SMOOTHING, fs));
      const auto filter = static_cast<Flt>(Part(1, 1.0 / (2.0 * PI * NOISE_CUTOFF), fs));
      // As loud at each rate: the same noise for each Hz.
      const auto loud = static_cast<Flt>(std::sqrt(fs / 48000.0));
      const Flt step = 1.f / static_cast<Flt>(count);
      const Flt most = (mouthTo.most - mouth.most) * step;
      const Flt bend = (mouthTo.bend - mouth.bend) * step;
      const Flt rough = (mouthTo.rough - mouth.rough) * step;
      for (UInt i = 0; i < count; ++i) {
        air += part * (Breath(signal != nullptr ? signal[i] : blown) - air);
        if (air < 1e-6f) air = 0.f;
        mouth.most += most;
        mouth.bend += bend;
        mouth.rough += rough;
        soft += filter * (static_cast<Flt>(detail::NextWhite(random)) - soft);
        const Flt newPressure = mouth.most * air / (air + mouth.bend);
        const Flt newGust = std::clamp(loud * mouth.rough * soft, -1.f, 1.f);
        if (times == FASTER) {
          pressures[2 * i] = 0.5f * (pressure + newPressure);
          pressures[2 * i + 1] = newPressure;
          gusts[2 * i] = 0.5f * (gust + newGust);
          gusts[2 * i + 1] = newGust;
        } else {
          pressures[i] = newPressure;
          gusts[i] = newGust;
        }
        pressure = newPressure;
        gust = newGust;
      }
    }

    // `count` samples at the rate of the tube. Returns the peak of the wave in it.
    template <bool MOVES> Flt reedModel::render(UInt count) {
      const Curves& curves = TheCurves();
      const Flt step = (mouthTo.curve - mouth.curve) / static_cast<Flt>(count);
      Flt curve = mouth.curve;
      Flt* const out = radiated.data() + 4 * HALF_TAPS;
      Flt peak = 0.f;
      cylinder::walk walk(tube, count);
      for (UInt i = 0; i < count; ++i) {
        if (MOVES) curve += step;
        const Flt back = walk.template back<MOVES>();
        const Flt flow = curves(pressures[i] - 2.f * back, curve) * (1.f + gusts[i]);
        const Flt wave = back + flow;
        out[i] = walk.send(wave);
        peak = std::max(peak, std::fabs(wave));
      }
      walk.end();
      return peak;
    }

    void reedModel::keepRegister(UInt count) {
      unheard += count;
      if (unheard < LOOK || static_cast<Flt>(unheard) < tube.half) return;
      unheard = 0;
      const cylinder::tone heard = tube.listen();
      const Flt power = heard.level * heard.level;
      const Flt first = 0.5f * (heard.cosine * heard.cosine + heard.sine * heard.sine);
      if (heard.level < FAINT || first >= IN_REGISTER * power) {
        astray = 0.f;
        return;
      }
      astray += IN_REGISTER - first / power;
      if (astray < PATIENCE) return;
      tube.mend(heard);
      astray = 0.f;
    }

    void reedModel::radiate(Flt* out, UInt count) {
      static_assert(FASTER == 2, "the filter is for twice the rate");
      const Flt* const in = radiated.data() + 4 * HALF_TAPS;
      if (times == FASTER) {
        const std::array<Flt, HALF_TAPS>& taps = TheTaps<HALF_TAPS>();
        // The samples that the filter takes to one output sample are every second one, so
        // put them next to each other.
        constexpr std::size_t BEFORE = 2 * HALF_TAPS;
        std::array<Flt, BEFORE + STEP> even{};
        std::array<Flt, BEFORE + STEP> odd{};
        for (std::size_t i = 0; i < BEFORE + count; ++i) {
          even[i] = radiated[2 * i];
          odd[i] = radiated[2 * i + 1];
        }
        // The middle is an odd one, HALF_TAPS samples back.
        for (UInt i = 0; i < count; ++i)
          out[i] = 0.5f * odd[HALF_TAPS + i];
        for (std::size_t k = 0; k < HALF_TAPS; ++k) {
          const Flt* const before = &even[HALF_TAPS - k];
          const Flt* const after = &even[HALF_TAPS + 1 + k];
          for (UInt i = 0; i < count; ++i)
            out[i] += taps[k] * (before[i] + after[i]);
        }
      } else {
        std::copy(in, in + count, out);
      }
      const Flt step = (mouthTo.level - mouth.level) / static_cast<Flt>(count);
      Flt level = mouth.level;
      for (UInt i = 0; i < count; ++i) {
        level += step;
        out[i] *= level;
      }
      const UInt used = count * times;
      std::copy(radiated.begin() + used, radiated.begin() + used + 4 * HALF_TAPS, radiated.begin());
    }

    buffer& reedModel::run(buffer* breathSignal, buffer* frequencySignal, buffer* stiffnessSignal,
                           buffer* embouchureSignal, UInt length) {
      Fit(output, length);
      followRate();
      const Flt* wind = breathSignal != nullptr ? breathSignal->getPtr() : nullptr;
      const Flt* hz = frequencySignal != nullptr ? frequencySignal->getPtr() : nullptr;
      const Flt* stiffly = stiffnessSignal != nullptr ? stiffnessSignal->getPtr() : nullptr;
      const Flt* openly = embouchureSignal != nullptr ? embouchureSignal->getPtr() : nullptr;
      Flt* y = output.getPtr();
      const auto follow = [&](UInt at) {
        if (hz != nullptr) frequency(hz[at]);
        if (stiffly != nullptr) stiffness(stiffly[at]);
        if (openly != nullptr) embouchure(openly[at]);
      };

      if (resting) {
        resting = wind != nullptr
                      ? std::none_of(wind, wind + length, [](Flt b) { return Breath(b) > 0.f; })
                      : blown <= 0.f;
        if (resting) {
          if (length > 0) follow(length - 1);
          if (length > 0 && wind != nullptr) breath(wind[length - 1]);
          std::fill(y, y + length, 0.f);
          return output;
        }
      }

      for (UInt done = 0; done < length; done += STEP) {
        const UInt count = std::min(STEP, length - done);
        follow(done + count - 1);
        if (wind != nullptr) breath(wind[done + count - 1]);
        move(count);
        blow(wind != nullptr ? wind + done : nullptr, count);
        const Flt peak = moves ? render<true>(count * times) : render<false>(count * times);
        radiate(y + done, count);
        mouth = mouthTo;
        keepRegister(count * times);
        silentFor = air > 0.f || peak > SILENT ? 0 : silentFor + count * times;
      }
      // Silent for longer than there and back, and than the filter is long: nothing is
      // left.
      if (static_cast<Flt>(silentFor) > tube.now[cylinder::DELAY] + 4.f * HALF_TAPS) clear();
      return output;
    }

    buffer& reedModel::operator()() {
      return run(nullptr, nullptr, nullptr, nullptr, STANDARD_BUFFERSIZE);
    }

    buffer& reedModel::operator()(buffer& breathSignal) {
      return run(&breathSignal, nullptr, nullptr, nullptr, Clamp(breathSignal.getLength()));
    }

    buffer& reedModel::operator()(buffer& breathSignal, buffer& frequencySignal,
                                  buffer& stiffnessSignal, buffer& embouchureSignal) {
      return run(&breathSignal, &frequencySignal, &stiffnessSignal, &embouchureSignal,
                 std::min({Clamp(breathSignal.getLength()), frequencySignal.getLength(),
                           stiffnessSignal.getLength(), embouchureSignal.getLength()}));
    }

  } // namespace DSP
} // namespace YSE
