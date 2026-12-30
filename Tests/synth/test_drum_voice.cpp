// Tests for SYNTH::drumVoice (YseEngine/synth/drumVoice.hpp), issue #1600: the drum of
// each note, its settings by name, what stops a hit and what does not, the hats, and a
// roll with too few voices. The drums themselves are tested in Tests/dsp/test_drums.cpp.
// Without an engine; the parameters over the bus are tested in test_synth_bus.cpp, and
// the C API, the positions and a clip in test_c_api_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dsp/drums/handClap.hpp"
#include "dsp/drums/hiHat.hpp"
#include "dsp/drums/kickDrum.hpp"
#include "dsp/drums/snareDrum.hpp"
#include "dsp/drums/tomDrum.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "synth/drumVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/voiceFactory.hpp"
#include "utils/misc.hpp"

namespace {

  using namespace YSE::SYNTH;
  using TestHelpers::ScopedSampleRate;
  using YSE::SOUND_STATUS;
  using YSE::DSP::drum;

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr int KICK = 36;
  constexpr int SNARE = 38;
  constexpr int CLAP = 39;
  constexpr int CLOSED = 42;
  constexpr int PEDAL = 44;
  constexpr int OPEN = 46;

  std::size_t Samples(double seconds) {
    return static_cast<std::size_t>(seconds * YSE::SAMPLERATE);
  }

  float Peak(const std::vector<float>& x, std::size_t from = 0, std::size_t to = SIZE_MAX) {
    float peak = 0.f;
    for (std::size_t i = from; i < std::min(to, x.size()); ++i)
      peak = std::max(peak, std::fabs(x[i]));
    return peak;
  }

  // The highest step from one sample to the next, which a click makes high.
  float Steepest(const std::vector<float>& x, std::size_t from = 1, std::size_t to = SIZE_MAX) {
    float most = 0.f;
    for (std::size_t i = std::max<std::size_t>(from, 1); i < std::min(to, x.size()); ++i)
      most = std::max(most, std::fabs(x[i] - x[i - 1]));
    return most;
  }

  double Level(const std::vector<float>& x) {
    double power = 0.0;
    for (const float sample : x)
      power += static_cast<double>(sample) * sample;
    return std::sqrt(power / static_cast<double>(x.size()));
  }

  // How bright it is: the level of its slope over its own.
  double Brightness(const std::vector<float>& x) {
    std::vector<float> slope;
    for (std::size_t i = 1; i < x.size(); ++i)
      slope.push_back(x[i] - x[i - 1]);
    return Level(slope) / Level(x);
  }

  void Set(drumVoice& voice, const std::string& name, float value) {
    REQUIRE(voice.parameterList()->set(name, value));
  }

  // One voice, played as the synth does but without its keyboard.
  std::vector<float> Hit(drumVoice& prototype, int note, double seconds, float velocity = 1.f) {
    const std::unique_ptr<dspVoice> voice(prototype.clone());
    voice->frequency(static_cast<float>(note));
    voice->velocity(velocity);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    std::vector<float> out;
    while (out.size() < Samples(seconds)) {
      voice->process(intent);
      const float* samples = voice->samples[0].getPtr();
      out.insert(out.end(), samples, samples + N);
    }
    return out;
  }

  std::vector<float> Hit(drum& d, double seconds, float velocity = 1.f) {
    std::vector<float> out;
    d.trigger(velocity);
    while (out.size() < Samples(seconds)) {
      const float* samples = d.process().getPtr();
      out.insert(out.end(), samples, samples + N);
    }
    return out;
  }

  // A synth with a kit and no engine, played by hand.
  struct Keys {
    implementationObject impl{nullptr};
    std::vector<float> out; // what it rendered

