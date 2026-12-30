// Tests for SYNTH::matrixFmVoice (YseEngine/synth/matrixFmVoice.hpp), issue #1602: its
// settings by name, which all reach the operators, also while a note sounds; the pitch by key,
// bend and glide; the velocity, the end of a note, a mono line, and that the audio thread
// allocates nothing. The operators themselves are tested in Tests/dsp/test_fm_matrix.cpp.
// Without an engine; the C API is tested in test_c_api_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dsp/fm/fmMatrix.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "synth/matrixFmVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/voiceFactory.hpp"
#include "synth/voiceParameters.hpp"

namespace {

  using namespace YSE::SYNTH;
  using TestHelpers::ScopedSampleRate;
  using YSE::SOUND_STATUS;
  using YSE::DSP::fmMatrix;

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr int OPS = matrixFmSettings::OPERATORS;
  using signal = std::vector<float>;

  // One voice, played as the synth does.
  struct Voice {
    std::unique_ptr<dspVoice> voice;
    SOUND_STATUS intent = YSE::SS_STOPPED;
    signal out;

    explicit Voice(matrixFmVoice& prototype) : voice(prototype.clone()) {}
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
        const float* const samples = voice->samples[0].getPtr();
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
    signal out;

    explicit Keys(matrixFmVoice& voice, int voices = 4) {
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
    void Bend(float value) {
      messageObject m = Message(PITCH_WHEEL);
      m.wheel = {1, value};
      impl.sendMessage(m);
    }
    void Render(double seconds) {
      for (int i = static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1; i > 0; --i) {
        SOUND_STATUS intent = YSE::SS_PLAYING;
        impl.getOutputSource().process(intent);
        const float* const samples = impl.getOutputSource().samples[0].getPtr();
        out.insert(out.end(), samples, samples + N);
      }
    }
  };

  signal Last(const signal& x, double seconds) {
    return {x.end() - static_cast<std::ptrdiff_t>(seconds * YSE::SAMPLERATE), x.end()};
  }
  float Peak(const signal& x) {
    float peak = 0.f;
    for (const float value : x)
      peak = std::max(peak, std::fabs(value));
    return peak;
  }
  float Difference(const signal& a, const signal& b) {
    REQUIRE(a.size() == b.size());
    float most = 0.f;
    for (std::size_t i = 0; i < a.size(); ++i)
      most = std::max(most, std::fabs(a[i] - b[i]));
    return most;
  }
  // The largest bend in a signal: a click is a large one.
  double Bend(const signal& x) {
    double most = 0.0;
    for (std::size_t i = 2; i < x.size(); ++i)
      most = std::max(most, std::fabs(static_cast<double>(x[i]) - 2.0 * x[i - 1] + x[i - 2]));
    return most;
  }
  double Amplitude(const signal& x, double hertz) {
    return TestHelpers::toneAmplitude(x.data(), x.size(), hertz / YSE::SAMPLERATE,
                                      TestHelpers::Window::BLACKMAN_HARRIS);
  }
  double Hertz(double note) {
    return 440.0 * std::exp2((note - 69.0) / 12.0);
  }
  // Whether a sine is within a cent of this frequency: a cent beside it, 10 s have less.
  bool InTune(const signal& x, double hertz) {
    const double at = Amplitude(x, hertz);
    const double cent = std::exp2(1.0 / 1200.0);
    return at > Amplitude(x, hertz * cent) && at > Amplitude(x, hertz / cent);
  }

  // Every operator is heard, modulates and is modulated, so that each setting counts.
  void Busy(matrixFmParams& p) {
    p.quality = MATRIX_FM_1X;
    p.gain = 0.5f;
    for (int i = 0; i < OPS; ++i) {
      p.waveform[i] = i;
      p.ratio[i] = 0.5f + 0.75f * static_cast<float>(i);
      p.frequency[i] = 200.f + 111.f * static_cast<float>(i);
      p.tuning[i] = i % 2;
      p.fine[i] = 10.f * static_cast<float>(i);
      p.level[i] = 0.9f - 0.1f * static_cast<float>(i);
      p.velocity[i] = 0.3f + 0.1f * static_cast<float>(i);
      p.keyTracking[i] = -1.f - static_cast<float>(i);
      p.phase[i] = 0.1f * static_cast<float>(i);
      p.delay[i] = 0.001f * static_cast<float>(i);
      p.attack[i] = 0.002f + 0.001f * static_cast<float>(i);
      p.hold[i] = 0.003f + 0.001f * static_cast<float>(i);
      p.decay[i] = 0.05f + 0.01f * static_cast<float>(i);
      p.sustain[i] = 0.3f + 0.1f * static_cast<float>(i);
      p.release[i] = 0.05f + 0.01f * static_cast<float>(i);
      p.output[i] = 0.1f + 0.01f * static_cast<float>(i);
      for (int to = 0; to < OPS; ++to)
        p.modulation[i][to] = 0.1f * static_cast<float>(i + 1) + 0.02f * static_cast<float>(to);
    }
  }

