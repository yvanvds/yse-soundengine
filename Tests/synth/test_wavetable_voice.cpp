// Tests for SYNTH::wavetableVoice (YseEngine/synth/wavetableVoice.hpp), issue #1598: its
// settings by name, the pitch, each source alone, what the oscillators do to each other,
// what the envelopes, the LFO, the velocity and the pressure move, another wavetable while
// notes sound, the end of a note, and that the audio thread allocates nothing. The parts are
// tested in Tests/dsp/test_wavetable_oscillator.cpp and test_analog_filter.cpp. Without an
// engine; the C API is tested in test_c_api_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "dsp/filters/analogFilter.hpp"
#include "dsp/generators/wavetableOscillator.hpp"
#include "dsp/generators/wavetableSet.hpp"
#include "dsp/lfo.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "support/temp_root.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/voiceFactory.hpp"
#include "synth/voiceParameters.hpp"
#include "synth/wavetableVoice.hpp"
#include "utils/misc.hpp"

namespace {

  using namespace YSE::SYNTH;
  using TestHelpers::ScopedSampleRate;
  using YSE::SOUND_STATUS;
  using YSE::DSP::analogFilter;
  using YSE::DSP::buffer;
  using YSE::DSP::wavetableOscillator;
  using YSE::DSP::wavetableSet;

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr std::size_t LATE = 27; // samples that the filter delays

  double Hz(double note) {
    return 440.0 * std::pow(2.0, (note - 69.0) / 12.0);
  }

  // The first oscillator alone, a sine, through a filter that is open, at full level for as
  // long as the key is down.
  void Plain(wavetableParams& p) {
    p.oscPosition[0] = 0.f;
    p.oscLevel[0] = 1.f;
    p.cutoff = 20000.f;
    p.resonance = 0.f;
    p.keyTracking = 0.f;
    p.filterEnvelope = 0.f;
    p.ampAttack = 0.f;
    p.ampSustain = 1.f;
    p.ampRelease = 0.05f;
    p.ampVelocity = 0.f;
    p.gain = 1.f;
  }

  // One voice, played as the synth does.
  struct Voice {
    std::unique_ptr<dspVoice> voice;
    SOUND_STATUS intent = YSE::SS_STOPPED;
    std::vector<float> out;

    explicit Voice(wavetableVoice& prototype) : voice(prototype.clone()) {}
    void On(float note, float velocity = 1.f) {
      voice->frequency(note);
      voice->velocity(velocity);
      intent = YSE::SS_WANTSTOPLAY;
    }
    void Off() {
      intent = YSE::SS_WANTSTOSTOP;
    }
    void Blocks(int count) {
      for (int i = 0; i < count; ++i) {
        voice->process(intent);
        const float* samples = voice->samples[0].getPtr();
        out.insert(out.end(), samples, samples + N);
      }
    }
    void Render(double seconds) {
      Blocks(static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1);
    }
  };

  // A synth of these voices without an engine, played by hand.
  struct Keys {
    implementationObject impl{nullptr};
    std::vector<float> out;

    explicit Keys(wavetableVoice& voice, int voices = 4) {
      impl.addVoiceGroup(&voice, voices, 0, 0, 127);
      impl.setup();
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      impl.getOutputSource().process(intent);
    }
    static messageObject Message(MESSAGE id) {
      messageObject m;
      m.ID = id;
      return m;
    }
    void On(int note, float velocity = 1.f) {
      messageObject m = Message(NOTE_ON);
      m.noteOn = {1, note, velocity};
      impl.sendMessage(m);
    }
    void Off(int note) {
      messageObject m = Message(NOTE_OFF);
      m.noteOff = {1, note, 0.f};
      impl.sendMessage(m);
    }
    void Press(int note, float value) {
      messageObject m = Message(AFTERTOUCH);
      m.touch = {1, note, value};
      impl.sendMessage(m);
    }
    void Glide(float seconds) {
      messageObject m = Message(GLIDE);
      m.glide = {seconds, GLIDE_ALWAYS};
      impl.sendMessage(m);
    }
    // However many speakers the engine has: the panner keeps the power of a note.
    void Blocks(int count) {
      for (int i = 0; i < count; ++i) {
        SOUND_STATUS intent = YSE::SS_PLAYING;
        impl.getOutputSource().process(intent);
        std::vector<buffer>& bed = impl.getOutputSource().samples;
        for (UInt s = 0; s < N; ++s) {
          float power = 0.f;
          for (buffer& channel : bed)
            power += channel.getPtr()[s] * channel.getPtr()[s];
          out.push_back(std::copysign(std::sqrt(power), bed[0].getPtr()[s]));
        }
      }
    }
    void Render(double seconds) {
      Blocks(static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1);
    }
  };

  // What a held note of 0.1 s and then `seconds` sounds like, without the first 0.1 s.
  std::vector<float> Hold(wavetableVoice& prototype, float note, double seconds,
                          float velocity = 1.f) {
    Voice v(prototype);
    v.On(note, velocity);
    v.Render(0.1);
    v.out.clear();
    v.Render(seconds);
    return v.out;
  }

  // How far the tone near `hz` is off, in cents, in the `window` + 1024 samples from `from`:
  // by how far its phase moves in 1024 of them.
  double Cents(const std::vector<float>& x, std::size_t from, double hz,
               std::size_t window = 2048) {
    constexpr std::size_t APART = 1024;
    REQUIRE(from + window + APART <= x.size());
    const double cycles = hz / static_cast<double>(YSE::SAMPLERATE);
    const auto at = [&](std::size_t start) {
      return TestHelpers::toneSum(x.data() + start, window, cycles, TestHelpers::Window::HANN);
    };
    const std::complex<double> first = at(from);
    REQUIRE(std::abs(first) > 1.0);
    double moved = std::arg(at(from + APART) / first) / (2.0 * PI) - cycles * APART;
    moved -= std::nearbyint(moved);
    return 1200.0 * std::log2((cycles + moved / APART) / cycles);
  }

