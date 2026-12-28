/*
  ==============================================================================

    vaVoice.cpp
    Virtual-analog + wavetable voice — see vaVoice.hpp and issues #175 and #1593.

  ==============================================================================
*/

#include "vaVoice.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "../dsp/generators/whiteSource.hpp"
#include "../dsp/math.hpp"
#include "../headers/constants.hpp"
#include "../utils/misc.hpp"

namespace YSE {
  namespace SYNTH {

    // Table resolution for the sine and the default morph bank. A power of two
    // keeps the phase→index math friendly.
    static const int kTableLen = 2048;
    // Number of summed partials in the shapes of the morph bank.
    static const int kHarmonics = 64;

    // The levels of the saw and the triangle. Before issue #1593 they came from a
    // table that was not quite a saw: its high partials were much too loud. With these
    // numbers a saw, a pulse and a triangle at 440 Hz have the RMS level they had then,
    // within 0.5 dB.
    static constexpr Flt kSawLevel = 0.303f;
    static constexpr Flt kTriangleLevel = 1.05f;

    // How long it takes to go to another filter, in samples. In the first of them it
    // runs but is not heard yet: that is for its latency, and lets it settle.
    static constexpr UInt kFade = 4 * STANDARD_BUFFERSIZE;
    static constexpr UInt kFadeWaits = STANDARD_BUFFERSIZE;

    static inline Flt clampf(Flt v, Flt lo, Flt hi) {
      return v < lo ? lo : (v > hi ? hi : v);
    }

    // ─── band-limited edges ─────────────────────────────────────────────────────

    namespace {

      // What makes a jump or a corner band-limited: the difference with the plain one,
      // for REACH samples on either side. DSP::blSaw does the same with a polynomial over
      // one sample (polyBLEP, issue #1055). That one takes 3.4 dB from a partial at
      // 15 kHz, and only 9 dB from what folds back just below half the sample rate.
      // This one is a windowed sinc: it is within 0.3 dB up to 0.34 times the sample
      // rate, and takes 27 dB at half of it and 58 dB from 0.55 times on.
      struct edgeTables {
        static constexpr int REACH = 8;
        static constexpr int STEPS = 128; // for a sample

        // Both from the edge on. Before it, step has the other sign and corner is the same.
        std::array<Flt, REACH * STEPS + 2> step; // for a jump up by 1
        std::array<Flt, REACH * STEPS + 2> corner; // for a slope that rises by 1 per sample

        edgeTables() {
          constexpr Dbl CUTOFF = 0.425; // times the sample rate
          constexpr Dbl BETA = 5.5; // of the Kaiser window
          constexpr Dbl WIDTH = 1.0 / STEPS;
          // The impulse response, from the outside to the middle, and its two integrals.
          step.fill(0.f);
          corner.fill(0.f);
          std::array<Dbl, REACH * STEPS + 1> one{};
          std::array<Dbl, REACH * STEPS + 1> two{};
          Dbl last = 0.0;
          for (std::size_t i = one.size() - 1; i-- > 0;) {
            const Dbl x = static_cast<Dbl>(i) * WIDTH;
            const Dbl angle = 2.0 * Pi * CUTOFF * x;
            const Dbl sinc = i == 0 ? 1.0 : std::sin(angle) / angle;
            const Dbl now = sinc * Bessel(BETA * std::sqrt(1.0 - (x / REACH) * (x / REACH)));
            one[i] = one[i + 1] + 0.5 * WIDTH * (now + last);
            two[i] = two[i + 1] + 0.5 * WIDTH * (one[i] + one[i + 1]);
            last = now;
          }
          // The whole of the impulse response is 1, so half of it is 1/2.
          const Dbl scale = 0.5 / one[0];
          for (std::size_t i = 0; i < one.size(); ++i) {
            step[i] = static_cast<Flt>(-scale * one[i]);
            corner[i] = static_cast<Flt>(scale * two[i]);
          }
        }

