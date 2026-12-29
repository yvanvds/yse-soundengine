/*
  ==============================================================================

    wavetableVoice.cpp
    See wavetableVoice.hpp and issue #1598.

  ==============================================================================
*/

#include "wavetableVoice.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "../dsp/generators/whiteSource.hpp"
#include "../dsp/math.hpp"
#include "../headers/constants.hpp"
#include "../utils/misc.hpp"

namespace YSE {
  namespace SYNTH {

    using DSP::analogFilter;
    using DSP::wavetableOscillator;
    using DSP::wavetableSet;

    namespace {

      constexpr UInt BLOCK = STANDARD_BUFFERSIZE;

      // How long it takes to go to another filter, in samples. In the first of them it runs
      // but is not heard yet: that is for its latency, and lets it settle.
      constexpr UInt FADE = 4 * BLOCK;
      constexpr UInt FADE_WAITS = BLOCK;

      template <class T> T Read(const std::atomic<T>& setting) {
        return setting.load(std::memory_order_relaxed);
      }

      Dbl Octaves(Flt semitones) {
        return std::exp2(static_cast<Dbl>(semitones) / 12.0);
      }

      // The two shapes of the sub oscillator, as the frames of a set. The square has the RMS
      // level of the sine. Made by the first voice.
      const wavetableSet::pointer& SubShapes() {
        static const wavetableSet::pointer shapes = [] {
          constexpr std::size_t LENGTH = wavetableSet::DEFAULT_LENGTH;
          constexpr Flt SQUARE = 0.70710678f;
          std::vector<Flt> frames(2 * LENGTH);
          for (std::size_t i = 0; i < LENGTH; ++i) {
            const Dbl angle = 2.0 * Pi * static_cast<Dbl>(i) / static_cast<Dbl>(LENGTH);
            frames[i] = static_cast<Flt>(std::sin(angle));
            frames[LENGTH + i] = i < LENGTH / 2 ? SQUARE : -SQUARE;
          }
          return wavetableSet::create(frames.data(), frames.size(), LENGTH);
        }();
        return shapes;
      }

