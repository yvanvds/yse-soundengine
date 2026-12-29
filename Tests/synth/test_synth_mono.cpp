// The mono modes and the glide of YSE::synth (issue #1588, docs/design/synth_core.md
// §5): synth::mono and synth::glide, for every voice type.
//
// The `synth` cases drive a SYNTH::implementationObject directly, block by block.
// The `synthmono` cases play a synth behind a sound in an offline engine: they drive
// System::initOffline()/close(), so that suite has a process of its own
// (yse_tests_synthmono).

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "yse.hpp"
#include "dsp/ADSRenvelope.hpp"
#include "dsp/dspObject.hpp"
#include "dsp/fm/fmVoice.hpp"
#include "headers/constants.hpp"
#include "patcher/pHandle.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/timer_pacing.hpp"
#include "synth/patcherVoice.hpp"
#include "synth/positionHandler.hpp"
#include "synth/samplerVoice.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/vaVoice.hpp"
#include "synth/wavetableVoice.hpp"

namespace {

  using YSE::SOUND_STATUS;
  using namespace YSE::SYNTH;

  constexpr int kBlock = static_cast<int>(YSE::STANDARD_BUFFERSIZE);

  double Hz(double note) {
    return 440. * std::pow(2., (note - 69.) / 12.);
  }
  double Note(double hz) {
    return 69. + 12. * std::log2(hz / 440.);
  }

  // What the voices of a test counted.
  struct Counts {
    int plays = 0;
    int restarts = 0;
    int starts() const {
      return plays + restarts;
    }
  };

  // A voice as a user writes it: it reads getFrequency() each block and knows
  // nothing of glides or mono modes. It renders its pitch, as a level, for as long as
  // the key is held, so what the synth renders is the sum of the notes that sound.
  class pitchVoice : public dspVoice {
  public:
    explicit pitchVoice(Counts* c, int tailBlocks = 0) : dspVoice(1), counts(c), tail(tailBlocks) {}
    dspVoice* clone() override {
      return new pitchVoice(*this);
    }
    void process(SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART) {
        ++(intent == YSE::SS_WANTSTOPLAY ? counts->plays : counts->restarts);
        intent = YSE::SS_PLAYING;
        left = tail;
      } else if (intent != YSE::SS_PLAYING && left-- <= 0) {
        intent = YSE::SS_STOPPED;
      }
      samples[0] = intent == YSE::SS_STOPPED ? 0.f : static_cast<Flt>(Note(getFrequency()));
    }

  protected:
    pitchVoice(const pitchVoice& o) : dspVoice(o), counts(o.counts), tail(o.tail) {}