        // The modified Bessel function of order 0.
        static Dbl Bessel(Dbl x) {
          Dbl sum = 1.0;
          Dbl term = 1.0;
          for (int n = 1; n < 30; ++n) {
            term *= (0.5 * x / n) * (0.5 * x / n);
            sum += term;
          }
          return sum;
        }
      };

      // Made by the first voice, never on the audio thread.
      const edgeTables& Edges() {
        static const edgeTables tables;
        return tables;
      }

      using edgeTable = std::array<Flt, edgeTables::REACH * edgeTables::STEPS + 2>;

      // The sum over all edges near a sample, for a waveform with one edge in each cycle, at
      // phase 0. `before` is the sign for the edges that are still to come.
      inline Flt Near(const edgeTable& table, Dbl phase, Flt inc, Flt before) {
        const Flt reach = static_cast<Flt>(edgeTables::REACH) * inc;
        Flt since = static_cast<Flt>(phase);
        Flt until = static_cast<Flt>(1.0 - phase);
        if (since >= reach && until >= reach) return 0.f;
        const Flt scale = static_cast<Flt>(edgeTables::STEPS) / inc;
        const auto read = [&table, scale](Flt distance) {
          const Flt at = distance * scale;
          const auto i = static_cast<std::size_t>(at);
          return table[i] + (at - static_cast<Flt>(i)) * (table[i + 1] - table[i]);
        };
        Flt sum = 0.f;
        // The edges are a cycle apart. When the pitch is high, several are near.
        while (since < reach) {
          sum += read(since);
          since += 1.f;
        }
        while (until < reach) {
          sum += before * read(until);
          until += 1.f;
        }
        return sum;
      }

      inline Dbl Wrapped(Dbl phase) {
        return phase < 1.0 ? phase : phase - 1.0;
      }

      // Falling from 1 to -1, with a jump up at phase 0.
      inline Flt Saw(const edgeTables& edges, Dbl phase, Flt inc) {
        return static_cast<Flt>(1.0 - 2.0 * phase) + 2.f * Near(edges.step, phase, inc, -1.f);
      }

      // Falling from 1 to -1 in the first half of the cycle, and up again.
      inline Flt Triangle(const edgeTables& edges, Dbl phase, Flt inc) {
        const auto plain = static_cast<Flt>(phase < 0.5 ? 1.0 - 4.0 * phase : 4.0 * phase - 3.0);
        return plain + 8.f * inc *
                           (Near(edges.corner, Wrapped(phase + 0.5), inc, 1.f) -
                            Near(edges.corner, phase, inc, 1.f));
      }

    } // namespace

    // ─── vaADSR ────────────────────────────────────────────────────────────────

    void vaADSR::configure(Flt attack, Flt decay, Flt sustain, Flt release, Flt sampleRate) {
      sr = sampleRate > 1.f ? sampleRate : 48000.f;
      sus = clampf(sustain, 0.f, 1.f);
      const Flt eps = 1e-4f;
      const Flt a = attack > eps ? attack : eps;
      const Flt d = decay > eps ? decay : eps;
      aInc = 1.f / (a * sr);
      dInc = (1.f - sus) / (d * sr);
      rSec = release > eps ? release : eps;
    }

    void vaADSR::gateOn() {
      stage = ATTACK;
    }

    void vaADSR::gateOff() {
      rInc = lvl / (rSec * sr);
      if (rInc < 1e-9f) rInc = 1e-9f;
      stage = RELEASE;
    }

    Flt vaADSR::tick() {
      switch (stage) {
      case ATTACK:
        lvl += aInc;
        if (lvl >= 1.f) {
          lvl = 1.f;
          stage = DECAY;
        }
        break;
      case DECAY:
        lvl -= dInc;
        if (lvl <= sus) {
          lvl = sus;
          stage = SUSTAIN;
        }
        break;
      case SUSTAIN:
        lvl = sus;
        break;
      case RELEASE:
        lvl -= rInc;
        if (lvl <= 0.f) {
          lvl = 0.f;
          stage = IDLE;
        }
        break;
      case IDLE:
      default:
        lvl = 0.f;
        break;
      }
      return lvl;
    }

