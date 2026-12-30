// Tests for SYNTH::reedVoice (YseEngine/synth/reedVoice.hpp), issue #1596: its settings
// by name, where the breath comes from — the velocity, the pressure or controller 2 —
// the slurred and the tongued notes of the mono modes, the bend and the glide, and the
// end of the voice, also by a mode message. The reed is DSP::reedModel's, tested in
// Tests/dsp/test_reed_model.cpp. Without an engine; the C API is tested in
// test_c_api_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dsp/physical/reedModel.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "synth/reedVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/voiceFactory.hpp"
#include "utils/misc.hpp"

namespace {

  using namespace YSE::SYNTH;
  using TestHelpers::ScopedSampleRate;
  using YSE::SOUND_STATUS;

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  // Seeds of the noise in the breath. Before #1682 some of these put the first note of a slur
  // (115 and 127 at 44.1 kHz) or of a glide (132 and 138) a twelfth too high, where it stayed.
  constexpr UInt FIRST_SEED = 100;
  constexpr UInt LAST_SEED = 139;

  float Hz(double note) {
    return static_cast<float>(440.0 * std::pow(2.0, (note - 69.0) / 12.0));
  }

  float Peak(YSE::DSP::buffer& b) {
    float peak = 0.f;
    for (UInt i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  // The level (RMS) of `seconds` of `x`, from `start`.
  double Level(const std::vector<float>& x, double start, double seconds) {
    const auto from = static_cast<std::size_t>(start * YSE::SAMPLERATE);
    const auto length = static_cast<std::size_t>(seconds * YSE::SAMPLERATE);
    REQUIRE(from + length <= x.size());
    double power = 0.0;
    for (std::size_t i = from; i < from + length; ++i)
      power += static_cast<double>(x[i]) * x[i];
    return std::sqrt(power / static_cast<double>(length));
  }

  // The lowest level of 16 ms, about four periods of a middle C, from `start` to `end`.
  double Lowest(const std::vector<float>& x, double start, double end) {
    double least = 1e9;
    const auto steps = static_cast<int>(std::ceil((end - start) / 0.002));
    for (int i = 0; i < steps; ++i)
      least = std::min(least, Level(x, start + 0.002 * i, 0.0153)); // four periods of 262 Hz
    return least;
  }

  // How bright the end of `x` is: the level of its slope over its own.
  double Brightness(const std::vector<float>& x) {
    double slope = 0.0;
    double power = 0.0;
    for (std::size_t i = x.size() - YSE::SAMPLERATE / 10; i < x.size(); ++i) {
      const double step = static_cast<double>(x[i]) - x[i - 1];
      slope += step * step;
      power += static_cast<double>(x[i]) * x[i];
    }
    return std::sqrt(slope / power);
  }

  // A synth of reed voices without an engine, played by hand.
  struct Keys {
    implementationObject impl{nullptr};
    std::vector<float> out; // what it rendered

    explicit Keys(reedVoice& voice, int voices = 4) {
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
    void Press(int note, float value) {
      messageObject m = Message(AFTERTOUCH);
      m.touch = {1, note, value};
      impl.sendMessage(m);
    }
    void Control(int number, float value) {
      messageObject m = Message(CONTROLLER);
      m.cc = {1, number, value};
      impl.sendMessage(m);
    }
    void Mono(MONO_MODE mode) {
      messageObject m = Message(MONO);
      m.mono = {mode, PRIORITY_LAST};
      impl.sendMessage(m);
    }
    void Glide(float seconds) {
      messageObject m = Message(GLIDE);
      m.glide = {seconds, GLIDE_ALWAYS};
      impl.sendMessage(m);
    }
    // Renders `seconds` and returns the level of the last 50 ms. However many speakers
    // the engine has: the panner keeps the power of a note.
    double Render(double seconds) {
      const auto blocks = static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1;
      for (int i = 0; i < blocks; ++i) {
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
      return out.size() < YSE::SAMPLERATE / 20 ? 0.0 : Level(out, Now() - 0.05, 0.05);
    }
    // The seconds that it rendered.
    double Now() const {
      return static_cast<double>(out.size()) / YSE::SAMPLERATE;
    }
  };

  // One voice, played as the synth does.
  struct Voice {
    std::unique_ptr<dspVoice> voice;
    SOUND_STATUS intent = YSE::SS_STOPPED;
    std::vector<float> out;

    explicit Voice(reedVoice& prototype) : voice(prototype.clone()) {}
    void On(float note, float velocity = 1.f, SOUND_STATUS how = YSE::SS_WANTSTOPLAY) {
      voice->frequency(note);
      voice->velocity(velocity);
      intent = how;
    }
    // Until it stops. Returns the peak of the last block, or 0 when it stopped.
    float Render(double seconds) {
      const auto blocks = static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1;
      for (int i = 0; i < blocks && intent != YSE::SS_STOPPED; ++i) {
        voice->process(intent);
        const float* samples = voice->samples[0].getPtr();
        out.insert(out.end(), samples, samples + N);
      }
      return intent == YSE::SS_STOPPED ? 0.f : Peak(voice->samples[0]);
    }
  };

  // The pitch at the end of `x`, in cents from `hz`: the shift by about so many
  // periods that matches best, between samples by a parabola. It finds what is less
  // than a third of a period off in all of them.
  double CentsOff(const std::vector<float>& x, double hz, int periods = 20) {
    const double period = YSE::SAMPLERATE / hz;
    const auto window = static_cast<std::size_t>(period * 10);
    const std::size_t start = x.size() - window;
    const auto match = [&](std::size_t lag) {
      double sum = 0.0;
      double a = 0.0;
      double b = 0.0;
      for (std::size_t i = start; i < x.size(); ++i) {
        const double now = x[i];
        const double then = x[i - lag];
        sum += now * then;
        a += now * now;
        b += then * then;
      }
      return sum / std::sqrt(a * b + 1e-30);
    };
    const auto middle = static_cast<std::size_t>(std::lround(period * periods));
    const auto half = static_cast<std::size_t>(period / 3);
    REQUIRE(start > middle + half);
    std::size_t best = middle;
    for (std::size_t lag = middle - half; lag <= middle + half; ++lag)
      if (match(lag) > match(best)) best = lag;
    const double l = match(best - 1);
    const double m = match(best);
    const double r = match(best + 1);
    const double lag = static_cast<double>(best) + 0.5 * (l - r) / (l - 2.0 * m + r);
    return 1200.0 * std::log2(period * periods / lag);
  }

} // namespace

TEST_SUITE("synth") {

  TEST_CASE("reed voice: every setting has an entry of its own (#1596)") {
    reedVoice voice;
    const std::shared_ptr<reedParams> patch = voice.patch();
    const std::shared_ptr<voiceParameters> list = voice.parameterList();
    REQUIRE(list != nullptr);
    const std::vector<std::pair<std::string, const aFlt*>> fields = {
        {"breath", &patch->breath},
        {"dynamics", &patch->dynamics},
        {"attack", &patch->attack},
        {"release", &patch->release},
        {"stiffness", &patch->stiffness},
        {"embouchure", &patch->embouchure},
        {"noise", &patch->noise},
        {"bell", &patch->bell},
        {"vibrato_depth", &patch->vibratoDepth},
        {"vibrato_rate", &patch->vibratoRate},
        {"gain", &patch->gain},
    };
    // A new field without an entry fails here: reedSettings is nothing but atomics of
    // one size. The one that is not in `fields` is the source of the breath.
    static_assert(sizeof(aInt) == sizeof(aFlt), "the fields must have one size");
    CHECK(sizeof(reedSettings) / sizeof(aFlt) == static_cast<std::size_t>(list->size()));
    REQUIRE(static_cast<std::size_t>(list->size()) == fields.size() + 1);
    for (std::size_t i = 0; i < fields.size(); ++i) {
      CAPTURE(fields[i].first);
      const int index = list->find(fields[i].first);
      REQUIRE(index >= 0);
      const voiceParameter& info = *list->info(index);
      CHECK(info.defaultValue == fields[i].second->load());
      std::vector<float> before;
      before.reserve(fields.size());
      for (const auto& field : fields)
        before.push_back(field.second->load());
      REQUIRE(list->set(index, info.maximum == info.defaultValue ? info.minimum : info.maximum));
      for (std::size_t other = 0; other < fields.size(); ++other)
        CHECK((fields[other].second->load() == before[other]) == (other != i));
    }
    CHECK(patch->breathSource.load() == REED_ENVELOPE);
    REQUIRE(list->set("breath_source", 2.f));
    CHECK(patch->breathSource.load() == REED_CONTROLLER);
    const std::vector<std::string>& sources = list->info(list->find("breath_source"))->labels;
    REQUIRE(sources.size() == static_cast<std::size_t>(REED_BREATH_SOURCE_COUNT_));
    CHECK(sources[REED_PRESSURE] == "pressure");
    CHECK(sources[REED_CONTROLLER] == "controller");

    const std::unique_ptr<dspVoice> made(createVoice(VOICE_REED));
    CHECK(dynamic_cast<reedVoice*>(made.get()) != nullptr);
  }

  TEST_CASE("reed voice: it plays the reed of its settings (#1596)") {
    const ScopedSampleRate rate(48000);
    reedVoice voice;
    reedParams& p = voice.parameters();
    p.breath = 0.9f;
    p.dynamics = 0.5f;
    p.attack = 0.02f;
    p.stiffness = 0.7f;
    p.embouchure = 0.8f;
    p.noise = 0.f;
    p.bell = 0.9f;
    p.vibratoDepth = 30.f;
    p.vibratoRate = 6.f;
    p.gain = 0.5f;
    Voice one(voice);
    one.On(65.f, 0.6f);
    one.Render(0.3);

    YSE::DSP::reedModel reed;
    reed.frequency(Hz(65)).stiffness(0.7f).embouchure(0.8f).noise(0.f).bell(0.9f);
    reed.vibratoDepth(30.f).vibratoRate(6.f);
    YSE::DSP::buffer wind(N);
    float open = 0.f;
    float most = 0.f;
    float off = 0.f;
    for (std::size_t i = 0; i + N <= one.out.size(); i += N) {
      for (UInt k = 0; k < N; ++k) {
        open = std::min(open + 1.f / (48000.f * 0.02f), 1.f);
        wind.getPtr()[k] = open * 0.9f * (1.f - 0.5f * 0.4f);
      }
      const float* expected = reed(wind).getPtr();
      for (std::size_t k = 0; k < N; ++k) {
        most = std::max(most, std::fabs(expected[k]));
        off = std::max(off, std::fabs(0.5f * expected[k] - one.out[i + k]));
      }
    }
    CHECK(most > 0.1f);
    CHECK(off < 1e-3f);
  }

  TEST_CASE("reed voice: it sounds until the key comes up (#1596)") {
    for (const UInt sampleRate : {44100u, 48000u}) {
      CAPTURE(sampleRate);
      const ScopedSampleRate rate(sampleRate);
      reedVoice voice;
      Keys keys(voice, 1);
      keys.On(60, 0.7f);
      const double early = keys.Render(0.3);
      CHECK(early > 0.02);
      CHECK(keys.Render(5.0) == doctest::Approx(early).epsilon(0.05)); // it does not decay
      const double start = keys.Now();
      keys.Off(60);
      CHECK(keys.Render(0.5) == 0.0);
      CHECK(Level(keys.out, start, 0.015) > 0.5 * early); // released, not cut
      CHECK(Level(keys.out, start + 0.2, 0.05) == 0.0);
      // The voice is free for the next note, and starts from rest.
      keys.On(67, 0.7f);
      CHECK(keys.Render(0.3) > 0.02);
      CHECK(std::fabs(CentsOff(keys.out, Hz(67))) < 6.0);
    }
    // The attack and the release are as long as asked.
    const ScopedSampleRate rate(48000);
    reedVoice voice;
    voice.parameters().attack = 1.f;
    voice.parameters().release = 1.f;
    Voice one(voice);
    one.On(60);
    one.Render(1.5);
    CHECK(Level(one.out, 0.1, 0.05) < 0.02 * Level(one.out, 1.4, 0.05));
    CHECK(Level(one.out, 0.6, 0.05) < 0.8 * Level(one.out, 1.4, 0.05));
    CHECK(Level(one.out, 0.6, 0.05) > 0.1 * Level(one.out, 1.4, 0.05));
    one.intent = YSE::SS_WANTSTOSTOP;
    CHECK(one.Render(0.4) > 0.02f);
    CHECK(one.Render(0.8) == 0.f);
    CHECK(one.intent == YSE::SS_STOPPED);
  }

  TEST_CASE("reed voice: a softer key is softer and darker, and still sounds (#1596)") {
    const ScopedSampleRate rate(48000);
    reedVoice voice;
    voice.parameters().noise = 0.f;
    for (const int note : {50, 64, 84}) {
      CAPTURE(note);
      double level = 0.0;
      double brightness = 0.0;
      for (const float velocity : {0.1f, 0.4f, 0.7f, 1.f}) {
        CAPTURE(velocity);
        Keys keys(voice);
        keys.On(note, velocity);
        const double now = keys.Render(0.5);
        CHECK(now > level * 1.2);
        CHECK(Brightness(keys.out) > brightness);
        level = now;
        brightness = Brightness(keys.out);
      }
      Keys soft(voice);
      soft.On(note, 0.1f);
      CHECK(soft.Render(0.5) > 0.01);
      voice.parameters().dynamics = 0.f;
      Keys same(voice);
      same.On(note, 0.1f);
      CHECK(same.Render(0.5) == doctest::Approx(level).epsilon(0.05));
      voice.parameters().dynamics = 0.6f;
    }
  }

  TEST_CASE("reed voice: pressure or controller 2 blows a note while it sounds (#1596)") {
    for (const UInt sampleRate : {44100u, 48000u}) {
      const ScopedSampleRate rate(sampleRate);
      for (const REED_BREATH_SOURCE source : {REED_PRESSURE, REED_CONTROLLER}) {
        CAPTURE(sampleRate);
        CAPTURE(source);
        reedVoice voice;
        voice.parameters().breathSource = source;
        voice.parameters().noise = 0.f;
        Keys keys(voice);
        const auto blow = [&keys, source](float value) {
          source == REED_PRESSURE ? keys.Press(60, value) : keys.Control(2, value);
        };
        keys.On(60);
        CHECK(keys.Render(0.5) == 0.0); // a key without breath
        blow(0.5f);
        const double soft = keys.Render(0.4);
        const double dark = Brightness(keys.out);
        CHECK(soft > 0.01);
        blow(1.f);
        CHECK(keys.Render(0.4) > 1.5 * soft);
        CHECK(Brightness(keys.out) > 1.1 * dark);
        blow(0.f);
        CHECK(keys.Render(0.5) == 0.0);
        blow(0.6f); // the key is still down
        CHECK(keys.Render(0.4) > 0.01);
        keys.Off(60); // it closes the note, whatever the breath does
        CHECK(keys.Render(0.5) == 0.0);
        blow(1.f);
        CHECK(keys.Render(0.3) == 0.0);

        // The other source does nothing.
        keys.On(60);
        blow(0.f);
        source == REED_PRESSURE ? keys.Control(2, 1.f) : keys.Press(60, 1.f);
        CHECK(keys.Render(0.3) == 0.0);
      }
    }
    // A step of a controller is smoothed over the block: no click, compared with the
    // slope of the tone itself.
    const ScopedSampleRate rate(48000);
    reedVoice voice;
    voice.parameters().breathSource = REED_CONTROLLER;
    voice.parameters().noise = 0.f;
    Keys keys(voice);
    keys.On(60);
    keys.Control(2, 0.6f);
    keys.Render(0.5);
    const auto steepest = [&keys](double start, double seconds) {
      float most = 0.f;
      const auto from = static_cast<std::size_t>(start * 48000);
      for (std::size_t i = from; i < from + static_cast<std::size_t>(seconds * 48000); ++i)
        most = std::max(most, std::fabs(keys.out[i] - keys.out[i - 1]));
      return most;
    };
    const double change = keys.Now();
    keys.Control(2, 0.8f);
    keys.Render(0.5);
    CHECK(steepest(change, 0.1) < 1.1f * steepest(keys.Now() - 0.1, 0.1));
  }

  TEST_CASE("reed voice: a slur has no gap, and a tongued note has (#1596)") {
    for (const UInt sampleRate : {44100u, 48000u}) {
      for (UInt seed = FIRST_SEED; seed <= LAST_SEED; ++seed) {
        CAPTURE(sampleRate);
        CAPTURE(seed);
        const ScopedSampleRate rate(sampleRate);
        YSE::RandomSeed(seed);
        reedVoice voice;
        CHECK(voice.restarts());
        CHECK(voice.followsPitch());
        const auto play = [&voice](MONO_MODE mode, float secondVelocity) {
          auto keys = std::make_unique<Keys>(voice);
          keys->Mono(mode);
          keys->On(60, 0.7f);
          keys->Render(0.5);
          keys->On(67, secondVelocity);
          keys->Render(0.03);
          keys->Off(60);
          keys->Render(0.47);
          return keys;
        };
        const std::unique_ptr<Keys> slurred = play(MONO_LEGATO, 0.7f);
        const double level = Level(slurred->out, 0.4, 0.05);
        CHECK(Lowest(slurred->out, 0.4, 0.9) > 0.7 * level); // -3 dB
        CHECK(std::fabs(CentsOff(slurred->out, Hz(67))) < 6.0);
        // Back to the first note, which is a slur too.
        slurred->On(60, 0.7f);
        slurred->Render(0.2);
        slurred->Off(60);
        const double back = slurred->Now();
        slurred->Render(0.4);
        CHECK(Lowest(slurred->out, back - 0.1, back + 0.35) > 0.7 * level);
        CHECK(std::fabs(CentsOff(slurred->out, Hz(67))) < 6.0);
        slurred->Off(67);
        CHECK(slurred->Render(0.5) == 0.0);

        const std::unique_ptr<Keys> tongued = play(MONO_RETRIGGER, 0.7f);
        CHECK(Lowest(tongued->out, 0.4, 0.48) > 0.7 * level);
        CHECK(Lowest(tongued->out, 0.48, 0.6) < 0.3 * level); // -10 dB
        CHECK(Lowest(tongued->out, 0.6, 0.9) > 0.7 * level);
        CHECK(std::fabs(CentsOff(tongued->out, Hz(67))) < 6.0);
        // It has the velocity of its own key.
        const std::unique_ptr<Keys> louder = play(MONO_RETRIGGER, 1.f);
        CHECK(Level(louder->out, 0.8, 0.1) > 1.2 * Level(tongued->out, 0.8, 0.1));
      }
    }
  }

  TEST_CASE("reed voice: the bend and the glide are in tune (#1596)") {
    const ScopedSampleRate rate(48000);
    for (UInt seed = FIRST_SEED; seed <= LAST_SEED; ++seed) {
      CAPTURE(seed);
      YSE::RandomSeed(seed);
      reedVoice voice;
      {
        Keys keys(voice);
        keys.On(57);
        keys.Render(0.5);
        CHECK(std::fabs(CentsOff(keys.out, Hz(57))) < 6.0);
        for (const float wheel : {1.f, -1.f, 0.f}) {
          CAPTURE(wheel);
          keys.Bend(wheel);
          keys.Render(0.4);
          CHECK(std::fabs(CentsOff(keys.out, Hz(57 + 2.0 * wheel))) < 6.0);
        }
      }
      Keys keys(voice, 1);
      keys.Mono(MONO_LEGATO);
      keys.Glide(0.3f);
      keys.On(57);
      const double level = keys.Render(0.5);
      keys.On(64);
      const double start = keys.Now();
      keys.Render(0.15);
      const double halfway = CentsOff(keys.out, Hz(57), 1);
      CHECK(halfway > 100.0);
      CHECK(halfway < 600.0);
      keys.Render(0.5);
      CHECK(std::fabs(CentsOff(keys.out, Hz(64))) < 6.0);
      CHECK(Lowest(keys.out, start, start + 0.6) > 0.7 * level);
    }
  }

  TEST_CASE("reed voice: all sound off cuts it, all notes off releases it (#1596)") {
    for (const REED_BREATH_SOURCE source : {REED_ENVELOPE, REED_PRESSURE, REED_CONTROLLER}) {
      for (const int number : {120, 123}) {
        CAPTURE(source);
        CAPTURE(number);
        const ScopedSampleRate rate(48000);
        reedVoice voice;
        voice.parameters().breathSource = source;
        voice.parameters().release = 0.3f;
        Keys keys(voice, 1);
        keys.Press(-1, 0.8f); // the whole channel
        keys.Control(2, 0.8f);
        keys.On(60);
        const double level = keys.Render(0.4);
        CHECK(level > 0.02);
        const double off = keys.Now();
        keys.Control(number, 0.f);
        keys.Render(1.0);
        // 120 fades in 5 ms, and 123 leaves the release of the voice.
        if (number == 120)
          CHECK(Level(keys.out, off + 0.01, 0.05) == 0.0);
        else
          CHECK(Level(keys.out, off + 0.05, 0.05) > 0.1 * level);
        CHECK(Level(keys.out, off + 0.8, 0.1) == 0.0);
        // The breath is still there, and the only voice is free.
        keys.On(67);
        CHECK(keys.Render(0.4) > 0.02);
        CHECK(std::fabs(CentsOff(keys.out, Hz(67))) < 6.0);
      }
    }
  }

  TEST_CASE("reed voice: a note after one that was cut starts from rest (#1596)") {
    const ScopedSampleRate rate(48000);
    reedVoice voice;
    voice.parameters().noise = 0.f;
    Voice cut(voice);
    cut.On(55.f);
    CHECK(cut.Render(0.2) > 0.f);
    cut.out.clear();
    cut.On(62.f, 0.5f);
    cut.Render(0.2);
    Voice fresh(voice);
    fresh.On(62.f, 0.5f);
    fresh.Render(0.2);
    CHECK(cut.out == fresh.out);
  }

  TEST_CASE("reed voice: clones share the settings and not the tube (#1596)") {
    const ScopedSampleRate rate(48000);
    reedVoice voice(2);
    const std::unique_ptr<dspVoice> a(voice.clone());
    const std::unique_ptr<dspVoice> b(voice.clone());
    CHECK(a->parameterList() == voice.parameterList());
    REQUIRE(a->samples.size() == 2);
    for (dspVoice* one : {a.get(), b.get()}) {
      one->frequency(81.f); // more than two periods in a block
      one->velocity(1.f);
    }
    SOUND_STATUS intentA = YSE::SS_WANTSTOPLAY;
    SOUND_STATUS intentB = YSE::SS_STOPPED;
    for (int i = 0; i < 100; ++i) {
      a->process(intentA);
      b->process(intentB);
      CHECK(Peak(b->samples[0]) == 0.f);
    }
    CHECK(intentB == YSE::SS_STOPPED);
    CHECK(Peak(a->samples[0]) > 0.05f);
    CHECK(TestHelpers::buffersNearlyEqual(a->samples[0], a->samples[1], 0.f));

    // The gain moves in a block, not at once.
    const float before = Peak(a->samples[0]);
    voice.parameters().gain = 0.f;
    a->process(intentA);
    CHECK(Peak(a->samples[0]) > 0.1f * before);
    CHECK(a->samples[0].getPtr()[N - 1] == doctest::Approx(0.f));
    a->process(intentA);
    CHECK(Peak(a->samples[0]) == 0.f);

    // A pause closes the note too.
    voice.parameters().gain = 0.8f;
    intentA = YSE::SS_WANTSTOPAUSE;
    int blocks = 0;
    for (; blocks < 1000 && intentA != YSE::SS_PAUSED; ++blocks)
      a->process(intentA);
    CHECK(blocks < 1000);
  }

  TEST_CASE("reed voice: playing allocates nothing (#1596)") {
    const ScopedSampleRate rate(48000);
    reedVoice voice;
    Keys keys(voice);
    keys.out.reserve(400 * N);
    const auto list = voice.parameterList();
    keys.On(60);
    keys.Render(0.01);
    int allocated = 0;
    {
      const TestHelpers::ProbeScope probe;
      list->set("vibrato_depth", 20.f);
      list->set("bell", 0.8f);
      list->set("breath_source", 1.f);
      keys.On(40);
      keys.Press(40, 0.7f);
      keys.Render(0.05);
      keys.Bend(0.5f);
      keys.Mono(MONO_RETRIGGER);
      keys.On(45);
      keys.On(47);
      keys.Render(0.05);
      keys.Off(60);
      keys.Off(47);
      keys.Render(0.2);
      allocated = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocated == 0);
  }

} // TEST_SUITE("synth")
