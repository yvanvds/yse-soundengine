// Tests for SYNTH::granularVoice (YseEngine/synth/granularVoice.hpp), issue #1601: its
// settings by name, the pitch by key, bend and glide, where notes start, what the pressure
// and the velocity do, another buffer while notes sound, the end of a note, the random
// values, and that the audio thread allocates nothing. The cloud itself is tested in
// Tests/dsp/test_grain_player.cpp. Without an engine; the C API is tested in
// test_c_api_synth.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "synth/granularVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"
#include "synth/voiceFactory.hpp"
#include "synth/voiceParameters.hpp"
#include "utils/misc.hpp"

namespace {

  using namespace YSE::SYNTH;
  using TestHelpers::ScopedSampleRate;
  using YSE::SOUND_STATUS;
  using YSE::DSP::sampleBuffer;

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  using signal = std::vector<float>;

  std::shared_ptr<sampleBuffer> Make(double rate, double seconds,
                                     const std::function<double(double)>& at) {
    const auto frames = static_cast<UInt>(rate * seconds);
    auto samples = sampleBuffer::create(1, frames, static_cast<float>(rate));
    signal values(frames);
    for (UInt i = 0; i < frames; ++i)
      values[i] = static_cast<float>(at(static_cast<double>(i) / rate));
    samples->setSamples(0, 0, values.data(), frames);
    return samples;
  }
  std::shared_ptr<sampleBuffer> Constant(float value) {
    return Make(48000.0, 2.0, [value](double) { return value; });
  }
  std::shared_ptr<sampleBuffer> Sine(double hz) {
    return Make(48000.0, 2.0, [hz](double t) { return 0.5 * std::sin(2.0 * PI * hz * t); });
  }
  // Each sample says where it is, from 0 to 1.
  std::shared_ptr<sampleBuffer> Ramp() {
    return Make(48000.0, 2.0, [](double t) { return t / 2.0; });
  }

  // Two deep and in step, so that the recording comes back as it is.
  void Plain(granularParams& p) {
    p.size = 100.f;
    p.density = 20.f;
    p.jitter = 0.f;
    p.spray = 0.f;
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
    signal out;

    explicit Voice(granularVoice& prototype) : voice(prototype.clone()) {}
    void On(float note, float velocity = 1.f) {
      voice->frequency(note);
      voice->velocity(velocity);
      intent = YSE::SS_WANTSTOPLAY;
    }
    void Off() {
      intent = YSE::SS_WANTSTOSTOP;
    }
    // Returns the last sample.
    float Blocks(int count) {
      for (int i = 0; i < count; ++i) {
        voice->process(intent);
        const float* const samples = voice->samples[0].getPtr();
        out.insert(out.end(), samples, samples + N);
      }
      return out.back();
    }
    float Render(double seconds) {
      return Blocks(static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1);
    }
  };

  // A synth of these voices without an engine, played by hand.
  struct Keys {
    implementationObject impl{nullptr};
    signal out;