    void vaADSR::advance(int n) {
      for (int i = 0; i < n; i++)
        tick();
    }

    // ─── vaParams ───────────────────────────────────────────────────────────────

    vaSettings::vaSettings()
      : wavetablePosition(0.f),
        filterModel(VA_LADDER),
        filterMode(DSP::analogFilter::LOWPASS_24),
        filterDrive(0.f),
        cutoff(2000.f),
        resonance(0.1f),
        keyTracking(0.5f),
        filterEnvAmount(2.f),
        filterVelAmount(0.f),
        ampAttack(0.005f),
        ampDecay(0.1f),
        ampSustain(0.8f),
        ampRelease(0.2f),
        ampVelAmount(1.f),
        filterAttack(0.005f),
        filterDecay(0.2f),
        filterSustain(0.3f),
        filterRelease(0.2f),
        lfoType(DSP::LFO_SINE),
        lfoRate(5.f),
        lfoToPitch(0.f),
        lfoToCutoff(0.f),
        lfoToWavetable(0.f),
        gain(0.8f),
        drift(0.f) {
      // Per-oscillator defaults: a single saw voice out of the box.
      for (int i = 0; i < kNumOsc; i++) {
        oscWave[i].store(VA_SAW, std::memory_order_relaxed);
        oscDetune[i].store(0.f, std::memory_order_relaxed);
        oscLevel[i].store(i == 0 ? 0.8f : 0.f, std::memory_order_relaxed);
        oscPulseWidth[i].store(0.5f, std::memory_order_relaxed);
      }
    }

    // The entries of vaParams::list, one for each field of vaSettings. The labels
    // are in the order of VA_WAVEFORM, VA_FILTER, DSP::analogFilter::MODE and
    // DSP::LFO_TYPE.
    static std::vector<voiceParameters::entry> vaEntries(vaSettings& p) {
      const std::vector<std::string> waves{"saw",  "pulse", "triangle",
                                           "sine", "noise", "wavetable"};
      const std::vector<std::string> shapes{"none", "saw",    "saw_reversed", "triangle",
                                            "sine", "square", "random"};
      const std::vector<std::string> filters{"ladder", "transistor", "diode", "sallen_key",
                                             "state_variable"};
      const std::vector<std::string> modes{"lowpass_24", "lowpass_12", "bandpass", "highpass",
                                           "notch"};
      std::vector<voiceParameters::entry> list;
      for (int i = 0; i < vaSettings::kNumOsc; i++) {
        const std::string osc = "osc" + std::to_string(i + 1) + "_";
        list.emplace_back(osc + "wave", p.oscWave[i], waves);
        list.emplace_back(osc + "detune", p.oscDetune[i], -24.f, 24.f, "semitones");
        list.emplace_back(osc + "level", p.oscLevel[i], 0.f, 1.f);
        list.emplace_back(osc + "pulse_width", p.oscPulseWidth[i], 0.01f, 0.99f);
      }
      list.emplace_back("wavetable_position", p.wavetablePosition, 0.f, 1.f);

      list.emplace_back("filter_model", p.filterModel, filters);
      list.emplace_back("filter_mode", p.filterMode, modes);
      list.emplace_back("filter_drive", p.filterDrive, DSP::analogFilter::LOWEST_DRIVE,
                        DSP::analogFilter::HIGHEST_DRIVE, "dB");
      list.emplace_back("filter_cutoff", p.cutoff, 20.f, 20000.f, "Hz");
      list.emplace_back("filter_resonance", p.resonance, 0.f, 1.f);
      list.emplace_back("filter_key_tracking", p.keyTracking, 0.f, 1.f);
      list.emplace_back("filter_env_amount", p.filterEnvAmount, -8.f, 8.f, "octaves");
      list.emplace_back("filter_velocity_amount", p.filterVelAmount, -8.f, 8.f, "octaves");

      list.emplace_back("amp_attack", p.ampAttack, 0.f, 20.f, "s");
      list.emplace_back("amp_decay", p.ampDecay, 0.f, 20.f, "s");
      list.emplace_back("amp_sustain", p.ampSustain, 0.f, 1.f);
      list.emplace_back("amp_release", p.ampRelease, 0.f, 20.f, "s");
      list.emplace_back("amp_velocity_amount", p.ampVelAmount, 0.f, 1.f);

      list.emplace_back("filter_attack", p.filterAttack, 0.f, 20.f, "s");
      list.emplace_back("filter_decay", p.filterDecay, 0.f, 20.f, "s");
      list.emplace_back("filter_sustain", p.filterSustain, 0.f, 1.f);
      list.emplace_back("filter_release", p.filterRelease, 0.f, 20.f, "s");

      list.emplace_back("lfo_shape", p.lfoType, shapes);
      list.emplace_back("lfo_rate", p.lfoRate, 0.f, 50.f, "Hz");
      list.emplace_back("lfo_to_pitch", p.lfoToPitch, -24.f, 24.f, "semitones");
      list.emplace_back("lfo_to_cutoff", p.lfoToCutoff, -8.f, 8.f, "octaves");
      list.emplace_back("lfo_to_wavetable", p.lfoToWavetable, 0.f, 1.f);

      list.emplace_back("gain", p.gain, 0.f, 1.f);
      list.emplace_back("drift", p.drift, 0.f, 1.f);
      return list;
    }