      // The entries of wavetableParams::list, one for each field of wavetableSettings. The
      // labels are in the order of the enums.
      std::vector<voiceParameters::entry> Entries(wavetableSettings& p) {
        const std::vector<std::string> warps{"none", "bend", "sync", "mirror"};
        const std::vector<std::string> routes{"filter", "direct"};
        const std::vector<std::string> models{"transistor", "diode", "sallen_key",
                                              "state_variable"};
        const std::vector<std::string> modes{"lowpass_24", "lowpass_12", "bandpass", "highpass",
                                             "notch"};
        const std::vector<std::string> shapes{"none", "saw",    "saw_reversed", "triangle",
                                              "sine", "square", "random"};
        std::vector<voiceParameters::entry> list;
        for (int i = 0; i < wavetableSettings::OSCILLATORS; ++i) {
          const std::string osc = "osc" + std::to_string(i + 1) + "_";
          list.emplace_back(osc + "position", p.oscPosition[i], 0.f, 1.f);
          list.emplace_back(osc + "env_to_position", p.oscEnvelope[i], -1.f, 1.f);
          list.emplace_back(osc + "lfo_to_position", p.oscLfo[i], -1.f, 1.f);
          list.emplace_back(osc + "pressure_to_position", p.oscPressure[i], -1.f, 1.f);
          list.emplace_back(osc + "warp", p.oscWarp[i], warps);
          list.emplace_back(osc + "warp_amount", p.oscAmount[i], 0.f, 1.f);
          list.emplace_back(osc + "coarse", p.oscCoarse[i], -48.f, 48.f, "semitones");
          list.emplace_back(osc + "fine", p.oscFine[i], -100.f, 100.f, "cents");
          list.emplace_back(osc + "level", p.oscLevel[i], 0.f, 1.f);
          list.emplace_back(osc + "route", p.oscRoute[i], routes);
          list.emplace_back(osc + "phase", p.oscPhase[i], 0.f, 1.f);
          list.emplace_back(osc + "phase_mode", p.oscRandom[i],
                            std::vector<std::string>{"fixed", "random"});
        }
        list.emplace_back("phase_modulation", p.phaseModulation, 0.f, 2.f, "cycles");
        list.emplace_back("ring_modulation", p.ringModulation, 0.f, 1.f);

        list.emplace_back("sub_shape", p.subShape, std::vector<std::string>{"sine", "square"});
        list.emplace_back("sub_octave", p.subOctave, std::vector<std::string>{"one", "two"});
        list.emplace_back("sub_level", p.subLevel, 0.f, 1.f);
        list.emplace_back("sub_route", p.subRoute, routes);
        list.emplace_back("noise_level", p.noiseLevel, 0.f, 1.f);
        list.emplace_back("noise_route", p.noiseRoute, routes);

        list.emplace_back("filter_model", p.filterModel, models);
        list.emplace_back("filter_mode", p.filterMode, modes);
        list.emplace_back("filter_drive", p.filterDrive, analogFilter::LOWEST_DRIVE,
                          analogFilter::HIGHEST_DRIVE, "dB");
        list.emplace_back("filter_cutoff", p.cutoff, analogFilter::LOWEST_CUTOFF,
                          analogFilter::HIGHEST_CUTOFF, "Hz");
        list.emplace_back("filter_resonance", p.resonance, 0.f, 1.f);
        list.emplace_back("filter_key_tracking", p.keyTracking, 0.f, 1.f);
        list.emplace_back("filter_env_amount", p.filterEnvelope, -8.f, 8.f, "octaves");
        list.emplace_back("filter_velocity_amount", p.filterVelocity, -8.f, 8.f, "octaves");

        list.emplace_back("amp_attack", p.ampAttack, 0.f, 20.f, "s");
        list.emplace_back("amp_decay", p.ampDecay, 0.f, 20.f, "s");
        list.emplace_back("amp_sustain", p.ampSustain, 0.f, 1.f);
        list.emplace_back("amp_release", p.ampRelease, 0.f, 20.f, "s");
        list.emplace_back("amp_velocity_amount", p.ampVelocity, 0.f, 1.f);

        list.emplace_back("env_attack", p.envAttack, 0.f, 20.f, "s");
        list.emplace_back("env_decay", p.envDecay, 0.f, 20.f, "s");
        list.emplace_back("env_sustain", p.envSustain, 0.f, 1.f);
        list.emplace_back("env_release", p.envRelease, 0.f, 20.f, "s");

        list.emplace_back("lfo_shape", p.lfoShape, shapes);
        list.emplace_back("lfo_rate", p.lfoRate, 0.f, 50.f, "Hz");
        list.emplace_back("lfo_to_pitch", p.lfoPitch, -24.f, 24.f, "semitones");
        list.emplace_back("lfo_to_cutoff", p.filterLfo, -8.f, 8.f, "octaves");

        list.emplace_back("gain", p.gain, 0.f, 1.f);
        return list;
      }

    } // namespace

    // ─── wavetableParams ──────────────────────────────────────────────────────────

    wavetableParams::wavetableParams() : list(Entries(*this)) {
      sets.fill(wavetableSet::builtIn(wavetableSet::SINE_TO_SAW));
    }

    wavetableParams::~wavetableParams() = default;

    bool wavetableParams::setWavetable(int oscillator, wavetableSet::pointer set) {
      if (oscillator < 0 || oscillator >= OSCILLATORS || set == nullptr) return false;
      const auto which = static_cast<std::size_t>(oscillator);
      const std::lock_guard<std::mutex> lock(loading);
      for (wavetableVoice* const voice : voices)
        voice->oscillators[which].set(set);
      sets[which] = std::move(set);
      return true;
    }

    bool wavetableParams::loadWavetable(int oscillator, const char* file, UInt length,
                                        std::string* error) {
      if (oscillator < 0 || oscillator >= OSCILLATORS) {
        if (error != nullptr) *error = "there is no such oscillator";
        return false;
      }
      return setWavetable(oscillator, wavetableSet::load(file, length, error));
    }

    bool wavetableParams::loadWavetable(int oscillator, const Flt* samples, std::size_t count,
                                        UInt length, std::string* error) {
      if (oscillator < 0 || oscillator >= OSCILLATORS) {
        if (error != nullptr) *error = "there is no such oscillator";
        return false;
      }
      return setWavetable(oscillator, wavetableSet::create(samples, count, length, error));
    }

    wavetableSet::pointer wavetableParams::wavetable(int oscillator) const {
      if (oscillator < 0 || oscillator >= OSCILLATORS) return nullptr;
      const std::lock_guard<std::mutex> lock(loading);
      return sets[static_cast<std::size_t>(oscillator)];
    }

