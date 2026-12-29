// MPE zones, bend ranges and the expression of each note in YSE::synth (issue #1591,
// docs/design/synth_core.md §5): synth::mpe and synth::pitchBendRange.
//
// These cases drive a SYNTH::implementationObject directly, block by block. A synth
// behind a sound is in test_c_api_synth.cpp, a MIDI file in test_midi_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "yse.hpp"
#include "dsp/fm/fmVoice.hpp"
#include "headers/constants.hpp"
#include "patcher/pHandle.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "support/timer_pacing.hpp"
#include "synth/modalVoice.hpp"
#include "synth/mpeZones.hpp"
#include "synth/patcherVoice.hpp"
#include "synth/positionHandler.hpp"
#include "synth/reedVoice.hpp"
#include "synth/samplerVoice.hpp"
#include "synth/sineVoice.hpp"
#include "synth/stringVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/vaVoice.hpp"
#include "synth/wavetableVoice.hpp"

namespace {

  using YSE::SOUND_STATUS;
  using namespace YSE::SYNTH;

  constexpr int kBlock = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
  constexpr double kPi = 3.14159265358979323846;

  double Hz(double note) {
    return 440. * std::pow(2., (note - 69.) / 12.);
  }

  // What one voice last heard of its note.
  struct Seen {
    bool sounds = false;
    bool released = false;
    int note = -1;
    int blocks = 0; // of this note
    Flt firstBend = 0.f; // in its first block
    Flt wheel = 0.f, bend = 0.f, pressure = 0.f, timbre = 0.f, velocity = 0.f;
    bool ranged = false;
    std::array<Flt, 128> cc{};
  };

  // Writes what it hears to its own place in a list. After its release it goes on for
  // a number of blocks.
  class seeingVoice final : public dspVoice {
  public:
    explicit seeingVoice(std::vector<std::unique_ptr<Seen>>* list, int tailBlocks = 0)
      : dspVoice(1), all(list), tail(tailBlocks) {}
    dspVoice* clone() override {
      auto* copy = new seeingVoice(*this);
      all->push_back(std::make_unique<Seen>());
      copy->mine = all->back().get();
      return copy;
    }
    void process(SOUND_STATUS& intent) override {
      Seen& s = *mine;
      const bool starts = intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART;
      if (starts) {
        intent = YSE::SS_PLAYING;
        left = tail;
        s.blocks = 0;
        s.firstBend = getPitchBend();
      }
      s.released = intent != YSE::SS_PLAYING;
      if (s.released && left-- <= 0) intent = YSE::SS_STOPPED;
      s.sounds = intent != YSE::SS_STOPPED;
      s.note = static_cast<int>(std::lround(69. + 12. * std::log2(getFrequency() / 440.)));
      ++s.blocks;
      s.wheel = getPitchWheel();
      s.bend = getPitchBend();
      s.pressure = getAftertouch();
      s.timbre = getTimbre();
      s.velocity = getVelocity();
      s.ranged = hasPitchBendRange();
      for (int i = 0; i < 128; ++i)
        s.cc[static_cast<std::size_t>(i)] = getController(i);
      samples[0] = s.sounds ? 0.1f : 0.f;
    }

  private:
    seeingVoice(const seeingVoice&) = default;
    std::vector<std::unique_ptr<Seen>>* all;
    Seen* mine = nullptr;
    int tail;
    int left = 0;
  };

  messageObject Message(MESSAGE id) {
    messageObject m;
    m.ID = id;
    return m;
  }

  // Voice groups without an engine, played by hand.
  struct Keys {
    implementationObject impl{nullptr};
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;

    Keys() = default;
    explicit Keys(dspVoice& voice, int voices = 8, int channel = 0) {
      Group(voice, voices, channel);
      Start();
    }
    void Group(dspVoice& voice, int voices, int channel) {
      impl.addVoiceGroup(&voice, voices, channel, 0, 127);
    }
    void Start() {
      impl.setup();
      Render(1);
    }
    void On(int channel, int note, float velocity = 1.f) {
      messageObject m = Message(NOTE_ON);
      m.noteOn = {channel, note, velocity};
      impl.sendMessage(m);
    }
    void Off(int channel, int note) {
      messageObject m = Message(NOTE_OFF);
      m.noteOff = {channel, note, 0.f};
      impl.sendMessage(m);
    }
    void AllOff(int channel) {
      messageObject m = Message(ALL_NOTES_OFF);
      m.allOff = {channel};
      impl.sendMessage(m);
    }
    void Pedal(MESSAGE which, int channel, bool down) {
      messageObject m = Message(which);
      m.pedal = {channel, down};
      impl.sendMessage(m);
    }
    void Wheel(int channel, float value) {
      messageObject m = Message(PITCH_WHEEL);
      m.wheel = {channel, value};
      impl.sendMessage(m);
    }
    void Pressure(int channel, float value, int note = -1) {
      messageObject m = Message(AFTERTOUCH);
      m.touch = {channel, note, value};
      impl.sendMessage(m);
    }
    void CC(int channel, int number, float value) {
      messageObject m = Message(CONTROLLER);
      m.cc = {channel, number, value};
      impl.sendMessage(m);
    }
    // A controller as a MIDI source sends it, 0 to 127.
    void Data(int channel, int number, int value) {
      CC(channel, number, static_cast<float>(value) / 127.f);
    }
    // A registered parameter with its data.
    void Parameter(int channel, int number, int value) {
      Data(channel, 101, 0);
      Data(channel, 100, number);
      Data(channel, 6, value);
    }
    void Mpe(int lower, int upper = 0) {
      messageObject m = Message(MPE);
      m.mpe = {lower, upper};
      impl.sendMessage(m);
    }
    void Range(int channel, float semitones) {
      messageObject m = Message(BEND_RANGE);
      m.bendRange = {channel, semitones};
      impl.sendMessage(m);
    }
    void Mono(MONO_MODE mode, NOTE_PRIORITY priority = PRIORITY_LAST) {
      messageObject m = Message(MONO);
      m.mono = {mode, priority};
      impl.sendMessage(m);
    }
    void Glide(float seconds) {
      messageObject m = Message(GLIDE);
      m.glide = {seconds, GLIDE_ALWAYS};
      impl.sendMessage(m);
    }
    void Render(int blocks) {
      for (int i = 0; i < blocks; ++i)
        impl.getOutputSource().process(intent);
    }
    std::vector<float> Hear(int blocks) {
      std::vector<float> heard;
      for (int i = 0; i < blocks; ++i) {
        impl.getOutputSource().process(intent);
        const float* p = impl.getOutputSource().samples[0].getPtr();
        heard.insert(heard.end(), p, p + kBlock);
      }
      return heard;
    }
  };