    vaParams::vaParams() : list(vaEntries(*this)), sineTable(kTableLen) {
      sineTable.createFourierTable(std::vector<Flt>{1.f}, kTableLen, 0.f);

      // Default morph bank: sine → triangle → saw → square. Continuous in the
      // morph position, so a wavetable sweep is click-free by construction.
      wtBank.reserve(4);
      wtBank.emplace_back(kTableLen);
      wtBank.back().createFourierTable(std::vector<Flt>{1.f}, kTableLen, 0.f);
      wtBank.emplace_back(kTableLen);
      wtBank.back().createTriangle(kHarmonics, kTableLen);
      wtBank.emplace_back(kTableLen);
      wtBank.back().createSaw(kHarmonics, kTableLen);
      wtBank.emplace_back(kTableLen);
      wtBank.back().createSquare(kHarmonics, kTableLen);
    }

    void vaParams::loadWavetable(int slot, const std::vector<Flt>& cycle) {
      if (slot < 0 || cycle.empty()) return;
      while (static_cast<int>(wtBank.size()) <= slot) {
        wtBank.emplace_back(static_cast<UInt>(cycle.size()));
      }
      // Build a fresh single-cycle table (with the wrap-around overflow tail)
      // and copy-assign it into the slot. Setup-thread only.
      DSP::wavetable fresh(static_cast<UInt>(cycle.size()));
      Flt* p = fresh.getPtr();
      for (UInt i = 0; i < cycle.size(); i++)
        p[i] = cycle[i];
      fresh.copyOverflow();
      wtBank[slot] = fresh;
    }

    // ─── vaVoice ────────────────────────────────────────────────────────────────

    // The noise seed of clone number `index` of a voice seeded with `parentSeed`.
    static inline UInt cloneSeed(UInt parentSeed, UInt index) {
      return static_cast<UInt>(RANDOM::Mix((static_cast<U64>(parentSeed) << 32) | index) >> 32);
    }

    vaVoice::vaVoice(int outputChannels)
      : dspVoice(outputChannels),
        params(std::make_shared<vaParams>()),
        noiseSeed(DSP::detail::NewWhiteSeed()),
        noiseState(noiseSeed),
        cloneCount(0),
        drift(noiseSeed),
        phase(IDLE) {
      for (int i = 0; i < vaParams::kNumOsc; i++)
        oscPhase[i] = 0.0;
      Edges();
    }