    void wavetableParams::join(wavetableVoice& voice) {
      const std::lock_guard<std::mutex> lock(loading);
      voices.push_back(&voice);
      for (std::size_t i = 0; i < sets.size(); ++i)
        voice.oscillators[i].set(sets[i]);
    }

    void wavetableParams::leave(wavetableVoice& voice) {
      const std::lock_guard<std::mutex> lock(loading);
      voices.erase(std::remove(voices.begin(), voices.end(), &voice), voices.end());
    }

    // ─── wavetableVoice ───────────────────────────────────────────────────────────

    wavetableVoice::wavetableVoice(int outputChannels)
      : dspVoice(outputChannels),
        params(std::make_shared<wavetableParams>()),
        seed(DSP::detail::NewWhiteSeed()),
        sub(SubShapes()) {
      params->join(*this);
    }

    wavetableVoice::wavetableVoice(const wavetableVoice& other)
      : dspVoice(other),
        params(other.params),
        seed(DSP::detail::CloneSeed(other.seed, ++other.clones)),
        sub(SubShapes()) {
      params->join(*this);
    }

    wavetableVoice::~wavetableVoice() {
      params->leave(*this);
    }

    std::shared_ptr<voiceParameters> wavetableVoice::parameterList() const {
      return {params, &params->list};
    }

    dspVoice* wavetableVoice::clone() {
      return new wavetableVoice(*this);
    }

    bool wavetableVoice::line::Go(Flt target, bool atOnce) {
      from = atOnce ? target : last;
      step = (target - from) / static_cast<Flt>(BLOCK);
      last = target;
      return from != 0.f || target != 0.f;
    }

    void wavetableVoice::silence() {
      for (DSP::buffer& channel : samples)
        channel = 0.f;
    }

    // From rest: the note before can have been cut anywhere, and is not heard any more.
    void wavetableVoice::start() {
      ampEnvelope.reset();
      envelope.reset();
      for (std::size_t i = 0; i < OSCILLATORS; ++i) {
        const bool anywhere = Read(params->oscRandom[i]) != 0;
        oscillators[i].reset(anywhere ? static_cast<Flt>(0.5 + 0.5 * DSP::detail::NextWhite(random))
                                      : Read(params->oscPhase[i]));
      }
      sub.reset();
      std::fill(bypass.begin(), bypass.end(), 0.f);
    }

    // All sums of a setting and what moves it are here. The modulation matrix that is planned
    // for every voice type (issue #1592) can take their place.
    wavetableVoice::moved wavetableVoice::modulate() {
      const wavetableParams& p = *params;
      envelope.advance(static_cast<int>(BLOCK));
      const Flt contour = envelope.level(); // at the end of this block, as all values are

      const auto shape = static_cast<DSP::LFO_TYPE>(Read(p.lfoShape));
      const Flt rate = Read(p.lfoRate);
      Flt swing = 0.f; // -1 to 1
      if (shape != DSP::LFO_NONE && rate > 0.f)
        swing = lfo(shape, rate, BLOCK).getPtr()[BLOCK - 1] * 2.f - 1.f;

      const Flt velocity = getVelocity();
      moved now;
      for (std::size_t i = 0; i < OSCILLATORS; ++i)
        now.position[i] = Read(p.oscPosition[i]) + Read(p.oscEnvelope[i]) * contour +
                          Read(p.oscLfo[i]) * swing + Read(p.oscPressure[i]) * getAftertouch();
      now.semitones = getPitchBend() + Read(p.lfoPitch) * swing;
      const Flt key = (DSP::FreqToMidi(getNextFrequency()) - 60.f) / 12.f;
      now.cutoff =
          Read(p.cutoff) * std::exp2(Read(p.keyTracking) * key + Read(p.filterEnvelope) * contour +
                                     Read(p.filterLfo) * swing + Read(p.filterVelocity) * velocity);
      now.gain = Read(p.gain) * (1.f - Read(p.ampVelocity) * (1.f - velocity));
      return now;
    }

    // The pitch goes from where the last block ended, and with a glide along with the note.
    void wavetableVoice::tune(Flt target, bool newNote) {
      const Dbl start = static_cast<Dbl>(getFrequency()) * Octaves(newNote ? target : semitones);
      hertz = static_cast<Dbl>(getNextFrequency()) * Octaves(target);
      semitones = target;
      slides = start != hertz;
      if (!slides) return;
      const Dbl ratio = std::pow(hertz / start, 1.0 / static_cast<Dbl>(BLOCK));
      Dbl at = start;
      for (Dbl& value : slide) {
        value = at;
        at *= ratio;
      }
    }

