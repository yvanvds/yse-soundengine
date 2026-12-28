// Tests for SYNTH::modalVoice (YseEngine/synth/modalVoice.hpp), issue #1595: its
// settings by name, and what the keyboard does to the sound — the release or the
// ringing on, the pressure, the bend and the glide, a note on what still rings, and
// the end of the voice. The resonances are DSP::modalResonator's, tested in
// Tests/dsp/test_modal_resonator.cpp. Without an engine; the C API is tested in
// test_c_api_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dsp/physical/modalResonator.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "synth/modalVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/voiceFactory.hpp"

namespace {

  using namespace YSE::SYNTH;
  using TestHelpers::ScopedSampleRate;
  using YSE::SOUND_STATUS;

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;

  float Hz(double note) {
    return static_cast<float>(440.0 * std::pow(2.0, (note - 69.0) / 12.0));
  }

  float Peak(YSE::DSP::buffer& b) {
    float peak = 0.f;
    for (UInt i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  // A synth of modal voices without an engine, played by hand.
  struct Keys {
    implementationObject impl{nullptr};
    std::vector<float> out; // what it rendered

    explicit Keys(modalVoice& voice, int voices = 4) {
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
    // Renders `seconds` and returns the peak of the last 20 ms. However many speakers
    // the engine has: the panner keeps the power of a note.
    float Render(double seconds) {
      const auto blocks = static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1;
      const auto last = static_cast<int>(0.02 * YSE::SAMPLERATE / N) + 1;
      float peak = 0.f;
      for (int i = 0; i < blocks; ++i) {
        SOUND_STATUS intent = YSE::SS_PLAYING;
        impl.getOutputSource().process(intent);
        std::vector<YSE::DSP::buffer>& bed = impl.getOutputSource().samples;
        for (UInt s = 0; s < N; ++s) {
          float power = 0.f;
          for (YSE::DSP::buffer& channel : bed)
            power += channel.getPtr()[s] * channel.getPtr()[s];
          out.push_back(std::copysign(std::sqrt(power), bed[0].getPtr()[s]));
          if (i >= blocks - last) peak = std::max(peak, std::fabs(out.back()));
        }
      }
      return peak;
    }
  };

  // One voice, played as the synth does.
  struct Voice {
    std::unique_ptr<dspVoice> voice;
    SOUND_STATUS intent = YSE::SS_STOPPED;

    explicit Voice(modalVoice& prototype) : voice(prototype.clone()) {}
    void On(float note, float velocity = 1.f, SOUND_STATUS how = YSE::SS_WANTSTOPLAY) {
      voice->frequency(note);
      voice->velocity(velocity);
      intent = how;
    }
    // The peak of the last of the blocks that take `seconds`, or 0 once it stopped.
    float Render(double seconds) {
      const auto blocks = static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1;
      for (int i = 0; i < blocks && intent != YSE::SS_STOPPED; ++i)
        voice->process(intent);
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

  TEST_CASE("modal voice: every setting has an entry of its own (#1595)") {
    modalVoice voice;
    const std::shared_ptr<modalParams> patch = voice.patch();
    const std::shared_ptr<voiceParameters> list = voice.parameterList();
    REQUIRE(list != nullptr);
    const std::vector<std::pair<std::string, const aFlt*>> fields = {
        {"structure", &patch->structure},
        {"decay", &patch->decay},
        {"decay_tracking", &patch->decayTracking},
        {"release", &patch->release},
        {"brightness", &patch->brightness},
        {"position", &patch->position},
        {"hardness", &patch->hardness},
        {"damping", &patch->damping},
        {"modes", &patch->modes},
        {"gain", &patch->gain},
    };
    // A new field without an entry fails here: modalSettings is nothing but
    // atomics of one size. The two that are not in `fields` are choices.
    static_assert(sizeof(aInt) == sizeof(aFlt), "the fields must have one size");
    CHECK(sizeof(modalSettings) / sizeof(aFlt) == static_cast<std::size_t>(list->size()));
    REQUIRE(static_cast<std::size_t>(list->size()) == fields.size() + 2);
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
    CHECK(patch->keyUp.load() == MODAL_DAMP);
    REQUIRE(list->set("key_up", 1.f));
    CHECK(patch->keyUp.load() == MODAL_RING);
    CHECK(list->info(list->find("key_up"))->labels.size() ==
          static_cast<std::size_t>(MODAL_KEY_UP_COUNT_));
    REQUIRE(list->set("table", 3.f));
    CHECK(patch->table.load() == YSE::DSP::MODAL_BELL);
    const std::vector<std::string>& tables = list->info(list->find("table"))->labels;
    REQUIRE(tables.size() == static_cast<std::size_t>(YSE::DSP::MODAL_OWN));
    CHECK(tables[YSE::DSP::MODAL_BELL] == "bell");
    CHECK(tables[YSE::DSP::MODAL_BOX] == "box");

    const std::unique_ptr<dspVoice> made(createVoice(VOICE_MODAL));
    CHECK(dynamic_cast<modalVoice*>(made.get()) != nullptr);
  }

  TEST_CASE("modal voice: it strikes what its settings say (#1595)") {
    const ScopedSampleRate rate(48000);
    for (int table = 0; table < YSE::DSP::MODAL_OWN; ++table) {
      CAPTURE(table);
      modalVoice voice;
      modalParams& p = voice.parameters();
      p.table = table;
      p.structure = 0.2f;
      p.decay = 3.f;
      p.decayTracking = 1.f;
      p.brightness = 0.7f;
      p.position = 0.2f;
      p.hardness = 0.8f;
      p.damping = 0.1f;
      p.modes = 20.f;
      p.gain = 0.5f;
      Keys keys(voice);
      keys.On(72, 0.6f);
      keys.Render(0.05);

      YSE::DSP::modalResonator resonator;
      resonator.table(static_cast<YSE::DSP::MODAL_TABLE>(table)).structure(0.2f);
      resonator.frequency(Hz(72)).decay(1.5f).brightness(0.7f); // an octave up
      resonator.position(0.2f).hardness(0.8f).damping(0.1f).modes(20).strike(0.6f);
      float most = 0.f;
      float off = 0.f;
      for (std::size_t i = 0; i + N <= keys.out.size(); i += N) {
        const float* expected = resonator().getPtr();
        if (i == 0) continue; // the synth pans a new note in over this block
        for (std::size_t k = 0; k < N; ++k) {
          most = std::max(most, std::fabs(expected[k]));
          off = std::max(off, std::fabs(0.5f * expected[k] - keys.out[i + k]));
        }
      }
      CHECK(most > 0.1f);
      CHECK(off < 1e-4f);
    }
  }

  TEST_CASE("modal voice: it ends when it is quiet, held or let go, and can ring on (#1595)") {
    const ScopedSampleRate rate(44100);
    modalVoice voice;
    voice.parameters().decay = 1.f;
    voice.parameters().release = 0.1f;
    {
      Voice one(voice);
      one.On(60);
      CHECK(one.Render(0.3) > 0.01f);
      one.intent = YSE::SS_WANTSTOSTOP;
      CHECK(one.Render(0.03) > 0.002f); // it dies, it is not cut
      CHECK(one.Render(0.12) < 1e-3f);
      CHECK(one.Render(0.15) == 0.f);
      CHECK(one.intent == YSE::SS_STOPPED);

      // Held for longer than it sounds, and then played again.
      one.On(60);
      CHECK(one.Render(1.0) > 0.f);
      CHECK(one.Render(1.5) == 0.f);
      CHECK(one.intent == YSE::SS_STOPPED);
      one.On(60);
      CHECK(one.Render(0.05) > 0.05f);
    }
    // A decay that is shorter than the release does not get longer.
    voice.parameters().decay = 0.1f;
    voice.parameters().release = 5.f;
    Voice one(voice);
    one.On(60);
    one.Render(0.02);
    one.intent = YSE::SS_WANTSTOSTOP;
    CHECK(one.Render(0.4) == 0.f);

    // One that rings on takes no notice of the key.
    voice.parameters().decay = 1.f;
    voice.parameters().release = 0.05f;
    voice.parameters().keyUp = MODAL_RING;
    one.On(60);
    one.Render(0.02);
    one.intent = YSE::SS_WANTSTOSTOP;
    CHECK(one.Render(0.4) > 0.003f);
    CHECK(one.Render(1.5) == 0.f);
    CHECK(one.intent == YSE::SS_STOPPED);
    voice.parameters().keyUp = MODAL_DAMP;

    // Behind a synth, with keys.
    voice.parameters().decay = 4.f;
    voice.parameters().release = 0.1f;
    Keys keys(voice, 1);
    keys.On(60);
    CHECK(keys.Render(0.3) > 0.05f);
    keys.Off(60);
    CHECK(keys.Render(0.4) == 0.f);
    keys.On(64);
    CHECK(keys.Render(0.1) > 0.05f);
  }

  TEST_CASE("modal voice: pressure is a hand on it (#1595)") {
    const ScopedSampleRate rate(48000);
    modalVoice voice;
    voice.parameters().damping = 0.2f;
    Keys pressed(voice);
    Keys other(voice);
    for (Keys* keys : {&pressed, &other}) {
      keys->On(50);
      keys->Render(0.1);
    }
    pressed.Press(50, 1.f);
    CHECK(other.Render(0.2) > 0.03f);
    CHECK(pressed.Render(0.2) == 0.f);
  }

  TEST_CASE("modal voice: the bend and the glide are in tune and do not click (#1595)") {
    for (const UInt sampleRate : {44100u, 48000u}) {
      CAPTURE(sampleRate);
      const ScopedSampleRate rate(sampleRate);
      modalVoice voice;
      modalParams& p = voice.parameters();
      p.brightness = 0.3f; // dull, so what is left of a click stands out
      p.hardness = 0.3f;
      p.modes = 1.f;
      p.decay = 10.f;
      const auto roughness = [](const std::vector<float>& x, std::size_t from) {
        float most = 0.f;
        for (std::size_t i = from; i < x.size(); ++i)
          most = std::max(
              most, std::fabs(x[i] - 4.f * x[i - 1] + 6.f * x[i - 2] - 4.f * x[i - 3] + x[i - 4]));
        return most;
      };
      {
        Keys keys(voice);
        keys.On(57);
        float level = keys.Render(1.0);
        std::size_t from = keys.out.size();
        CHECK(std::fabs(CentsOff(keys.out, Hz(57))) < 2.0);
        for (const float wheel : {1.f, -1.f, 0.f}) {
          CAPTURE(wheel);
          keys.Bend(wheel);
          keys.Render(0.5);
          CHECK(std::fabs(CentsOff(keys.out, Hz(57 + 2.0 * wheel))) < 2.0);
        }
        CHECK(roughness(keys.out, from) < 0.03f * level);
      }
      {
        // A glide with a mono synth that does not play the string again.
        Keys keys(voice, 1);
        messageObject m = Keys::Message(MONO);
        m.mono = {MONO_LEGATO, PRIORITY_LAST};
        keys.impl.sendMessage(m);
        m = Keys::Message(GLIDE);
        m.glide = {0.3f, GLIDE_ALWAYS};
        keys.impl.sendMessage(m);
        keys.On(57);
        const float level = keys.Render(1.0);
        const std::size_t from = keys.out.size();
        keys.On(64);
        keys.Render(0.15);
        const double halfway = CentsOff(keys.out, Hz(57), 1);
        CHECK(halfway > 100.0);
        CHECK(halfway < 600.0);
        keys.Render(0.65);
        CHECK(std::fabs(CentsOff(keys.out, Hz(64))) < 2.0);
        CHECK(roughness(keys.out, from) < 0.03f * level);
      }
    }
  }

  TEST_CASE("modal voice: a note on the same voice strikes what still rings (#1595)") {
    const ScopedSampleRate rate(48000);
    modalVoice voice;
    CHECK(voice.restarts());
    voice.parameters().decay = 10.f;
    // Two notes as the synth gives them to one voice, and what is left of the first.
    const auto play = [&voice](SOUND_STATUS second, float velocity) {
      Voice one(voice);
      one.On(48);
      one.Render(0.25);
      REQUIRE(one.intent == YSE::SS_PLAYING);
      one.On(48, velocity, second);
      std::vector<float> out;
      for (int i = 0; i < 50; ++i) {
        one.Render(0.0);
        REQUIRE(one.intent == YSE::SS_PLAYING);
        const float* samples = one.voice->samples[0].getPtr();
        out.insert(out.end(), samples, samples + N);
      }
      return out;
    };
    const auto added = play(YSE::SS_WANTSTORESTART, 0.5f);
    const auto first = play(YSE::SS_PLAYING, 0.5f);
    const auto fresh = play(YSE::SS_WANTSTOPLAY, 0.5f);
    float off = 0.f;
    float most = 0.f;
    for (std::size_t i = 0; i < added.size(); ++i) {
      most = std::max(most, std::fabs(first[i]));
      off = std::max(off, std::fabs(added[i] - first[i] - fresh[i]));
    }
    CHECK(most > 0.05f);
    CHECK(off < 1e-3f);
  }

  TEST_CASE("modal voice: clones share the settings and not the sound (#1595)") {
    const ScopedSampleRate rate(48000);
    modalVoice voice(2);
    const std::unique_ptr<dspVoice> a(voice.clone());
    const std::unique_ptr<dspVoice> b(voice.clone());
    CHECK(a->parameterList() == voice.parameterList());
    REQUIRE(a->samples.size() == 2);
    for (dspVoice* one : {a.get(), b.get()}) {
      one->frequency(45.f);
      one->velocity(1.f);
    }
    SOUND_STATUS intentA = YSE::SS_WANTSTOPLAY;
    SOUND_STATUS intentB = YSE::SS_STOPPED;
    for (int i = 0; i < 20; ++i) {
      a->process(intentA);
      b->process(intentB);
      CHECK(Peak(b->samples[0]) == 0.f);
    }
    CHECK(intentB == YSE::SS_STOPPED);
    CHECK(Peak(a->samples[0]) > 0.05f);
    CHECK(TestHelpers::buffersNearlyEqual(a->samples[0], a->samples[1], 0.f));

    // The gain moves in a block, not at once.
    const float before = a->samples[0].getPtr()[N - 1];
    voice.parameters().gain = 0.f;
    a->process(intentA);
    CHECK(a->samples[0].getPtr()[0] == doctest::Approx(before).epsilon(0.3));
    CHECK(a->samples[0].getPtr()[N - 1] == doctest::Approx(0.f));
    a->process(intentA);
    CHECK(Peak(a->samples[0]) == 0.f);

    // A pause lets it die too.
    voice.parameters().gain = 0.8f;
    intentA = YSE::SS_WANTSTOPAUSE;
    int blocks = 0;
    for (; blocks < 1000 && intentA != YSE::SS_PAUSED; ++blocks)
      a->process(intentA);
    CHECK(blocks < 1000);
  }

  TEST_CASE("modal voice: playing allocates nothing (#1595)") {
    const ScopedSampleRate rate(48000);
    modalVoice voice;
    Keys keys(voice);
    keys.out.reserve(200 * N);
    const auto list = voice.parameterList();
    keys.On(60);
    keys.Render(0.01);
    int allocated = 0;
    {
      const TestHelpers::ProbeScope probe;
      list->set("table", 5.f);
      list->set("structure", 0.5f);
      list->set("decay", 0.3f);
      list->set("key_up", 1.f);
      keys.On(40);
      keys.Render(0.05);
      keys.Bend(0.5f);
      keys.Press(40, 0.5f);
      keys.Off(60);
      keys.Render(0.1);
      allocated = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocated == 0);
  }

} // TEST_SUITE("synth")