    vaVoice::vaVoice(const vaVoice& other)
      : dspVoice(other),
        params(other.params), // share the patch — all voices track one sound
        noiseSeed(cloneSeed(other.noiseSeed, ++other.cloneCount)),
        noiseState(noiseSeed),
        cloneCount(0),
        drift(noiseSeed),
        phase(IDLE) {
      // Fresh, independent DSP state (phases, filter, envelopes) — a clone
      // shares only the patch, never the running state.
      for (int i = 0; i < vaParams::kNumOsc; i++)
        oscPhase[i] = 0.0;
      ampEnv.reset();
      filEnv.reset();
    }

    std::shared_ptr<voiceParameters> vaVoice::parameterList() const {
      return {params, &params->list};
    }

    dspVoice* vaVoice::clone() {
      return new vaVoice(*this);
    }

    Flt vaVoice::readTable(DSP::wavetable& t, Dbl phase) {
      const UInt len = t.getLength();
      if (len == 0) return 0.f;
      Dbl fp = phase - std::floor(phase); // wrap to [0,1)
      Dbl fidx = fp * len;
      UInt i0 = static_cast<UInt>(fidx);
      if (i0 >= len) i0 = len - 1; // guard rounding at the top edge
      Flt frac = static_cast<Flt>(fidx - i0);
      Flt* p = t.getPtr(); // storage has a 1-sample overflow tail: p[len] == p[0]
      return p[i0] + frac * (p[i0 + 1] - p[i0]);
    }

    Flt vaVoice::renderOsc(VA_WAVEFORM wave, Dbl phase, Flt inc, Flt pulseWidth, Flt wtPos) {
      vaParams& p = *params;
      switch (wave) {
      case VA_SINE:
        return readTable(p.sineTable, phase);
      // Above half the sample rate these have nothing that can be heard.
      case VA_TRIANGLE:
        return inc < 0.5f ? kTriangleLevel * Triangle(Edges(), phase, inc) : 0.f;
      case VA_SAW:
        return inc < 0.5f ? kSawLevel * Saw(Edges(), phase, inc) : 0.f;
      case VA_PULSE: {
        if (!(inc < 0.5f)) return 0.f;
        // Variable-width pulse = saw(φ) − saw(φ + width). Mean-free for any width.
        const edgeTables& edges = Edges();
        return (0.5f * kSawLevel) *
               (Saw(edges, phase, inc) - Saw(edges, Wrapped(phase + pulseWidth), inc));
      }
      case VA_NOISE: {
        noiseState = noiseState * 1664525u + 1013904223u;
        return (static_cast<Flt>(noiseState >> 8) / 8388608.f) - 1.f;
      }
      case VA_WAVETABLE: {
        const int cnt = static_cast<int>(p.wtBank.size());
        if (cnt == 0) return 0.f;
        if (cnt == 1) return readTable(p.wtBank[0], phase);
        Flt fpos = clampf(wtPos, 0.f, 1.f) * static_cast<Flt>(cnt - 1);
        int i0 = static_cast<int>(fpos);
        if (i0 > cnt - 2) i0 = cnt - 2;
        if (i0 < 0) i0 = 0;
        Flt fr = fpos - static_cast<Flt>(i0);
        return readTable(p.wtBank[i0], phase) * (1.f - fr) +
               readTable(p.wtBank[i0 + 1], phase) * fr;
      }
      default:
        return 0.f;
      }
    }

    // ---- the filter ---------------------------------------------------------

    // VA_FILTER is DSP::analogFilter::MODEL with the ladder before it.
    static_assert(VA_TRANSISTOR_LADDER == DSP::analogFilter::TRANSISTOR_LADDER + 1);
    static_assert(VA_DIODE_LADDER == DSP::analogFilter::DIODE_LADDER + 1);
    static_assert(VA_SALLEN_KEY == DSP::analogFilter::SALLEN_KEY + 1);
    static_assert(VA_STATE_VARIABLE == DSP::analogFilter::STATE_VARIABLE + 1);