    // Tunes `osc` to `factor` times the pitch. Returns the signal for that, or null when a
    // number is enough.
    DSP::buffer* wavetableVoice::pitch(wavetableOscillator& osc, Dbl factor) {
      osc.frequency(static_cast<Flt>(hertz * factor));
      if (!slides) return nullptr;
      Flt* out = scratch.getPtr();
      for (UInt i = 0; i < BLOCK; ++i)
        out[i] = static_cast<Flt>(slide[i] * factor);
      return &scratch;
    }

    DSP::buffer& wavetableVoice::play(std::size_t oscillator, Flt position, bool newNote,
                                      DSP::buffer* phase) {
      const wavetableParams& p = *params;
      wavetableOscillator& osc = oscillators[oscillator];
      const Int choice = Read(p.oscWarp[oscillator]);
      const auto warp = choice > wavetableOscillator::NONE && choice < wavetableOscillator::PHASE
                            ? static_cast<wavetableOscillator::WARP>(choice)
                            : wavetableOscillator::NONE;
      // To another warp without a click: the amount first goes to 0, in one block.
      if (newNote || osc.amount() == 0.f) osc.warp(warp);
      osc.amount(osc.warp() == warp ? Read(p.oscAmount[oscillator]) : 0.f);
      osc.position(position);
      const Flt tuning =
          std::round(Read(p.oscCoarse[oscillator])) + Read(p.oscFine[oscillator]) / 100.f;
      return osc(BLOCK, pitch(osc, Octaves(tuning)), nullptr, nullptr, phase);
    }

    void wavetableVoice::add(const source& from, const Flt* sound) {
      Flt* const filtered = mix.getPtr();
      Flt* const direct = bypass.data() + (bypass.size() - BLOCK);
      for (UInt i = 0; i < BLOCK; ++i) {
        filtered[i] += sound[i] * from.filtered.At(i);
        direct[i] += sound[i] * from.direct.At(i);
      }
    }

    // The sources, into the filter and past it.
    void wavetableVoice::render(const moved& now, bool newNote) {
      const wavetableParams& p = *params;
      const auto set = [this, newNote](std::size_t which, const aFlt& loudness, const aInt& route) {
        source& s = sources[which];
        const Flt target = Read(loudness);
        const bool past = Read(route) == WAVETABLE_DIRECT;
        const bool one = s.filtered.Go(past ? 0.f : target, newNote);
        const bool other = s.direct.Go(past ? target : 0.f, newNote);
        s.heard = one || other;
      };
      for (std::size_t i = 0; i < OSCILLATORS; ++i)
        set(i, p.oscLevel[i], p.oscRoute[i]);
      set(SUB, p.subLevel, p.subRoute);
      set(NOISE, p.noiseLevel, p.noiseRoute);
      const bool bends = phaseDepth.Go(Read(p.phaseModulation), newNote);
      const bool rings = ringDepth.Go(Read(p.ringModulation), newNote);

      tune(now.semitones, newNote);
      mix = 0.f;

      const Flt* second = nullptr;
      if (sources[1].heard || (sources[0].heard && (bends || rings))) {
        second = play(1, now.position[1], newNote).getPtr();
        add(sources[1], second);
      }
      if (sources[0].heard) {
        if (bends) {
          for (UInt i = 0; i < BLOCK; ++i)
            phaseInput.getPtr()[i] = second[i] * phaseDepth.At(i);
        }
        Flt* const first =
            play(0, now.position[0], newNote, bends ? &phaseInput : nullptr).getPtr();
        if (rings) {
          for (UInt i = 0; i < BLOCK; ++i)
            first[i] *= 1.f + ringDepth.At(i) * (second[i] - 1.f);
        }
        add(sources[0], first);
      }
      if (sources[SUB].heard) {
        sub.position(Read(p.subShape) != 0 ? 1.f : 0.f);
        const Flt below = Read(p.subOctave) != 0 ? 24.f : 12.f;
        const Flt tuning = std::round(Read(p.oscCoarse[0])) + Read(p.oscFine[0]) / 100.f - below;
        add(sources[SUB], sub(BLOCK, pitch(sub, Octaves(tuning))).getPtr());
      }
      if (sources[NOISE].heard) {
        for (UInt i = 0; i < BLOCK; ++i)
          scratch.getPtr()[i] = static_cast<Flt>(DSP::detail::NextWhite(random));
        add(sources[NOISE], scratch.getPtr());
      }
    }