  // The amplitude of partial `number` of `hz` in the 0.05 s from `from` seconds.
  double Partial(const std::vector<float>& x, double from, double hz, int number) {
    const auto start = static_cast<std::size_t>(from * YSE::SAMPLERATE);
    const auto length = static_cast<std::size_t>(0.05 * YSE::SAMPLERATE);
    REQUIRE(start + length <= x.size());
    return TestHelpers::toneAmplitude(x.data() + start, length, number * hz / YSE::SAMPLERATE,
                                      TestHelpers::Window::HANN);
  }

  double Rms(const std::vector<float>& x, std::size_t from = 0) {
    double power = 0.0;
    for (std::size_t i = from; i < x.size(); ++i)
      power += static_cast<double>(x[i]) * x[i];
    return std::sqrt(power / static_cast<double>(x.size() - from));
  }

  double Difference(const std::vector<float>& a, const std::vector<float>& b) {
    REQUIRE(a.size() == b.size());
    double most = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i)
      most = std::max(most, std::fabs(static_cast<double>(a[i]) - b[i]));
    return most;
  }

  // The largest step from one sample to the next.
  double Step(const std::vector<float>& x) {
    double most = 0.0;
    for (std::size_t i = 1; i < x.size(); ++i)
      most = std::max(most, std::fabs(static_cast<double>(x[i]) - x[i - 1]));
    return most;
  }

  // A frame with only partial `number`.
  std::vector<float> Tone(int number) {
    std::vector<float> frame(2048);
    for (std::size_t i = 0; i < frame.size(); ++i)
      frame[i] = static_cast<float>(std::sin(2.0 * PI * number * static_cast<double>(i) / 2048.0));
    return frame;
  }

  // The fields by the name they should have.
  struct Field {
    std::string name;
    std::function<float()> read;
  };

  std::vector<Field> FieldsOf(const wavetableParams& p) {
    std::vector<Field> fields;
    const auto add = [&fields](const std::string& name, const auto& field) {
      fields.push_back({name, [&field] { return static_cast<float>(field.load()); }});
    };
    for (int i = 0; i < wavetableParams::OSCILLATORS; ++i) {
      const std::string osc = "osc" + std::to_string(i + 1) + "_";
      add(osc + "position", p.oscPosition[i]);
      add(osc + "env_to_position", p.oscEnvelope[i]);
      add(osc + "lfo_to_position", p.oscLfo[i]);
      add(osc + "pressure_to_position", p.oscPressure[i]);
      add(osc + "warp", p.oscWarp[i]);
      add(osc + "warp_amount", p.oscAmount[i]);
      add(osc + "coarse", p.oscCoarse[i]);
      add(osc + "fine", p.oscFine[i]);
      add(osc + "level", p.oscLevel[i]);
      add(osc + "route", p.oscRoute[i]);
      add(osc + "phase", p.oscPhase[i]);
      add(osc + "phase_mode", p.oscRandom[i]);
    }
    add("phase_modulation", p.phaseModulation);
    add("ring_modulation", p.ringModulation);
    add("sub_shape", p.subShape);
    add("sub_octave", p.subOctave);
    add("sub_level", p.subLevel);
    add("sub_route", p.subRoute);
    add("noise_level", p.noiseLevel);
    add("noise_route", p.noiseRoute);
    add("filter_model", p.filterModel);
    add("filter_mode", p.filterMode);
    add("filter_drive", p.filterDrive);
    add("filter_cutoff", p.cutoff);
    add("filter_resonance", p.resonance);
    add("filter_key_tracking", p.keyTracking);
    add("filter_env_amount", p.filterEnvelope);
    add("filter_velocity_amount", p.filterVelocity);
    add("amp_attack", p.ampAttack);
    add("amp_decay", p.ampDecay);
    add("amp_sustain", p.ampSustain);
    add("amp_release", p.ampRelease);
    add("amp_velocity_amount", p.ampVelocity);
    add("env_attack", p.envAttack);
    add("env_decay", p.envDecay);
    add("env_sustain", p.envSustain);
    add("env_release", p.envRelease);
    add("lfo_shape", p.lfoShape);
    add("lfo_rate", p.lfoRate);
    add("lfo_to_pitch", p.lfoPitch);
    add("lfo_to_cutoff", p.filterLfo);
    add("gain", p.gain);
    return fields;
  }

  // A patch in which every setting can be heard.
  void Everything(voiceParameters& list) {
    for (const std::string osc : {"osc1_", "osc2_"}) {
      list.set(osc + "position", 0.4f);
      list.set(osc + "env_to_position", 0.2f);
      list.set(osc + "lfo_to_position", 0.2f);
      list.set(osc + "pressure_to_position", 0.2f);
      list.set(osc + "warp", 1.f);
      list.set(osc + "warp_amount", 0.3f);
      list.set(osc + "level", 0.4f);
    }
    list.set("osc2_coarse", 7.f);
    list.set("phase_modulation", 0.2f);
    list.set("ring_modulation", 0.3f);
    list.set("sub_level", 0.3f);
    list.set("noise_level", 0.1f);
    list.set("filter_cutoff", 900.f);
    list.set("filter_velocity_amount", 1.f);
    list.set("amp_attack", 0.02f);
    list.set("amp_decay", 0.05f);
    list.set("amp_sustain", 0.6f);
    list.set("amp_velocity_amount", 0.5f);
    list.set("env_attack", 0.02f);
    list.set("env_decay", 0.05f);
    list.set("lfo_to_pitch", 0.5f);
    list.set("lfo_to_cutoff", 0.5f);
  }

} // namespace