  private:
    Counts* counts;
    int tail; // blocks that it still sounds after its release
    int left = 0;
  };

  // The same for one that says that it can take over a note.
  class restartVoice final : public pitchVoice {
  public:
    using pitchVoice::pitchVoice;
    dspVoice* clone() override {
      return new restartVoice(*this);
    }
    bool restarts() const override {
      return true;
    }
  };

  // And for one whose sound belongs to its key.
  class keyVoice final : public pitchVoice {
  public:
    using pitchVoice::pitchVoice;
    dspVoice* clone() override {
      return new keyVoice(*this);
    }
    bool followsPitch() const override {
      return false;
    }
  };

  messageObject Message(MESSAGE id) {
    messageObject m;
    m.ID = id;
    return m;
  }

  // One or more voice groups without an engine, played by hand.
  struct Keys {
    implementationObject impl{nullptr};
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    int channel = 1;

    explicit Keys(dspVoice& voice, int voices = 4, int groups = 1) {
      for (int i = 0; i < groups; ++i)
        impl.addVoiceGroup(&voice, voices, 0, 0, 127);
      impl.setup();
      Render(1);
    }
    void On(int note, float velocity = 1.f) {
      messageObject m = Message(NOTE_ON);
      m.noteOn.channel = channel;
      m.noteOn.note = note;
      m.noteOn.velocity = velocity;
      impl.sendMessage(m);
    }
    void Off(int note) {
      messageObject m = Message(NOTE_OFF);
      m.noteOff.channel = channel;
      m.noteOff.note = note;
      m.noteOff.velocity = 0.f;
      impl.sendMessage(m);
    }
    void AllOff(int which = 0) {
      messageObject m = Message(ALL_NOTES_OFF);
      m.allOff.channel = which;
      impl.sendMessage(m);
    }
    void Pedal(MESSAGE which, bool down) {
      messageObject m = Message(which);
      m.pedal.channel = channel;
      m.pedal.down = down;
      impl.sendMessage(m);
    }
    void Mono(MONO_MODE mode, NOTE_PRIORITY priority = PRIORITY_LAST) {
      messageObject m = Message(MONO);
      m.mono = {mode, priority};
      impl.sendMessage(m);
    }
    void Glide(float seconds, GLIDE_MODE mode = GLIDE_ALWAYS) {
      messageObject m = Message(GLIDE);
      m.glide = {seconds, mode};
      impl.sendMessage(m);
    }
    void Legato(bool on) {
      messageObject m = Message(LEGATO);
      m.legato = {on, 0.f, 0.01f, 0.f};
      impl.sendMessage(m);
    }
    std::vector<float> Hear(int blocks) {
      std::vector<float> heard;
      for (int i = 0; i < blocks; ++i) {
        impl.getOutputSource().process(intent);
        for (std::size_t s = 0; s < YSE::STANDARD_BUFFERSIZE; ++s)
          heard.push_back(Sample(s));
      }
      return heard;
    }
    // The last sample of `blocks` blocks: a new note pans in over its first block.
    float Render(int blocks) {
      for (int i = 0; i < blocks; ++i)
        impl.getOutputSource().process(intent);
      return Sample(YSE::STANDARD_BUFFERSIZE - 1);
    }
    // What the voices rendered, however many speakers the engine has: the panner
    // keeps the power of a note.
    float Sample(std::size_t s) {
      float power = 0.f;
      for (YSE::DSP::buffer& channel : impl.getOutputSource().samples)
        power += channel.getPtr()[s] * channel.getPtr()[s];
      return std::copysign(std::sqrt(power), impl.getOutputSource().samples[0].getPtr()[s]);
    }
    // Long enough for a steal fade, and then what sounds.
    float Settled() {
      return Render(5);
    }
  };

  int BlocksFor(double seconds) {
    return static_cast<int>(std::ceil(seconds * YSE::SAMPLERATE / kBlock));
  }

  float Peak(const std::vector<float>& samples) {
    float peak = 0.f;
    for (float s : samples)
      peak = std::max(peak, std::fabs(s));
    return peak;
  }

  float Step(const std::vector<float>& samples) {
    float step = 0.f;
    for (std::size_t i = 1; i < samples.size(); i++)
      step = std::max(step, std::fabs(samples[i] - samples[i - 1]));
    return step;
  }

  // One pitch reading: at a sample, a note number with a fraction.
  struct Reading {
    double at;
    double note;
  };

  // Where a tone crosses zero upwards, once per period.
  std::vector<double> Crossings(const std::vector<float>& samples) {
    std::vector<double> crossings;
    for (std::size_t i = 1; i < samples.size(); i++) {
      if (samples[i - 1] < 0.f && samples[i] >= 0.f) {
        crossings.push_back(static_cast<double>(i - 1) +
                            static_cast<double>(samples[i - 1]) /
                                (static_cast<double>(samples[i - 1]) - samples[i]));
      }
    }
    return crossings;
  }

  // The pitch of a tone, over windows of `periods` periods.
  std::vector<Reading> Pitches(const std::vector<float>& samples, std::size_t periods) {
    const std::vector<double> crossings = Crossings(samples);
    std::vector<Reading> readings;
    for (std::size_t i = periods; i < crossings.size(); i++) {
      const double length = crossings[i] - crossings[i - periods];
      readings.push_back(
          {(crossings[i] + crossings[i - periods]) / 2.,
           Note(static_cast<double>(periods) * static_cast<double>(YSE::SAMPLERATE) / length)});
    }
    return readings;
  }

  // The most a tone is off, in cents, from the glide that starts at the first sample.
  double MostOff(const std::vector<float>& heard, double from, double to, double seconds) {
    const double length = seconds * YSE::SAMPLERATE;
    double most = 0.;
    for (const Reading& r : Pitches(heard, 4)) {
      const double line = from + (to - from) * std::min(1., r.at / length);
      // Over the corner at the end a window has two slopes.
      if (std::fabs(r.at - length) > 0.03 * YSE::SAMPLERATE)
        most = std::max(most, 100. * std::fabs(r.note - line));
    }
    return most;
  }

  // The key that a line should play, kept in the plainest way.
  struct Model {
    NOTE_PRIORITY priority;
    std::vector<int> down; // in the order of their strokes
    int now = 0; // 0 = none

    int Pick() const {
      if (down.empty()) return 0;
      if (priority == PRIORITY_HIGHEST) return *std::max_element(down.begin(), down.end());
      if (priority == PRIORITY_LOWEST) return *std::min_element(down.begin(), down.end());
      return down.back();
    }
    void On(int note) {
      down.erase(std::remove(down.begin(), down.end(), note), down.end());
      down.push_back(note);
      now = Pick();
    }
    void Off(int note) {
      down.erase(std::remove(down.begin(), down.end(), note), down.end());
      if (now == note) now = Pick();
    }
  };

  // A resident sample of a sine with one region over all keys, which plays it at its
  // own pitch for key 60.
  std::shared_ptr<samplerInstrument> SineInstrument() {
    auto inst = std::make_shared<samplerInstrument>();
    residentSample rs;
    YSE::DSP::fileBuffer b;
    const long frames = 200000;
    b.resize(static_cast<UInt>(frames));
    for (long i = 0; i < frames; ++i)
      b.getPtr()[i] = static_cast<float>(0.5 * std::sin(static_cast<double>(i) * 0.034));
    rs.frames = frames;
    rs.loaded = true;
    rs.channels.push_back(b);
    inst->samples.push_back(std::move(rs));
    YSE::DSP::sfzRegion r;
    r.sampleIndex = 0;
    r.ampVeltrack = 0.f;
    r.egRelease = 0.02f;
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    return inst;
  }

  // Where a handler puts a note, and how often one started.
  class countingHandler final : public positionHandler {
  public:
    explicit countingHandler(int* c) : count(c) {}
    positionHandler* clone() override {
      return new countingHandler(*this);
    }
    YSE::Pos noteOn(const voiceContext& ctx) override {
      ++*count;
      place = YSE::Pos(static_cast<Flt>(ctx.note), 0.f, 0.f);
      return place;
    }
    YSE::Pos update(const voiceContext&, Flt) override {
      return place;
    }

  private:
    int* count;
    YSE::Pos place;
  };

  // What the voice of the last note heard of its channel.
  struct Heard {
    Flt note, velocity, wheel, bend, touch, breath, sustain, sostenuto, soft;
  };
  class listeningVoice final : public dspVoice {
  public:
    explicit listeningVoice(Heard* h) : dspVoice(1), heard(h) {}
    dspVoice* clone() override {
      return new listeningVoice(*this);
    }
    void process(SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
        intent = YSE::SS_PLAYING;
      if (intent != YSE::SS_PLAYING) intent = YSE::SS_STOPPED;
      *heard = {static_cast<Flt>(Note(getFrequency())),
                getVelocity(),
                getPitchWheel(),
                getPitchBend(),
                getAftertouch(),
                getController(2),
                getController(64),
                getController(66),
                getController(67)};
      samples[0] = intent == YSE::SS_PLAYING ? 1.f : 0.f;
    }

  private:
    Heard* heard;
  };

} // namespace