    explicit Keys(drumVoice& kit, int voices = 8, int channel = 0) {
      impl.addVoiceGroup(&kit, voices, channel, 0, 127);
      impl.setup();
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      impl.getOutputSource().process(intent);
    }
    static messageObject Message(MESSAGE id) {
      messageObject m;
      m.ID = id;
      return m;
    }
    void On(int note, float velocity = 1.f, int channel = 1) {
      messageObject m = Message(NOTE_ON);
      m.noteOn = {channel, note, velocity};
      impl.sendMessage(m);
    }
    void Off(int note, int channel = 1) {
      messageObject m = Message(NOTE_OFF);
      m.noteOff = {channel, note, 0.f};
      impl.sendMessage(m);
    }
    void AllOff(int channel) {
      messageObject m = Message(ALL_NOTES_OFF);
      m.allOff = {channel};
      impl.sendMessage(m);
    }
    void Control(int number, float value, int channel = 1) {
      messageObject m = Message(CONTROLLER);
      m.cc = {channel, number, value};
      impl.sendMessage(m);
    }
    void Bend(float value) {
      messageObject m = Message(PITCH_WHEEL);
      m.wheel = {1, value};
      impl.sendMessage(m);
    }
    // Renders `seconds` and returns where that starts in `out`. The panner keeps the power
    // of a note, however many speakers there are.
    std::size_t Render(double seconds) {
      const std::size_t start = out.size();
      while (out.size() < start + Samples(seconds)) {
        SOUND_STATUS intent = YSE::SS_PLAYING;
        impl.getOutputSource().process(intent);
        std::vector<YSE::DSP::buffer>& bed = impl.getOutputSource().samples;
        for (UInt s = 0; s < N; ++s) {
          float power = 0.f;
          for (YSE::DSP::buffer& channel : bed)
            power += channel.getPtr()[s] * channel.getPtr()[s];
          out.push_back(std::copysign(std::sqrt(power), bed[0].getPtr()[s]));
        }
      }
      return start;
    }
    // The peak of the next `seconds`, after `skip`.
    float PeakOf(double seconds, double skip = 0.0) {
      const std::size_t start = Render(skip + seconds);
      return Peak(out, start + Samples(skip));
    }
  };

  // A kick that is a sine without a click, so that any click is that of the synth.
  void MakeSmooth(drumVoice& kit) {
    Set(kit, "kick_click", 0.f);
    Set(kit, "kick_drive", 0.f);
    Set(kit, "kick_drop", 0.f);
    Set(kit, "kick_pitch", 60.f);
    Set(kit, "kick_decay", 1.f);
  }

} // namespace