TEST_SUITE("synth") {

  // ─── the settings ─────────────────────────────────────────────────────────────

  TEST_CASE("wavetable voice: every setting has an entry of its own (#1598)") {
    const auto made = createVoice(VOICE_WAVETABLE);
    auto* const voice = dynamic_cast<wavetableVoice*>(made.get());
    REQUIRE(voice != nullptr);
    const auto list = voice->parameterList();
    REQUIRE(list != nullptr);
    const std::vector<Field> fields = FieldsOf(voice->parameters());

    // Nothing but atomics of one size, so its size counts its fields. A new field without an
    // entry fails here. Give it one in Entries(), and a line in FieldsOf().
    static_assert(sizeof(aInt) == sizeof(aFlt), "the fields must have one size");
    CHECK(sizeof(wavetableSettings) / sizeof(aFlt) == static_cast<std::size_t>(list->size()));
    REQUIRE(static_cast<std::size_t>(list->size()) == fields.size());

    for (std::size_t i = 0; i < fields.size(); ++i) {
      CAPTURE(fields[i].name);
      const int index = list->find(fields[i].name);
      REQUIRE(index >= 0);
      const voiceParameter& info = *list->info(index);
      CHECK(info.defaultValue == fields[i].read());
      std::vector<float> before;
      before.reserve(fields.size());
      for (const Field& f : fields)
        before.push_back(f.read());
      const float target = fields[i].read() == info.maximum ? info.minimum : info.maximum;
      REQUIRE(list->set(index, target));
      for (std::size_t other = 0; other < fields.size(); ++other)
        CHECK(fields[other].read() == (other == i ? target : before[other]));
    }

    // The labels are as many as the choices have values.
    const auto labels = [&list](const char* name) {
      return list->info(list->find(name))->labels.size();
    };
    CHECK(labels("osc1_warp") == static_cast<std::size_t>(wavetableOscillator::PHASE));
    CHECK(labels("osc1_route") == static_cast<std::size_t>(WAVETABLE_ROUTE_COUNT_));
    CHECK(labels("filter_model") == static_cast<std::size_t>(analogFilter::STATE_VARIABLE + 1));
    CHECK(labels("filter_mode") == static_cast<std::size_t>(analogFilter::NOTCH + 1));
    CHECK(labels("lfo_shape") == static_cast<std::size_t>(YSE::DSP::LFO_COUNT_));
  }

  TEST_CASE("wavetable voice: every setting is heard (#1598)") {
    const ScopedSampleRate scoped(TestHelpers::rateOfRun());
    // A note of 0.2 s with a pressure of a half, and its release.
    const auto play = [](const std::string& name, float value) {
      YSE::RandomSeed(7); // the same noise and random phases each time
      wavetableVoice voice;
      Everything(*voice.parameterList());
      if (!name.empty()) REQUIRE(voice.parameterList()->set(name, value));
      Keys keys(voice, 1);
      keys.On(65, 0.6f);
      keys.Press(65, 0.5f);
      keys.Render(0.2);
      keys.Off(65);
      keys.Render(0.1);
      return keys.out;
    };
    const std::vector<float> before = play("", 0.f);
    REQUIRE(Rms(before) > 0.01);
    CHECK(Difference(before, play("", 0.f)) == 0.0);

    wavetableVoice voice;
    Everything(*voice.parameterList());
    const auto list = voice.parameterList();
    for (int i = 0; i < list->size(); ++i) {
      const voiceParameter& info = *list->info(i);
      CAPTURE(info.name);
      float now = 0.f;
      REQUIRE(list->get(i, now));
      float target = now == info.maximum ? info.minimum : info.maximum;
      if (info.name == "filter_mode") target = analogFilter::HIGHPASS; // this model has no notch
      if (info.name == "osc1_phase" || info.name == "osc2_phase") target = 0.4f; // 1 is 0
      const std::vector<float> after = play(info.name, target);
      CHECK(Difference(before, after) > 1e-3);
      CHECK(std::all_of(after.begin(), after.end(), [](float s) { return std::fabs(s) < 4.f; }));
    }
  }

  // ─── the pitch ────────────────────────────────────────────────────────────────

  TEST_CASE("wavetable voice: it is in tune over the keyboard, also tuned, bent and in a glide "
            "(#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      for (int note = 24; note <= 108; note += 7) {
        CAPTURE(note);
        const auto heard = Hold(voice, static_cast<float>(note), 0.25);
        CHECK(std::fabs(Cents(heard, 0, Hz(note), 8192)) < 1.0);
      }

      p.oscCoarse[0] = -12.f;
      p.oscFine[0] = 37.f;
      CHECK(std::fabs(Cents(Hold(voice, 72.f, 0.1), 0, Hz(60.37))) < 1.0);

      // The second oscillator has a tuning of its own, and the sub oscillator follows the
      // first.
      p.oscLevel[1] = 1.f;
      p.oscCoarse[1] = 7.f;
      p.oscFine[1] = -20.f;
      p.oscLevel[0] = 0.f;
      CHECK(std::fabs(Cents(Hold(voice, 72.f, 0.1), 0, Hz(78.8))) < 1.0);
      p.oscLevel[1] = 0.f;
      p.subLevel = 1.f;
      CHECK(std::fabs(Cents(Hold(voice, 84.f, 0.1), 0, Hz(60.37))) < 1.0);
      p.subOctave = 1;
      CHECK(std::fabs(Cents(Hold(voice, 84.f, 0.1), 0, Hz(48.37))) < 1.0);
      Plain(p);
      p.subLevel = 0.f;
      p.oscCoarse[0] = 0.f;
      p.oscFine[0] = 0.f;

      // The wheel is two semitones on a channel without a range.
      Voice bent(voice);
      bent.On(60.f);
      bent.Render(0.05);
      bent.voice->pitchWheel(0.75f);
      bent.Render(0.02);
      bent.out.clear();
      bent.Render(0.1);
      CHECK(std::fabs(Cents(bent.out, 0, Hz(61.5))) < 1.0);

      // Halfway a glide of a second over an octave, and at the end of it.
      Keys keys(voice, 1);
      keys.On(48);
      keys.Render(0.05);
      keys.Off(48);
      keys.Render(0.1);
      keys.Glide(1.f);
      keys.On(60);
      keys.out.clear();
      keys.Render(1.2);
      const std::size_t middle = rate / 2 + LATE;
      CHECK(std::fabs(Cents(keys.out, middle - 1536, Hz(54))) < 1.0);
      CHECK(std::fabs(Cents(keys.out, rate + rate / 20, Hz(60))) < 1.0);
    }
  }

  // ─── the sources ──────────────────────────────────────────────────────────────

  TEST_CASE("wavetable voice: without sources it is silent (#1598)") {
    wavetableVoice voice;
    wavetableParams& p = voice.parameters();
    p.oscLevel[0] = 0.f;
    p.resonance = 1.f;
    p.filterDrive = 48.f;
    p.phaseModulation = 1.f;
    p.ringModulation = 1.f;
    Voice v(voice);
    v.On(60.f);
    v.Render(0.3);
    CHECK(std::all_of(v.out.begin(), v.out.end(), [](float s) { return s == 0.f; }));
  }

  TEST_CASE("wavetable voice: one source alone is that oscillator through the filter (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      constexpr int BLOCKS = 40;
      const auto saws = wavetableSet::builtIn(wavetableSet::SINE_TO_SAW);
      const auto vowels = wavetableSet::builtIn(wavetableSet::VOWELS);

      // `osc` through the filter of the settings, or as much later without it.
      const auto expected = [](wavetableOscillator& osc, const wavetableParams& p, float level,
                               bool direct) {
        analogFilter filter(static_cast<analogFilter::MODEL>(p.filterModel.load()));
        filter.mode(static_cast<analogFilter::MODE>(p.filterMode.load()))
            .cutoff(p.cutoff)
            .resonance(p.resonance)
            .drive(p.filterDrive);
        std::vector<float> out(direct ? LATE : 0, 0.f);
        for (int b = 0; b < BLOCKS; ++b) {
          buffer& sound = osc();
          sound *= level;
          buffer& heard = direct ? sound : filter(sound);
          out.insert(out.end(), heard.getPtr(), heard.getPtr() + N);
        }
        out.resize(BLOCKS * N);
        return out;
      };
      const auto played = [](wavetableVoice& voice) {
        Voice v(voice);
        v.On(57.f);
        v.Blocks(BLOCKS);
        return v.out;
      };
      // The attack of a tenth of a millisecond is not compared.
      const auto check = [&](wavetableVoice& voice, wavetableOscillator& osc, float level,
                             bool direct) {
        std::vector<float> a = played(voice);
        std::vector<float> b = expected(osc, voice.parameters(), level, direct);
        a.erase(a.begin(), a.begin() + 8);
        b.erase(b.begin(), b.begin() + 8);
        CHECK(Rms(b) > 0.01);
        CHECK(Difference(a, b) < 1e-5);
      };

      for (const bool direct : {false, true}) {
        CAPTURE(direct);
        wavetableVoice voice;
        wavetableParams& p = voice.parameters();
        Plain(p);
        p.filterModel = analogFilter::DIODE_LADDER;
        p.cutoff = 900.f;
        p.resonance = 0.5f;
        p.filterDrive = 6.f;
        const Int route = direct ? WAVETABLE_DIRECT : WAVETABLE_FILTER;
        const float a3 = 220.f;
        {
          p.oscRoute[0] = route;
          p.oscLevel[0] = 0.6f;
          p.oscPosition[0] = 0.7f;
          p.oscWarp[0] = wavetableOscillator::BEND;
          p.oscAmount[0] = 0.4f;
          p.oscPhase[0] = 0.3f;
          wavetableOscillator osc(saws);
          osc.frequency(a3).position(0.7f).warp(wavetableOscillator::BEND).amount(0.4f);
          osc.reset(0.3f);
          check(voice, osc, 0.6f, direct);
          p.oscLevel[0] = 0.f;
        }
        {
          REQUIRE(p.setWavetable(1, vowels));
          p.oscRoute[1] = route;
          p.oscLevel[1] = 0.8f;
          p.oscPosition[1] = 0.25f;
          p.oscCoarse[1] = 12.f;
          wavetableOscillator osc(vowels);
          osc.frequency(2.f * a3).position(0.25f);
          check(voice, osc, 0.8f, direct);
          p.oscLevel[1] = 0.f;
        }
        {
          p.subRoute = route;
          p.subLevel = 0.5f;
          const std::vector<float> tone = Tone(1);
          wavetableOscillator osc(wavetableSet::create(tone.data(), tone.size()));
          osc.frequency(0.5f * a3);
          check(voice, osc, 0.5f, direct);
          // The square is as loud, and has odd partials.
          p.subRoute = WAVETABLE_DIRECT;
          const auto sine = Hold(voice, 57.f, 0.5);
          p.subShape = 1;
          const auto square = Hold(voice, 57.f, 0.5);
          CHECK(Rms(square) == doctest::Approx(Rms(sine)).epsilon(0.03));
          const double first = Partial(square, 0.1, 110.0, 1);
          CHECK(Partial(square, 0.1, 110.0, 3) == doctest::Approx(first / 3).epsilon(0.02));
          CHECK(Partial(square, 0.1, 110.0, 2) < 0.01 * first);
        }
      }

      // Noise, past the filter and through it.
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      p.oscLevel[0] = 0.f;
      p.noiseLevel = 0.5f;
      p.noiseRoute = WAVETABLE_DIRECT;
      p.cutoff = 300.f;
      CHECK(Rms(Hold(voice, 60.f, 0.5)) == doctest::Approx(0.5 / std::sqrt(3.0)).epsilon(0.03));
      p.noiseRoute = WAVETABLE_FILTER;
      CHECK(Rms(Hold(voice, 60.f, 0.5)) < 0.1);
    }
  }

  TEST_CASE("wavetable voice: the second oscillator modulates the phase of the first, or rings "
            "with it (#1598)") {
    const auto saws = wavetableSet::builtIn(wavetableSet::SINE_TO_SAW);
    constexpr int BLOCKS = 30;
    for (const bool ring : {false, true}) {
      CAPTURE(ring);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      p.oscRoute[0] = WAVETABLE_DIRECT;
      p.oscCoarse[1] = 7.f;
      (ring ? p.ringModulation : p.phaseModulation) = ring ? 1.f : 0.3f;
      Voice v(voice);
      v.On(57.f);
      v.Blocks(BLOCKS);

      wavetableOscillator first(saws);
      wavetableOscillator second(saws);
      first.frequency(220.f);
      second.frequency(static_cast<float>(220.0 * std::exp2(7.0 / 12.0)));
      std::vector<float> expected(LATE, 0.f);
      for (int b = 0; b < BLOCKS; ++b) {
        buffer other(second());
        if (!ring) other *= 0.3f;
        buffer& sound = first(N, nullptr, nullptr, nullptr, ring ? nullptr : &other);
        if (ring) sound *= other;
        expected.insert(expected.end(), sound.getPtr(), sound.getPtr() + N);
      }
      expected.resize(v.out.size());
      CHECK(Rms(expected) > 0.1);
      CHECK(Difference(v.out, expected) < 1e-4);
    }
  }

  TEST_CASE("wavetable voice: a note starts at its phase, or anywhere (#1598)") {
    YSE::RandomSeed(3);
    wavetableVoice voice;
    wavetableParams& p = voice.parameters();
    Plain(p);
    p.oscRoute[0] = WAVETABLE_DIRECT;
    const std::vector<float> sine = Tone(1);
    REQUIRE(p.loadWavetable(0, sine.data(), sine.size()));
    const auto first = [](Voice& v) {
      v.out.clear();
      v.On(45.f);
      v.Blocks(1);
      return v.out[LATE + 8]; // after the attack
    };
    Voice v(voice);
    const float fixed = first(v);
    CHECK(first(v) == fixed);
    p.oscPhase[0] = 0.25f;
    CHECK(first(v) > 0.99f);
    p.oscRandom[0] = 1;
    std::vector<float> values(40);
    for (float& value : values)
      value = first(v);
    CHECK(*std::max_element(values.begin(), values.end()) > 0.8f);
    CHECK(*std::min_element(values.begin(), values.end()) < -0.8f);
    // Another voice draws others.
    Voice w(voice);
    CHECK(first(w) != values[0]);
  }

  TEST_CASE("wavetable voice: each voice has noise of its own, which RandomSeed repeats (#1598)") {
    const auto play = [] {
      YSE::RandomSeed(11);
      wavetableVoice voice;
      Plain(voice.parameters());
      voice.parameters().oscLevel[0] = 0.f;
      voice.parameters().noiseLevel = 1.f;
      std::pair<std::vector<float>, std::vector<float>> both;
      both.first = Hold(voice, 60.f, 0.05);
      both.second = Hold(voice, 60.f, 0.05);
      return both;
    };
    const auto once = play();
    const auto again = play();
    CHECK(Difference(once.first, once.second) > 0.1);
    CHECK(Difference(once.first, again.first) == 0.0);
    CHECK(Difference(once.second, again.second) == 0.0);
  }

  // ─── what moves the settings ──────────────────────────────────────────────────

  TEST_CASE("wavetable voice: the amplitude envelope shapes the level (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      p.ampAttack = 0.2f;
      p.ampDecay = 0.2f;
      p.ampSustain = 0.4f;
      p.ampRelease = 0.4f;
      Voice v(voice);
      v.On(81.f);
      v.Render(0.6);
      const double off = static_cast<double>(v.out.size()) / rate;
      v.Off();
      v.Render(0.3);
      const double full = [&] {
        Plain(p);
        return Partial(Hold(voice, 81.f, 0.1), 0.0, Hz(81), 1);
      }();
      const auto level = [&](double at) { return Partial(v.out, at - 0.025, Hz(81), 1) / full; };
      CHECK(level(0.1) == doctest::Approx(0.5).epsilon(0.03));
      CHECK(level(0.3) == doctest::Approx(0.7).epsilon(0.03));
      CHECK(level(0.5) == doctest::Approx(0.4).epsilon(0.03));
      CHECK(level(off + 0.2) == doctest::Approx(0.2).epsilon(0.05));
    }
  }

  TEST_CASE("wavetable voice: the second envelope moves the position and the cutoff (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      const double hz = Hz(57);
      const auto shape = [](wavetableParams& p) {
        p.envAttack = 0.f;
        p.envDecay = 0.2f;
        p.envSustain = 0.f;
      };
      for (int o = 0; o < wavetableParams::OSCILLATORS; ++o) {
        CAPTURE(o);
        wavetableVoice voice;
        wavetableParams& p = voice.parameters();
        Plain(p);
        shape(p);
        p.oscLevel[0] = 0.f;
        p.oscLevel[o] = 1.f;
        p.oscEnvelope[o] = 1.f;
        Voice v(voice);
        v.On(57.f);
        v.Render(0.4);
        // From a saw to a sine.
        CHECK(Partial(v.out, 0.0, hz, 4) > 0.1);
        CHECK(Partial(v.out, 0.3, hz, 4) < 1e-3);
        CHECK(Partial(v.out, 0.3, hz, 1) > 0.5);
      }
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      shape(p);
      p.oscPosition[0] = 1.f;
      p.cutoff = 200.f;
      p.filterEnvelope = 6.f;
      Voice v(voice);
      v.On(57.f);
      v.Render(0.4);
      CHECK(Partial(v.out, 0.0, hz, 8) > 20.0 * Partial(v.out, 0.3, hz, 8));
    }
  }

  TEST_CASE("wavetable voice: the LFO moves the pitch, the cutoff and the position (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      const double hz = Hz(69);
      // The lowest and the highest of `measure` over a cycle of half a second.
      const auto range = [&](wavetableVoice& voice, const auto& measure) {
        voice.parameters().lfoRate = 2.f;
        Voice v(voice);
        v.On(69.f);
        v.Render(0.7);
        std::pair<double, double> ends(1e9, -1e9);
        for (int i = 2; i < 60; ++i) {
          const double value = measure(v.out, i * 0.01);
          ends.first = std::min(ends.first, value);
          ends.second = std::max(ends.second, value);
        }
        return ends;
      };
      const auto cents = [&](const std::vector<float>& x, double at) {
        return Cents(x, static_cast<std::size_t>(at * rate), hz);
      };
      {
        wavetableVoice voice;
        Plain(voice.parameters());
        voice.parameters().lfoPitch = 0.5f;
        const auto ends = range(voice, cents);
        CHECK(ends.first == doctest::Approx(-50.0).epsilon(0.05));
        CHECK(ends.second == doctest::Approx(50.0).epsilon(0.05));

        // An LFO that is off, or stands still, moves nothing.
        voice.parameters().lfoPitch = 12.f;
        voice.parameters().lfoRate = 0.f;
        CHECK(std::fabs(Cents(Hold(voice, 69.f, 0.1), 0, hz)) < 1.0);
        voice.parameters().lfoShape = YSE::DSP::LFO_NONE;
        const auto off = range(voice, cents);
        CHECK(off.second - off.first < 1.0);
      }
      {
        wavetableVoice voice;
        Plain(voice.parameters());
        voice.parameters().cutoff = 440.f;
        voice.parameters().filterLfo = 2.f;
        const auto ends = range(
            voice, [&](const std::vector<float>& x, double at) { return Partial(x, at, hz, 1); });
        CHECK(ends.second > 10.0 * ends.first);
      }
      for (int o = 0; o < wavetableParams::OSCILLATORS; ++o) {
        CAPTURE(o);
        wavetableVoice voice;
        wavetableParams& p = voice.parameters();
        Plain(p);
        p.oscLevel[0] = 0.f;
        p.oscLevel[o] = 1.f;
        p.oscPosition[o] = 0.5f;
        p.oscLfo[o] = 0.5f;
        const auto ends = range(
            voice, [&](const std::vector<float>& x, double at) { return Partial(x, at, hz, 8); });
        CHECK(ends.first < 0.01);
        CHECK(ends.second > 0.04);
      }
    }
  }

  TEST_CASE("wavetable voice: velocity moves the level and the cutoff, pressure the position "
            "(#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      const double hz = Hz(57);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      const auto partial = [&](float velocity, int number) {
        return Partial(Hold(voice, 57.f, 0.1, velocity), 0.0, hz, number);
      };
      const double full = partial(1.f, 1);
      CHECK(partial(0.25f, 1) == doctest::Approx(full).epsilon(0.001));
      p.ampVelocity = 1.f;
      CHECK(partial(0.25f, 1) == doctest::Approx(0.25 * full).epsilon(0.01));
      p.ampVelocity = 0.5f;
      CHECK(partial(0.25f, 1) == doctest::Approx(0.625 * full).epsilon(0.01));

      p.ampVelocity = 0.f;
      p.oscPosition[0] = 1.f;
      p.cutoff = 200.f;
      p.filterVelocity = 5.f;
      CHECK(partial(1.f, 8) > 10.0 * partial(0.25f, 8));

      Plain(p);
      p.filterVelocity = 0.f;
      p.oscPressure[0] = 1.f;
      Keys keys(voice, 1);
      keys.On(57);
      keys.Render(0.1);
      keys.out.clear();
      keys.Render(0.06);
      CHECK(Partial(keys.out, 0.0, hz, 4) < 1e-3);
      keys.Press(57, 1.f);
      keys.Render(0.02);
      keys.out.clear();
      keys.Render(0.06);
      CHECK(Partial(keys.out, 0.0, hz, 4) > 0.1);
    }
  }

  // ─── changes while a note sounds ──────────────────────────────────────────────

  TEST_CASE("wavetable voice: another wavetable while notes sound does not click (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      const std::vector<float> first = Tone(1);
      const std::vector<float> third = Tone(3);
      const double hz = Hz(45);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      REQUIRE(p.loadWavetable(0, first.data(), first.size()));
      Voice v(voice);
      Voice resting(voice);
      v.On(45.f);
      v.Render(0.1);
      v.out.clear();
      v.Render(0.1);
      const double before = Step(v.out);
      CHECK(Partial(v.out, 0.0, hz, 1) > 0.8);

      const std::weak_ptr<const wavetableSet> own = [&] {
        REQUIRE(p.loadWavetable(0, third.data(), third.size()));
        return std::weak_ptr<const wavetableSet>(p.wavetable(0));
      }();
      int allocated = 0;
      std::vector<float> across(v.out.end() - N, v.out.end());
      for (int b = 0; b < 40; ++b) {
        {
          const TestHelpers::ProbeScope probe;
          v.voice->process(v.intent);
          allocated += TestHelpers::g_alloc_count.load();
        }
        const float* samples = v.voice->samples[0].getPtr();
        across.insert(across.end(), samples, samples + N);
      }
      CHECK(allocated == 0);
      v.out.clear();
      v.Render(0.1);
      const double after = Step(v.out);
      CHECK(Partial(v.out, 0.0, hz, 3) > 0.8);
      CHECK(Partial(v.out, 0.0, hz, 1) < 0.01);
      CHECK(Step(across) < 1.1 * std::max(before, after));

      // A voice that rests has it at its next note, and so has a new one.
      Voice made(voice);
      for (Voice* other : {&resting, &made}) {
        other->On(45.f);
        other->Render(0.1);
        CHECK(Partial(other->out, 0.02, hz, 3) > 0.8);
        CHECK(Partial(other->out, 0.02, hz, 1) < 0.01);
      }

      // When all voices play yet another one, nothing holds it any more.
      const std::vector<float> fifth = Tone(5);
      for (int i = 0; i < 2; ++i) {
        REQUIRE(p.loadWavetable(0, fifth.data(), fifth.size()));
        for (Voice* each : {&v, &resting, &made})
          each->Render(0.05);
      }
      CHECK(p.setWavetable(0, wavetableSet::builtIn(wavetableSet::VOWELS)));
      CHECK(own.expired());
    }
  }

  TEST_CASE("wavetable voice: what is no wavetable leaves the old one (#1598)") {
    wavetableVoice voice;
    wavetableParams& p = voice.parameters();
    Plain(p);
    const std::vector<float> second = Tone(2);
    REQUIRE(p.loadWavetable(0, second.data(), second.size(), 1024)); // two frames
    const auto set = p.wavetable(0);
    CHECK(set->frames() == 2);
    Voice same(voice);
    same.On(57.f);
    same.Render(0.2);
    Voice v(voice);
    v.On(57.f);
    v.Blocks(5);

    std::string error;
    CHECK_FALSE(
        p.loadWavetable(0, (TestHelpers::tempRoot() / "no.wav").string().c_str(), 0, &error));
    CHECK_FALSE(error.empty());
    error.clear();
    CHECK_FALSE(p.loadWavetable(0, second.data(), 100, 200, &error));
    CHECK_FALSE(error.empty());
    for (const int none : {-1, wavetableParams::OSCILLATORS}) {
      error.clear();
      CHECK_FALSE(p.loadWavetable(none, second.data(), second.size(), 0, &error));
      CHECK_FALSE(error.empty());
      error.clear();
      CHECK_FALSE(p.loadWavetable(none, "no.wav", 0, &error));
      CHECK_FALSE(error.empty());
      CHECK_FALSE(p.setWavetable(none, set));
      CHECK(p.wavetable(none) == nullptr);
    }
    CHECK_FALSE(p.setWavetable(0, nullptr));
    CHECK(p.wavetable(0) == set);
    v.Blocks(static_cast<int>(same.out.size() / N) - 5);
    CHECK(Difference(v.out, same.out) == 0.0);
  }

  TEST_CASE("wavetable voice: wavetables from another thread while voices play and are made "
            "(#1598)") {
    wavetableVoice voice;
    Plain(voice.parameters());
    const auto patch = voice.patch();
    std::atomic<bool> stop{false};
    std::thread loader([&patch, &stop] {
      const std::vector<float> tones[] = {Tone(2), Tone(3)};
      for (int i = 0; !stop; ++i)
        patch->loadWavetable(i % 2, tones[i / 2 % 2].data(), 2048, 1024);
    });
    Voice v(voice);
    v.On(57.f);
    for (int i = 0; i < 60; ++i) {
      v.Blocks(5);
      Voice other(voice);
      other.On(60.f);
      other.Blocks(2);
    }
    stop = true;
    loader.join();
    CHECK(std::all_of(v.out.begin(), v.out.end(), [](float s) { return std::fabs(s) < 1.5f; }));
    CHECK(Rms(v.out) > 0.3);
  }

  TEST_CASE("wavetable voice: a choice that changes while a note sounds does not click (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      wavetableVoice voice;
      const auto list = voice.parameterList();
      wavetableParams& p = voice.parameters();
      const std::vector<std::string> choices{"osc1_route", "sub_shape",    "sub_route",
                                             "sub_octave", "filter_model", "filter_mode"};
      for (const std::string& name : choices) {
        const int index = list->find(name);
        const auto values = static_cast<int>(list->info(index)->labels.size());
        for (int value = 0; value < values; ++value) {
          CAPTURE(name);
          CAPTURE(value);
          // Low sines, so that a jump stands out. The square of the sub oscillator has jumps of
          // its own, so that is dull.
          Plain(p);
          p.oscLevel[0] = 0.5f;
          p.subLevel = 0.3f;
          p.cutoff = 400.f;
          for (const std::string& other : choices)
            list->set(other, 0.f);
          const auto after = value + 1 == values ? 0 : value + 1;
          list->set(index, static_cast<float>(value));
          Voice v(voice);
          v.On(45.f);
          v.Render(0.1);
          v.out.clear();
          v.Render(0.05);
          const double one = Step(v.out);
          list->set(index, static_cast<float>(after));
          std::vector<float> across(v.out.end() - 1, v.out.end());
          v.out.clear();
          v.Render(0.05);
          across.insert(across.end(), v.out.begin(), v.out.end());
          v.out.clear();
          v.Render(0.05);
          CHECK(Step(across) < 1.6 * std::max(one, Step(v.out)));
        }
      }
    }
  }

  TEST_CASE("wavetable voice: another warp while a note sounds does not click (#1598)") {
    // The amount goes to 0 and back around the change. So nothing is steeper than when only
    // the amount goes there, with the one warp and with the other.
    enum CHANGE { WARP, AMOUNT_DOWN, AMOUNT_UP };
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      const auto steepest = [&](CHANGE change, int from, int to) {
        double most = 0.0;
        for (int moment = 0; moment < 20; ++moment) { // at places in the wave that differ
          Plain(p);
          p.oscRoute[0] = WAVETABLE_DIRECT; // the filter would hide a jump
          p.oscWarp[0] = change == AMOUNT_UP ? to : from;
          p.oscAmount[0] = change == AMOUNT_UP ? 0.f : 0.8f;
          Voice v(voice);
          v.On(45.f);
          v.Blocks(40 + moment);
          v.out.clear();
          if (change == WARP)
            p.oscWarp[0] = to;
          else
            p.oscAmount[0] = change == AMOUNT_UP ? 0.8f : 0.f;
          v.Blocks(10);
          most = std::max(most, Step(v.out));
        }
        return most;
      };
      for (int from = 0; from < wavetableOscillator::PHASE; ++from) {
        for (int to = 0; to < wavetableOscillator::PHASE; ++to) {
          if (from == to) continue;
          CAPTURE(from);
          CAPTURE(to);
          const double alone =
              std::max(steepest(AMOUNT_DOWN, from, to), steepest(AMOUNT_UP, from, to));
          CHECK(steepest(WARP, from, to) < 1.1 * alone);
        }
      }
    }
  }

  // ─── the end of a note ────────────────────────────────────────────────────────

  TEST_CASE("wavetable voice: a note ends after its release (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      p.ampRelease = 0.1f;
      p.oscLevel[1] = 0.5f;
      p.resonance = 1.f; // the filter sings on by itself
      Voice v(voice);
      v.On(48.f);
      v.Render(0.3);
      CHECK(v.intent == YSE::SS_PLAYING);
      v.Off();
      v.Render(0.09);
      CHECK(v.intent == YSE::SS_WANTSTOSTOP);
      v.Render(0.01);
      CHECK(v.intent == YSE::SS_STOPPED);
      CHECK(std::fabs(v.out.back()) < 1e-3f);
      v.Blocks(1);
      CHECK(v.out.back() == 0.f);

      // A pause fades out too, and what never began is gone at once.
      v.On(48.f);
      v.Render(0.1);
      v.intent = YSE::SS_WANTSTOPAUSE;
      v.Render(0.11);
      CHECK(v.intent == YSE::SS_PAUSED);
      Voice early(voice);
      early.Off();
      early.Blocks(1);
      CHECK(early.intent == YSE::SS_STOPPED);

      // In a synth the voice is free then: the next note starts at once, and not after the
      // fade of a stolen one.
      p.resonance = 0.f;
      const auto second = [&voice](double wait) {
        Keys keys(voice, 1);
        keys.On(48);
        keys.Render(0.1);
        keys.Off(48);
        keys.Render(wait);
        keys.out.clear();
        keys.On(60);
        keys.Blocks(4);
        return keys.out;
      };
      const std::vector<float> later = second(0.5);
      CHECK(Rms(later) > 0.01);
      CHECK(Difference(second(0.11), later) < 1e-5);
      CHECK(Difference(second(0.05), later) > 0.01);
    }
  }

  TEST_CASE("wavetable voice: a stolen note and the next one do not click (#1598)") {
    for (const UInt rate : RATES) {
      CAPTURE(rate);
      const ScopedSampleRate scoped(rate);
      wavetableVoice voice;
      wavetableParams& p = voice.parameters();
      Plain(p);
      p.ampAttack = 0.01f;
      Keys keys(voice, 1);
      keys.On(45);
      keys.Render(0.1);
      keys.out.clear();
      keys.Render(0.05);
      const double steady = Step(keys.out);
      keys.On(50);
      keys.Render(0.1);
      CHECK(Step(keys.out) < 2.0 * steady);
      keys.out.clear();
      keys.Render(0.1);
      CHECK(std::fabs(Cents(keys.out, 0, Hz(50))) < 1.0);

      // A note after one that was cut anywhere is as the first.
      Voice first(voice);
      first.On(57.f);
      first.Blocks(20);
      Voice after(voice);
      after.On(70.f);
      after.Blocks(7);
      after.out.clear();
      after.On(57.f);
      after.Blocks(20);
      CHECK(Difference(first.out, after.out) == 0.0);
    }
  }

  TEST_CASE("wavetable voice: clones share the settings and play on their own (#1598)") {
    std::unique_ptr<dspVoice> a;
    std::unique_ptr<dspVoice> b;
    std::shared_ptr<wavetableParams> patch;
    {
      wavetableVoice prototype(2);
      patch = prototype.patch();
      a.reset(prototype.clone());
      b.reset(a->clone());
    }
    patch->gain = 0.5f;
    CHECK(a->parameterList().get() == &patch->list);
    CHECK(b->parameterList().get() == &patch->list);
    REQUIRE(a->samples.size() == 2);
    a->frequency(60.f);
    a->velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 20; ++i)
      a->process(intent);
    CHECK(TestHelpers::measureRms(a->samples[0]) > 0.05f);
    CHECK(TestHelpers::buffersNearlyEqual(a->samples[0], a->samples[1], 0.f));
    CHECK(b->samples[0].isSilent());
    // A wavetable reaches the voices that are left.
    a.reset();
    CHECK(patch->setWavetable(1, wavetableSet::builtIn(wavetableSet::VOWELS)));
    b.reset();
    CHECK(patch->setWavetable(1, wavetableSet::builtIn(wavetableSet::PULSE_WIDTH)));
  }

  TEST_CASE("wavetable voice: playing allocates nothing (#1598)") {
    wavetableVoice voice;
    const auto list = voice.parameterList();
    Everything(*list);
    Voice v(voice);
    int allocated = 0;
    const auto run = [&](int blocks) {
      const TestHelpers::ProbeScope probe;
      for (int i = 0; i < blocks; ++i)
        v.voice->process(v.intent);
      allocated += TestHelpers::g_alloc_count.load();
    };
    v.On(60.f, 0.7f);
    run(20);
    for (int model = 0; model < 4; ++model) {
      list->set("filter_model", static_cast<float>(model));
      list->set("filter_mode", static_cast<float>(model));
      list->set("osc1_warp", static_cast<float>(model));
      list->set("lfo_shape", static_cast<float>(3 + model));
      v.voice->pitchWheel(0.2f * static_cast<float>(model));
      run(10);
    }
    v.intent = YSE::SS_WANTSTORESTART;
    run(10);
    v.Off();
    run(200);
    CHECK(v.intent == YSE::SS_STOPPED);
    CHECK(allocated == 0);
  }

} // TEST_SUITE("synth")