    // Get ready to play through the filter that the patch asks for: at once for a new note,
    // or else with a fade.
    void wavetableVoice::chooseFilter(bool newNote) {
      if (newNote) fading = 0;
      if (fading > 0) return; // that one first
      const auto model = static_cast<analogFilter::MODEL>(
          std::clamp<Int>(Read(params->filterModel), 0, analogFilter::STATE_VARIABLE));
      auto mode = static_cast<analogFilter::MODE>(Read(params->filterMode));
      if (!analogFilter::Has(model, mode))
        mode = analogFilter::Has(model, analogFilter::LOWPASS_24) ? analogFilter::LOWPASS_24
                                                                  : analogFilter::LOWPASS_12;
      if (!newNote) {
        if (filters[active].model() == model && filters[active].mode() == mode) return;
        fading = FADE;
      }
      filters[newNote ? active : 1 - active].model(model).mode(mode).clear();
    }

    // Leaves the sound of the voice, without its level, in `mix`.
    void wavetableVoice::filter(const moved& now) {
      const std::size_t next = 1 - active;
      std::array<const Flt*, 2> filtered{};
      for (const std::size_t which : {active, next}) {
        if (which == next && fading == 0) break;
        filtered[which] = filters[which]
                              .cutoff(now.cutoff)
                              .resonance(Read(params->resonance))
                              .drive(Read(params->filterDrive))(mix)
                              .getPtr();
      }
      Flt* const out = mix.getPtr();
      if (fading == 0) {
        std::copy_n(filtered[active], BLOCK, out);
      } else {
        for (UInt i = 0; i < BLOCK; ++i) {
          --fading;
          const Flt old =
              std::min(1.f, static_cast<Flt>(fading) / static_cast<Flt>(FADE - FADE_WAITS));
          out[i] = old * filtered[active][i] + (1.f - old) * filtered[next][i];
        }
        if (fading == 0) active = next;
      }

      for (UInt i = 0; i < BLOCK; ++i)
        out[i] += bypass[i];
      std::copy(bypass.begin() + BLOCK, bypass.end(), bypass.begin());
      std::fill(bypass.end() - BLOCK, bypass.end(), 0.f);
    }

    void wavetableVoice::process(SOUND_STATUS& intent) {
      if (samples.empty()) return;
      const bool starts = intent == SS_WANTSTOPLAY || intent == SS_WANTSTORESTART;
      const bool stops = intent == SS_WANTSTOSTOP || intent == SS_WANTSTOPAUSE;
      const bool pauses = intent == SS_WANTSTOPAUSE;
      if (!starts && !stops && intent != SS_PLAYING && intent != SS_PLAYING_FULL_VOLUME) {
        silence();
        return;
      }
      if (stops && stage == RESTING) { // released before it began
        silence();
        intent = pauses ? SS_PAUSED : SS_STOPPED;
        return;
      }

      const wavetableParams& p = *params;
      const auto rate = static_cast<Flt>(SAMPLERATE);
      ampEnvelope.configure(Read(p.ampAttack), Read(p.ampDecay), Read(p.ampSustain),
                            Read(p.ampRelease), rate);
      envelope.configure(Read(p.envAttack), Read(p.envDecay), Read(p.envSustain),
                         Read(p.envRelease), rate);

      // The next note of a mono line goes on from what sounds.
      const bool newNote = starts && (intent == SS_WANTSTOPLAY || stage == RESTING);
      if (newNote) start();
      if (starts) {
        ampEnvelope.gateOn();
        envelope.gateOn();
        stage = PLAYING;
        intent = SS_PLAYING;
      } else if (stops && stage != RELEASED) {
        ampEnvelope.gateOff();
        envelope.gateOff();
        stage = RELEASED;
      }

      const moved now = modulate();
      render(now, newNote);
      chooseFilter(newNote);
      filter(now);

      level.Go(now.gain, newNote);
      const Flt* const in = mix.getPtr();
      Flt* const out = samples[0].getPtr();
      for (UInt i = 0; i < BLOCK; ++i)
        out[i] = in[i] * ampEnvelope.tick() * level.At(i);
      for (std::size_t channel = 1; channel < samples.size(); ++channel)
        samples[channel] = samples[0];

      if (stage == RELEASED && ampEnvelope.idle()) {
        intent = pauses ? SS_PAUSED : SS_STOPPED;
        stage = RESTING;
      }
    }

  } // namespace SYNTH
} // namespace YSE