TEST_SUITE("synth") {

  // ─── the messages ─────────────────────────────────────────────────────────

  TEST_CASE("synth message: each ID reads its own payload, whatever the others hold (#1616)") {
    messageObject m;
    m.noteOn = {1, 60, 0.75f};
    m.noteOff = {1, 60, 0.f};
    m.allOff = {2};
    m.wheel = {1, -0.5f};
    m.cc = {1, 2, 0.25f};
    m.touch = {1, 60, 0.375f};
    m.pedal = {1, true};
    m.handlerParam = {3, 0.625f};
    m.notePosition = {1, 60, 3.f, 4.f, 5.f};
    m.legato = {true, 0.f, 0.01f, 0.f};
    m.mono = {MONO_RETRIGGER, PRIORITY_LAST};
    m.glide = {0.5f, GLIDE_ALWAYS};
    m.mpe = {0, 3};
    m.bendRange = {1, 12.f};

    Heard heard{};
    listeningVoice voice(&heard);
    Keys keys(voice, 1);
    const auto send = [&](MESSAGE id) {
      m.ID = id;
      keys.impl.sendMessage(m);
    };
    // In one block, so that one message object of the synth takes all of them.
    for (const MESSAGE id :
         {GLIDE, MONO, LEGATO, HANDLER_PARAM, MPE, BEND_RANGE, NOTE_ON, PITCH_WHEEL, CONTROLLER,
          AFTERTOUCH, SUSTAIN, SOSTENUTO, NOTE_POSITION})
      send(id);
    keys.Render(1);
    CHECK(heard.note == doctest::Approx(60.f));
    CHECK(heard.velocity == 0.75f);
    CHECK(heard.wheel == -0.5f);
    CHECK(heard.bend == -6.f);
    CHECK(heard.breath == 0.25f);
    CHECK(heard.touch == 0.375f);
    CHECK(heard.sustain == 1.f);
    CHECK(heard.sostenuto == 1.f);
    CHECK(heard.soft == 0.f);
    CHECK(keys.impl.getVoicePosition(1, 60).x == doctest::Approx(3.f));
    CHECK(keys.impl.getVoicePosition(1, 60).y == doctest::Approx(4.f));
    CHECK(keys.impl.getVoicePosition(1, 60).z == doctest::Approx(5.f));

    // The next note takes over the voice once it faded out, and glides up from 60.
    m.noteOn.note = 72;
    send(NOTE_ON);
    send(SOFTPEDAL);
    keys.Render(10);
    CHECK(heard.soft == 1.f);
    CHECK(heard.note > 60.f);
    CHECK(heard.note < 62.f);

    // All notes off was for channel 2. The note ends with its key and the pedals.
    send(ALL_NOTES_OFF);
    CHECK(keys.Render(2) > 0.f);
    send(NOTE_OFF);
    m.noteOff.note = 72;
    send(NOTE_OFF);
    m.pedal.down = false;
    send(SUSTAIN);
    send(SOSTENUTO);
    CHECK(keys.Settled() == 0.f);
  }

  // ─── which key sounds ─────────────────────────────────────────────────────

  TEST_CASE("synth mono: one voice plays the key with priority, whatever the order (#1588)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      const TestHelpers::ScopedSampleRate scoped(rate);
      Counts counts;
      pitchVoice plain(&counts);
      restartVoice restarting(&counts);
      keyVoice fixed(&counts);
      for (dspVoice* voice : std::initializer_list<dspVoice*>{&plain, &restarting, &fixed}) {
        for (const MONO_MODE mode : {MONO_RETRIGGER, MONO_LEGATO}) {
          for (const NOTE_PRIORITY priority : {PRIORITY_LAST, PRIORITY_HIGHEST, PRIORITY_LOWEST}) {
            CAPTURE(rate);
            CAPTURE(mode);
            CAPTURE(priority);
            CAPTURE(voice->followsPitch());
            CAPTURE(voice->restarts());
            Keys keys(*voice, 3);
            keys.Mono(mode, priority);
            Model model{priority, {}};
            std::mt19937 rng(static_cast<unsigned int>(10 * mode + priority));
            int wrong = 0;
            for (int i = 0; i < 400; ++i) {
              // One to three keys per block.
              for (unsigned int e = rng() % 3 + 1; e > 0; --e) {
                const int note = 50 + static_cast<int>(rng() % 7);
                if (rng() % 2 == 0) {
                  keys.On(note);
                  model.On(note);
                } else {
                  keys.Off(note);
                  model.Off(note);
                }
              }
              const float heard = keys.Settled();
              if (std::fabs(heard - static_cast<float>(model.now)) > 0.001f) ++wrong;
            }
            CHECK(wrong == 0);
          }
        }
      }
    }
  }

  TEST_CASE("synth mono: legato moves the pitch, retrigger starts each note (#1588)") {
    Counts counts;
    restartVoice voice(&counts);
    {
      Keys keys(voice);
      keys.Mono(MONO_LEGATO);
      keys.On(60);
      keys.Render(4);
      keys.On(64);
      CHECK(keys.Render(1) == doctest::Approx(64.f));
      keys.On(67);
      CHECK(keys.Render(1) == doctest::Approx(67.f));
      keys.Off(67);
      CHECK(keys.Render(1) == doctest::Approx(64.f));
      CHECK(counts.starts() == 1);
      // Nothing is held any more: the next note starts.
      keys.Off(60);
      keys.Off(64);
      keys.Render(2);
      keys.On(62);
      CHECK(keys.Render(1) == doctest::Approx(62.f));
      CHECK(counts.starts() == 2);
    }
    counts = {};
    {
      Keys keys(voice);
      keys.Mono(MONO_RETRIGGER);
      keys.On(60);
      keys.Render(4);
      CHECK(counts.plays == 1);
      keys.On(64);
      CHECK(keys.Render(1) == doctest::Approx(64.f));
      CHECK(counts.restarts == 1);
      keys.Off(64); // the way back starts one too
      CHECK(keys.Render(1) == doctest::Approx(60.f));
      CHECK(counts.restarts == 2);
      CHECK(counts.plays == 1);
      // Two notes in one block are one start.
      keys.On(65);
      keys.On(67);
      CHECK(keys.Render(1) == doctest::Approx(67.f));
      CHECK(counts.restarts == 3);
    }
  }

  TEST_CASE("synth mono: a voice that cannot restart fades out first (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    Keys keys(voice, 1);
    keys.Mono(MONO_RETRIGGER);
    keys.On(60);
    keys.Render(4);
    keys.On(64);
    const std::vector<float> heard = keys.Hear(BlocksFor(0.005) + 1);
    // In 5 ms from 60 to nothing, and then the note from its start.
    CHECK(heard.front() > 59.f);
    CHECK(heard.back() == doctest::Approx(64.f));
    CHECK(*std::min_element(heard.begin(), heard.end()) < 1.f);
    CHECK(counts.plays == 2);
    CHECK(counts.restarts == 0);
  }

  TEST_CASE("synth mono: legato keeps the velocity of the first note (#1588)") {
    sineVoice voice;
    voice.attack(0.001f).decay(0.001f).sustain(1.f).release(0.01f);
    for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
      Keys keys(voice);
      keys.Mono(mode);
      keys.On(60, 0.25f);
      keys.Render(BlocksFor(0.05));
      keys.On(67, 0.75f);
      keys.Render(BlocksFor(0.05));
      const float level = Peak(keys.Hear(BlocksFor(0.05)));
      CHECK(level == doctest::Approx(mode == MONO_LEGATO ? 0.25f : 0.75f).epsilon(0.02));
      // The way back in a retrigger has the velocity of its key.
      keys.Off(67);
      keys.Render(BlocksFor(0.05));
      CHECK(Peak(keys.Hear(BlocksFor(0.05))) == doctest::Approx(0.25f).epsilon(0.02));
    }
  }

  TEST_CASE("synth mono: each group and each channel has a line of its own (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    Keys keys(voice, 4, 2);
    keys.Mono(MONO_LEGATO);
    keys.On(40);
    keys.On(43);
    CHECK(keys.Settled() == doctest::Approx(2 * 43.f));
    keys.channel = 2;
    keys.On(50);
    keys.On(55);
    CHECK(keys.Settled() == doctest::Approx(2 * (43.f + 55.f)));
    keys.Off(55);
    CHECK(keys.Settled() == doctest::Approx(2 * (43.f + 50.f)));
    keys.channel = 1;
    keys.Off(43);
    keys.Off(40);
    CHECK(keys.Settled() == doctest::Approx(2 * 50.f));
  }

  TEST_CASE("synth mono: the mode counts for the notes after it (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    Keys keys(voice);
    keys.On(40);
    keys.On(44);
    CHECK(keys.Settled() == doctest::Approx(84.f));
    // The two go on beside the line, and it does not go to them.
    keys.Mono(MONO_LEGATO);
    keys.On(50);
    keys.On(52);
    CHECK(keys.Settled() == doctest::Approx(84.f + 52.f));
    keys.Off(52);
    keys.Off(50);
    CHECK(keys.Settled() == doctest::Approx(84.f));
    keys.On(50);
    keys.On(52);
    keys.Settled();
    // And back.
    keys.Mono(MONO_OFF);
    keys.On(60);
    CHECK(keys.Settled() == doctest::Approx(84.f + 52.f + 60.f));
    keys.Off(52);
    CHECK(keys.Settled() == doctest::Approx(84.f + 50.f + 60.f));
    for (const int note : {40, 44, 50, 60})
      keys.Off(note);
    CHECK(keys.Settled() == 0.f);
  }

  // ─── pedals ───────────────────────────────────────────────────────────────

  TEST_CASE("synth mono: the sustain pedal keeps the pitch that sounds (#1588)") {
    Counts counts;
    pitchVoice plain(&counts);
    keyVoice fixed(&counts);
    for (dspVoice* voice : std::initializer_list<dspVoice*>{&plain, &fixed}) {
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
        CAPTURE(mode);
        CAPTURE(voice->followsPitch());
        Keys keys(*voice);
        keys.Mono(mode);
        keys.On(60);
        keys.On(64);
        keys.Pedal(SUSTAIN, true);
        keys.Off(64);
        CHECK(keys.Settled() == doctest::Approx(64.f));
        // The pedal up lets it go: to the key that is down.
        keys.Pedal(SUSTAIN, false);
        CHECK(keys.Settled() == doctest::Approx(60.f));
        // With that key up too, there is nothing to go back to.
        keys.On(64);
        keys.Pedal(SUSTAIN, true);
        keys.Off(60);
        keys.Off(64);
        CHECK(keys.Settled() == doctest::Approx(64.f));
        keys.On(67);
        CHECK(keys.Settled() == doctest::Approx(67.f));
        keys.Off(67);
        CHECK(keys.Settled() == doctest::Approx(67.f));
        keys.Pedal(SUSTAIN, false);
        CHECK(keys.Settled() == 0.f);
      }
    }
  }

  TEST_CASE("synth mono: the sostenuto pedal keeps the note it caught (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
      CAPTURE(mode);
      Keys keys(voice);
      keys.Mono(mode);
      keys.On(60);
      keys.On(64);
      keys.Pedal(SOSTENUTO, true);
      // A note after the pedal is not caught: the line goes back.
      keys.On(67);
      CHECK(keys.Settled() == doctest::Approx(67.f));
      keys.Off(67);
      CHECK(keys.Settled() == doctest::Approx(64.f));
      // This one is.
      keys.Off(64);
      CHECK(keys.Settled() == doctest::Approx(64.f));
      keys.Pedal(SOSTENUTO, false);
      CHECK(keys.Settled() == doctest::Approx(60.f));
      keys.Off(60);
      CHECK(keys.Settled() == 0.f);
    }
  }

  // ─── the voice goes away ──────────────────────────────────────────────────

  TEST_CASE("synth mono: all notes off ends the line (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    Keys keys(voice);
    keys.Mono(MONO_RETRIGGER);
    keys.On(60);
    keys.On(64);
    keys.Settled();
    keys.AllOff(1);
    CHECK(keys.Settled() == 0.f);
    // The keys are let go, so their note-offs have nothing to go back to.
    keys.Off(64);
    keys.Off(60);
    CHECK(keys.Settled() == 0.f);
    keys.On(65);
    CHECK(keys.Settled() == doctest::Approx(65.f));
    keys.Off(65);
    CHECK(keys.Settled() == 0.f);
  }

  TEST_CASE("synth mono: a line whose voice is stolen is not heard, and leaves nothing (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
      CAPTURE(mode);
      Keys keys(voice, 1);
      keys.Mono(mode);
      keys.On(60);
      keys.On(64);
      keys.Settled();
      keys.channel = 2;
      keys.On(50); // takes the only voice
      CHECK(keys.Settled() == doctest::Approx(50.f));
      keys.channel = 1;
      keys.Off(64);
      // A retrigger starts the other key anew.
      CHECK(keys.Settled() == doctest::Approx(mode == MONO_RETRIGGER ? 60.f : 50.f));
      keys.Off(60);
      keys.channel = 2;
      keys.Off(50);
      CHECK(keys.Settled() == 0.f);
    }
  }

  TEST_CASE("synth mono: a pause or a stop of the sound leaves no note (#1588)") {
    for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
      Counts counts;
      restartVoice voice(&counts);
      CAPTURE(mode);
      Keys keys(voice);
      keys.Mono(mode);
      keys.On(60);
      keys.On(64);
      keys.Settled();

      // The key goes up in a pause: the line goes back after it.
      keys.intent = YSE::SS_WANTSTOPAUSE;
      keys.Render(4);
      keys.Off(64);
      keys.Render(2);
      keys.intent = YSE::SS_WANTSTOPLAY;
      CHECK(keys.Settled() == doctest::Approx(60.f));

      // Of the keys that go down in a pause only the one with priority starts.
      keys.intent = YSE::SS_WANTSTOPAUSE;
      keys.Render(4);
      const int starts = counts.starts();
      keys.On(65);
      keys.On(67);
      keys.On(69);
      keys.Off(69);
      keys.Render(2);
      keys.intent = YSE::SS_WANTSTOPLAY;
      CHECK(keys.Settled() == doctest::Approx(67.f));
      CHECK(counts.starts() == starts + (mode == MONO_RETRIGGER ? 1 : 0));

      // All of them up in a pause.
      keys.intent = YSE::SS_WANTSTOPAUSE;
      keys.Render(4);
      for (const int note : {60, 65, 67})
        keys.Off(note);
      keys.Render(2);
      keys.intent = YSE::SS_WANTSTOPLAY;
      CHECK(keys.Settled() == 0.f);

      // A stop ends everything, and what was down is forgotten.
      keys.On(60);
      keys.On(64);
      keys.Settled();
      keys.intent = YSE::SS_WANTSTOSTOP;
      keys.Render(BlocksFor(0.1));
      keys.intent = YSE::SS_WANTSTOPLAY;
      CHECK(keys.Settled() == 0.f);
      keys.Off(64);
      CHECK(keys.Settled() == 0.f);
    }
  }

  TEST_CASE("synth mono: any play leaves silence once every key and pedal is up (#1588)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      const TestHelpers::ScopedSampleRate scoped(rate);
      Counts counts;
      pitchVoice plain(&counts, 3);
      restartVoice restarting(&counts, 3);
      keyVoice fixed(&counts, 3);
      samplerVoice sampler;
      sampler.setInstrument(SineInstrument());
      sineVoice sine;
      sine.attack(0.002f).decay(0.01f).sustain(0.5f).release(0.01f);
      for (dspVoice* voice :
           std::initializer_list<dspVoice*>{&plain, &restarting, &fixed, &sampler, &sine}) {
        for (unsigned int seed = 1; seed <= 12; ++seed) {
          Keys keys(*voice, 1 + static_cast<int>(seed % 4), 1 + static_cast<int>(seed % 2));
          std::mt19937 rng(seed);
          const auto pick = [&rng](int n) {
            return static_cast<int>(rng() % static_cast<unsigned>(n));
          };
          for (int i = 0; i < 1500; ++i) {
            keys.channel = 1 + pick(2);
            const int note = 50 + pick(6);
            switch (pick(18)) {
            case 0:
              keys.Mono(static_cast<MONO_MODE>(pick(3)), static_cast<NOTE_PRIORITY>(pick(3)));
              break;
            case 1:
              keys.Glide(0.01f * static_cast<float>(pick(3)), static_cast<GLIDE_MODE>(pick(2)));
              break;
            case 2:
              keys.Legato(pick(2) == 0);
              break;
            case 3:
              keys.Pedal(SUSTAIN, pick(2) == 0);
              break;
            case 4:
              keys.Pedal(SOSTENUTO, pick(2) == 0);
              break;
            case 5:
              if (pick(4) == 0) keys.AllOff(pick(3));
              break;
            case 6:
              keys.intent = pick(3) == 0   ? YSE::SS_WANTSTOSTOP
                            : pick(2) == 0 ? YSE::SS_WANTSTOPAUSE
                                           : YSE::SS_WANTSTOPLAY;
              break;
            case 7:
            case 8:
            case 9:
            case 10:
            case 11:
              keys.Off(note);
              break;
            default:
              keys.On(note, 0.2f + 0.2f * static_cast<float>(pick(5)));
            }
            if (pick(2) == 0) keys.Render(1 + pick(4));
          }
          keys.intent = YSE::SS_WANTSTOPLAY;
          keys.Render(2);
          for (keys.channel = 1; keys.channel <= 2; ++keys.channel) {
            for (int note = 50; note < 56; ++note)
              keys.Off(note);
            keys.Pedal(SUSTAIN, false);
            keys.Pedal(SOSTENUTO, false);
          }
          keys.Render(BlocksFor(0.2));
          CAPTURE(rate);
          CAPTURE(seed);
          CAPTURE(voice->followsPitch());
          CHECK(Peak(keys.Hear(4)) == 0.f);
        }
      }
    }
  }

  // ─── voices that cannot follow ────────────────────────────────────────────

  TEST_CASE("synth mono: a sampled line takes another voice for each note (#1588)") {
    samplerVoice voice;
    voice.setInstrument(SineInstrument());
    // The pitch that sounds, as a key.
    const auto key = [](Keys& keys) {
      keys.Render(BlocksFor(0.06));
      const std::vector<float> heard = keys.Hear(BlocksFor(0.2));
      const std::vector<Reading> readings = Pitches(heard, 20);
      REQUIRE_FALSE(readings.empty());
      // One note alone has an even level.
      CHECK(Peak(heard) == doctest::Approx(0.5f).epsilon(0.02));
      const double own = 0.034 * YSE::SAMPLERATE / (2. * 3.14159265358979);
      return 60. + readings.back().note - Note(own);
    };
    for (const bool slurred : {false, true}) {
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
        CAPTURE(slurred);
        CAPTURE(mode);
        Keys keys(voice, 2);
        keys.Legato(slurred);
        keys.Glide(0.5f); // not for samples
        keys.Mono(mode);
        keys.On(60);
        CHECK(key(keys) == doctest::Approx(60.).epsilon(0.0005));
        keys.On(64);
        CHECK(key(keys) == doctest::Approx(64.).epsilon(0.0005));
        keys.On(67);
        CHECK(key(keys) == doctest::Approx(67.).epsilon(0.0005));
        keys.Off(67);
        CHECK(key(keys) == doctest::Approx(64.).epsilon(0.0005));
        keys.Off(64);
        CHECK(key(keys) == doctest::Approx(60.).epsilon(0.0005));
        keys.Off(60);
        keys.Render(BlocksFor(0.1));
        CHECK(Peak(keys.Hear(4)) == 0.f);
      }
    }
  }

  TEST_CASE("synth mono: two groups of one sampled instrument both go back (#1588)") {
    samplerVoice voice;
    voice.setInstrument(SineInstrument());
    for (const bool slurred : {false, true}) {
      CAPTURE(slurred);
      Keys keys(voice, 2, 2);
      keys.Legato(slurred);
      keys.Mono(MONO_LEGATO);
      keys.On(60);
      keys.Render(BlocksFor(0.06));
      const float both = Peak(keys.Hear(BlocksFor(0.05)));
      CHECK(both == doctest::Approx(1.f).epsilon(0.02));
      keys.On(64);
      keys.Render(BlocksFor(0.06));
      keys.Off(64);
      keys.Render(BlocksFor(0.06));
      CHECK(Peak(keys.Hear(BlocksFor(0.05))) > 0.5f);
      keys.Off(60);
      keys.Render(BlocksFor(0.1));
      CHECK(Peak(keys.Hear(4)) == 0.f);
    }
  }

  // ─── glides ───────────────────────────────────────────────────────────────

  TEST_CASE("synth glide: a voice that only reads getFrequency() glides (#1588)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      Counts counts;
      pitchVoice voice(&counts);
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_OFF}) {
        CAPTURE(mode);
        Keys keys(voice, 2);
        keys.Mono(mode);
        keys.Glide(0.25f);
        keys.On(48);
        CHECK(keys.Render(1) == doctest::Approx(48.f)); // the first one does not glide
        if (mode == MONO_OFF) {
          keys.Off(48);
          keys.Settled();
        }
        keys.On(60);
        const int length = static_cast<int>(0.25f * static_cast<float>(rate));
        for (int at = 0; at < length + 4 * kBlock; at += kBlock) {
          const float line =
              48.f + 12.f * std::min(1.f, static_cast<float>(at) / static_cast<float>(length));
          CHECK(keys.Render(1) == doctest::Approx(line).epsilon(0.0002));
        }
        CHECK(keys.Render(1) == doctest::Approx(60.f));
      }
    }
  }

  TEST_CASE("synth glide: it starts from the pitch of the moment, and takes as long (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    Keys keys(voice, 4);
    keys.Mono(MONO_LEGATO);
    const int blocks = 40;
    keys.Glide(static_cast<float>(blocks * kBlock) / static_cast<float>(YSE::SAMPLERATE) + 1e-5f);
    keys.On(48);
    keys.Render(1);
    keys.On(60);
    CHECK(keys.Render(blocks / 2 + 1) == doctest::Approx(54.f).epsilon(0.001));
    keys.On(84); // halfway: from 54.3, which the next block has
    CHECK(keys.Render(1) == doctest::Approx(54.3f).epsilon(0.001));
    CHECK(keys.Render(blocks / 2) == doctest::Approx((54.3f + 84.f) / 2).epsilon(0.001));
    CHECK(keys.Render(blocks / 2 + 1) == doctest::Approx(84.f));
    // The way back glides too.
    keys.Off(84);
    CHECK(keys.Render(blocks / 2 + 1) == doctest::Approx(72.f).epsilon(0.001));
    CHECK(keys.Render(blocks) == doctest::Approx(60.f));
    // Glides off while one runs: the next note is just there.
    keys.On(72);
    keys.Render(4);
    keys.Glide(0.f);
    keys.On(50);
    CHECK(keys.Render(1) == doctest::Approx(50.f));
  }

  TEST_CASE("synth glide: with GLIDE_HELD only a note that starts while one is held (#1588)") {
    Counts counts;
    restartVoice voice(&counts);
    for (const MONO_MODE mode : {MONO_LEGATO, MONO_OFF}) {
      CAPTURE(mode);
      Keys keys(voice, 4);
      keys.Mono(mode);
      keys.Glide(1.f, GLIDE_HELD);
      keys.On(48);
      keys.Settled();
      keys.Off(48);
      keys.Settled();
      keys.On(60);
      CHECK(keys.Settled() == doctest::Approx(60.f));
      keys.Pedal(SUSTAIN, true);
      keys.Off(60); // held by the pedal
      keys.On(72);
      const float expected = mode == MONO_OFF ? 60.f + 60.f : 60.f;
      CHECK(keys.Render(2) == doctest::Approx(expected).epsilon(0.01));
      keys.Pedal(SUSTAIN, false);
      keys.Off(72);
      CHECK(keys.Settled() == 0.f);
    }
  }

  TEST_CASE("synth glide: chords glide from the note that started last on the channel (#1588)") {
    Counts counts;
    pitchVoice voice(&counts);
    Keys keys(voice, 6);
    keys.On(40);
    keys.On(50);
    keys.Settled();
    keys.Glide(1.f);
    keys.channel = 2;
    keys.On(70); // the first note of its channel
    CHECK(keys.Settled() == doctest::Approx(40.f + 50.f + 70.f));
    keys.channel = 1;
    keys.On(80); // from 50
    CHECK(keys.Render(1) == doctest::Approx(160.f + 50.f));
    CHECK(keys.Render(BlocksFor(1.) + 2) == doctest::Approx(160.f + 80.f));

    // After a stop a note is a first one again.
    keys.intent = YSE::SS_WANTSTOSTOP;
    keys.Render(BlocksFor(0.1));
    keys.intent = YSE::SS_WANTSTOPLAY;
    keys.On(60);
    CHECK(keys.Settled() == doctest::Approx(60.f));
  }

  TEST_CASE("synth glide: a sine has no steps at the block boundaries (#1588)") {
    struct Slide {
      int from, to, blocks;
    };
    for (const unsigned int rate : {44100u, 48000u}) {
      const TestHelpers::ScopedSampleRate scoped(rate);
      // A slow one, and one so fast that a step per block would be three semitones.
      for (const Slide& slide : {Slide{76, 88, 750}, Slide{84, 48, 12}}) {
        CAPTURE(rate);
        CAPTURE(slide.blocks);
        sineVoice voice;
        voice.attack(0.001f).decay(0.001f).sustain(1.f).release(0.01f);
        Keys keys(voice);
        keys.Mono(MONO_LEGATO);
        const double length = slide.blocks * kBlock;
        keys.Glide(static_cast<float>((length + 0.5) / rate));
        keys.On(slide.from);
        keys.Render(BlocksFor(0.05));
        keys.On(slide.to);
        const std::vector<double> crossings = Crossings(keys.Hear(slide.blocks));
        REQUIRE(crossings.size() > 8);
        // The cycles up to each sample when the pitch moves on every one. Between two
        // rising zero crossings there is one cycle, everywhere.
        std::vector<double> total(1, 0.);
        for (int i = 0; i <= slide.blocks * kBlock; ++i) {
          const double note = slide.from + (slide.to - slide.from) * i / length;
          total.push_back(total.back() + Hz(note) / rate);
        }
        const auto cycles = [&total](double at) {
          const auto i = static_cast<std::size_t>(at);
          return total[i] + (at - static_cast<double>(i)) * (total[i + 1] - total[i]);
        };
        // Rounding of the pitch adds up over the cycles, to 0.01 cents at most.
        double most = 0.;
        for (std::size_t i = 0; i < crossings.size(); ++i) {
          const double count = static_cast<double>(i);
          const double since = cycles(crossings[i]) - cycles(crossings[0]);
          most = std::max(most, std::fabs(since - count) - 6e-6 * count);
        }
        CHECK(most < 0.002);
      }
    }
  }

  // ─── positions ────────────────────────────────────────────────────────────

  TEST_CASE("synth mono: the line keeps its place, and a handler hears the starts (#1588)") {
    Counts counts;
    pitchVoice plain(&counts);
    restartVoice restarting(&counts);
    for (dspVoice* voice : std::initializer_list<dspVoice*>{&plain, &restarting}) {
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
        CAPTURE(mode);
        CAPTURE(voice->restarts());
        Keys keys(*voice);
        keys.Mono(mode);
        keys.On(60);
        keys.Render(2);
        messageObject m = Message(NOTE_POSITION);
        m.notePosition = {1, 60, 3.f, 0.f, 1.f};
        keys.impl.sendMessage(m);
        keys.Render(2);
        keys.On(64);
        keys.Settled();
        CHECK(keys.impl.getVoicePosition(1, 64).x == doctest::Approx(3.f));
        // It is found by its new note.
        m.notePosition = {1, 64, -2.f, 0.f, 1.f};
        keys.impl.sendMessage(m);
        keys.Render(2);
        CHECK(keys.impl.getVoicePosition(1, 64).x == doctest::Approx(-2.f));

        int started = 0;
        countingHandler handler(&started);
        implementationObject impl(nullptr);
        impl.setPositionHandler(&handler);
        impl.addVoiceGroup(voice, 2, 0, 0, 127);
        impl.setup();
        SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
        messageObject mono = Message(MONO);
        mono.mono = {mode, PRIORITY_LAST};
        impl.sendMessage(mono);
        for (const int note : {60, 64, 67}) {
          messageObject on = Message(NOTE_ON);
          on.noteOn = {1, note, 1.f};
          impl.sendMessage(on);
          for (int i = 0; i < 5; ++i)
            impl.getOutputSource().process(intent);
        }
        CHECK(started == (mode == MONO_LEGATO ? 1 : 3));
        CHECK(impl.getVoicePosition(1, 67).x == doctest::Approx(mode == MONO_LEGATO ? 60.f : 67.f));
      }
    }
  }

  // ─── the audio thread ─────────────────────────────────────────────────────

  TEST_CASE("synth mono: lines and glides do not allocate (#1588)") {
    Counts counts;
    pitchVoice plain(&counts);
    sineVoice sine;
    vaVoice va;
    wavetableVoice wavetable;
    fmVoice fm;
    samplerVoice sampler;
    sampler.setInstrument(SineInstrument());
    for (dspVoice* voice :
         std::initializer_list<dspVoice*>{&plain, &sine, &va, &wavetable, &fm, &sampler}) {
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
        Keys keys(*voice, 3);
        keys.Mono(mode, PRIORITY_HIGHEST);
        keys.Glide(0.02f);
        for (int i = 0; i < 4; ++i) {
          for (const int note : {60, 64, 67})
            keys.On(note);
          keys.Pedal(SUSTAIN, i % 2 == 0);
          for (const int note : {67, 64})
            keys.Off(note);
        }
        const TestHelpers::ProbeScope probe;
        keys.Render(20);
        CHECK(TestHelpers::g_alloc_count.load() == 0);
      }
    }
  }

  // ─── the envelope ─────────────────────────────────────────────────────────

  TEST_CASE("ADSRenvelope: restart goes on from the present level (#1588)") {
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const TestHelpers::ScopedSampleRate scoped(rate);
      YSE::DSP::ADSRenvelope env;
      env.addPoint({0.f, 0.f, 1.f});
      env.addPoint({0.1f, 1.f, 1.f});
      env.addPoint({0.2f, 0.4f, 1.f, true, false});
      env.addPoint({0.3f, 0.4f, 1.f, false, true});
      env.addPoint({0.4f, 0.f, 1.f});
      env.generate();
      const auto run = [&env](YSE::DSP::ADSRenvelope::STATE state, double seconds) {
        float last = 0.f;
        const int blocks = BlocksFor(seconds);
        for (int i = 0; i < blocks; ++i) {
          YSE::DSP::buffer& out = env(i == 0 ? state : YSE::DSP::ADSRenvelope::RESUME);
          last = out.getPtr()[kBlock - 1];
        }
        return last;
      };
      // In the sustain, halfway the release, and at the end of it.
      for (const double release : {0., 0.05, 0.3}) {
        CAPTURE(release);
        float level = run(YSE::DSP::ADSRenvelope::ATTACK, 0.35);
        CHECK(level == doctest::Approx(0.4f).epsilon(0.02));
        if (release > 0.) level = run(YSE::DSP::ADSRenvelope::RELEASE, release);
        env.restart();
        const float* p = env(YSE::DSP::ADSRenvelope::RESUME).getPtr();
        CHECK(p[0] == doctest::Approx(level).epsilon(0.01));
        // Up, as fast as the attack.
        CHECK(p[100] - p[0] ==
              doctest::Approx(100.f / (0.1f * static_cast<float>(rate))).epsilon(0.02));
        // And then the rest of it.
        CHECK(run(YSE::DSP::ADSRenvelope::RESUME, 0.4) == doctest::Approx(0.4f).epsilon(0.02));
        run(YSE::DSP::ADSRenvelope::RELEASE, 0.5);
      }
    }
  }
}