    vaVoice::circuit vaVoice::wantedCircuit() const {
      circuit wanted;
      const Int model = params->filterModel.load(std::memory_order_relaxed);
      if (model <= VA_LADDER || model >= VA_FILTER_COUNT_) return wanted;
      wanted.model = static_cast<VA_FILTER>(model);
      const auto analogModel = static_cast<DSP::analogFilter::MODEL>(model - 1);
      const Int mode = params->filterMode.load(std::memory_order_relaxed);
      if (DSP::analogFilter::Has(analogModel, static_cast<DSP::analogFilter::MODE>(mode)))
        wanted.mode = static_cast<DSP::analogFilter::MODE>(mode);
      else if (!DSP::analogFilter::Has(analogModel, wanted.mode))
        wanted.mode = DSP::analogFilter::LOWPASS_12;
      return wanted;
    }

    void vaVoice::startCircuit(std::size_t slot, const circuit& next) {
      circuits[slot] = next;
      if (next.model == VA_LADDER) {
        ladderStarts = true;
        return;
      }
      analog[slot]
          .model(static_cast<DSP::analogFilter::MODEL>(next.model - 1))
          .mode(next.mode)
          .clear();
    }

    void vaVoice::chooseCircuit(bool newNote) {
      if (newNote) {
        fadeLeft = 0;
        startCircuit(active, wantedCircuit());
        return;
      }
      if (fadeLeft > 0) return; // that one first
      const circuit wanted = wantedCircuit();
      if (wanted == circuits[active]) return;
      startCircuit(1 - active, wanted);
      fadeLeft = kFade;
    }

    void vaVoice::setLadder(Flt cutoffHz, Flt resonance) {
      ladder.setResonance(resonance);
      ladder.setCutoff(cutoffHz);
      if (ladderStarts) ladder.reset(); // at that cutoff, not gliding to it
      ladderStarts = false;
    }

    void vaVoice::runFilter(Flt cutoffHz, Flt resonance, UInt length) {
      const Flt drive = params->filterDrive.load(std::memory_order_relaxed);
      const std::size_t next = 1 - active;
      Flt* const out = samples[0].getPtr();
      std::array<const Flt*, 2> filtered{out, out};
      bool usesLadder = false;
      for (const std::size_t slot : {active, next}) {
        if (slot == next && fadeLeft == 0) break;
        if (circuits[slot].model == VA_LADDER) {
          usesLadder = true;
          continue;
        }
        analog[slot].cutoff(cutoffHz).resonance(resonance).drive(drive);
        filtered[slot] = analog[slot](samples[0]).getPtr();
      }
      // The ladder is last, as it works in place.
      if (usesLadder) {
        setLadder(cutoffHz, resonance);
        for (UInt i = 0; i < length; i++)
          out[i] = ladder.process(out[i]);
      }
      if (fadeLeft == 0) {
        if (!usesLadder) std::copy(filtered[active], filtered[active] + length, out);
        return;
      }
      constexpr Flt STEP = 1.f / static_cast<Flt>(kFade - kFadeWaits);
      for (UInt i = 0; i < length; i++) {
        if (fadeLeft > 0) fadeLeft--;
        const Flt old = fadeLeft < kFade - kFadeWaits ? static_cast<Flt>(fadeLeft) * STEP : 1.f;
        out[i] = old * filtered[active][i] + (1.f - old) * filtered[next][i];
      }
      if (fadeLeft == 0) active = next;
    }

    void vaVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return; // degenerate 0-channel voice — nothing to render
      const UInt n = samples[0].getLength();
      // The next note of a mono line, while this voice sounds.
      const bool goesOn = intent == SS_WANTSTORESTART && phase != IDLE;
      const bool newNote = intent == SS_WANTSTOPLAY || (intent == SS_WANTSTORESTART && !goesOn);