  // A synth whose voices tell what they hear.
  struct Listeners {
    std::vector<std::unique_ptr<Seen>> all;
    seeingVoice voice;
    Keys keys;

    explicit Listeners(int voices = 8, int tail = 0, std::initializer_list<int> channels = {0})
      : voice(&all, tail) {
      for (const int channel : channels)
        keys.Group(voice, voices, channel);
      keys.Start();
    }
    // The voice that sounds a note. Fails the test when there is none, or more.
    const Seen& Of(int note) const {
      static const Seen none;
      const Seen* found = nullptr;
      for (const auto& s : all) {
        if (!s->sounds || s->note != note) continue;
        CHECK_MESSAGE(found == nullptr, "two voices sound note ", note);
        found = s.get();
      }
      CHECK_MESSAGE(found != nullptr, "nothing sounds note ", note);
      return found != nullptr ? *found : none;
    }
    int Sounding() const {
      return static_cast<int>(
          std::count_if(all.begin(), all.end(), [](const auto& s) { return s->sounds; }));
    }
    // Those whose release has not begun.
    int Held() const {
      return static_cast<int>(std::count_if(
          all.begin(), all.end(), [](const auto& s) { return s->sounds && !s->released; }));
    }
  };

  int BlocksFor(double seconds) {
    return static_cast<int>(std::ceil(seconds * YSE::SAMPLERATE / kBlock));
  }

  // The strength of one frequency, over a Hann window.
  double Strength(const std::vector<float>& samples, double hz) {
    return std::abs(TestHelpers::toneSum(samples.data(), samples.size(), hz / YSE::SAMPLERATE,
                                         TestHelpers::Window::HANN)) /
           static_cast<double>(samples.size());
  }

  // The pitch of the tone within a semitone of `note`, among others: a note number with
  // a fraction, or 0 when there is no tone.
  double PitchNear(const std::vector<float>& samples, double note) {
    double best = 0., strongest = 1e-4;
    for (int i = -20; i <= 20; ++i) {
      const double at = note + 0.05 * i;
      const double strength = Strength(samples, Hz(at));
      if (strength > strongest) {
        strongest = strength;
        best = at;
      }
    }
    if (best == 0.) return 0.;
    double low = best - 0.05, high = best + 0.05;
    while (high - low > 0.0005) {
      const double a = low + (high - low) / 3., b = high - (high - low) / 3.;
      if (Strength(samples, Hz(a)) < Strength(samples, Hz(b)))
        low = a;
      else
        high = b;
    }
    return (low + high) / 2.;
  }

  // A resident sample of a sine with one region over all keys. It is at its own pitch
  // for key 60, and bends three semitones up and five down.
  std::shared_ptr<samplerInstrument> SineInstrument() {
    auto inst = std::make_shared<samplerInstrument>();
    residentSample rs;
    YSE::DSP::fileBuffer b;
    const long frames = 200000;
    b.resize(static_cast<UInt>(frames));
    const double step = 2. * kPi * Hz(60.) / YSE::SAMPLERATE;
    for (long i = 0; i < frames; ++i)
      b.getPtr()[i] = static_cast<float>(0.5 * std::sin(static_cast<double>(i) * step));
    rs.frames = frames;
    rs.loaded = true;
    rs.channels.push_back(b);
    inst->samples.push_back(std::move(rs));
    YSE::DSP::sfzRegion r;
    r.sampleIndex = 0;
    r.egRelease = 0.02f;
    r.bendUp = 300.f;
    r.bendDown = -500.f;
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    return inst;
  }

  // Follows the bend of the synth: outlet 6 of .voice, added to the pitch.
  void BuildPatch(YSE::patcher& patch) {
    YSE::pHandle* note = patch.CreateObject(".voice");
    YSE::pHandle* key = patch.CreateObject("~sig");
    YSE::pHandle* bend = patch.CreateObject("~sig");
    YSE::pHandle* pitch = patch.CreateObject("~+");
    YSE::pHandle* mtof = patch.CreateObject("~mtof");
    YSE::pHandle* sine = patch.CreateObject("~sine");
    YSE::pHandle* env = patch.CreateObject("~adsr", "2 10 1 20 1");
    YSE::pHandle* level = patch.CreateObject("~*");
    patch.Connect(note, 0, key, 0);
    patch.Connect(note, 6, bend, 0);
    patch.Connect(key, 0, pitch, 0);
    patch.Connect(bend, 0, pitch, 1);
    patch.Connect(pitch, 0, mtof, 0);
    patch.Connect(mtof, 0, sine, 0);
    patch.Connect(note, 2, env, 0);
    patch.Connect(sine, 0, level, 0);
    patch.Connect(env, 0, level, 1);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patch.Connect(env, 0, patch.CreateObject("~thispoly"), 0);
  }

  // A voice type, playing a sine, and what a full turn of the wheel is for it.
  struct Type {
    std::string name;
    dspVoice* voice;
    double up;
    double down;
  };

  // Runs `test` for the voice types of the issue at both rates.
  void ForEachVoice(const std::function<void(const Type&)>& test) {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      {
        sineVoice voice;
        voice.attack(0.002f).decay(0.01f).sustain(1.f).release(0.02f);
        test({"sine", &voice, 2., -2.});
      }
      {
        vaVoice voice;
        vaParams& p = voice.parameters();
        p.oscWave[0] = VA_SINE;
        for (int i = 1; i < vaParams::kNumOsc; i++)
          p.oscLevel[i] = 0.f;
        p.cutoff = 18000.f;
        p.filterEnvAmount = 0.f;
        p.ampAttack = 0.002f;
        p.ampSustain = 1.f;
        test({"va", &voice, 2., -2.});
      }
      {
        wavetableVoice voice;
        wavetableParams& p = voice.parameters();
        p.oscPosition[0] = 0.f; // a sine
        p.cutoff = 18000.f;
        p.filterEnvelope = 0.f;
        p.ampAttack = 0.002f;
        p.ampSustain = 1.f;
        test({"wavetable", &voice, 2., -2.});
      }
      {
        fmVoice voice;
        test({"fm", &voice, 3., -3.});
      }
      {
        samplerVoice voice;
        voice.setInstrument(SineInstrument());
        test({"sampler", &voice, 3., -5.});
      }
      {
        YSE::patcher patch;
        patch.create(1);
        BuildPatch(patch);
        patcherVoice voice(patch);
        test({"patch", &voice, 2., -2.});
      }
    }
  }

  // Cents that a tone is off.
  double Off(const std::vector<float>& heard, double note) {
    const double pitch = PitchNear(heard, note);
    return pitch == 0. ? 1e6 : 100. * (pitch - note);
  }

} // namespace