// ─── every voice type, behind a sound ─────────────────────────────────────────

namespace {

  // Insert on the sound of a synth: keeps the sum of what it hears.
  class Ear final : public YSE::DSP::dspObject {
  public:
    std::vector<float> mix;
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      const std::size_t start = mix.size();
      mix.resize(start + YSE::STANDARD_BUFFERSIZE);
      for (auto& channel : buffer) {
        for (std::size_t i = 0; i < YSE::STANDARD_BUFFERSIZE; i++)
          mix[start + i] += channel.getPtr()[i];
      }
    }
  };

  void Pump(int blocks) {
    for (int i = 0; i < blocks; i++) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
  }

  // A line behind a sound that plays.
  struct Lead {
    Ear ear;
    YSE::synth syn;
    YSE::sound snd;

    explicit Lead(dspVoice& voice, int voices = 4) {
      syn.create().addVoices(voice, voices);
      snd.create(syn);
      snd.setDSP(&ear);
      REQUIRE(TestHelpers::pacedPump(
          2000, [&] { return syn.getNumVoices() == voices; }, [] { Pump(1); }, 2));
      snd.play();
      Pump(8);
    }
    ~Lead() {
      snd.setDSP(nullptr);
      snd.stop();
      Pump(4);
    }
    Lead(const Lead&) = delete;
    Lead& operator=(const Lead&) = delete;

    std::vector<float> Hear(double seconds) {
      ear.mix.clear();
      Pump(BlocksFor(seconds));
      return ear.mix;
    }
  };

  void BuildPatch(YSE::patcher& patch) {
    YSE::pHandle* note = patch.CreateObject(".voice");
    YSE::pHandle* mtof = patch.CreateObject(".mtof");
    YSE::pHandle* sine = patch.CreateObject("~sine");
    YSE::pHandle* env = patch.CreateObject("~adsr", "10 100 0.4 100 1");
    YSE::pHandle* level = patch.CreateObject("~*");
    patch.Connect(note, 0, mtof, 0);
    patch.Connect(mtof, 0, sine, 0);
    patch.Connect(note, 2, env, 0);
    patch.Connect(sine, 0, level, 0);
    patch.Connect(env, 0, level, 1);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patch.Connect(env, 0, patch.CreateObject("~thispoly"), 0);
  }

  // Runs `test` for each type of voice, at both rates, in an engine of its own. They
  // all play a sine, with an attack, a decay to a lower level and a release.
  void ForEachVoice(const std::function<void(const std::string&, dspVoice&)>& test) {
    const unsigned int requested = YSE::System().requestSampleRate();
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      YSE::System().close();
      YSE::System().requestSampleRate(rate);
      if (!YSE::System().initOffline()) break;
      REQUIRE(YSE::SAMPLERATE == rate);

      {
        sineVoice voice;
        voice.attack(0.01f).decay(0.1f).sustain(0.4f).release(0.1f);
        test("sine", voice);
      }
      {
        vaVoice voice;
        vaParams& p = voice.parameters();
        p.oscWave[0] = VA_SINE;
        for (int i = 1; i < vaParams::kNumOsc; i++)
          p.oscLevel[i] = 0.f;
        p.cutoff = 18000.f;
        p.filterEnvAmount = 0.f;
        p.ampAttack = 0.01f;
        p.ampDecay = 0.1f;
        p.ampSustain = 0.4f;
        p.ampRelease = 0.1f;
        test("va", voice);
      }
      {
        wavetableVoice voice;
        wavetableParams& p = voice.parameters();
        p.oscPosition[0] = 0.f; // a sine
        // Past the filter: that rings at -118 dB before a note comes through, and the pitch
        // is read from zero crossings.
        p.oscRoute[0] = YSE::SYNTH::WAVETABLE_DIRECT;
        p.ampAttack = 0.01f;
        p.ampDecay = 0.1f;
        p.ampSustain = 0.4f;
        p.ampRelease = 0.1f;
        test("wavetable", voice);
      }
      {
        fmVoice voice;
        YSE::SYNTH::fmOperator& op = voice.parameters().op[0];
        const uint8_t rates[4] = {75, 60, 99, 55};
        const uint8_t levels[4] = {99, 85, 85, 0};
        std::copy(rates, rates + 4, op.egRate);
        std::copy(levels, levels + 4, op.egLevel);
        op.keyVelSens = 3;
        test("fm", voice);
      }
      {
        YSE::patcher patch;
        patch.create(1);
        BuildPatch(patch);
        patcherVoice voice(patch);
        test("patch", voice);
      }
      Pump(4);
    }
    YSE::System().close();
    YSE::System().requestSampleRate(requested);
  }

} // namespace