      // ---- lifecycle / gates -------------------------------------------------
      if (intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART) {
        // Re-gate the envelopes. A new note starts from rest: the one before it
        // can have been cut anywhere, by a stop of the sound (issue #1528) or by
        // stealing, and is not heard any more. A restart goes on from the current
        // levels, oscillator phases and ladder state, which avoids a click.
        if (newNote) {
          ampEnv.reset();
          filEnv.reset();
          for (int o = 0; o < vaParams::kNumOsc; o++)
            oscPhase[o] = 0.0;
        }
        ampEnv.gateOn();
        filEnv.gateOn();
        phase = PLAYING;
        intent = SS_PLAYING;
      } else if (intent == SS_WANTSTOSTOP || intent == SS_WANTSTOPAUSE) {
        if (phase == IDLE) {
          // Released before it ever attacked — settle immediately (mirrors
          // sineVoice): nothing is sounding.
          intent = (intent == SS_WANTSTOPAUSE) ? SS_PAUSED : SS_STOPPED;
          for (UInt ch = 0; ch < samples.size(); ch++)
            samples[ch] = 0.f;
          return;
        }
        if (phase != RELEASING) {
          ampEnv.gateOff();
          filEnv.gateOff();
          phase = RELEASING;
        }
      } else if (intent == SS_PLAYING || intent == SS_PLAYING_FULL_VOLUME) {
        // keep rendering
      } else {
        // SS_STOPPED / SS_PAUSED: emit silence.
        for (UInt ch = 0; ch < samples.size(); ch++)
          samples[ch] = 0.f;
        return;
      }

      const Flt sr = static_cast<Flt>(SAMPLERATE);
      vaParams& p = *params;
      drift.advance(p.drift.load(std::memory_order_relaxed), n);

      // Envelope slopes — recomputed each block so patch times are live-settable.
      const Flt ampTime = drift.time(0);
      ampEnv.configure(p.ampAttack.load(std::memory_order_relaxed) * ampTime,
                       p.ampDecay.load(std::memory_order_relaxed) * ampTime,
                       p.ampSustain.load(std::memory_order_relaxed),
                       p.ampRelease.load(std::memory_order_relaxed) * ampTime, sr);
      const Flt filterTime = drift.time(1);
      filEnv.configure(p.filterAttack.load(std::memory_order_relaxed) * filterTime,
                       p.filterDecay.load(std::memory_order_relaxed) * filterTime,
                       p.filterSustain.load(std::memory_order_relaxed),
                       p.filterRelease.load(std::memory_order_relaxed) * filterTime, sr);

      const Flt vel = getVelocity();
      const Flt wheelSemi = getPitchBend(); // ±2 semitones on a channel without a range
      const Flt baseHz = getFrequency();

      // LFO — one bipolar value per block (control-rate is plenty for an LFO).
      const DSP::LFO_TYPE lt =
          static_cast<DSP::LFO_TYPE>(p.lfoType.load(std::memory_order_relaxed));
      const Flt lfoRate = p.lfoRate.load(std::memory_order_relaxed);
      Flt lfoS = 0.f;
      {
        DSP::buffer& lb = lfoOsc(lt, lfoRate, n > 0 ? n : STANDARD_BUFFERSIZE);
        if (n > 0) lfoS = lb.getPtr()[n - 1] * 2.f - 1.f;
      }

      // Per-oscillator phase increments and mix levels (block-rate).
      const Flt lfoPitchSemi = lfoS * p.lfoToPitch.load(std::memory_order_relaxed);
      Dbl inc[vaParams::kNumOsc];
      Flt lvlOsc[vaParams::kNumOsc];
      Flt pw[vaParams::kNumOsc];
      VA_WAVEFORM wave[vaParams::kNumOsc];
      for (int o = 0; o < vaParams::kNumOsc; o++) {
        wave[o] = static_cast<VA_WAVEFORM>(p.oscWave[o].load(std::memory_order_relaxed));
        lvlOsc[o] = p.oscLevel[o].load(std::memory_order_relaxed);
        pw[o] = clampf(p.oscPulseWidth[o].load(std::memory_order_relaxed) + drift.width(o), 0.01f,
                       0.99f);
        const Flt semi = p.oscDetune[o].load(std::memory_order_relaxed) + lfoPitchSemi + wheelSemi +
                         drift.pitch(o);
        const Flt hz = baseHz * std::exp2(semi / 12.f);
        inc[o] = static_cast<Dbl>(hz) / static_cast<Dbl>(sr);
      }
      // In a glide the pitch moves on every sample, in a straight line.
      const Flt nextHz = getNextFrequency();
      const bool slides = nextHz != baseHz;
      const Dbl slide = slides ? std::pow(static_cast<Dbl>(nextHz) / static_cast<Dbl>(baseHz),
                                          1.0 / static_cast<Dbl>(n))
                               : 1.0;
      const Flt wtPos = clampf(p.wavetablePosition.load(std::memory_order_relaxed) +
                                   lfoS * p.lfoToWavetable.load(std::memory_order_relaxed),
                               0.f, 1.f);