TEST_SUITE("synth") {

  TEST_CASE("drum voice: the parameters are those of the drums, and a level for each (#1600)") {
    drumVoice kit;
    const auto list = kit.parameterList();
    REQUIRE(list != nullptr);
    YSE::DSP::kickDrum kick;
    YSE::DSP::snareDrum snare;
    YSE::DSP::handClap clap;
    YSE::DSP::hiHat hat;
    YSE::DSP::tomDrum tom;
    const std::vector<std::pair<std::string, const drum*>> drums = {
        {"kick_", &kick},      {"snare_", &snare},  {"clap_", &clap},
        {"hat_closed_", &hat}, {"hat_open_", &hat}, {"tom_", &tom}};
    std::size_t count = 1; // the variation
    for (const auto& [prefix, d] : drums) {
      CHECK(list->find(prefix + "level") >= 0);
      ++count;
      for (UInt i = 0; i < d->settings(); ++i) {
        const YSE::DSP::drumSetting& s = d->setting(i);
        const std::string name = prefix + s.name;
        CAPTURE(name);
        const int index = list->find(name);
        if (i == drum::VARIATION) {
          CHECK(index == -1);
          continue;
        }
        REQUIRE(index >= 0);
        ++count;
        CHECK(list->info(index)->minimum == s.lowest);
        CHECK(list->info(index)->maximum == s.highest);
        CHECK(list->info(index)->unit == s.unit);
        if (name != "hat_open_decay" && name != "tom_pitch")
          CHECK(list->info(index)->defaultValue == s.initial);
      }
    }
    CHECK(list->find("variation") >= 0);
    CHECK(static_cast<std::size_t>(list->size()) == count);
    // An open hat is longer than a closed one.
    CHECK(list->info(list->find("hat_open_decay"))->defaultValue >
          4.f * list->info(list->find("hat_closed_decay"))->defaultValue);

    const std::unique_ptr<dspVoice> made(createVoice(VOICE_DRUMS));
    CHECK(dynamic_cast<drumVoice*>(made.get()) != nullptr);
    CHECK_FALSE(kit.followsPitch());
  }

  TEST_CASE("drum voice: each note has the sound of its class (#1600)") {
    for (const UInt sampleRate : RATES) {
      CAPTURE(sampleRate);
      const ScopedSampleRate rate(sampleRate);
      drumVoice kit;
      const auto list = kit.parameterList();
      for (int i = 0; i < list->size(); ++i)
        if (list->info(i)->name.find("_level") != std::string::npos) list->set(i, 1.f);

      // Without noise a hit is the same each time, so these are equal to the sample.
      Set(kit, "kick_decay", 0.3f);
      Set(kit, "kick_drop", 40.f);
      Set(kit, "kick_drive", 0.7f);
      YSE::DSP::kickDrum kick;
      kick.decay(0.3f).drop(40.f).drive(0.7f);
      Set(kit, "snare_pitch", 220.f);
      Set(kit, "snare_snap", 0.f);
      YSE::DSP::snareDrum snare;
      snare.pitch(220.f).snap(0.f);
      for (const float velocity : {1.f, 0.4f}) {
        CAPTURE(velocity);
        kick.clear();
        const std::vector<float> expected = Hit(kick, 0.3, velocity);
        CHECK(Peak(expected) > 0.05f);
        CHECK(Hit(kit, 35, 0.3, velocity) == expected);
        CHECK(Hit(kit, 36, 0.3, velocity) == expected);
        snare.clear();
        const std::vector<float> body = Hit(snare, 0.3, velocity);
        CHECK(Peak(body) > 0.01f);
        CHECK(Hit(kit, 38, 0.3, velocity) == body);
        CHECK(Hit(kit, 40, 0.3, velocity) == body);
      }

      // Six toms, each at its own distance.
      Set(kit, "tom_pitch", 90.f);
      Set(kit, "tom_noise", 0.f);
      const std::vector<std::pair<int, float>> toms = {{41, 0.f},  {43, 3.f},  {45, 7.f},
                                                       {47, 10.f}, {48, 12.f}, {50, 15.f}};
      for (const auto& [note, semitones] : toms) {
        CAPTURE(note);
        YSE::DSP::tomDrum tom;
        tom.pitch(90.f * std::exp2(semitones / 12.f)).noise(0.f);
        CHECK(Hit(kit, note, 0.3) == Hit(tom, 0.3));
      }

      // The hats and the clap have other noise in each hit: as loud and as bright.
      const auto alike = [&kit](int note, drum& d) {
        CAPTURE(note);
        std::vector<float> mine;
        std::vector<float> its;
        for (int i = 0; i < 8; ++i) {
          const std::vector<float> a = Hit(kit, note, 0.4);
          const std::vector<float> b = Hit(d, 0.4);
          mine.insert(mine.end(), a.begin(), a.end());
          its.insert(its.end(), b.begin(), b.end());
        }
        CHECK(Level(mine) == doctest::Approx(Level(its)).epsilon(0.15));
        CHECK(Brightness(mine) == doctest::Approx(Brightness(its)).epsilon(0.1));
      };
      Set(kit, "hat_closed_brightness", 0.2f);
      Set(kit, "hat_open_decay", 0.3f);
      Set(kit, "clap_pitch", 700.f);
      YSE::DSP::hiHat closed;
      closed.brightness(0.2f);
      alike(CLOSED, closed);
      alike(PEDAL, closed);
      YSE::DSP::hiHat open;
      open.decay(0.3f);
      alike(OPEN, open);
      YSE::DSP::handClap clap;
      clap.pitch(700.f);
      alike(CLAP, clap);
    }
  }

  TEST_CASE("drum voice: another note is silent and takes no voice (#1600)") {
    const ScopedSampleRate rate(48000);
    drumVoice kit;
    MakeSmooth(kit);
    // Also without a synth.
    for (const int note : {0, 34, 37, 49, 51, 127}) {
      CAPTURE(note);
      CHECK(Peak(Hit(kit, note, 0.05)) == 0.f);
    }
    const std::unique_ptr<dspVoice> voice(kit.clone());
    voice->frequency(60.f);
    voice->velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    voice->process(intent);
    CHECK(intent == YSE::SS_STOPPED);

    Keys keys(kit, 1);
    for (int note = 0; note < 128; ++note)
      if (note < 35 || note > 50 || note == 37 || note == 49) keys.On(note);
    keys.On(KICK, 0.f);
    CHECK(keys.PeakOf(0.1) == 0.f);
    // They do not take the only voice from a hit that sounds.
    keys.On(KICK);
    keys.Render(0.05);
    keys.On(60);
    keys.On(37);
    keys.Render(0.2);
    Keys alone(kit, 1);
    alone.Render(0.1);
    alone.On(KICK);
    alone.Render(0.05);
    alone.Render(0.2);
    CHECK(keys.out == alone.out);
  }

  TEST_CASE("drum voice: a key that comes up and the pedals do nothing, all notes off stops it "
            "(#1600)") {
    for (const UInt sampleRate : RATES) {
      CAPTURE(sampleRate);
      const ScopedSampleRate rate(sampleRate);
      drumVoice kit;
      MakeSmooth(kit);
      const auto play = [&kit](const std::function<void(Keys&)>& then) {
        auto keys = std::make_unique<Keys>(kit);
        keys->On(KICK);
        keys->Render(0.05);
        then(*keys);
        keys->Render(0.6);
        return keys->out;
      };
      const std::vector<float> rings = play([](Keys&) {});
      CHECK(Peak(rings, Samples(0.5)) > 0.02f);
      CHECK(play([](Keys& k) { k.Off(KICK); }) == rings);
      CHECK(play([](Keys& k) {
              k.Control(64, 1.f);
              k.Off(KICK);
              k.Control(64, 0.f);
              k.Control(66, 1.f);
              k.Control(66, 0.f);
            }) == rings);
      CHECK(play([](Keys& k) { k.Bend(1.f); }) == rings);

      // Whether its key is down or not. 123 and allNotesOff() let other voices release.
      for (const bool down : {true, false}) {
        for (const int how : {0, 1, 2, 3}) {
          CAPTURE(down);
          CAPTURE(how);
          const std::vector<float> stopped = play([&](Keys& k) {
            if (!down) k.Off(KICK);
            how == 0   ? k.Control(123, 0.f)
            : how == 1 ? k.Control(120, 0.f)
            : how == 2 ? k.AllOff(0)
                       : k.AllOff(1);
          });
          const std::size_t off = (Samples(0.05) + N - 1) / N * N;
          CHECK(Peak(stopped, off + Samples(0.01)) == 0.f);
          CHECK(Peak(stopped, off) > 0.02f); // not cut off
          CHECK(Steepest(stopped) < 1.5f * Steepest(rings));
        }
        // Another channel does not stop it.
        CHECK(play([&](Keys& k) {
                if (!down) k.Off(KICK);
                k.Control(123, 0.f, 2);
                k.AllOff(3);
              }) == rings);
      }
      // A hit that comes after it in the same block sounds.
      Keys keys(kit);
      keys.On(KICK);
      keys.AllOff(1);
      CHECK(keys.PeakOf(0.1) == 0.f);
      keys.AllOff(1);
      keys.On(KICK);
      CHECK(keys.PeakOf(0.1) > 0.3f);
    }
  }

  TEST_CASE("drum voice: a closed hat stops the open one of its channel (#1600)") {
    for (const UInt sampleRate : RATES) {
      CAPTURE(sampleRate);
      const ScopedSampleRate rate(sampleRate);
      drumVoice kit;
      Set(kit, "hat_open_decay", 2.f);
      Set(kit, "hat_closed_level", 0.f); // so only the open one is heard
      for (const int by : {CLOSED, PEDAL}) {
        CAPTURE(by);
        Keys keys(kit);
        keys.On(OPEN);
        const std::size_t start = keys.Render(0.2);
        keys.Off(OPEN); // it rings on
        CHECK(keys.PeakOf(0.05) > 0.05f);
        keys.On(by);
        const std::size_t stop = keys.Render(0.2);
        CHECK(Peak(keys.out, stop, stop + Samples(0.002)) > 0.02f); // it fades
        CHECK(Peak(keys.out, stop + Samples(0.01)) == 0.f);
        CHECK(Steepest(keys.out, stop) <= Steepest(keys.out, start, stop));
        // The next open one sounds.
        keys.On(OPEN);
        CHECK(keys.PeakOf(0.1) > 0.05f);

        // In one block the order counts.
        keys.On(by);
        keys.Render(0.1);
        keys.On(OPEN);
        keys.On(by);
        CHECK(keys.PeakOf(0.2) == 0.f);
        keys.On(by);
        keys.On(OPEN);
        CHECK(keys.PeakOf(0.2, 0.1) > 0.05f);

        // Not on another channel, for voices that play them all.
        keys.On(by, 1.f, 2);
        CHECK(keys.PeakOf(0.2, 0.05) > 0.02f);
        keys.On(OPEN, 1.f, 2);
        keys.On(by, 1.f, 1);
        CHECK(keys.PeakOf(0.2, 0.05) > 0.02f);
        keys.On(by, 1.f, 2);
        CHECK(keys.PeakOf(0.2, 0.01) == 0.f);

        // One that waits for a voice is stopped too.
        Keys one(kit, 1);
        one.On(OPEN);
        one.Render(0.1);
        one.On(OPEN);
        one.On(by);
        CHECK(one.PeakOf(0.2, 0.015) == 0.f);
      }
      // No other drum does.
      Keys keys(kit);
      keys.On(OPEN);
      keys.Render(0.1);
      Set(kit, "kick_level", 0.f);
      keys.On(KICK);
      CHECK(keys.PeakOf(0.1, 0.05) > 0.05f);
      Set(kit, "kick_level", 0.8f);
    }
  }

  TEST_CASE("drum voice: a roll with fewer voices than hits has no clicks (#1600)") {
    for (const UInt sampleRate : RATES) {
      CAPTURE(sampleRate);
      const ScopedSampleRate rate(sampleRate);
      drumVoice kit;
      MakeSmooth(kit);
      const auto roll = [&kit](int voices) {
        auto keys = std::make_unique<Keys>(kit, voices);
        for (int i = 0; i < 40; ++i) {
          keys->On(KICK, i % 2 == 0 ? 1.f : 0.7f);
          keys->Render(0.012);
          keys->Off(KICK);
          keys->Render(0.025);
        }
        return keys;
      };
      const float steepest = Steepest(roll(40)->out);
      for (const int voices : {1, 2, 3}) {
        CAPTURE(voices);
        const std::unique_ptr<Keys> few = roll(voices);
        // A sine of 60 Hz rises by 0.008 of its peak in a sample, and a fade of 5 ms that
        // starts at the peak falls by 0.0045 of it.
        CHECK(Steepest(few->out) < 1.5f * steepest);
        // Every hit is heard.
        for (int i = 1; i < 40; ++i) {
          CAPTURE(i);
          const std::size_t hit = few->out.size() * static_cast<std::size_t>(i) / 40;
          CHECK(Peak(few->out, hit, hit + Samples(0.03)) > 0.2f);
        }
      }
      // Other drums take the voices of each other in the same way.
      Keys keys(kit, 2);
      for (int i = 0; i < 60; ++i) {
        keys.On(i % 3 == 0 ? KICK : i % 3 == 1 ? 45 : 50);
        keys.Render(0.01);
      }
      CHECK(Peak(keys.out) < 2.f);
      CHECK(keys.PeakOf(0.05) > 0.05f);
    }
  }

  TEST_CASE("drum voice: a setting changes a hit that sounds (#1600)") {
    const ScopedSampleRate rate(48000);
    drumVoice kit;
    MakeSmooth(kit);
    Keys keys(kit);
    keys.On(KICK);
    keys.Render(0.1);
    const float before = keys.PeakOf(0.05);
    CHECK(before > 0.3f);
    // The level goes there in one block, not at once.
    const float slope = Steepest(keys.out);
    Set(kit, "kick_level", 0.f);
    const std::size_t change = keys.Render(0.05);
    CHECK(Peak(keys.out, change + N) == 0.f);
    CHECK(Steepest(keys.out, change) < 2.5f * slope);
    Set(kit, "kick_level", 0.8f);
    CHECK(keys.PeakOf(0.05) > 0.1f);
    Set(kit, "kick_decay", 0.05f);
    CHECK(keys.PeakOf(0.05, 0.1) < 0.001f);

    // Those of another drum do nothing.
    Set(kit, "kick_decay", 1.f);
    const std::vector<float> plain = Hit(kit, KICK, 0.2);
    for (const char* const name : {"tom_pitch", "snare_level", "hat_open_decay", "clap_decay"})
      Set(kit, name, 0.f);
    CHECK(Hit(kit, KICK, 0.2) == plain);

    // The variation is one for the whole kit.
    Set(kit, "variation", 1.f);
    CHECK(Hit(kit, KICK, 0.2) != plain);
    Set(kit, "tom_noise", 0.f);
    CHECK(Hit(kit, 45, 0.2) != Hit(kit, 45, 0.2));
  }

  TEST_CASE("drum voice: the mono modes and a glide leave a hit alone (#1600)") {
    const ScopedSampleRate rate(48000);
    drumVoice kit;
    MakeSmooth(kit);
    Set(kit, "tom_noise", 0.f); // that differs between two synths
    Keys plain(kit);
    Keys mono(kit);
    messageObject m = Keys::Message(MONO);
    m.mono = {MONO_LEGATO, PRIORITY_LAST};
    mono.impl.sendMessage(m);
    m = Keys::Message(GLIDE);
    m.glide = {0.2f, GLIDE_ALWAYS};
    mono.impl.sendMessage(m);
    m = Keys::Message(LEGATO);
    m.legato = {true, 0.1f, 0.05f, 0.1f};
    mono.impl.sendMessage(m);
    for (Keys* keys : {&plain, &mono}) {
      keys->On(KICK);
      keys->Render(0.05);
      keys->On(45);
      keys->Render(0.3);
    }
    CHECK(plain.out == mono.out);
  }

  TEST_CASE("drum voice: clones share the settings, and each has noise of its own that "
            "RandomSeed() repeats (#1600)") {
    const ScopedSampleRate rate(48000);
    const auto play = [] {
      YSE::RandomSeed(7);
      drumVoice kit(2);
      return std::pair<std::vector<float>, std::vector<float>>{Hit(kit, OPEN, 0.1),
                                                               Hit(kit, OPEN, 0.1)};
    };
    const auto first = play();
    CHECK(first.first != first.second);
    CHECK(play() == first);

    drumVoice kit(2);
    const std::unique_ptr<dspVoice> voice(kit.clone());
    CHECK(voice->parameterList() == kit.parameterList());
    REQUIRE(voice->samples.size() == 2);
    voice->frequency(36.f);
    voice->velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 4; ++i)
      voice->process(intent);
    CHECK(Peak({voice->samples[0].getPtr(), voice->samples[0].getPtr() + N}) > 0.1f);
    CHECK(TestHelpers::buffersNearlyEqual(voice->samples[0], voice->samples[1], 0.f));

    // A pause ends it soon, without a jump to silence.
    intent = YSE::SS_WANTSTOPAUSE;
    int blocks = 0;
    for (; blocks < 100 && intent != YSE::SS_PAUSED; ++blocks)
      voice->process(intent);
    CHECK(blocks > 1);
    CHECK(blocks < 5);
    voice->process(intent);
    CHECK(Peak({voice->samples[0].getPtr(), voice->samples[0].getPtr() + N}) == 0.f);
  }

  TEST_CASE("drum voice: playing allocates nothing (#1600)") {
    const ScopedSampleRate rate(48000);
    drumVoice kit;
    Keys keys(kit, 4);
    keys.out.reserve(600 * N);
    const auto list = kit.parameterList();
    keys.On(KICK);
    keys.Render(0.01);
    int allocated = 0;
    {
      const TestHelpers::ProbeScope probe;
      for (int note = 30; note < 55; ++note) {
        keys.On(note);
        keys.Render(0.004);
        keys.Off(note);
        list->set("kick_decay", 0.02f * static_cast<float>(note));
        list->set("hat_open_level", 0.5f);
      }
      keys.On(OPEN);
      keys.On(OPEN);
      keys.Render(0.02);
      keys.On(CLOSED);
      keys.Render(0.05);
      keys.AllOff(0);
      keys.Render(0.2);
      allocated = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocated == 0);
  }

} // TEST_SUITE("synth")