TEST_SUITE("synth") {

  // ─── the zones ────────────────────────────────────────────────────────────

  TEST_CASE("synth MPE: which channels a zone has (#1591)") {
    mpeZones zones;
    for (int c = 0; c <= 17; ++c)
      CHECK(zones.masterOf(c) == 0);

    zones.configure(1, 15);
    for (int c = 1; c <= 16; ++c)
      CHECK(zones.masterOf(c) == 1);
    CHECK(zones.masterOf(0) == 0);
    CHECK(zones.masterOf(17) == 0);
    CHECK(zones.isMaster(1));
    CHECK_FALSE(zones.isMember(1));
    CHECK(zones.isMember(16));

    // The newest goes first, also when that ends the other.
    zones.configure(16, 3);
    CHECK(zones.masterOf(12) == 1); // 1 to 12
    CHECK(zones.masterOf(13) == 16);
    CHECK(zones.masterOf(16) == 16);
    zones.configure(16, 14);
    CHECK(zones.masterOf(1) == 0);
    CHECK(zones.masterOf(2) == 16);
    zones.configure(16, 99);
    CHECK(zones.masterOf(1) == 16);
    zones.configure(16, -1);
    for (int c = 1; c <= 16; ++c)
      CHECK(zones.masterOf(c) == 0);

    zones.configure(1, 4);
    CHECK(zones.reaches(1, 5));
    CHECK_FALSE(zones.reaches(1, 6));
    CHECK_FALSE(zones.reaches(2, 1));
    CHECK_FALSE(zones.reaches(2, 3));
    CHECK(zones.reaches(9, 9));
  }

  // ─── the pitch ────────────────────────────────────────────────────────────

  TEST_CASE("synth MPE: two notes bend apart, and the master moves both (#1591)") {
    ForEachVoice([](const Type& type) {
      CAPTURE(type.name);
      Keys keys(*type.voice);
      keys.Mpe(15);
      keys.On(2, 50, 0.8f);
      keys.On(3, 74, 0.8f);
      keys.Render(BlocksFor(0.05));
      const auto both = [&](double low, double high) {
        keys.Render(BlocksFor(0.03));
        const std::vector<float> heard = keys.Hear(BlocksFor(0.25));
        CHECK(std::fabs(Off(heard, low)) < 2.);
        CHECK(std::fabs(Off(heard, high)) < 2.);
      };
      both(50., 74.);
      keys.Wheel(2, 7.f / 48.f);
      both(57., 74.);
      keys.Wheel(3, -5.f / 48.f);
      both(57., 69.);
      keys.Wheel(1, 0.75f); // of two semitones
      both(58.5, 70.5);
      keys.Wheel(1, 0.f);
      keys.Range(2, 24.f); // of all members
      both(53.5, 71.5);
    });
  }

  TEST_CASE("synth MPE: a note on a bent channel is bent in its first block (#1591)") {
    ForEachVoice([](const Type& type) {
      CAPTURE(type.name);
      const auto firstBlock = [&](int note, float wheel) {
        Keys keys(*type.voice);
        keys.Mpe(15);
        keys.Wheel(4, wheel);
        keys.On(4, note);
        return keys.Hear(1);
      };
      // The same pitch as a key, and as a bend of an octave up to it. What the voice
      // does besides pitch, such as the level of its key, may differ.
      const std::vector<float> key = firstBlock(98, 0.f);
      const std::vector<float> bent = firstBlock(86, 0.25f);
      const std::vector<float> unbent = firstBlock(86, 0.f);
      const auto alike = [&](const std::vector<float>& other) {
        double a = 0., b = 0., ab = 0.;
        for (std::size_t i = 0; i < key.size(); ++i) {
          a += key[i] * key[i];
          b += other[i] * other[i];
          ab += key[i] * other[i];
        }
        REQUIRE(a > 0.);
        REQUIRE(b > 0.);
        return ab / std::sqrt(a * b);
      };
      CHECK(alike(bent) > 0.99);
      CHECK(alike(unbent) < 0.6);
    });
  }

  TEST_CASE("synth MPE: the string and the modal voice bend by the same (#1591)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      stringVoice string;
      modalVoice modal;
      for (dspVoice* voice : std::initializer_list<dspVoice*>{&string, &modal}) {
        CAPTURE(voice == &string);
        const auto pitch = [&](int note, float wheel, double near) {
          Keys keys(*voice);
          keys.Mpe(15);
          keys.Wheel(2, wheel);
          keys.On(2, note);
          return PitchNear(keys.Hear(BlocksFor(0.4)), near);
        };
        const double key = pitch(64, 0.f, 64.);
        REQUIRE(key > 0.);
        CHECK(std::fabs(pitch(57, 7.f / 48.f, 64.) - key) < 0.05);
      }
    }
  }

  TEST_CASE("synth MPE: the VA voice is in tune with each wave and filter (#1593)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      vaVoice voice;
      vaParams& p = voice.parameters();
      p.cutoff = 5000.f;
      p.filterEnvAmount = 0.f;
      p.ampAttack = 0.002f;
      p.ampSustain = 1.f;
      for (int filter = 0; filter < VA_FILTER_COUNT_; ++filter) {
        for (const VA_WAVEFORM wave : {VA_SAW, VA_PULSE, VA_TRIANGLE}) {
          CAPTURE(filter);
          CAPTURE(wave);
          p.filterModel = filter;
          p.oscWave[0] = wave;
          Keys keys(voice);
          keys.Mpe(15);
          keys.On(2, 50);
          keys.On(3, 74);
          keys.Wheel(2, 7.f / 48.f);
          keys.Wheel(3, -4.f / 48.f);
          keys.Wheel(1, 0.75f); // of two semitones
          keys.Render(BlocksFor(0.05));
          const std::vector<float> heard = keys.Hear(BlocksFor(0.25));
          CHECK(std::fabs(Off(heard, 58.5)) < 2.);
          CHECK(std::fabs(Off(heard, 71.5)) < 2.);
        }
      }
    }
  }

  TEST_CASE("synth MPE: each note of the reed voice has its own bend and breath (#1596)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      reedVoice voice;
      voice.parameters().breathSource = REED_PRESSURE;
      voice.parameters().noise = 0.f;
      const auto start = [](Keys& keys, int low, int high) {
        keys.Mpe(15);
        keys.On(2, low);
        keys.On(3, high);
        keys.Pressure(2, 0.7f);
        keys.Pressure(3, 0.7f);
        keys.Render(BlocksFor(0.3));
        return keys.Hear(BlocksFor(0.4));
      };
      // A bent note is as much in tune as the key of that pitch: a clarinet is not in
      // tune to the cent.
      Keys keys(voice);
      start(keys, 50, 73);
      keys.Wheel(2, 7.f / 48.f);
      keys.Wheel(3, -4.f / 48.f);
      keys.Wheel(1, 0.5f); // of two semitones
      keys.Render(BlocksFor(0.3));
      const std::vector<float> bent = keys.Hear(BlocksFor(0.4));
      Keys unbent(voice);
      const std::vector<float> plain = start(unbent, 58, 70);
      for (const double note : {58., 70.}) {
        CAPTURE(note);
        const double key = PitchNear(plain, note);
        REQUIRE(key > 0.);
        CHECK(std::fabs(PitchNear(bent, note) - key) < 0.02);
      }

      // Without pressure a note is silent, and the other one plays on.
      const double before = Strength(bent, Hz(70.));
      keys.Pressure(2, 0.f);
      keys.Render(BlocksFor(0.5));
      const std::vector<float> one = keys.Hear(BlocksFor(0.4));
      CHECK(Strength(one, Hz(58.)) < 0.01 * Strength(bent, Hz(58.)));
      CHECK(Strength(one, Hz(70.)) == doctest::Approx(before).epsilon(0.1));
    }
  }

  TEST_CASE("synth bend: without a range each voice type keeps its own (#1591)") {
    ForEachVoice([](const Type& type) {
      CAPTURE(type.name);
      for (const int channel : {1, 5}) {
        Keys keys(*type.voice);
        // With the zones off, or gone again, a channel is as it was.
        if (channel == 5) {
          keys.Mpe(8, 2);
          keys.Mpe(0);
        }
        keys.On(channel, 60);
        keys.Wheel(channel, 1.f);
        keys.Render(BlocksFor(0.05));
        CHECK(std::fabs(Off(keys.Hear(BlocksFor(0.25)), 60. + type.up)) < 2.);
        keys.Wheel(channel, -0.5f);
        keys.Render(BlocksFor(0.03));
        CHECK(std::fabs(Off(keys.Hear(BlocksFor(0.25)), 60. + type.down / 2.)) < 2.);

        keys.Range(channel, 12.f);
        keys.Render(BlocksFor(0.03));
        CHECK(std::fabs(Off(keys.Hear(BlocksFor(0.25)), 54.)) < 2.);
      }
    });
  }

  TEST_CASE("synth bend: a voice tells the bend, with a range or without (#1591)") {
    Listeners synth;
    synth.keys.Wheel(3, 0.5f);
    synth.keys.On(3, 60);
    synth.keys.Render(1);
    CHECK_FALSE(synth.Of(60).ranged);
    CHECK(synth.Of(60).bend == 1.f); // the default of getPitchBend()

    synth.keys.Range(3, 12.f);
    synth.keys.On(4, 64);
    synth.keys.Render(1);
    CHECK(synth.Of(60).ranged);
    CHECK(synth.Of(60).bend == 6.f);
    CHECK(synth.Of(60).wheel == 0.5f);
    CHECK_FALSE(synth.Of(64).ranged); // another channel

    synth.keys.Range(3, 1000.f);
    synth.keys.Render(1);
    CHECK(synth.Of(60).bend == 48.f); // half of 96
    for (const float none : {-3.f, NAN}) {
      synth.keys.Range(3, 5.f);
      synth.keys.Range(3, none);
      synth.keys.Render(1);
      CHECK(synth.Of(60).bend == 0.f);
    }
  }

  // ─── notes ────────────────────────────────────────────────────────────────

  TEST_CASE("synth MPE: one key on two channels is two notes (#1591)") {
    Listeners synth;
    Keys& keys = synth.keys;
    keys.Mpe(15);
    keys.Wheel(2, 0.25f);
    keys.Wheel(3, -0.25f);
    keys.On(2, 60);
    keys.On(3, 60);
    keys.Render(1);
    CHECK(synth.Held() == 2);
    float sum = 0.f, most = 0.f;
    for (const auto& s : synth.all) {
      if (!s->sounds) continue;
      sum += s->bend;
      most = std::max(most, s->bend);
    }
    CHECK(sum == 0.f);
    CHECK(most == 12.f);

    keys.Off(2, 60);
    keys.Render(1);
    CHECK(synth.Held() == 1);
    CHECK(synth.Of(60).bend == -12.f);
    keys.Off(2, 60); // no longer there
    keys.Render(1);
    CHECK(synth.Held() == 1);
    keys.Off(3, 60);
    keys.Render(1);
    CHECK(synth.Sounding() == 0);
  }

  TEST_CASE("synth MPE: which groups play a zone (#1591)") {
    // One voice group each: for every channel, both masters, and one member.
    Listeners synth(8, 0, {0, 1, 16, 3});
    Keys& keys = synth.keys;
    const auto voices = [&](int channel) {
      keys.On(channel, 60);
      keys.Render(1);
      const int sounding = synth.Sounding();
      keys.Off(channel, 60);
      keys.Render(1);
      return sounding;
    };
    CHECK(voices(1) == 2);
    CHECK(voices(2) == 1);
    CHECK(voices(3) == 2);
    CHECK(voices(15) == 1);

    keys.Mpe(4, 4);
    CHECK(voices(1) == 2);
    CHECK(voices(2) == 2); // the first, and the one of the lower zone
    CHECK(voices(3) == 3);
    CHECK(voices(8) == 1); // in no zone
    CHECK(voices(15) == 2);
    CHECK(voices(16) == 2);
  }

  TEST_CASE("synth MPE: a note that waits for a stolen voice hears its channel (#1591)") {
    Listeners synth(1);
    Keys& keys = synth.keys;
    keys.Mpe(15);
    keys.On(2, 60);
    keys.Render(1);
    keys.Wheel(3, 0.25f);
    keys.On(3, 72); // steals the only voice
    keys.Render(1);
    REQUIRE(synth.Of(60).sounds); // it fades out
    keys.Wheel(3, 0.5f);
    keys.Wheel(2, 0.75f);
    keys.Pressure(3, 0.5f);
    keys.CC(3, 74, 0.875f);
    keys.CC(1, 74, 0.25f);
    keys.CC(1, 11, 0.625f);
    keys.Wheel(1, 1.f);
    keys.Render(1);
    CHECK(synth.Of(60).bend == 2.f); // of its zone, but no more of a channel
    CHECK(synth.Of(60).timbre == 0.25f);
    CHECK(synth.Of(60).cc[11] == 0.625f);
    keys.Render(BlocksFor(0.02));
    const Seen& next = synth.Of(72);
    CHECK(next.firstBend == 26.f);
    CHECK(next.bend == 26.f);
    CHECK(next.pressure == 0.5f);
    CHECK(next.timbre == 0.875f);
    CHECK(next.cc[74] == 0.875f);
    CHECK(next.cc[11] == 0.625f);
  }

  // ─── the master ───────────────────────────────────────────────────────────

  TEST_CASE("synth MPE: pedals and all notes off on a master reach its zone (#1591)") {
    // The lower zone, a channel in none, the upper zone. 60 + the channel is the key.
    const std::vector<int> played = {1, 2, 5, 8, 12, 15, 16};
    for (const bool lower : {true, false}) {
      CAPTURE(lower);
      const int master = lower ? 1 : 16;
      const auto inZone = [&](int channel) { return lower ? channel <= 5 : channel >= 12; };
      const auto keysOf = [&](Keys& keys, bool down) {
        for (const int c : played)
          down ? keys.On(c, 60 + c) : keys.Off(c, 60 + c);
      };
      const auto onlyZone = [&](const Listeners& synth) {
        for (const int c : played) {
          CAPTURE(c);
          const bool sounds = std::any_of(synth.all.begin(), synth.all.end(), [&](const auto& s) {
            return s->sounds && s->note == 60 + c;
          });
          CHECK(sounds == inZone(c));
        }
      };

      for (const bool controller : {false, true}) {
        CAPTURE(controller);
        Listeners synth(16);
        Keys& keys = synth.keys;
        const auto pedal = [&](MESSAGE which, int number, bool down) {
          if (controller)
            keys.CC(master, number, down ? 1.f : 0.f);
          else
            keys.Pedal(which, master, down);
        };
        keys.Mpe(4, 4);
        pedal(SUSTAIN, 64, true);
        keysOf(keys, true);
        keys.Render(1);
        keysOf(keys, false);
        keys.Render(1);
        onlyZone(synth);
        pedal(SUSTAIN, 64, false);
        keys.Render(1);
        CHECK(synth.Sounding() == 0);

        keysOf(keys, true);
        keys.Render(1);
        pedal(SOSTENUTO, 66, true);
        keysOf(keys, false);
        keys.Render(1);
        onlyZone(synth);
        keys.On(master, 90); // after the pedal
        keys.Render(1);
        keys.Off(master, 90);
        keys.Render(1);
        onlyZone(synth);
        pedal(SOSTENUTO, 66, false);
        keys.Render(1);
        CHECK(synth.Sounding() == 0);

        pedal(SOFTPEDAL, 67, true);
        keysOf(keys, true);
        keys.Render(1);
        for (const int c : played) {
          CAPTURE(c);
          CHECK((synth.Of(60 + c).velocity < 1.f) == inZone(c));
        }
      }

      // The notes that are left are those of the others.
      Listeners synth(16);
      synth.keys.Mpe(4, 4);
      keysOf(synth.keys, true);
      synth.keys.Render(1);
      synth.keys.AllOff(master);
      synth.keys.Render(1);
      for (const int c : played) {
        CAPTURE(c);
        const bool sounds = std::any_of(synth.all.begin(), synth.all.end(), [&](const auto& s) {
          return s->sounds && s->note == 60 + c;
        });
        CHECK(sounds != inZone(c));
      }
      synth.keys.AllOff(0);
      synth.keys.Render(1);
      CHECK(synth.Sounding() == 0);
    }
  }

  TEST_CASE("synth MPE: a pedal on a member channel does nothing (#1591)") {
    Listeners synth;
    Keys& keys = synth.keys;
    keys.Mpe(15);
    keys.Pedal(SUSTAIN, 2, true);
    keys.CC(2, 64, 1.f);
    keys.CC(2, 11, 0.5f);
    keys.On(2, 60);
    keys.Render(1);
    CHECK(synth.Of(60).cc[64] == 0.f);
    CHECK(synth.Of(60).cc[11] == 0.f);
    keys.Off(2, 60);
    keys.Render(1);
    CHECK(synth.Sounding() == 0);

    // It does not let go of what the pedal of the master holds either.
    keys.Pedal(SUSTAIN, 1, true);
    keys.On(2, 60);
    keys.Render(1);
    keys.Off(2, 60);
    keys.Pedal(SUSTAIN, 2, false);
    keys.Render(1);
    CHECK(synth.Held() == 1);
  }

  TEST_CASE("synth MPE: controllers, pressure and timbre of note and master (#1591)") {
    Listeners synth;
    Keys& keys = synth.keys;
    keys.Mpe(4, 4);
    keys.CC(1, 11, 0.5f);
    keys.On(2, 60);
    keys.On(3, 64);
    keys.On(1, 67); // on the master itself
    keys.On(15, 72); // in the other zone
    keys.On(8, 76); // in none
    keys.Render(1);
    CHECK(synth.Of(60).cc[11] == 0.5f);
    CHECK(synth.Of(72).cc[11] == 0.f);
    CHECK(synth.Of(76).cc[11] == 0.f);
    CHECK(synth.Of(60).timbre == 0.5f);
    CHECK(synth.Of(67).timbre == 0.5f);
    CHECK(synth.Of(76).timbre == 0.5f);

    keys.CC(1, 11, 0.25f);
    keys.CC(1, 74, 0.125f);
    keys.Render(1);
    CHECK(synth.Of(60).cc[11] == 0.25f);
    CHECK(synth.Of(60).timbre == 0.125f); // it has none itself
    CHECK(synth.Of(67).timbre == 0.125f);
    CHECK(synth.Of(72).timbre == 0.5f);

    keys.CC(2, 74, 0.75f);
    keys.CC(8, 74, 1.f);
    keys.Render(1);
    CHECK(synth.Of(60).timbre == 0.75f);
    CHECK(synth.Of(60).cc[74] == 0.75f);
    CHECK(synth.Of(64).timbre == 0.125f);
    CHECK(synth.Of(76).timbre == 1.f);
    keys.CC(1, 74, 0.25f);
    keys.On(2, 61); // the next note of the channel
    keys.Render(1);
    CHECK(synth.Of(60).timbre == 0.75f);
    CHECK(synth.Of(61).timbre == 0.75f);
    CHECK(synth.Of(64).timbre == 0.25f);
    CHECK(synth.Of(64).cc[74] == 0.25f);

    keys.Pressure(1, 0.5f);
    keys.Pressure(2, 0.25f);
    keys.Pressure(3, 0.75f);
    keys.Render(1);
    CHECK(synth.Of(60).pressure == 0.5f);
    CHECK(synth.Of(64).pressure == 0.75f);
    CHECK(synth.Of(67).pressure == 0.5f);
    CHECK(synth.Of(72).pressure == 0.f);
    keys.Pressure(1, 0.f);
    keys.Render(1);
    CHECK(synth.Of(60).pressure == 0.25f);
    CHECK(synth.Of(64).pressure == 0.75f);
    // The pressure of one key on the master is not that of the zone.
    keys.Pressure(1, 1.f, 67);
    keys.Render(1);
    CHECK(synth.Of(67).pressure == 1.f);
    CHECK(synth.Of(60).pressure == 0.25f);
  }

  TEST_CASE("synth MPE: a note keeps its expression once its key is up (#1591)") {
    // RP-053 3.3.3: the channel of the note no longer reaches it, the master does.
    for (const bool pedal : {false, true}) {
      CAPTURE(pedal);
      Listeners synth(8, 40);
      Keys& keys = synth.keys;
      keys.Mpe(15);
      if (pedal) keys.Pedal(SUSTAIN, 1, true);
      keys.Wheel(2, 0.25f);
      keys.Pressure(2, 0.5f);
      keys.CC(2, 74, 0.75f);
      keys.On(2, 60);
      keys.On(3, 72); // without a timbre of its own
      keys.Render(1);
      keys.Off(2, 60);
      keys.Off(3, 72);
      keys.Render(1);
      keys.Wheel(2, -1.f);
      keys.Pressure(2, 0.f);
      keys.CC(2, 74, 0.f);
      keys.CC(3, 74, 1.f);
      keys.Render(1);
      CHECK(synth.Of(60).bend == 12.f);
      CHECK(synth.Of(60).pressure == 0.5f);
      CHECK(synth.Of(60).timbre == 0.75f);
      CHECK(synth.Of(60).cc[74] == 0.75f);
      CHECK(synth.Of(72).timbre == 0.5f);

      keys.On(2, 64); // the next one has the values of now
      keys.Wheel(1, 0.5f);
      keys.CC(1, 74, 0.125f);
      keys.CC(1, 7, 0.875f);
      keys.Render(1);
      CHECK(synth.Of(64).bend == -47.f);
      CHECK(synth.Of(64).timbre == 0.f);
      CHECK(synth.Of(60).bend == 13.f);
      CHECK(synth.Of(60).timbre == 0.75f);
      CHECK(synth.Of(60).cc[7] == 0.875f);
      CHECK(synth.Of(72).timbre == 0.125f);
      CHECK(synth.Of(72).cc[74] == 0.125f);
    }

    // On an ordinary channel the wheel moves released notes too.
    Listeners synth(8, 40);
    synth.keys.On(2, 60);
    synth.keys.Render(1);
    synth.keys.Off(2, 60);
    synth.keys.Wheel(2, 1.f);
    synth.keys.CC(2, 74, 0.25f);
    synth.keys.Render(1);
    CHECK(synth.Of(60).bend == 2.f);
    CHECK(synth.Of(60).timbre == 0.25f);
  }

  // ─── registered parameters ────────────────────────────────────────────────

  TEST_CASE("synth bend: RPN 0 sets the range (#1591)") {
    Listeners synth;
    Keys& keys = synth.keys;
    keys.On(4, 60);
    keys.Wheel(4, 1.f);
    const auto bend = [&] {
      keys.Render(1);
      return synth.Of(60).bend;
    };
    keys.Parameter(4, 0, 12);
    CHECK(bend() == 12.f);
    CHECK(synth.Of(60).cc[6] == doctest::Approx(12.f / 127.f)); // still a controller
    keys.Data(4, 38, 50); // cents
    CHECK(bend() == 12.5f);
    keys.Data(4, 6, 7); // the parameter stays selected
    CHECK(bend() == 7.f);
    keys.Data(4, 6, 127);
    CHECK(bend() == 96.f);
    keys.Data(4, 6, 24);

    // Other parameters, and none.
    keys.Parameter(4, 1, 99);
    keys.Data(4, 101, 127);
    keys.Data(4, 100, 127);
    keys.Data(4, 6, 98);
    keys.Data(4, 101, 0);
    keys.Data(4, 100, 0);
    keys.Data(4, 99, 0); // an NRPN
    keys.Data(4, 98, 0);
    keys.Data(4, 6, 97);
    keys.Parameter(5, 0, 3); // another channel
    CHECK(bend() == 24.f);

    // In a zone it is for all members, or for the master.
    keys.Mpe(4);
    keys.Parameter(3, 0, 24);
    keys.On(4, 60);
    keys.Wheel(4, 0.5f);
    keys.Wheel(1, 1.f);
    CHECK(bend() == 14.f);
    keys.Parameter(1, 0, 12);
    CHECK(bend() == 24.f);
    keys.Parameter(9, 0, 5); // outside of the zone
    CHECK(bend() == 24.f);
  }

  TEST_CASE("synth MPE: RPN 6 sets the zones, once MPE is on (#1591)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      const TestHelpers::ScopedSampleRate scoped(rate);
      Listeners synth(8, 0, {1});
      Keys& keys = synth.keys;
      // The group is on channel 1, so it plays another channel only as a member.
      const auto members = [&] {
        int count = 0;
        for (int c = 2; c <= 16; ++c) {
          keys.On(c, 60);
          keys.Render(1);
          count += synth.Sounding();
          keys.Off(c, 60);
          keys.Render(1);
        }
        return count;
      };
      keys.Parameter(1, 6, 5);
      CHECK(members() == 0); // off
      keys.Mpe(2);
      CHECK(members() == 2);
      keys.Parameter(1, 6, 5);
      CHECK(members() == 5);
      keys.Parameter(2, 6, 9); // not a master channel
      keys.Parameter(8, 6, 9);
      CHECK(members() == 5);
      keys.Parameter(16, 6, 12); // the upper zone takes channels
      CHECK(members() == 2);
      keys.Parameter(16, 6, 15);
      CHECK(members() == 0);
      keys.Parameter(1, 6, 15);
      CHECK(members() == 15);
      keys.Parameter(16, 6, 0); // that zone is off already
      CHECK(members() == 15);
      keys.Parameter(1, 6, 0);
      CHECK(members() == 0);
      keys.Data(1, 6, 3); // a keyboard can switch it on again
      CHECK(members() == 3);

      // The ranges start again.
      keys.Range(2, 5.f);
      keys.Range(1, 5.f);
      keys.Parameter(1, 6, 3);
      keys.Wheel(2, 0.5f);
      keys.Wheel(1, 0.5f);
      keys.On(2, 60);
      keys.Render(1);
      CHECK(synth.Of(60).bend == 25.f);
      keys.Off(2, 60);

      keys.Mpe(0);
      keys.Data(1, 6, 7);
      CHECK(members() == 0); // the host switched it off
    }
  }

  TEST_CASE("synth MPE: RPN 6 changes nothing in a synth without MPE (#1591)") {
    ForEachVoice([](const Type& type) {
      CAPTURE(type.name);
      const auto render = [&](bool messages) {
        Keys keys(*type.voice, 4);
        std::mt19937 rng(7); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
        const auto pick = [&rng](int n) {
          return static_cast<int>(rng() % static_cast<unsigned>(n));
        };
        std::vector<float> heard;
        for (int i = 0; i < 300; ++i) {
          const int channel = pick(3) == 0 ? 16 : 1 + pick(3);
          const int note = 48 + pick(24);
          switch (pick(6)) {
          case 0:
          case 1:
            keys.On(channel, note, 0.2f + 0.1f * static_cast<float>(pick(8)));
            break;
          case 2:
            keys.Off(channel, note);
            break;
          case 3:
            keys.Wheel(channel, 0.1f * static_cast<float>(pick(21) - 10));
            break;
          case 4:
            keys.Pedal(SUSTAIN, channel, pick(3) == 0);
            break;
          default:
            keys.CC(channel, 74, 0.1f * static_cast<float>(pick(10)));
            break;
          }
          if (messages && i % 20 == 3) {
            keys.Parameter(1, 6, 1 + i % 15);
            keys.Parameter(16, 6, 4);
          }
          const std::vector<float> block = keys.Hear(2);
          heard.insert(heard.end(), block.begin(), block.end());
        }
        return heard;
      };
      const std::vector<float> without = render(false);
      CHECK(std::any_of(without.begin(), without.end(), [](float s) { return s != 0.f; }));
      CHECK(render(true) == without);
    });
  }

  // ─── a change of the zones ────────────────────────────────────────────────

  TEST_CASE("synth MPE: channels that enter or leave a zone start afresh (#1591)") {
    // RP-053 2.1.4.
    Listeners synth(8, 40);
    Keys& keys = synth.keys;
    keys.Pedal(SUSTAIN, 2, true);
    keys.Wheel(2, 1.f);
    keys.CC(2, 11, 0.5f);
    keys.Pressure(2, 0.5f);
    keys.CC(1, 11, 0.75f);
    keys.On(2, 60);
    keys.On(9, 64);
    keys.Render(1);
    CHECK(synth.Held() == 2);

    keys.Mpe(4);
    keys.Render(1);
    CHECK(synth.Of(60).released); // also with its pedal down
    CHECK_FALSE(synth.Of(64).released); // its channel is in no zone
    CHECK(synth.Of(60).bend == 2.f); // what still sounds stays as it was
    CHECK(synth.Of(60).cc[11] == 0.5f);
    keys.Wheel(1, 1.f);
    keys.On(2, 67);
    keys.Render(1);
    CHECK(synth.Of(60).bend == 2.f);
    CHECK(synth.Of(67).bend == 2.f); // of the master
    CHECK(synth.Of(67).wheel == 0.f);
    CHECK(synth.Of(67).pressure == 0.f);
    CHECK(synth.Of(67).cc[11] == 0.f); // the master changed as well
    keys.Off(2, 67);
    keys.Render(1);
    CHECK(synth.Of(67).released); // the pedal went up

    // A larger zone leaves the notes on the channels that it had.
    keys.CC(1, 11, 0.25f);
    keys.CC(1, 74, 0.375f);
    keys.Pedal(SUSTAIN, 1, true);
    keys.On(3, 69);
    keys.On(8, 71);
    keys.Render(1);
    keys.Parameter(1, 6, 8);
    keys.Render(1);
    CHECK_FALSE(synth.Of(69).released);
    CHECK(synth.Of(71).released);
    CHECK(synth.Of(64).released);
    keys.On(8, 73);
    keys.Render(1);
    CHECK(synth.Of(73).cc[11] == 0.25f); // the new members have what the master has
    CHECK(synth.Of(73).timbre == 0.375f);
    CHECK(synth.Of(73).bend == 2.f);
    keys.Off(8, 73);
    keys.Render(1);
    CHECK_FALSE(synth.Of(73).released);
    keys.Pedal(SUSTAIN, 1, false);
    keys.Render(1);
    CHECK(synth.Of(73).released);
  }

  TEST_CASE("synth MPE: a zone that changes while a note waits for its voice (#1591)") {
    Listeners synth(1);
    Keys& keys = synth.keys;
    keys.On(2, 60);
    keys.Render(1);
    keys.Wheel(3, 1.f);
    keys.On(3, 72); // steals the voice
    keys.Mpe(15);
    keys.Render(BlocksFor(0.03));
    CHECK(synth.Sounding() == 0); // its key is taken to be up
    keys.On(3, 74);
    keys.Render(1);
    CHECK(synth.Of(74).bend == 0.f);
  }

  // ─── with the rest of the synth ───────────────────────────────────────────

  TEST_CASE("synth MPE: messages in a silence count for the notes after it (#1591)") {
    Listeners synth;
    Keys& keys = synth.keys;
    keys.Mpe(2);
    keys.Render(1);
    keys.intent = YSE::SS_WANTSTOPAUSE;
    keys.Render(2);
    keys.Parameter(1, 6, 15);
    keys.Parameter(9, 0, 24);
    keys.Wheel(9, 0.5f);
    keys.CC(9, 74, 1.f);
    keys.On(9, 60);
    keys.On(10, 64);
    keys.Pedal(SUSTAIN, 1, true);
    keys.Off(10, 64);
    keys.Render(2);
    CHECK(synth.Sounding() == 0);
    keys.intent = YSE::SS_WANTSTOPLAY;
    keys.Render(1);
    CHECK(synth.Held() == 2);
    CHECK(synth.Of(60).firstBend == 12.f);
    CHECK(synth.Of(60).timbre == 1.f);
    CHECK(synth.Of(64).timbre == 0.5f);
  }

  TEST_CASE("synth MPE: each member channel is a mono line, with its own bend (#1591)") {
    for (const int group : {0, 1}) {
      CAPTURE(group);
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
        CAPTURE(mode);
        Listeners synth(8, 40, {group});
        Keys& keys = synth.keys;
        keys.Mpe(15);
        keys.Mono(mode);
        keys.Wheel(2, 0.25f);
        keys.On(2, 60);
        keys.On(3, 64); // a chord: a line each
        keys.Render(2);
        CHECK(synth.Held() == 2);

        // A second key on one channel takes over from the first, and is bent from its
        // start.
        keys.On(2, 62);
        keys.Render(BlocksFor(0.03));
        CHECK(synth.Held() == 2);
        CHECK(synth.Of(62).bend == 12.f);
        keys.Wheel(2, 0.5f);
        keys.Off(2, 62); // back to 60
        keys.Render(BlocksFor(0.03));
        CHECK(synth.Of(60).bend == 24.f);
        CHECK_FALSE(synth.Of(60).released);
        CHECK(synth.Of(64).bend == 0.f);

        // Held by the pedal the note is out of reach of its channel. The next key that
        // takes over its voice is not.
        keys.Pedal(SUSTAIN, 1, true);
        keys.Off(2, 60);
        keys.Render(1);
        keys.Wheel(2, -0.25f);
        keys.CC(2, 74, 0.875f);
        keys.Render(1);
        CHECK(synth.Of(60).bend == 24.f);
        keys.On(2, 65);
        keys.Render(BlocksFor(0.03));
        CHECK(synth.Of(65).bend == -12.f);
        CHECK(synth.Of(65).timbre == 0.875f);
        CHECK(synth.Of(65).cc[74] == 0.875f);
        keys.Wheel(2, 0.f);
        keys.Render(1);
        CHECK(synth.Of(65).bend == 0.f);
      }
    }
  }

  TEST_CASE("synth MPE: the bend comes on top of a glide (#1591)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      sineVoice voice;
      voice.attack(0.002f).decay(0.01f).sustain(1.f).release(0.02f);
      Keys keys(voice);
      keys.Mpe(15);
      keys.Mono(MONO_LEGATO);
      keys.Glide(0.1f);
      keys.Wheel(2, 5.f / 48.f);
      keys.On(2, 60);
      keys.On(3, 81); // the notes of other channels do not slide to it
      keys.Render(BlocksFor(0.02));
      CHECK(std::fabs(Off(keys.Hear(BlocksFor(0.2)), 81.)) < 2.);
      keys.On(2, 67);
      keys.Render(BlocksFor(0.15));
      const std::vector<float> heard = keys.Hear(BlocksFor(0.25));
      CHECK(std::fabs(Off(heard, 72.)) < 2.);
      CHECK(std::fabs(Off(heard, 81.)) < 2.);
      CHECK(PitchNear(heard, 60.) == 0.);
    }
  }

  TEST_CASE("synth MPE: a position handler gets the bend and the timbre (#1591)") {
    struct Told {
      Flt bend, timbre, cc;
    };
    class tellingHandler final : public positionHandler {
    public:
      explicit tellingHandler(Told* t) : told(t) {}
      positionHandler* clone() override {
        return new tellingHandler(*this);
      }
      YSE::Pos noteOn(const voiceContext& ctx) override {
        return update(ctx, 0.f);
      }
      YSE::Pos update(const voiceContext& ctx, Flt) override {
        *told = {ctx.pitchBend, ctx.timbre, ctx.controller(74)};
        return YSE::Pos(0.f);
      }

    private:
      Told* told;
    };
    Told told{};
    tellingHandler handler(&told);
    std::vector<std::unique_ptr<Seen>> all;
    seeingVoice voice(&all, 40);
    Keys keys;
    keys.impl.setPositionHandler(&handler);
    keys.Group(voice, 2, 0);
    keys.Start();
    keys.Mpe(15);
    keys.On(2, 60);
    keys.Render(1);
    CHECK(told.bend == 0.f);
    CHECK(told.timbre == 0.5f);
    keys.Wheel(2, 0.25f);
    keys.Wheel(1, 1.f);
    keys.CC(2, 74, 0.75f);
    keys.Render(1);
    CHECK(told.bend == 14.f);
    CHECK(told.timbre == 0.75f);
    keys.Off(2, 60);
    keys.CC(2, 74, 0.f);
    keys.Render(1);
    CHECK(told.timbre == 0.75f);
    CHECK(told.cc == 0.75f); // the controllers of the note, not of its channel
  }

  TEST_CASE("synth MPE: nothing allocates on the audio thread (#1591)") {
    sineVoice sine;
    sine.attack(0.002f).release(0.05f);
    samplerVoice sampler;
    sampler.setInstrument(SineInstrument());
    fmVoice fm;
    Keys keys;
    keys.Group(sine, 6, 0);
    keys.Group(sampler, 6, 1);
    keys.Group(fm, 6, 16);
    keys.Start();
    keys.On(1, 60);
    keys.Render(8);
    // Its first use allocates on the calling thread (issue #753).
    TestHelpers::paceTicks();

    std::mt19937 rng(3); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
    const auto pick = [&rng](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    TestHelpers::ProbeScope probe;
    for (int i = 0; i < 2000; ++i) {
      const int channel = 1 + pick(16);
      const float value = static_cast<float>(pick(128)) / 127.f;
      switch (pick(12)) {
      case 0:
        if (pick(8) == 0) keys.Mpe(pick(16), pick(16));
        break;
      case 1:
        if (pick(4) == 0) keys.Parameter(pick(2) == 0 ? 1 : 16, 6, pick(16));
        break;
      case 2:
        keys.Parameter(channel, 0, pick(128));
        break;
      case 3:
        keys.Range(channel, 48.f * value);
        break;
      case 4:
        keys.Wheel(channel, 2.f * value - 1.f);
        break;
      case 5:
        keys.Pressure(channel, value);
        break;
      case 6:
        keys.CC(channel, pick(2) == 0 ? 74 : pick(128), value);
        break;
      case 7:
        keys.Pedal(SUSTAIN, channel, pick(3) == 0);
        break;
      case 8:
        if (pick(4) == 0) keys.AllOff(channel);
        break;
      case 9:
        keys.Off(channel, 48 + pick(12));
        break;
      default:
        keys.On(channel, 48 + pick(12), value);
        break;
      }
      keys.Render(1);
    }
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }
}