      // Filter cutoff (block-rate, glided inside each filter for click-free sweeps).
      const Flt noteMidi = DSP::FreqToMidi(baseHz);
      const Flt keyOct = p.keyTracking.load(std::memory_order_relaxed) * (noteMidi - 60.f) / 12.f;
      const Flt envOct = p.filterEnvAmount.load(std::memory_order_relaxed) * filEnv.level();
      const Flt lfoOct = lfoS * p.lfoToCutoff.load(std::memory_order_relaxed);
      const Flt velOct = vel * p.filterVelAmount.load(std::memory_order_relaxed);
      const Flt cutoffHz = p.cutoff.load(std::memory_order_relaxed) *
                           std::exp2(keyOct + envOct + lfoOct + velOct + drift.cutoff() / 12.f);
      const Flt resonance = p.resonance.load(std::memory_order_relaxed) + drift.resonance();
      chooseCircuit(newNote);
      filEnv.advance(static_cast<int>(n)); // move the filter env on for next block

      // Amplitude: velocity blend then master gain.
      const Flt ampVelAmt = p.ampVelAmount.load(std::memory_order_relaxed);
      Flt g = p.gain.load(std::memory_order_relaxed) * ((1.f - ampVelAmt) + ampVelAmt * vel) *
              drift.level();
      // A restart goes to the new velocity within this block.
      const Flt gStep = goesOn ? (g - level) / static_cast<Flt>(n) : 0.f;
      if (goesOn)
        std::swap(g, level);
      else
        level = g;

      // ---- per-sample render -------------------------------------------------
      Flt* out = samples[0].getPtr();
      const auto shape = [this, &g, gStep](Flt filtered) {
        const Flt a = ampEnv.tick();
        g += gStep;
        return filtered * a * g;
      };
      // The ladder alone is done here: a processor works on the oscillators while it
      // waits for the ladder, so that they cost next to nothing.
      const bool simple = fadeLeft == 0 && circuits[active].model == VA_LADDER;
      if (simple) setLadder(cutoffHz, resonance);
      for (UInt i = 0; i < n; i++) {
        Flt oscSum = 0.f;
        for (int o = 0; o < vaParams::kNumOsc; o++) {
          oscPhase[o] += inc[o];
          if (oscPhase[o] >= 1.0) oscPhase[o] -= std::floor(oscPhase[o]);
          if (lvlOsc[o] <= 0.f) continue; // muted osc: keep phase, skip render
          oscSum +=
              renderOsc(wave[o], oscPhase[o], static_cast<Flt>(inc[o]), pw[o], wtPos) * lvlOsc[o];
        }
        out[i] = simple ? shape(ladder.process(oscSum)) : oscSum;
        if (slides) {
          for (Dbl& oscInc : inc)
            oscInc *= slide;
        }
      }
      if (!simple) {
        runFilter(cutoffHz, resonance, n);
        for (UInt i = 0; i < n; i++)
          out[i] = shape(out[i]);
      }

      // Mirror the mono voice signal to any extra output channels.
      for (UInt ch = 1; ch < samples.size(); ch++)
        samples[ch] = samples[0];

      // Release tail finished — hand the slot back to the engine.
      if (phase == RELEASING && ampEnv.idle()) {
        intent = SS_STOPPED;
        phase = IDLE;
      }
    }

  } // namespace SYNTH
} // namespace YSE