  bool EndsWith(const std::string& name, const std::string& end) {
    return name.size() >= end.size() &&
           name.compare(name.size() - end.size(), end.size(), end) == 0;
  }

} // namespace

TEST_SUITE("synth") {

  TEST_CASE("matrixFmVoice: the list has every setting (#1602)") {
    CHECK(dynamic_cast<matrixFmVoice*>(createVoice(VOICE_MATRIX_FM).get()) != nullptr);
    matrixFmVoice voice;
    matrixFmParams& p = voice.parameters();
    const auto list = voice.parameterList();
    REQUIRE(list != nullptr);
    static_assert(sizeof(aFlt) == sizeof(aInt), "the count below");
    CHECK(static_cast<std::size_t>(list->size()) == sizeof(matrixFmSettings) / sizeof(aFlt));
    CHECK(list->info(list->find("op1_wave"))->labels.size() ==
          static_cast<std::size_t>(fmMatrix::WAVEFORM_COUNT_));
    CHECK(list->info(list->find("op1_tuning"))->labels.size() ==
          static_cast<std::size_t>(MATRIX_FM_TUNING_COUNT_));
    CHECK(list->info(list->find("quality"))->labels.size() ==
          static_cast<std::size_t>(MATRIX_FM_QUALITY_COUNT_));

    // The names count from 1 and the fields from 0; in the matrix it is from, to.
    CHECK(list->set("op3_ratio", 7.f));
    CHECK(p.ratio[2].load() == 7.f);
    CHECK(list->set("op6_level", 0.25f));
    CHECK(p.level[5].load() == 0.25f);
    CHECK(list->set("mod_2_to_1", 3.f));
    CHECK(p.modulation[1][0].load() == 3.f);
    CHECK(list->set("mod_4_to_4", 1.f));
    CHECK(p.modulation[3][3].load() == 1.f);
    CHECK(list->set("limit_index", 0.f));
    CHECK(p.limitIndex.load() == 0);
  }

  TEST_CASE("matrixFmVoice: every setting reaches the operators (#1602)") {
    const ScopedSampleRate rate(48000);
    matrixFmVoice prototype;
    matrixFmParams& p = prototype.parameters();
    Busy(p);
    Voice v(prototype);
    v.On(57.f, 0.6f);
    v.Render(0.3);

    // The same by hand.
    fmMatrix fm;
    fm.quality(1);
    for (UInt i = 0; i < fmMatrix::OPERATORS; ++i) {
      fmMatrix::settings op;
      op.waveform = static_cast<fmMatrix::WAVEFORM>(i);
      op.fixed = i % 2 == 1;
      op.ratio = p.ratio[i];
      op.frequency = p.frequency[i];
      op.fine = p.fine[i];
      op.level = p.level[i];
      op.velocity = p.velocity[i];
      op.keyTracking = p.keyTracking[i];
      op.phase = p.phase[i];
      op.delay = p.delay[i];
      op.attack = p.attack[i];
      op.hold = p.hold[i];
      op.decay = p.decay[i];
      op.sustain = p.sustain[i];
      op.release = p.release[i];
      fm.set(i, op).output(i, p.output[i]);
      for (UInt to = 0; to < fmMatrix::OPERATORS; ++to)
        fm.modulation(i, to, p.modulation[i][to]);
    }
    fm.start(v.voice->getFrequency(), 0.6f);
    signal wanted;
    while (wanted.size() < v.out.size()) {
      const float* const block = fm().getPtr();
      for (UInt i = 0; i < N; ++i)
        wanted.push_back(0.5f * block[i]);
    }
    CHECK(Peak(wanted) > 0.05f);
    CHECK(Difference(v.out, wanted) < 1e-6f);
  }

  TEST_CASE("matrixFmVoice: every parameter changes a note, most while it sounds (#1602)") {
    const ScopedSampleRate rate(TestHelpers::rateOfRun());
    matrixFmVoice still;
    Busy(still.parameters());
    for (int index = 0; index < still.parameterList()->size(); ++index) {
      const voiceParameter& info = *still.parameterList()->info(index);
      const std::string& name = info.name;
      CAPTURE(name);
      matrixFmVoice changed;
      matrixFmVoice same;
      for (matrixFmVoice* const voice : {&changed, &same}) {
        Busy(voice->parameters());
        // Those that count for one of the tunings only.
        if (EndsWith(name, "_ratio"))
          voice->parameterList()->set(name.substr(0, 4) + "tuning", MATRIX_FM_RATIO);
        if (EndsWith(name, "_frequency"))
          voice->parameterList()->set(name.substr(0, 4) + "tuning", MATRIX_FM_FIXED);
      }
      Voice a(changed);
      Voice b(same);
      for (Voice* const v : {&a, &b}) {
        v->On(90.f, 0.6f); // above C6, for limit_index
        v->Blocks(120);
      }
      REQUIRE(a.out == b.out);
      float value = 0.f;
      REQUIRE(changed.parameterList()->get(index, value));
      const float middle = 0.5f * (info.minimum + info.maximum);
      float target = value < middle ? info.maximum : info.minimum;
      if (EndsWith(name, "_phase")) target = value + 0.4f; // 1 is the same as 0
      REQUIRE(changed.parameterList()->set(index, target));
      a.Blocks(10);
      b.Blocks(10);
      const bool next = EndsWith(name, "_phase") || EndsWith(name, "_delay") ||
                        EndsWith(name, "_attack") || EndsWith(name, "_hold") ||
                        EndsWith(name, "_decay") || EndsWith(name, "_release");
      CHECK((Difference(a.out, b.out) > 1e-4f) == !next);
      // The parts of an envelope and the phase, in the next note or at the end of it.
      if (!EndsWith(name, "_release")) {
        a.On(90.f, 0.6f);
        b.On(90.f, 0.6f);
        a.Blocks(10);
        b.Blocks(10);
      }
      a.Off();
      b.Off();
      a.Blocks(10);
      b.Blocks(10);
      CHECK(Difference(a.out, b.out) > 1e-4f);
      CHECK(std::all_of(a.out.begin(), a.out.end(), [](float x) { return std::isfinite(x); }));
      CHECK(Peak(a.out) < 1.5f);
    }
  }

  TEST_CASE("matrixFmVoice: a ratio follows the key, the bend and a glide, a fixed frequency "
            "does not (#1602)") {
    for (const UInt engine : RATES) {
      CAPTURE(engine);
      const ScopedSampleRate rate(engine);
      matrixFmVoice prototype;
      matrixFmParams& p = prototype.parameters();
      p.ratio[0] = 3.f;
      p.output[0] = 0.4f;
      p.tuning[1] = MATRIX_FM_FIXED;
      p.frequency[1] = 777.f;
      p.output[1] = 0.4f;
      for (const float note : {40.f, 69.f, 84.f}) {
        CAPTURE(note);
        Voice v(prototype);
        v.On(note);
        v.Render(6.0);
        CHECK(InTune(Last(v.out, 5.5), 3.0 * Hertz(note)));
        CHECK(InTune(Last(v.out, 5.5), 777.0));
      }
      // Two semitones for a full turn of the wheel, and then the note moves.
      Keys keys(prototype);
      keys.On(60);
      keys.Bend(1.f);
      keys.Render(6.0);
      CHECK(InTune(Last(keys.out, 5.5), 3.0 * Hertz(62.0)));
      CHECK(InTune(Last(keys.out, 5.5), 777.0));
      Voice v(prototype);
      v.On(60.f);
      v.Render(0.2);
      v.voice->frequency(64.5f);
      v.Render(6.0);
      CHECK(InTune(Last(v.out, 5.5), 3.0 * Hertz(64.5)));
      CHECK(InTune(Last(v.out, 5.5), 777.0));
      CHECK(Bend(Last(v.out, 6.1)) < 1.1 * Bend(Last(v.out, 1.0)));
    }
  }

  TEST_CASE("matrixFmVoice: a parameter that moves during a note gives no click (#1602)") {
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const auto& [name, value] : std::vector<std::pair<std::string, float>>{
               {"op1_level", 0.1f},
               {"op2_level", 0.f},
               {"op1_ratio", 2.f},
               {"op2_ratio", 0.5f},
               {"mod_2_to_1", 5.f},
               {"mod_1_to_1", 0.7f},
               {"gain", 0.f},
           }) {
        CAPTURE(engine);
        CAPTURE(name);
        matrixFmVoice prototype;
        const auto list = prototype.parameterList();
        list->set("mod_2_to_1", 2.f);
        Voice v(prototype);
        v.On(45.f);
        v.Render(0.3);
        const double before = Bend(Last(v.out, 0.1));
        REQUIRE(list->set(name, value));
        v.Render(0.1);
        const double during = Bend(Last(v.out, 0.105));
        v.Render(0.1);
        // A jump of 0.01 would be a bend of 0.01.
        CHECK(during < 1.25 * std::max(before, Bend(Last(v.out, 0.05))) + 0.005);
      }
    }
  }

  TEST_CASE("matrixFmVoice: the velocity, the gain and the end of a note (#1602)") {
    const ScopedSampleRate rate(48000);
    matrixFmVoice prototype;
    matrixFmParams& p = prototype.parameters();
    p.release[0] = 0.1f;
    p.velocity[0] = 1.f;
    p.gain = 0.5f;
    Voice v(prototype);
    v.On(69.f, 0.5f);
    v.Render(0.3);
    CHECK(Peak(Last(v.out, 0.1)) == doctest::Approx(0.25).epsilon(0.02));
    p.gain = 1.f;
    v.Render(0.3);
    CHECK(Peak(Last(v.out, 0.1)) == doctest::Approx(0.5).epsilon(0.02));
    v.Off();
    v.Blocks(1);
    CHECK(v.intent == YSE::SS_WANTSTOSTOP);
    v.Render(0.2);
    CHECK(v.intent == YSE::SS_STOPPED);
    CHECK(Peak(Last(v.out, 0.02)) < 1e-4f);
    // One that was released before it began, and a pause.
    v.Off();
    v.Blocks(1);
    CHECK(v.intent == YSE::SS_STOPPED);
    v.On(69.f);
    v.Blocks(2);
    v.intent = YSE::SS_WANTSTOPAUSE;
    v.Render(0.2);
    CHECK(v.intent == YSE::SS_PAUSED);
    v.Blocks(1);
    CHECK(Peak(Last(v.out, 0.002)) == 0.f);

    // A new note starts from rest, whatever sounded.
    Voice other(prototype);
    other.On(50.f);
    other.Blocks(20);
    other.out.clear();
    Voice fresh(prototype);
    for (Voice* const voice : {&other, &fresh}) {
      voice->On(69.f);
      voice->Blocks(20);
    }
    CHECK(other.out == fresh.out);
  }

  TEST_CASE("matrixFmVoice: a note of a mono line takes over without a jump (#1602)") {
    const ScopedSampleRate rate(48000);
    matrixFmVoice prototype;
    prototype.parameters().modulation[1][0] = 2.f;
    prototype.parameters().attack[0] = 0.02f;
    Voice v(prototype);
    CHECK(v.voice->restarts());
    v.On(45.f);
    v.Render(0.3);
    v.On(52.f, 0.5f);
    v.intent = YSE::SS_WANTSTORESTART;
    v.Render(0.3);
    CHECK(v.intent == YSE::SS_PLAYING);
    const signal sound = Last(v.out, 0.55);
    CHECK(Bend(sound) < 1.25 * Bend(Last(v.out, 0.1)) + 0.005);
    CHECK(Peak(Last(v.out, 0.29)) > 0.3f);
  }

  TEST_CASE("matrixFmVoice: the audio thread allocates nothing (#1602)") {
    const ScopedSampleRate rate(48000);
    matrixFmVoice prototype(2);
    Busy(prototype.parameters());
    const auto list = prototype.parameterList();
    Keys keys(prototype);
    keys.out.reserve(200 * N);
    const auto probed = [&] {
      const TestHelpers::ProbeScope probe;
      keys.On(60);
      keys.On(64, 0.4f);
      keys.Bend(0.5f);
      keys.Render(0.05);
      list->set("quality", 2.f);
      list->set("op1_wave", 5.f);
      list->set("mod_2_to_1", 5.f);
      list->set("op2_ratio", 5.f);
      keys.Render(0.05);
      keys.Off(60);
      keys.Off(64);
      keys.Render(0.1);
      return TestHelpers::g_alloc_count.load();
    };
    CHECK(probed() == 0);
    CHECK(Peak(keys.out) > 0.01f);
  }

} // TEST_SUITE("synth")