    explicit Keys(granularVoice& voice, int voices = 4) {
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
  float LargestStep(const signal& x) {
    float most = 0.f;
    for (std::size_t i = 1; i < x.size(); ++i)
      most = std::max(most, std::fabs(x[i] - x[i - 1]));
    return most;
  }
  // The mean frequency of a sine whose level moves.
  double Frequency(const signal& x) {
    double both = 0.0;
    double one = 0.0;
    for (std::size_t i = 1; i + 1 < x.size(); ++i) {
      both += (static_cast<double>(x[i - 1]) + x[i + 1]) * x[i];
      one += 2.0 * x[i] * x[i];
    }
    return std::acos(both / one) * YSE::SAMPLERATE / (2.0 * PI);
  }
  double Cents(double hz, double wanted) {
    return 1200.0 * std::log2(hz / wanted);
  }

} // namespace

TEST_SUITE("synth") {

  TEST_CASE("granularVoice: the list has every setting (#1601)") {
    CHECK(dynamic_cast<granularVoice*>(createVoice(VOICE_GRANULAR).get()) != nullptr);
    granularVoice voice;
    const auto list = voice.parameterList();
    REQUIRE(list != nullptr);
    static_assert(sizeof(aFlt) == sizeof(aInt), "the count below");
    CHECK(static_cast<std::size_t>(list->size()) == sizeof(granularSettings) / sizeof(aFlt));
    CHECK(list->info(list->find("start"))->labels.size() ==
          static_cast<std::size_t>(GRANULAR_START_COUNT_));

    CHECK(list->set("root_key", 57.f));
    CHECK(voice.parameters().rootKey.load() == 57.f);
    CHECK(list->set("start", 1.f));
    CHECK(voice.parameters().start.load() == GRANULAR_ANYWHERE);
    CHECK(list->set("pressure_to_spray", 200.f));
    CHECK(voice.parameters().pressureSpray.load() == 200.f);
  }

  TEST_CASE("granularVoice: a key plays its pitch, and a bend and a glide move it (#1601)") {
    for (const UInt engine : RATES) {
      CAPTURE(engine);
      const ScopedSampleRate rate(engine);
      granularVoice prototype;
      granularParams& p = prototype.parameters();
      Plain(p);
      p.jitter = 1.f;
      p.size = 200.f;
      p.density = 50.f;
      p.position = 0.3f;
      p.rootKey = 57.f;
      p.setBuffer(Sine(2000.0));
      for (const float note : {45.f, 57.f, 64.f}) {
        CAPTURE(note);
        Voice v(prototype);
        v.On(note);
        v.Render(5.0);
        CHECK(std::fabs(Cents(Frequency(v.out), 2000.0 * std::exp2((note - 57.f) / 12.0))) < 3.0);
      }

      // Two semitones for a full turn of the wheel, and the note moves with the glide.
      Voice v(prototype);
      v.On(57.f);
      v.voice->pitchWheel(1.f);
      v.Render(5.0);
      CHECK(std::fabs(Cents(Frequency(v.out), 2000.0 * std::exp2(2.0 / 12.0))) < 3.0);
      v.voice->pitchWheel(0.f);
      v.voice->frequency(50.f);
      v.Render(5.0);
      CHECK(std::fabs(Cents(Frequency(Last(v.out, 4.7)), 2000.0 * std::exp2(-7.0 / 12.0))) < 3.0);
    }
  }

  TEST_CASE("granularVoice: where a note starts, and how it goes on (#1601)") {
    const ScopedSampleRate rate(48000);
    granularVoice prototype;
    granularParams& p = prototype.parameters();
    Plain(p);
    p.setBuffer(Ramp());
    p.position = 0.4f;
    Voice v(prototype);
    v.On(60.f);
    CHECK(v.Render(0.5) == doctest::Approx(0.42f).epsilon(0.05));
    // The parameter takes the note along.
    p.position = 0.1f;
    CHECK(v.Render(0.5) == doctest::Approx(0.12f).epsilon(0.15));
    // By itself it moves with the speed, from where it is.
    p.speed = 1.f;
    CHECK(v.Render(0.6) == doctest::Approx(0.4f).epsilon(0.05));
    p.speed = 0.f;
    CHECK(v.Render(0.5) == doctest::Approx(0.42f).epsilon(0.05));
    // The next one starts at the parameter again.
    v.On(60.f);
    CHECK(v.Render(0.5) == doctest::Approx(0.12f).epsilon(0.15));

    // Anywhere: each note at a place of its own, where it stays.
    p.start = GRANULAR_ANYWHERE;
    std::vector<float> places;
    for (int i = 0; i < 24; ++i) {
      v.On(60.f);
      const float place = v.Render(0.3);
      CHECK(v.Render(0.3) == doctest::Approx(place).epsilon(0.2));
      places.push_back(place);
    }
    std::sort(places.begin(), places.end());
    CHECK(places.front() < 0.2f);
    CHECK(places[12] > 0.25f);
    CHECK(places[12] < 0.75f);
    CHECK(places.back() > 0.8f);
    p.position = 0.5f;
    CHECK(v.Render(0.5) == doctest::Approx(0.52f).epsilon(0.05));
  }

  TEST_CASE("granularVoice: the pressure of a key sprays its grains (#1601)") {
    const ScopedSampleRate rate(48000);
    granularVoice prototype;
    granularParams& p = prototype.parameters();
    Plain(p);
    p.size = 20.f;
    p.density = 40.f; // one after the other
    p.position = 0.5f;
    p.pressureSpray = 500.f; // a quarter of the buffer
    p.setBuffer(Ramp());
    Keys keys(prototype);
    keys.On(60);
    keys.Render(1.0);
    const float still = Peak(Last(keys.out, 0.9));
    keys.Press(60, 1.f);
    keys.Render(2.0);
    const float sprayed = Peak(Last(keys.out, 1.9));
    CHECK(sprayed > 1.3f * still);
    CHECK(sprayed < 1.6f * still);
    keys.Press(60, 0.f);
    keys.Render(1.0);
    CHECK(Peak(Last(keys.out, 0.9)) == doctest::Approx(still).epsilon(0.01));
  }

  TEST_CASE("granularVoice: the envelope, the velocity and the end of a note (#1601)") {
    const ScopedSampleRate rate(48000);
    granularVoice prototype;
    granularParams& p = prototype.parameters();
    Plain(p);
    p.setBuffer(Constant(0.5f));
    Voice v(prototype);
    v.On(60.f);
    CHECK(v.Render(0.3) == doctest::Approx(0.5f).epsilon(0.01));
    p.ampSustain = 0.5f;
    p.ampDecay = 0.01f;
    v.On(60.f);
    CHECK(v.Render(0.3) == doctest::Approx(0.25f).epsilon(0.01));
    p.ampVelocity = 1.f;
    v.On(60.f, 0.5f);
    CHECK(v.Render(0.3) == doctest::Approx(0.125f).epsilon(0.01));
    p.gain = 0.4f;
    CHECK(v.Render(0.1) == doctest::Approx(0.05f).epsilon(0.01));
    v.Off();
    v.Blocks(1);
    CHECK(v.intent != YSE::SS_STOPPED);
    CHECK(v.Render(0.06) == 0.f);
    CHECK(v.intent == YSE::SS_STOPPED);
    CHECK(LargestStep(Last(v.out, 0.3)) < 0.01f);

    // Without a buffer a note is silent, and ends all the same.
    p.setBuffer(nullptr);
    v.On(60.f);
    v.Render(0.2);
    CHECK(Peak(Last(v.out, 0.2)) == 0.f);
    v.Off();
    v.Render(0.06);
    CHECK(v.intent == YSE::SS_STOPPED);
    // And one that was released before it began.
    v.Off();
    v.Blocks(1);
    CHECK(v.intent == YSE::SS_STOPPED);
  }

  TEST_CASE("granularVoice: a note of a mono line takes over without a jump (#1601)") {
    const ScopedSampleRate rate(48000);
    granularVoice prototype;
    granularParams& p = prototype.parameters();
    Plain(p);
    p.ampAttack = 0.05f;
    p.setBuffer(Constant(0.5f));
    Voice v(prototype);
    CHECK(v.voice->restarts());
    v.On(60.f);
    v.Render(0.3);
    v.On(72.f);
    v.intent = YSE::SS_WANTSTORESTART;
    v.Render(0.3);
    CHECK(LargestStep(v.out) < 0.01f);
    CHECK(Peak(Last(v.out, 0.3)) < 0.501f);
    CHECK(v.out[static_cast<std::size_t>(0.31 * 48000)] > 0.45f);
  }

  TEST_CASE("granularVoice: another buffer while notes sound (#1601)") {
    const ScopedSampleRate rate(48000);
    granularVoice prototype;
    granularParams& p = prototype.parameters();
    Plain(p);
    CHECK(p.buffer() == nullptr);
    auto first = Constant(0.5f);
    const std::weak_ptr<sampleBuffer> watched = first;
    p.setBuffer(first);
    CHECK(p.buffer() == first);
    Voice v(prototype);
    Voice later(prototype); // a clone has the buffer there is
    v.On(60.f);
    CHECK(v.Render(0.3) == doctest::Approx(0.5f).epsilon(0.01));
    first.reset(); // the group keeps it
    CHECK(v.Render(0.1) == doctest::Approx(0.5f).epsilon(0.01));
    p.setBuffer(Constant(-0.25f));
    CHECK(v.Render(0.2) == doctest::Approx(-0.25f).epsilon(0.01));
    later.On(60.f);
    CHECK(later.Render(0.2) == doctest::Approx(-0.25f).epsilon(0.01));
    CHECK(LargestStep(v.out) < 0.01f);
    // The buffer before the last one goes with the next.
    p.setBuffer(Constant(0.1f));
    v.Render(0.1);
    later.Render(0.1);
    p.setBuffer(nullptr);
    CHECK(watched.expired());
    CHECK(v.Render(0.1) == 0.f);
  }

  TEST_CASE("granularVoice: buffers and settings from another thread (#1601)") {
    const ScopedSampleRate rate(48000);
    granularVoice prototype;
    const auto patch = prototype.patch();
    const auto one = Constant(0.5f);
    const auto two = Ramp();
    patch->setBuffer(one);
    Keys keys(prototype, 8);
    for (int note = 60; note < 66; ++note)
      keys.On(note);
    std::atomic<bool> done{false};
    std::thread host([&] {
      for (int i = 0; i < 300; ++i) {
        patch->setBuffer(i % 3 == 0 ? one : i % 3 == 1 ? two : nullptr);
        patch->list.set("position", static_cast<float>(i % 10) / 10.f);
        one->setSize(static_cast<UInt>(100 + 500 * (i % 50)));
        std::this_thread::yield();
      }
      patch->setBuffer(two);
      done = true;
    });
    while (!done)
      keys.Render(0.01);
    host.join();
    keys.Render(0.3);
    CHECK(std::all_of(keys.out.begin(), keys.out.end(), [](float x) { return std::isfinite(x); }));
    CHECK(Peak(Last(keys.out, 0.1)) > 0.f);
  }

  TEST_CASE("granularVoice: every voice has random values of its own, which a seed repeats "
            "(#1601)") {
    const ScopedSampleRate rate(48000);
    const auto samples = Ramp();
    const auto render = [&samples](unsigned int seed) {
      YSE::RandomSeed(seed);
      granularVoice prototype;
      prototype.parameters().setBuffer(samples);
      prototype.parameters().spray = 500.f;
      prototype.parameters().start = GRANULAR_ANYWHERE;
      Voice first(prototype);
      Voice second(prototype);
      for (Voice* v : {&first, &second}) {
        v->On(60.f);
        v->Render(0.4);
      }
      CHECK(first.out != second.out);
      first.out.insert(first.out.end(), second.out.begin(), second.out.end());
      return first.out;
    };
    const signal out = render(1);
    CHECK(out == render(1));
    CHECK(out != render(2));
  }

  TEST_CASE("granularVoice: the audio thread allocates nothing (#1601)") {
    const ScopedSampleRate rate(48000);
    granularVoice prototype;
    granularParams& p = prototype.parameters();
    p.density = 400.f;
    p.setBuffer(Ramp());
    Keys keys(prototype);
    keys.out.reserve(200 * N);
    const auto probed = [&] {
      const TestHelpers::ProbeScope probe;
      keys.On(60);
      keys.On(64, 0.4f);
      keys.Bend(0.5f);
      keys.Press(60, 0.7f);
      keys.Render(0.1);
      keys.Off(60);
      keys.Off(64);
      keys.Render(0.1);
      return TestHelpers::g_alloc_count.load();
    };
    CHECK(probed() == 0);
    p.setBuffer(Constant(0.5f)); // the voices take it in the next block
    CHECK(probed() == 0);
  }

} // TEST_SUITE("synth")