TEST_SUITE("synthmono") {

  TEST_CASE("synth mono: neither a legato nor a restart jumps, for every voice (#1588)") {
    ForEachVoice([](const std::string& name, dspVoice& voice) {
      CAPTURE(name);
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_RETRIGGER}) {
        CAPTURE(mode);
        Lead lead(voice);
        lead.syn.mono(mode);
        lead.syn.noteOn(1, 60, 0.9f);
        const std::vector<float> attack = lead.Hear(0.3);
        const std::vector<float> steady = lead.Hear(0.05);
        const float peak = Peak(attack);
        REQUIRE(peak > 0.05f);

        // Two notes over it, and the way back, at places in the wave that differ.
        std::vector<float> heard;
        const auto hear = [&](double seconds) {
          const std::vector<float> more = lead.Hear(seconds);
          heard.insert(heard.end(), more.begin(), more.end());
          return Peak(more);
        };
        lead.syn.noteOn(1, 62, 0.9f);
        const float second = hear(0.05);
        hear(0.0701);
        lead.syn.noteOn(1, 64, 0.5f);
        hear(0.0907);
        lead.syn.noteOff(1, 64);
        hear(0.0803);
        lead.syn.noteOff(1, 62);
        hear(0.1);

        // The steepest that a sine of this level goes, at the highest pitch, and a bit
        // for the attack.
        const double slope = 2. * 3.14159265358979 * Hz(64) / YSE::SAMPLERATE;
        CHECK(Step(heard) < 1.15 * slope * std::max(peak, Peak(heard)));

        // The envelope goes on in the one and starts again in the other.
        CHECK(Peak(steady) < 0.6f * peak);
        CHECK(second == doctest::Approx(mode == MONO_LEGATO ? Peak(steady) : peak).epsilon(0.1));

        // One voice, whatever is down.
        const std::vector<Reading> readings = Pitches(lead.Hear(0.1), 8);
        REQUIRE_FALSE(readings.empty());
        CHECK(readings.back().note == doctest::Approx(60.).epsilon(0.0005));

        lead.syn.noteOff(1, 60);
        lead.Hear(1.);
        CHECK(Peak(lead.Hear(0.05)) < 1e-4f);
      }
    });
  }

  TEST_CASE("synth glide: every voice follows the line and arrives on pitch (#1588)") {
    ForEachVoice([](const std::string& name, dspVoice& voice) {
      CAPTURE(name);
      for (const MONO_MODE mode : {MONO_LEGATO, MONO_OFF}) {
        CAPTURE(mode);
        for (const std::pair<int, int>& keys : {std::pair{57, 69}, std::pair{72, 60}}) {
          CAPTURE(keys.first);
          Lead lead(voice);
          lead.syn.mono(mode).glide(0.5f);
          lead.syn.noteOn(1, keys.first, 0.9f);
          lead.Hear(0.2);
          if (mode == MONO_OFF) {
            lead.syn.noteOff(1, keys.first);
            lead.Hear(1.);
          }
          lead.syn.noteOn(1, keys.second, 0.9f);
          const std::vector<float> heard = lead.Hear(0.7);
          // In a line, so halfway at half its time.
          CHECK(MostOff(heard, keys.first, keys.second, 0.5) < 5.);
          const std::vector<Reading> readings = Pitches(lead.Hear(0.2), 16);
          REQUIRE_FALSE(readings.empty());
          CHECK(100. * std::fabs(readings.back().note - keys.second) < 1.);
        }
      }
    });
  }
}
