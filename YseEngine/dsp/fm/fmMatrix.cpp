/*
  ==============================================================================

    fmMatrix.cpp
    See fmMatrix.hpp and issue #1602.

  ==============================================================================
*/

#include "fmMatrix.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace YSE {
  namespace DSP {

    namespace {

      constexpr Dbl PI = 3.14159265358979323846;
      constexpr Dbl MIDDLE_C = 8.031359713524660; // these two in octaves from 1 Hz
      constexpr Dbl HIGH_C = 10.031359713524660; // C6

      constexpr Dbl THOUSANDTH = -6.907755278982137; // the logarithm of -60 dB
      constexpr Dbl FLOOR = 1e-5; // -100 dB: what is softer is nothing
      constexpr Dbl SHORTEST_ATTACK = 0.0005; // seconds
      constexpr Dbl SHORTEST_FALL = 0.005;

      constexpr Dbl SMOOTHING = 0.005; // the time constant, in seconds
      constexpr Dbl CLOSE = 1e-4; // from here, straight to the target
      constexpr Dbl BLOCKED = 5.0; // Hz
      constexpr Flt WAVE_STEP = 0.125f; // of the way to another wave

      // Samples to another quality. In the first of them it runs but is not heard yet: that
      // is for its latency.
      constexpr UInt FADE = 320;
      constexpr UInt FADE_WAITS = 64;

      // ─── the waves ───────────────────────────────────────────────────────────────

      constexpr std::size_t LENGTH = 2048;
      constexpr std::size_t STRIDE = LENGTH + 1; // the first sample again at the end
      constexpr std::size_t PARTIALS = 16; // of the waves that would have an edge

      // One wave without its constant part, with a peak of 1. When `soft`, of its first
      // partials only, the higher ones softer, so that it does not ring at an edge.
      template <typename SHAPE> void Draw(Flt* out, bool soft, SHAPE&& shape) {
        std::vector<Dbl> wave(LENGTH);
        for (std::size_t i = 0; i < LENGTH; ++i)
          wave[i] = shape((static_cast<Dbl>(i) + (soft ? 0.5 : 0.0)) / static_cast<Dbl>(LENGTH));
        if (soft) {
          std::vector<Dbl> sine(LENGTH);
          for (std::size_t i = 0; i < LENGTH; ++i)
            sine[i] = std::sin(2.0 * PI * static_cast<Dbl>(i) / static_cast<Dbl>(LENGTH));
          std::vector<Dbl> sum(LENGTH, 0.0);
          for (std::size_t k = 1; k <= PARTIALS; ++k) {
            const auto sineAt = [&](std::size_t i) { return sine[k * i % LENGTH]; };
            const auto cosineAt = [&](std::size_t i) {
              return sine[(k * i + LENGTH / 4) % LENGTH];
            };
            Dbl a = 0.0;
            Dbl b = 0.0;
            for (std::size_t i = 0; i < LENGTH; ++i) {
              a += wave[i] * sineAt(i);
              b += wave[i] * cosineAt(i);
            }
            const Dbl x = PI * static_cast<Dbl>(k) / static_cast<Dbl>(PARTIALS + 1);
            const Dbl softer = std::sin(x) / x;
            for (std::size_t i = 0; i < LENGTH; ++i)
              sum[i] += softer * (a * sineAt(i) + b * cosineAt(i));
          }
          wave.swap(sum);
        }
        Dbl mean = 0.0;
        for (const Dbl value : wave)
          mean += value / static_cast<Dbl>(LENGTH);
        Dbl peak = 0.0;
        for (const Dbl value : wave)
          peak = std::max(peak, std::fabs(value - mean));
        for (std::size_t i = 0; i <= LENGTH; ++i)
          out[i] = static_cast<Flt>((wave[i % LENGTH] - mean) / peak);
      }

      // Made by the first fmMatrix.
      const Flt* Waves() {
        static const std::vector<Flt> tables = [] {
          std::vector<Flt> all(fmMatrix::WAVEFORM_COUNT_ * STRIDE);
          const auto at = [&all](fmMatrix::WAVEFORM wave) {
            return all.data() + static_cast<std::size_t>(wave) * STRIDE;
          };
          const auto sine = [](Dbl x) { return std::sin(2.0 * PI * x); };
          Draw(at(fmMatrix::SINE), false, sine);
          Draw(at(fmMatrix::HALF_SINE), false, [&](Dbl x) { return std::max(0.0, sine(x)); });
          Draw(at(fmMatrix::RECTIFIED_SINE), false, [&](Dbl x) { return std::fabs(sine(x)); });
          Draw(at(fmMatrix::QUARTER_SINE), true,
               [&](Dbl x) { return std::fmod(x, 0.5) < 0.25 ? std::fabs(sine(x)) : 0.0; });
          Draw(at(fmMatrix::TRIANGLE), true,
               [](Dbl x) { return 1.0 - 4.0 * std::fabs(std::fmod(x + 0.75, 1.0) - 0.5); });
          Draw(at(fmMatrix::SAW), true, [](Dbl x) { return 1.0 - 2.0 * x; });
          Draw(at(fmMatrix::SQUARE), true, [](Dbl x) { return x < 0.5 ? 1.0 : -1.0; });
          return all;
        }();
        return tables.data();
      }

      // The wave at `cycles`, from -200 to 200: more than all modulation together.
      inline Flt Read(const Flt* wave, Dbl cycles) {
        const Dbl place = (cycles + 256.0) * static_cast<Dbl>(LENGTH);
        const auto whole = static_cast<std::int32_t>(place);
        const auto part = static_cast<Flt>(place - static_cast<Dbl>(whole));
        const Flt* const at = wave + (static_cast<std::size_t>(whole) & (LENGTH - 1));
        return at[0] + part * (at[1] - at[0]);
      }

      // ─── small things ────────────────────────────────────────────────────────────

      constexpr std::uint32_t Bit(UInt op) {
        return std::uint32_t{1} << op;
      }

      Flt Within(Flt value, Flt before, Flt lowest, Flt highest) {
        return std::isfinite(value) ? std::clamp(value, lowest, highest) : before;
      }

      Dbl Toward(Dbl from, Dbl target, Dbl share) {
        const Dbl way = target - from;
        return std::fabs(way) < CLOSE ? target : from + share * way;
      }

      // The next step of a line, from where it is. Returns whether there is more to come.
      template <typename LINE, typename T> bool Go(LINE& line, T end, UInt step) {
        line.now = line.end;
        line.end = end;
        line.rise = (line.end - line.now) / static_cast<T>(step);
        return line.rise != 0;
      }

    } // namespace

    // ─── settings ─────────────────────────────────────────────────────────────────

    fmMatrix::fmMatrix()
      : waves(Waves()), silence(STANDARD_BUFFERSIZE), result(STANDARD_BUFFERSIZE) {
      outputs[0] = 1.f;
      silence = 0.f;
      result = 0.f;
      weigh();
    }

    fmMatrix::fmMatrix(const fmMatrix& other) : fmMatrix() {
      ops = other.ops;
      matrix = other.matrix;
      outputs = other.outputs;
      wanted = other.wanted;
      limited = other.limited;
      weigh();
    }

    fmMatrix& fmMatrix::set(UInt op, const settings& to) {
      if (op >= OPERATORS) return *this;
      settings& mine = ops[op];
      bool changed = false;
      const auto number = [&](Flt settings::* field, Flt lowest, Flt highest) {
        const Flt value = Within(to.*field, mine.*field, lowest, highest);
        if (value == mine.*field) return;
        mine.*field = value;
        changed = true;
      };
      if (to.waveform != mine.waveform && to.waveform >= SINE && to.waveform < WAVEFORM_COUNT_) {
        mine.waveform = to.waveform;
        changed = true;
      }
      if (to.fixed != mine.fixed) {
        mine.fixed = to.fixed;
        changed = true;
      }
      number(&settings::ratio, LOWEST_RATIO, HIGHEST_RATIO);
      number(&settings::frequency, LOWEST_FREQUENCY, HIGHEST_FREQUENCY);
      number(&settings::fine, -LARGEST_FINE, LARGEST_FINE);
      number(&settings::level, 0.f, 1.f);
      number(&settings::velocity, 0.f, 1.f);
      number(&settings::keyTracking, -LARGEST_KEY_TRACKING, LARGEST_KEY_TRACKING);
      number(&settings::phase, 0.f, 1.f);
      number(&settings::delay, 0.f, LONGEST_TIME);
      number(&settings::attack, 0.f, LONGEST_TIME);
      number(&settings::hold, 0.f, LONGEST_TIME);
      number(&settings::decay, 0.f, LONGEST_TIME);
      number(&settings::sustain, 0.f, 1.f);
      number(&settings::release, 0.f, LONGEST_TIME);
      if (!changed) return *this;
      ++revision;
      weigh();
      return *this;
    }

    const fmMatrix::settings& fmMatrix::get(UInt op) const {
      return ops[op < OPERATORS ? op : 0];
    }

    fmMatrix& fmMatrix::modulation(UInt from, UInt to, Flt radians) {
      if (from >= OPERATORS || to >= OPERATORS) return *this;
      const Flt value = Within(radians, matrix[to][from], 0.f, LARGEST_INDEX);
      if (value == matrix[to][from]) return *this;
      matrix[to][from] = value;
      ++revision;
      return *this;
    }

    Flt fmMatrix::modulation(UInt from, UInt to) const {
      return from < OPERATORS && to < OPERATORS ? matrix[to][from] : 0.f;
    }

    fmMatrix& fmMatrix::output(UInt op, Flt amount) {
      if (op >= OPERATORS) return *this;
      const Flt value = Within(amount, outputs[op], 0.f, 1.f);
      if (value == outputs[op]) return *this;
      outputs[op] = value;
      ++revision;
      return *this;
    }

    Flt fmMatrix::output(UInt op) const {
      return op < OPERATORS ? outputs[op] : 0.f;
    }

    fmMatrix& fmMatrix::quality(UInt times) {
      wanted = times >= 4 ? 4 : times >= 2 ? 2 : 1;
      return *this;
    }

    fmMatrix& fmMatrix::limitIndex(bool on) {
      if (on != limited) ++revision;
      limited = on;
      return *this;
    }

    // What the level of each operator is for this note.
    void fmMatrix::weigh() {
      for (UInt i = 0; i < OPERATORS; ++i) {
        const settings& p = ops[i];
        const Dbl decibels = static_cast<Dbl>(p.keyTracking) * (key - MIDDLE_C);
        const Dbl level = static_cast<Dbl>(p.level) * std::pow(10.0, decibels / 20.0);
        loudness[i] =
            static_cast<Flt>(std::min(1.0, level)) * (1.f - p.velocity * (1.f - velocity));
      }
    }

    // ─── playing ──────────────────────────────────────────────────────────────────

    template <typename WORK> void fmMatrix::withEngines(WORK&& work) {
      work(engines[current]);
      if (fading > 0) work(engines[1 - current]);
    }

    void fmMatrix::gate(engine& e) const {
      for (UInt i = 0; i < OPERATORS; ++i) {
        contour& envelope = e.now.ops[i].envelope;
        envelope.stage = DELAY;
        envelope.left = static_cast<Dbl>(ops[i].delay) * SAMPLERATE;
      }
    }

    fmMatrix& fmMatrix::clear() {
      for (engine& e : engines) {
        e.now = state();
        e.over.clear();
      }
      fading = 0;
      held = false;
      glide.from = glide.to;
      glide.start = 0;
      glide.length = 0;
      blockedIn = 0.0;
      blockedOut = 0.0;
      return *this;
    }

    fmMatrix& fmMatrix::start(Flt hertz, Flt newVelocity) {
      clear();
      pitch(hertz);
      key = glide.to;
      velocity = Within(newVelocity, velocity, 0.f, 1.f);
      weigh();
      engine& e = engines[current];
      e.now.times = wanted;
      e.over.factor(wanted);
      for (UInt i = 0; i < OPERATORS; ++i)
        e.now.ops[i].phase = static_cast<Dbl>(ops[i].phase);
      gate(e);
      held = true;
      return *this;
    }

    fmMatrix& fmMatrix::restart(Flt hertz, Flt newVelocity) {
      if (quiet()) return start(hertz, newVelocity);
      withEngines([this](engine& e) {
        cut(e.now);
        gate(e);
      });
      pitch(hertz);
      key = glide.to;
      velocity = Within(newVelocity, velocity, 0.f, 1.f);
      weigh();
      held = true;
      return *this;
    }

    fmMatrix& fmMatrix::release() {
      held = false;
      withEngines([](engine& e) {
        for (oscillator& o : e.now.ops)
          o.envelope.stage = o.envelope.level > 0.0 ? RELEASE : OVER;
      });
      return *this;
    }

    fmMatrix& fmMatrix::pitch(Flt hertz, UInt samples) {
      if (!std::isfinite(hertz)) return *this;
      const Dbl target =
          std::log2(static_cast<Dbl>(std::clamp(hertz, LOWEST_FREQUENCY, HIGHEST_FREQUENCY)));
      const state& s = engines[current].now;
      const std::uint64_t now = s.clock + s.place;
      glide.from = samples > 0 ? noteAt(now) : target;
      glide.to = target;
      glide.start = now;
      glide.length = samples;
      return *this;
    }

    bool fmMatrix::quiet() const {
      if (held) return false;
      for (UInt i = 0; i < OPERATORS; ++i) {
        if (outputs[i] > 0.f && loudness[i] > 0.f &&
            engines[current].now.ops[i].envelope.stage != OVER)
          return false;
      }
      return true;
    }

    // ─── the steps ────────────────────────────────────────────────────────────────

    // The pitch of the note in octaves from 1 Hz.
    Dbl fmMatrix::noteAt(std::uint64_t time) const {
      if (time >= glide.start + glide.length) return glide.to;
      const Dbl part = static_cast<Dbl>(time - glide.start) / static_cast<Dbl>(glide.length);
      return glide.from + (glide.to - glide.from) * part;
    }

    // End the step where it is, so that the next one starts now.
    void fmMatrix::cut(state& s) const {
      if (s.place == 0) return;
      const auto end = [&s](auto& line) {
        using T = decltype(line.now);
        line.end = line.at(static_cast<T>(s.place));
      };
      for (UInt i = 0; i < OPERATORS; ++i) {
        oscillator& o = s.ops[i];
        end(o.turn);
        end(o.gain);
        end(o.heard);
        end(o.mix);
        for (line<Flt>& cell : s.cells[i])
          end(cell);
      }
      s.clock += s.place;
      s.place = 0;
      s.note = noteAt(s.clock);
      s.moving = true;
    }

    // What the settings of the envelopes come to.
    void fmMatrix::shape(state& s) const {
      const auto rate = static_cast<Dbl>(SAMPLERATE);
      const auto fall = [rate](Flt seconds) {
        return THOUSANDTH / (std::max(static_cast<Dbl>(seconds), SHORTEST_FALL) * rate);
      };
      for (UInt i = 0; i < OPERATORS; ++i) {
        const settings& p = ops[i];
        contourRates& r = s.ops[i].rates;
        r.hold = static_cast<Dbl>(p.hold) * rate;
        r.rise = 1.0 / (std::max(static_cast<Dbl>(p.attack), SHORTEST_ATTACK) * rate);
        r.sustain = static_cast<Dbl>(p.sustain);
        r.decayLog = fall(p.decay);
        r.releaseLog = fall(p.release);
        r.decay = std::exp(r.decayLog / s.times);
        r.release = std::exp(r.releaseLog / s.times);
        contour& envelope = s.ops[i].envelope;
        if (envelope.stage == SUSTAIN && envelope.level != r.sustain) envelope.stage = DECAY;
      }
    }

    void fmMatrix::step(state& s) const {
      if (s.fresh || s.seen != revision) {
        shape(s);
        s.seen = revision;
        s.moving = true;
      }
      if (s.moving || noteAt(s.clock + STEP) != s.note) move(s);
      choose(s);
    }

    // Everything one step closer to its target.
    void fmMatrix::move(state& s) const {
      const Dbl note = noteAt(s.clock + STEP);
      const Dbl share = 1.0 - std::exp(-static_cast<Dbl>(STEP) / (SMOOTHING * SAMPLERATE));
      const auto toward = [&s, share](line<Flt>& line, Dbl target) {
        if (s.fresh) line.end = static_cast<Flt>(target);
        const Flt end = static_cast<Flt>(Toward(static_cast<Dbl>(line.end), target, share));
        const bool rises = Go(line, end, STEP);
        return rises || end != static_cast<Flt>(target);
      };
      const auto turn = [](const oscillator& o, Dbl at) {
        return std::min(1.0, std::exp2(o.tuning + (o.fixed ? 0.0 : at)) / SAMPLERATE);
      };
      const Dbl depth = (limited && note > HIGH_C ? std::exp2(HIGH_C - note) : 1.0) / (2.0 * PI);

      bool moving = false;
      bool rewired = s.fresh;
      each<mask> sources{};
      for (UInt i = 0; i < OPERATORS; ++i) {
        const settings& p = ops[i];
        oscillator& o = s.ops[i];
        const Dbl tuning = std::log2(static_cast<Dbl>(p.fixed ? p.frequency : p.ratio)) +
                           static_cast<Dbl>(p.fine) / 1200.0;
        if (s.fresh) {
          o.fixed = p.fixed;
          o.tuning = tuning;
          o.turn.end = turn(o, noteAt(s.clock));
          o.wave = p.waveform;
        } else if (o.fixed != p.fixed) { // the same pitch, counted from somewhere else
          o.fixed = p.fixed;
          o.tuning += p.fixed ? s.note : -s.note;
        }
        o.tuning = Toward(o.tuning, tuning, share);
        moving |= o.tuning != tuning;
        moving |= Go(o.turn, turn(o, note), STEP);

        if (o.mix.end == 1.f) {
          o.wave = o.next;
          o.mix = line<Flt>();
        }
        if (o.mix.end == 0.f) o.next = p.waveform;
        if (o.next != o.wave) {
          Go(o.mix, std::min(1.f, o.mix.end + WAVE_STEP), STEP);
          moving = true;
        }

        const bool tooHigh = o.turn.end >= 0.5;
        moving |= toward(o.gain, tooHigh ? 0.0 : static_cast<Dbl>(loudness[i]));
        moving |= toward(o.heard, static_cast<Dbl>(outputs[i]));
        for (UInt from = 0; from < OPERATORS; ++from) {
          line<Flt>& cell = s.cells[i][from];
          moving |= toward(cell, static_cast<Dbl>(matrix[i][from]) * depth);
          if (from != i && (cell.now != 0.f || cell.end != 0.f)) sources[i] |= Bit(from);
        }
        rewired |= sources[i] != s.sources[i];
      }
      s.note = note;
      s.moving = moving;
      s.fresh = false;
      if (rewired) arrange(s, sources);
    }

    // Puts the operators in order, and finds out where a loop needs a delay.
    //
    // What is new is tried one by one, and is late when it would close a loop. First where an
    // operator modulates one with a lower number, as they mostly do: with those alone there is
    // no loop. What was there before keeps what it had, because the sound would jump if a
    // modulator came a sample later or earlier.
    void fmMatrix::arrange(state& s, const each<mask>& sources) {
      each<mask> direct{};
      each<mask> added{};
      for (UInt i = 0; i < OPERATORS; ++i) {
        s.late[i] &= sources[i];
        direct[i] = s.sources[i] & sources[i] & ~s.late[i];
        added[i] = sources[i] & ~s.sources[i];
      }
      s.sources = sources;

      const auto feeds = [&direct](UInt from, UInt to) {
        mask all = Bit(to);
        for (UInt round = 0; round < OPERATORS; ++round) {
          for (UInt i = 0; i < OPERATORS; ++i) {
            if ((all & Bit(i)) != 0) all |= direct[i];
          }
        }
        return (all & Bit(from)) != 0;
      };
      for (const bool down : {true, false}) {
        for (UInt i = 0; i < OPERATORS; ++i) {
          for (UInt from = 0; from < OPERATORS; ++from) {
            if ((added[i] & Bit(from)) == 0 || (from > i) != down) continue;
            (feeds(i, from) ? s.late : direct)[i] |= Bit(from);
          }
        }
      }

      mask placed = 0;
      for (UInt& place : s.order) {
        for (UInt i = 0; i < OPERATORS; ++i) {
          if ((placed & Bit(i)) != 0 || (direct[i] & ~placed) != 0) continue;
          place = i;
          placed |= Bit(i);
          break;
        }
      }
    }

    // Finds out which operators are heard in this step, directly or through others. The rest
    // only move on in time.
    void fmMatrix::choose(state& s) {
      mask sounding = 0;
      mask heard = 0;
      for (UInt i = 0; i < OPERATORS; ++i) {
        const oscillator& o = s.ops[i];
        const contour& e = o.envelope;
        const bool silent =
            e.level == 0.0 && (e.stage == OVER || e.stage == SUSTAIN ||
                               (e.stage == DELAY && e.left >= static_cast<Dbl>(STEP)));
        if (silent || (o.gain.now == 0.f && o.gain.end == 0.f)) continue;
        sounding |= Bit(i);
        if (o.heard.now != 0.f || o.heard.end != 0.f) heard |= Bit(i);
      }
      for (mask before = 0; heard != before;) {
        before = heard;
        for (UInt i = 0; i < OPERATORS; ++i) {
          if ((heard & Bit(i)) != 0) heard |= s.sources[i] & sounding;
        }
      }
      s.active = heard;

      for (UInt i = 0; i < OPERATORS; ++i) {
        if ((heard & Bit(i)) != 0) continue;
        oscillator& o = s.ops[i];
        o.last = 0.f;
        o.older = 0.f;
        o.phase += static_cast<Dbl>(STEP) * (o.turn.now + 0.5 * (o.turn.end - o.turn.now));
        o.phase -= std::floor(o.phase);
        pass(o.envelope, o.rates);
      }
    }

    // One step of an envelope that nobody hears.
    void fmMatrix::pass(contour& e, const contourRates& r) {
      auto samples = static_cast<Dbl>(STEP);
      // The way to `target` by a number of samples.
      const auto fall = [&](Dbl target, Dbl log, STAGE end) {
        e.level = target + (e.level - target) * std::exp(samples * log);
        samples = 0.0;
        if (std::fabs(e.level - target) >= FLOOR) return;
        e.level = target;
        e.stage = end;
      };
      while (samples > 0.0) {
        switch (e.stage) {
        case DELAY:
        case HOLD: {
          const Dbl part = std::clamp(e.left, 0.0, samples);
          samples -= part;
          e.left -= part;
          if (e.left <= 0.0) e.stage = e.stage == DELAY ? ATTACK : DECAY;
          break;
        }
        case ATTACK: {
          const Dbl part = std::min(samples, (1.0 - e.level) / r.rise);
          samples -= part;
          e.level += part * r.rise;
          if (samples <= 0.0 && e.level < 1.0) break;
          e.level = 1.0;
          e.left = r.hold;
          e.stage = HOLD;
          break;
        }
        case DECAY:
          fall(r.sustain, r.decayLog, SUSTAIN);
          break;
        case RELEASE:
          fall(0.0, r.releaseLog, OVER);
          break;
        case SUSTAIN:
        case OVER:
          return;
        }
      }
    }

    // ─── the samples ──────────────────────────────────────────────────────────────

    // Writes the envelope of `count` samples at `times` the sample rate.
    void fmMatrix::draw(contour& e, const contourRates& r, UInt times, UInt count, Flt* out) {
      const Dbl one = 1.0 / static_cast<Dbl>(times); // a sample here, in samples of the output
      UInt i = 0;
      while (i < count) {
        switch (e.stage) {
        case DELAY:
        case HOLD:
          for (; i < count && e.left > 0.0; ++i) {
            out[i] = static_cast<Flt>(e.level);
            e.left -= one;
          }
          if (e.left <= 0.0) e.stage = e.stage == DELAY ? ATTACK : DECAY;
          break;
        case ATTACK:
          for (; i < count && e.level < 1.0; ++i) {
            e.level = std::min(1.0, e.level + r.rise * one);
            out[i] = static_cast<Flt>(e.level);
          }
          if (e.level < 1.0) break;
          e.stage = HOLD;
          e.left = r.hold;
          break;
        case DECAY:
        case RELEASE: {
          const bool ends = e.stage == RELEASE;
          const Dbl target = ends ? 0.0 : r.sustain;
          const Dbl factor = ends ? r.release : r.decay;
          Dbl way = e.level - target;
          for (; i < count && std::fabs(way) >= FLOOR; ++i) {
            way *= factor;
            out[i] = static_cast<Flt>(target + way);
          }
          e.level = target + way;
          if (std::fabs(way) >= FLOOR) break;
          e.level = target;
          e.stage = ends ? OVER : SUSTAIN;
          break;
        }
        case SUSTAIN:
        case OVER:
          std::fill(out + i, out + count, static_cast<Flt>(e.level));
          return;
        }
      }
    }

    // `count` samples at s.times the sample rate, all within one step.
    void fmMatrix::operate(state& s, UInt count, Flt* out) const {
      struct source {
        line<Flt> strength;
        const Flt* from = nullptr;
      };
      struct task {
        UInt op = 0;
        const Flt* wave = nullptr;
        const Flt* next = nullptr;
        const Flt* loud = nullptr;
        Dbl phase = 0.0;
        line<Dbl> turn;
        line<Flt> heard;
        line<Flt> mix;
        line<Flt> self;
        bool feedback = false;
        UInt sources = 0;
        each<source> from;
      };
      each<std::array<Flt, STEP * HIGHEST_QUALITY>> loud; // written before it is read
      each<task> tasks;
      each<Flt> now{};
      each<Flt> last{};
      each<Flt> older{};

      const Flt one = 1.f / static_cast<Flt>(s.times);
      const auto start = static_cast<Flt>(s.place);
      UInt used = 0;
      bool looks = false; // whether anything looks back a sample
      for (const UInt i : s.order) {
        if ((s.active & Bit(i)) == 0) continue;
        oscillator& o = s.ops[i];
        draw(o.envelope, o.rates, s.times, count, loud[i].data());
        for (UInt k = 0; k < count; ++k)
          loud[i][k] *= o.gain.at(start + static_cast<Flt>(k + 1) * one);
        last[i] = o.last;
        older[i] = o.older;

        task& t = tasks[used++];
        t.op = i;
        t.wave = waves + static_cast<std::size_t>(o.wave) * STRIDE;
        if (o.next != o.wave) t.next = waves + static_cast<std::size_t>(o.next) * STRIDE;
        t.loud = loud[i].data();
        t.phase = o.phase;
        t.turn = o.turn;
        t.heard = o.heard;
        t.mix = o.mix;
        t.self = s.cells[i][i];
        t.feedback = t.self.now != 0.f || t.self.end != 0.f;
        looks |= t.feedback;
        for (UInt from = 0; from < OPERATORS; ++from) {
          if ((s.sources[i] & s.active & Bit(from)) == 0) continue;
          const bool late = (s.late[i] & Bit(from)) != 0;
          looks |= late;
          t.from[t.sources++] = {s.cells[i][from], late ? &last[from] : &now[from]};
        }
      }

      for (UInt k = 0; k < count; ++k) {
        const Flt place = start + static_cast<Flt>(k + 1) * one;
        Flt sum = 0.f;
        for (UInt n = 0; n < used; ++n) {
          task& t = tasks[n];
          // Not for a cell of 0: a processor can work on the next sample while it does not
          // have to wait for this one.
          Flt bend = t.feedback ? t.self.at(place) * 0.5f * (last[t.op] + older[t.op]) : 0.f;
          for (UInt m = 0; m < t.sources; ++m)
            bend += t.from[m].strength.at(place) * *t.from[m].from;
          const Dbl cycles = t.phase + static_cast<Dbl>(bend);
          Flt value = Read(t.wave, cycles);
          if (t.next != nullptr) value += t.mix.at(place) * (Read(t.next, cycles) - value);
          value *= t.loud[k];
          now[t.op] = value;
          sum += t.heard.at(place) * value;
          t.phase += t.turn.at(static_cast<Dbl>(place)) * static_cast<Dbl>(one);
          if (t.phase >= 1.0) t.phase -= 1.0;
        }
        out[k] = sum;
        if (!looks) continue;
        for (UInt n = 0; n < used; ++n) { // each alone: it was written alone
          const UInt i = tasks[n].op;
          older[i] = last[i];
          last[i] = now[i];
        }
      }

      for (UInt n = 0; n < used; ++n) {
        oscillator& o = s.ops[tasks[n].op];
        o.phase = tasks[n].phase;
        o.last = last[tasks[n].op];
        o.older = older[tasks[n].op];
      }
    }

    void fmMatrix::run(engine& e, UInt count, Flt* out) {
      if (silence.getLength() != count) silence.resize(count);
      Flt* inner = e.over.up(silence).getPtr();
      state& s = e.now;
      for (UInt left = count; left > 0;) {
        if (s.place == 0) step(s);
        const UInt part = std::min(left, STEP - s.place);
        operate(s, part * s.times, inner);
        inner += part * s.times;
        left -= part;
        s.place += part;
        if (s.place < STEP) continue;
        s.place = 0;
        s.clock += STEP;
      }
      const Flt* const made = e.over.down().getPtr();
      std::copy(made, made + count, out);
    }

    buffer& fmMatrix::operator()(UInt count) {
      count = std::clamp<UInt>(count, 1, STANDARD_BUFFERSIZE);
      // Within the capacity set in the constructor: no allocation.
      if (result.getLength() != count) result.resize(count);
      Flt* const out = result.getPtr();
      if (engines[current].now.fresh && !held) { // no note since clear()
        std::fill(out, out + count, 0.f);
        return result;
      }

      for (UInt done = 0; done < count;) {
        engine& e = engines[current];
        engine& other = engines[1 - current];
        if (fading == 0 && wanted != e.now.times) {
          other.now = e.now;
          other.now.times = wanted;
          shape(other.now);
          other.over.factor(wanted).clear();
          fading = FADE;
        }
        const UInt part = fading > 0 ? std::min(fading, count - done) : count - done;
        run(e, part, out + done);
        if (fading > 0) {
          std::array<Flt, STANDARD_BUFFERSIZE> next; // written by run()
          run(other, part, next.data());
          for (UInt i = 0; i < part; ++i) {
            --fading;
            const Flt old =
                std::min(1.f, static_cast<Flt>(fading) / static_cast<Flt>(FADE - FADE_WAITS));
            out[done + i] = old * out[done + i] + (1.f - old) * next[i];
          }
          if (fading == 0) current = 1 - current;
        }
        done += part;
      }

      const Dbl keep = 1.0 - 2.0 * PI * BLOCKED / SAMPLERATE;
      for (UInt i = 0; i < count; ++i) {
        const auto in = static_cast<Dbl>(out[i]);
        blockedOut = in - blockedIn + keep * blockedOut;
        blockedIn = in;
        out[i] = static_cast<Flt>(blockedOut);
      }
      return result;
    }

  } // namespace DSP
} // namespace YSE
