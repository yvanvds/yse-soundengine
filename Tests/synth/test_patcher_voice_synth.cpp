// SYNTH::patcherVoice in a real synth behind a sound, rendered offline
// (issue #1479, docs/design/patcher_voice.md). One voice by itself, block by
// block, is in test_patcher_voice.cpp.
//
// The code between the `// tutorial:<name>:begin` / `:end` markers is what
// documentation/source/tutorials/16_patch_as_instrument.rst shows.
//
// Every case drives System::initOffline()/close(), so the suite has a process
// of its own (yse_tests_patchervoicesynth).

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "yse.hpp"
#include "dsp/dspObject.hpp"
#include "headers/constants.hpp"
#include "internal/global.h"
#include "internal/namedBus.h"
#include "internal/rtLogQueue.h"
#include "internal/threadPool.h"
#include "patcher/pHandle.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/voiceSource.h"
#include "support/device_block.hpp"
#include "support/pool_blocker.hpp"
#include "support/timer_pacing.hpp"
#include "support/work_file.hpp"
#include "synth/patcherVoice.hpp"
#include "utils/json.hpp"

namespace {

  using YSE::pHandle;

  // ─── tutorial code ──────────────────────────────────────────────────────────

  // tutorial:patch-voice:begin
  void BuildInstrument(YSE::patcher& patch) {
    // The note.
    pHandle* note = patch.CreateObject(".voice");

    // The pitch plus the bend, which goes two semitones either way.
    pHandle* pitch = patch.CreateObject("~sig");
    pHandle* range = patch.CreateObject(".*", "2");
    pHandle* bent = patch.CreateObject("~+");
    pHandle* mtof = patch.CreateObject("~mtof");
    pHandle* saw = patch.CreateObject("~saw");
    patch.Connect(note, 0, pitch, 0);
    patch.Connect(note, 4, range, 0);
    patch.Connect(pitch, 0, bent, 0);
    patch.Connect(range, 0, bent, 1);
    patch.Connect(bent, 0, mtof, 0);
    patch.Connect(mtof, 0, saw, 0);

    // The mod wheel opens the filter. It starts at 0.3 of its range.
    pHandle* wheel = patch.CreateObject(".voicectl", "1 0.3");
    pHandle* cutoff = patch.CreateObject(".*", "5000");
    pHandle* filter = patch.CreateObject("~lp", "1500");
    patch.Connect(wheel, 0, cutoff, 0);
    patch.Connect(cutoff, 0, filter, 1);
    patch.Connect(saw, 0, filter, 0);

    // The gate runs the envelope: attack, decay, sustain, release.
    pHandle* envelope = patch.CreateObject("~adsr", "5 200 0.6 300");
    pHandle* shaped = patch.CreateObject("~*");
    patch.Connect(note, 2, envelope, 0);
    patch.Connect(filter, 0, shaped, 0);
    patch.Connect(envelope, 0, shaped, 1);

    // The velocity sets the level.
    pHandle* level = patch.CreateObject("~*");
    patch.Connect(shaped, 0, level, 0);
    patch.Connect(note, 1, level, 1);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);

    // The voice is free again when the envelope is at rest.
    patch.Connect(envelope, 0, patch.CreateObject("~thispoly"), 0);
  }
  // tutorial:patch-voice:end

  // ─── the rig ────────────────────────────────────────────────────────────────

  // Insert on the sound of a synth: keeps what it hears, per output channel.
  class Capture final : public YSE::DSP::dspObject {
  public:
    std::vector<std::vector<float>> channels;

    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      if (channels.size() < buffer.size()) channels.resize(buffer.size());
      for (std::size_t i = 0; i < buffer.size(); i++) {
        const float* p = buffer[i].getPtr();
        channels[i].insert(channels[i].end(), p, p + buffer[i].getLength());
      }
    }
    void Clear() {
      for (auto& channel : channels)
        channel.clear();
    }
    std::vector<float> Mix() const {
      std::vector<float> mix;
      for (const auto& channel : channels) {
        mix.resize(std::max(mix.size(), channel.size()));
        for (std::size_t i = 0; i < channel.size(); i++)
          mix[i] += channel[i];
      }
      return mix;
    }
  };

  void Render(int blocks) {
    for (int i = 0; i < blocks; i++) {
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
  }

  int BlocksFor(double seconds) {
    return static_cast<int>(std::ceil(seconds * YSE::SAMPLERATE / YSE::STANDARD_BUFFERSIZE));
  }

  bool BringToReady(YSE::synth& syn, int voices) {
    return TestHelpers::pacedPump(
        2000, [&syn, voices] { return syn.getNumVoices() == voices; }, [] { Render(1); }, 2);
  }

  // Render, and wait for the background pool to finish what that asked of it,
  // however long it takes. It has one worker, which takes the jobs in order, so
  // once this one has run, the ones before it have too. The second round is for
  // what the results of the first ask for, and for what comes too often.
  void RenderWithPool() {
    struct Marker final : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> ran{false};
      Marker() = default;
      ~Marker() override {
        join(); // not only in ~threadPoolJob: by then run() is no longer this one
      }
      Marker(const Marker&) = delete;
      Marker& operator=(const Marker&) = delete;
      Marker(Marker&&) = delete;
      Marker& operator=(Marker&&) = delete;
      void run() override {
        ran = true;
      }
    };
    for (int round = 0; round < 2; round++) {
      Render(4);
      Marker marker;
      YSE::INTERNAL::Global().addSlowJob(&marker);
      REQUIRE(TestHelpers::pacedUntil(10000, [&marker] { return marker.ran.load(); }));
    }
    Render(4);
  }

  // Until the new copies of an edit are there for the next notes (issue #1609).
  void RenderEdit() {
    using YSE::PATCHER::voiceSource;
    // The edit was before this, so the first update after it asks for the copies.
    const auto due = voiceSource::clock::now() + voiceSource::EDIT_PAUSE;
    while (voiceSource::clock::now() < due) {
      Render(1);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    RenderWithPool();
  }

  // The engine offline, for one case. The members go in reverse order: the
  // sound first, then the synth.
  struct Rig {
    bool ready = false;
    Rig() {
      YSE::System().close();
      ready = YSE::System().initOffline();
    }
    ~Rig() {
      YSE::System().close();
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
  };

  // A synth of `voices` patcher voices behind a sound that plays.
  struct Instrument {
    Capture capture;
    std::unique_ptr<YSE::SYNTH::patcherVoice> prototype;
    YSE::synth syn;
    YSE::sound snd;

    Instrument(YSE::patcher& patch, int voices, YSE::SYNTH::positionHandler* positions = nullptr) {
      prototype = std::make_unique<YSE::SYNTH::patcherVoice>(patch);
      syn.create().addVoices(*prototype, voices);
      if (positions != nullptr) syn.positionHandler(*positions);
      snd.create(syn);
      snd.setDSP(&capture);
      REQUIRE(BringToReady(syn, voices));
      snd.play();
      Render(8);
      capture.Clear();
    }
    ~Instrument() {
      snd.setDSP(nullptr);
      snd.stop();
      Render(4);
    }
    Instrument(const Instrument&) = delete;
    Instrument& operator=(const Instrument&) = delete;

    std::vector<float> Hear(int blocks) {
      capture.Clear();
      Render(blocks);
      return capture.Mix();
    }
  };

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

  // How much of `hz` is in `samples` (one bin of a Fourier transform, Hann
  // window); a sine of amplitude 1 gives 1.
  double Level(const std::vector<float>& samples, double hz) {
    const double turn = 2.0 * 3.14159265358979 / static_cast<double>(samples.size());
    const double step = 2.0 * 3.14159265358979 * hz / static_cast<double>(YSE::SAMPLERATE);
    double re = 0.;
    double im = 0.;
    for (std::size_t i = 0; i < samples.size(); i++) {
      const double n = static_cast<double>(i);
      const double value = samples[i] * (1. - std::cos(turn * n));
      re += value * std::cos(step * n);
      im += value * std::sin(step * n);
    }
    return 2. * std::sqrt(re * re + im * im) / static_cast<double>(samples.size());
  }

  double Hz(double note) {
    return 440. * std::pow(2., (note - 69.) / 12.);
  }

  // A sine at the pitch with an envelope that ends the voice.
  void BuildSine(YSE::patcher& patch, const std::string& envelope = "2 0 1 20") {
    pHandle* note = patch.CreateObject(".voice");
    pHandle* mtof = patch.CreateObject(".mtof");
    pHandle* sine = patch.CreateObject("~sine");
    pHandle* env = patch.CreateObject("~adsr", envelope);
    pHandle* level = patch.CreateObject("~*");
    patch.Connect(note, 0, mtof, 0);
    patch.Connect(mtof, 0, sine, 0);
    patch.Connect(note, 2, env, 0);
    patch.Connect(sine, 0, level, 0);
    patch.Connect(env, 0, level, 1);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patch.Connect(env, 0, patch.CreateObject("~thispoly"), 0);
  }

  // Low notes on the left, high ones on the right.
  class LeftRight final : public YSE::SYNTH::positionHandler {
  public:
    positionHandler* clone() override {
      return new LeftRight();
    }
    YSE::Pos noteOn(const YSE::SYNTH::voiceContext& ctx) override {
      place = YSE::Pos(ctx.note < 60 ? -5.f : 5.f, 0.f, 0.f);
      return place;
    }
    YSE::Pos update(const YSE::SYNTH::voiceContext&, Flt) override {
      return place;
    }

  private:
    YSE::Pos place;
  };

} // namespace

TEST_SUITE("patchervoicesynth") {

  TEST_CASE("patcherVoice: a chord has a pitch and an envelope per note (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    Instrument in(patch, 4);

    in.syn.noteOn(1, 57, 1.f);
    in.syn.noteOn(1, 64, 1.f);
    Render(20);
    std::vector<float> heard = in.Hear(BlocksFor(0.25));
    const double low = Level(heard, Hz(57));
    CHECK(low > 0.1);
    CHECK(Level(heard, Hz(64)) == doctest::Approx(low).epsilon(0.05));
    CHECK(Level(heard, Hz(60)) < low * 0.01);

    // One key up: the other note goes on.
    in.syn.noteOff(1, 57, 0.f);
    Render(BlocksFor(0.05));
    heard = in.Hear(BlocksFor(0.25));
    CHECK(Level(heard, Hz(57)) < low * 0.01);
    CHECK(Level(heard, Hz(64)) == doctest::Approx(low).epsilon(0.05));

    in.syn.noteOff(1, 64, 0.f);
    Render(BlocksFor(0.05));
    CHECK(Peak(in.Hear(10)) == 0.f);
  }

  TEST_CASE("patcherVoice: two notes come from two directions (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    LeftRight positions;
    Instrument in(patch, 4, &positions);
    in.syn.noteOn(1, 57, 1.f);
    in.syn.noteOn(1, 64, 1.f);
    Render(20);
    in.Hear(BlocksFor(0.25));
    REQUIRE(in.capture.channels.size() >= 2);
    const auto& left = in.capture.channels[0];
    const auto& right = in.capture.channels[1];
    CHECK(Level(left, Hz(57)) > 2. * Level(right, Hz(57)));
    CHECK(Level(right, Hz(64)) > 2. * Level(left, Hz(64)));
  }

  TEST_CASE("patcherVoice: the sustain pedal, pressure and controllers reach the patch (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* total = patch.CreateObject("~+");
    pHandle* gate = patch.CreateObject("~sig");
    pHandle* pressure = patch.CreateObject("~sig");
    pHandle* wheel = patch.CreateObject("~sig");
    pHandle* dac = patch.CreateObject("~dac");
    pHandle* tenth = patch.CreateObject(".*", "0.1");
    patch.Connect(note, 2, tenth, 0);
    patch.Connect(tenth, 0, gate, 0);
    patch.Connect(note, 3, pressure, 0);
    patch.Connect(patch.CreateObject(".voicectl", "1"), 0, wheel, 0);
    patch.Connect(gate, 0, total, 0);
    patch.Connect(pressure, 0, total, 1);
    patch.Connect(total, 0, dac, 0);
    patch.Connect(wheel, 0, dac, 0);
    Instrument in(patch, 1);
    const auto level = [&in] {
      Render(4);
      return static_cast<double>(in.Hear(1).back());
    };

    in.syn.noteOn(1, 60, 1.f);
    const double gain = level() / 0.1;
    REQUIRE(gain > 0.);
    in.syn.aftertouch(1, 60, 0.5f);
    CHECK(level() / gain == doctest::Approx(0.6));
    in.syn.controller(1, 1, 0.25f);
    CHECK(level() / gain == doctest::Approx(0.85));
    // The pedal holds the gate.
    in.syn.sustain(1, true);
    in.syn.noteOff(1, 60, 0.f);
    CHECK(level() / gain == doctest::Approx(0.85));
    in.syn.sustain(1, false);
    CHECK(level() / gain == doctest::Approx(0.75));
  }

  TEST_CASE("patcherVoice: the host hears a .s of a voice, the other voices do not (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    patch.name("voices_1479");
    pHandle* note = patch.CreateObject(".voice");
    pHandle* hold = patch.CreateObject("~sig");
    patch.Connect(note, 0, patch.CreateObject(".s", "pitch"), 0);
    patch.Connect(patch.CreateObject(".r", "pitch"), 0, hold, 0);
    patch.Connect(hold, 0, patch.CreateObject("~dac"), 0);
    // Keeps the voices from fading out.
    patch.Connect(note, 2, patch.CreateObject(".i"), 0);
    std::vector<float> heard;
    const YSE::INTERNAL::SubHandle tap = YSE::INTERNAL::Bus().subscribe(
        "patcher.voices_1479.pitch", [&heard](const YSE::INTERNAL::BusValue& v) {
          if (const float* pitch = std::get_if<float>(&v)) heard.push_back(*pitch);
        });
    Instrument in(patch, 2);
    in.syn.noteOn(1, 60, 1.f);
    Render(8);
    const float one = in.Hear(1).back();
    in.syn.noteOn(1, 60 + 12, 1.f);
    Render(8);
    // 60 and 72: with the 72 in both voices it would be 144.
    CHECK(in.Hear(1).back() / one == doctest::Approx(132. / 60.));
    REQUIRE(heard.size() == 2);
    CHECK(heard[0] == 60.f);
    CHECK(heard[1] == 72.f);
    YSE::INTERNAL::Bus().unsubscribe(tap);
  }

  TEST_CASE("patcherVoice: a clip plays the patch (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    Instrument in(patch, 4);
    REQUIRE(YSE::System().createClock("patchervoice_1479", 240.f));
    {
      YSE::clip clip;
      REQUIRE(clip.create("patchervoice_1479"));
      YSE::clipEvent first;
      first.startBeat = 0.;
      first.durationBeats = 1.;
      first.channel = 1;
      first.pitch = 57;
      first.velocity = 1.f;
      YSE::clipEvent second = first;
      second.startBeat = 1.;
      second.pitch = 64;
      clip.setEvents({first, second}).loopLength(2.).connect(in.syn);
      clip.play();
      const std::vector<float> heard = in.Hear(BlocksFor(1.0));
      const double low = Level(heard, Hz(57));
      const double high = Level(heard, Hz(64));
      CHECK(low > 0.05);
      CHECK(high > 0.05);
      CHECK(Level(heard, Hz(60)) < 0.1 * low);
      clip.stop();
      Render(BlocksFor(0.1));
      CHECK(Peak(in.Hear(4)) == 0.f);
    }
    YSE::System().destroyClock("patchervoice_1479");
    Render(4);
  }

  TEST_CASE("patcherVoice: stealing does not click (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch, "5 0 1 500");
    Instrument in(patch, 1);
    in.syn.noteOn(1, 69, 1.f);
    Render(20);
    std::vector<float> heard = in.Hear(20);
    const float peak = Peak(heard);
    const float smooth = Step(heard);
    REQUIRE(peak > 0.1f);

    // The same pitch again and again on the one voice, at any phase.
    in.capture.Clear();
    for (int i = 0; i < 20; i++) {
      in.syn.noteOn(1, i % 2 == 0 ? 68 : 69, 1.f);
      Render(9 + i % 3);
    }
    heard = in.capture.Mix();
    CHECK(Peak(heard) <= peak * 1.05f);
    CHECK(Step(heard) < smooth * 1.6f);
  }

  TEST_CASE("patcherVoice: a note after the sound stopped starts from rest (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch, "5 0 1 500");
    Instrument in(patch, 1);
    in.syn.noteOn(1, 69, 1.f);
    Render(20);
    in.Hear(20);
    const float smooth = Step(in.capture.Mix());
    in.snd.stop();
    Render(20);
    in.snd.play();
    Render(20);
    in.capture.Clear();
    in.syn.noteOn(1, 69, 1.f);
    Render(20);
    CHECK(std::fabs(in.capture.Mix().front()) < 0.01f);
    CHECK(Peak(in.capture.Mix()) > 0.1f);
    CHECK(Step(in.capture.Mix()) < smooth * 1.6f);
  }

  TEST_CASE("patcherVoice: the patcher may go before the synth is set up (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    auto patch = std::make_unique<YSE::patcher>();
    patch->create(1);
    BuildSine(*patch);
    YSE::SYNTH::patcherVoice voice(*patch);
    patch.reset();
    Capture capture;
    YSE::synth syn;
    syn.create().addVoices(voice, 4);
    YSE::sound snd;
    snd.create(syn);
    snd.setDSP(&capture);
    REQUIRE(BringToReady(syn, 4));
    snd.play();
    syn.noteOn(1, 69, 1.f);
    Render(20);
    CHECK(Peak(capture.Mix()) > 0.1f);
    snd.setDSP(nullptr);
    snd.stop();
    Render(4);
  }

  TEST_CASE("patcherVoice: the engine closes while notes sound (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(2);
    BuildInstrument(patch);
    patch.Connect(patch.CreateObject(".loadbang"), 0, patch.CreateObject(".metro", "20"), 0);
    YSE::SYNTH::patcherVoice voice(patch);
    YSE::synth syn;
    syn.create().addVoices(voice, 16);
    YSE::sound snd;
    snd.create(syn);
    REQUIRE(BringToReady(syn, 16));
    snd.play();
    for (int n = 40; n < 64; n++)
      syn.noteOn(1, n, 0.8f);
    Render(4);
    YSE::System().close();
    CHECK(true);
  }

  // ─── edits while it plays (issue #1480) ─────────────────────────────────────

  TEST_CASE("patcherVoice: the bus, .s <name> 1 and a new name reach every voice (#1480)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    patch.name("voices_1480");
    pHandle* note = patch.CreateObject(".voice");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(patch.CreateObject(".r", "x"), 0, level, 0);
    // Two of one name are one message for the voices.
    pHandle* counter = patch.CreateObject(".counter");
    pHandle* counted = patch.CreateObject("~sig");
    patch.Connect(patch.CreateObject(".r", "tick"), 0, counter, 0);
    patch.CreateObject(".r", "tick");
    patch.Connect(counter, 0, counted, 0);
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(level, 0, dac, 0);
    patch.Connect(counted, 0, dac, 0);
    // Keeps the voices from fading out.
    patch.Connect(note, 2, patch.CreateObject(".i"), 0);
    Instrument in(patch, 2);
    auto& bus = YSE::INTERNAL::Bus();
    // Both voices sound the same level, so the sum is twice that.
    in.syn.noteOn(1, 60, 1.f);
    in.syn.noteOn(1, 64, 1.f);
    Render(8);
    const auto send = [&](const std::string& address, float value) {
      bus.publish(address, value, YSE::T_GUI);
      Render(4);
      return in.Hear(1).back();
    };
    const float unit = send("patcher.voices_1480.x", 1.f);
    REQUIRE(unit > 0.f);
    CHECK(send("patcher.voices_1480.x", 0.5f) / unit == doctest::Approx(0.5f));

    bus.publish("patcher.voices_1480.tick", std::monostate{}, YSE::T_GUI);
    Render(4);
    const float one = in.Hear(1).back();
    bus.publish("patcher.voices_1480.tick", std::monostate{}, YSE::T_GUI);
    Render(4);
    CHECK((in.Hear(1).back() - one) / unit == doctest::Approx(1.f));

    patch.name("renamed_1480");
    const float before = in.Hear(1).back();
    CHECK(send("patcher.voices_1480.x", 0.25f) == doctest::Approx(before));
    CHECK((send("patcher.renamed_1480.x", 0.25f) - before) / unit == doctest::Approx(-0.25f));
  }

  TEST_CASE("patcherVoice: one voice can send to all with .s <name> 1 (#1480)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 0, patch.CreateObject(".s", "pitch 1"), 0);
    patch.Connect(patch.CreateObject(".r", "pitch"), 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patch.Connect(note, 2, patch.CreateObject(".i"), 0);
    Instrument in(patch, 2);
    in.syn.noteOn(1, 60, 1.f);
    Render(8);
    const float one = in.Hear(1).back(); // one voice at 60
    REQUIRE(one > 0.f);
    in.syn.noteOn(1, 30, 1.f);
    Render(8);
    CHECK(in.Hear(1).back() / one == doctest::Approx(60. / 60.)); // two at 30
  }

  TEST_CASE("patcherVoice: a loop through .s <name> 1 ends (#1480)") {
    // The patcher sends to itself and to every voice.
    for (const bool counts : {false, true}) {
      CAPTURE(counts);
      const Rig rig;
      if (!rig.ready) return;
      YSE::patcher patch;
      patch.create(1);
      patch.name("loop_1480");
      pHandle* in = patch.CreateObject(".r", "x");
      pHandle* out = patch.CreateObject(".s", "x 1");
      pHandle* note = patch.CreateObject(".voice");
      if (counts) {
        pHandle* one = patch.CreateObject(".+", "1");
        patch.Connect(in, 0, one, 0);
        patch.Connect(one, 0, out, 0);
      } else {
        patch.Connect(in, 0, out, 0);
      }
      patch.Connect(note, 2, patch.CreateObject(".i"), 0);
      Instrument playing(patch, 8);
      for (int n = 60; n < 68; n++)
        playing.syn.noteOn(1, n, 1.f);
      Render(4);
      int heard = 0;
      const YSE::INTERNAL::SubHandle tap = YSE::INTERNAL::Bus().subscribe(
          "patcher.loop_1480.x", [&heard](const YSE::INTERNAL::BusValue&) { heard++; });
      patch.PassData(1.f, "x");
      Render(30);
      CHECK(heard > 8);
      heard = 0;
      Render(30);
      CHECK(heard == 0);
      YSE::INTERNAL::Bus().unsubscribe(tap);
    }
  }

  TEST_CASE("patcherVoice: values sent while the sound is paused or stopped arrive (#1480)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* named = patch.CreateObject("~sig");
    pHandle* own = patch.CreateObject("~+", "0");
    pHandle* sum = patch.CreateObject("~+");
    patch.Connect(patch.CreateObject(".r", "x"), 0, named, 0);
    patch.Connect(named, 0, sum, 0);
    patch.Connect(own, 0, sum, 1);
    patch.Connect(sum, 0, patch.CreateObject("~dac"), 0);
    patch.Connect(note, 2, patch.CreateObject(".i"), 0);
    Instrument in(patch, 1);
    patch.PassData(1.f, "x");
    in.syn.noteOn(1, 60, 1.f);
    Render(8);
    const float unit = in.Hear(1).back();
    REQUIRE(unit > 0.f);
    const auto thousand = [&] {
      for (int i = 1; i <= 1000; i++) {
        patch.PassData(static_cast<float>(i % 7) / 8.f, "x");
        own->SetParams(std::to_string(static_cast<float>(i % 3) / 8.f));
      }
      return static_cast<float>(1000 % 7 + 1000 % 3) / 8.f;
    };
    in.snd.pause();
    Render(20);
    float last = thousand();
    in.snd.play();
    Render(20);
    CHECK(in.Hear(1).back() / unit == doctest::Approx(last)); // the note goes on

    patch.PassData(1.f, "x");
    in.snd.stop();
    Render(20);
    last = thousand();
    in.snd.play();
    in.syn.noteOn(1, 60, 1.f);
    Render(20);
    CHECK(in.Hear(1).back() / unit == doctest::Approx(last));
  }

  // No synth here, but the engine offline, which this suite has.
  TEST_CASE("patcher: values sent while its sound is paused or stopped arrive (#1573)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    pHandle* number = patch.CreateObject(".f", "0");
    patch.Connect(patch.CreateObject(".r", "x"), 0, number, 0);
    const auto shown = [number] { return std::stof(number->GetGuiValue()); };
    const auto thousand = [&patch] {
      for (int i = 1; i <= 1000; i++)
        patch.PassData(i, "x");
    };
    YSE::sound snd;
    snd.create(patch);
    snd.play();
    // The background pool gets the sound ready.
    REQUIRE(TestHelpers::pacedPump(2000, [&snd] { return snd.isPlaying(); }, [] { Render(1); }, 2));
    Render(4);
    patch.PassData(-1, "x");
    CHECK(shown() == 0.f); // it plays: at the next block
    Render(1);
    CHECK(shown() == -1.f);

    snd.pause();
    Render(20);
    thousand();
    CHECK(shown() == 1000.f);
    snd.play();
    Render(20);
    CHECK(shown() == 1000.f);

    patch.PassData(-1, "x");
    snd.stop();
    Render(20);
    CHECK(shown() == -1.f);
    thousand();
    snd.play();
    Render(20);
    CHECK(shown() == 1000.f);
    snd.stop();
    Render(4);
  }

  TEST_CASE("patcherVoice: a new start value is for controllers that did not move (#1480)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    pHandle* wheel = patch.CreateObject(".voicectl", "1 1");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(wheel, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patch.Connect(patch.CreateObject(".voice"), 2, patch.CreateObject(".i"), 0);
    Instrument in(patch, 1);
    const auto play = [&] {
      in.syn.noteOn(1, 60, 1.f);
      Render(12);
      return in.Hear(1).back();
    };
    const float unit = play();
    REQUIRE(unit > 0.f);
    wheel->SetParams("1 0.5");
    CHECK(play() / unit == doctest::Approx(0.5f));
    in.syn.controller(1, 1, 0.25f);
    CHECK(play() / unit == doctest::Approx(0.25f));
    wheel->SetParams("1 0.75");
    CHECK(play() / unit == doctest::Approx(0.25f));
  }

  TEST_CASE("patcherVoice: the patcher reads its files while nothing renders it (#1480)") {
    const Rig rig;
    if (!rig.ready) return;
    const TestHelpers::WorkFolder folder("patchervoice_idle_files");
    const std::string file = folder / "values.txt";
    std::ofstream(file) << "1, 42;\n";
    YSE::patcher patch;
    patch.create(1);
    std::vector<pHandle*> stores;
    stores.reserve(6);
    for (int i = 0; i < 6; i++)
      stores.push_back(patch.CreateObject(".coll"));
    pHandle* shown = patch.CreateObject(".i");
    patch.Connect(stores.back(), 0, shown, 0);
    const YSE::SYNTH::patcherVoice voice(patch);
    // More than there are places for requests, so each has to be given back.
    for (pHandle* store : stores) {
      store->SetListData(0, "read " + file);
      CHECK(TestHelpers::pacedPump(
          2000,
          [&] {
            patch.Connect(store, 0, shown, 0);
            store->SetIntData(0, 1);
            return shown->GetGuiValue() == "42";
          },
          [] { Render(1); }, 2));
      shown->SetIntData(0, 0);
    }
  }

  TEST_CASE("patcherVoice: a clip plays on while another thread edits the patch (#1480)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* mtof = patch.CreateObject(".mtof");
    pHandle* sine = patch.CreateObject("~sine");
    pHandle* env = patch.CreateObject("~adsr", "2 0 1 20");
    pHandle* shaped = patch.CreateObject("~*");
    pHandle* gain = patch.CreateObject("~*", "0.5");
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(note, 0, mtof, 0);
    patch.Connect(mtof, 0, sine, 0);
    patch.Connect(note, 2, env, 0);
    patch.Connect(sine, 0, shaped, 0);
    patch.Connect(env, 0, shaped, 1);
    patch.Connect(shaped, 0, gain, 0);
    patch.Connect(gain, 0, dac, 0);
    patch.Connect(env, 0, patch.CreateObject("~thispoly"), 0);
    patch.CreateObject("~param", "cutoff 0 0 1");
    patch.CreateObject(".r", "x");
    Instrument in(patch, 4);
    REQUIRE(YSE::System().createClock("patchervoice_1480", 480.f));
    {
      YSE::clip clip;
      REQUIRE(clip.create("patchervoice_1480"));
      YSE::clipEvent first;
      first.startBeat = 0.;
      first.durationBeats = 1.5;
      first.channel = 1;
      first.pitch = 57;
      first.velocity = 1.f;
      YSE::clipEvent second = first;
      second.startBeat = 1.;
      second.pitch = 64;
      clip.setEvents({first, second}).loopLength(2.).connect(in.syn);
      clip.play();
      Render(20);

      std::atomic<bool> stop{false};
      std::atomic<int> rounds{0};
      std::thread editor([&] {
        while (!stop.load(std::memory_order_relaxed)) {
          const int i = rounds.fetch_add(1, std::memory_order_relaxed);
          gain->SetParams(i % 2 == 0 ? "0.45" : "0.55");
          patch.SetParameter("cutoff", static_cast<float>(i % 2));
          patch.PassData(i, "x");
          pHandle* extra = patch.CreateObject("~*", "0");
          patch.Connect(shaped, 0, extra, 0);
          patch.Connect(extra, 0, dac, 0);
          if (i % 3 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(35));
          patch.DeleteObject(extra);
          if (i % 10 == 0) patch.name("clip_" + std::to_string(i));
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      });
      std::vector<float> heard = in.Hear(BlocksFor(0.5));
      TestHelpers::pacedPump(
          10000, [&] { return rounds.load(std::memory_order_relaxed) > 30; }, [] { Render(8); }, 2);
      stop = true;
      editor.join();
      CHECK(Level(heard, Hz(57)) > 0.02);
      CHECK(Level(heard, Hz(64)) > 0.02);

      // An octave up for the notes that start from here on.
      patch.Disconnect(note, 0, mtof, 0);
      pHandle* octave = patch.CreateObject(".+", "12");
      patch.Connect(note, 0, octave, 0);
      patch.Connect(octave, 0, mtof, 0);
      const auto up = [&] {
        const std::vector<float> now = in.Hear(BlocksFor(0.25));
        const double wanted = std::min(Level(now, Hz(69)), Level(now, Hz(76)));
        return wanted > 0.02 && Level(now, Hz(57)) < 0.1 * wanted &&
               Level(now, Hz(64)) < 0.1 * wanted;
      };
      CHECK(TestHelpers::pacedUntil(10000, up));
      clip.stop();
      Render(BlocksFor(0.2));
      CHECK(Peak(in.Hear(4)) == 0.f); // no note hangs
    }
    YSE::System().destroyClock("patchervoice_1480");
    Render(4);
  }

  TEST_CASE("patcherVoice: a held note stays as it was, the next one has the edit (#1480)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch, "5 0 1 100");
    Instrument in(patch, 2);
    in.syn.noteOn(1, 57, 1.f);
    Render(20);
    std::vector<float> heard = in.Hear(BlocksFor(0.25));
    const double held = Level(heard, Hz(57));
    const float smooth = Step(heard);
    REQUIRE(held > 0.1);

    patch.Clear();
    BuildSine(patch, "5 0 0.5 100");
    in.capture.Clear();
    const auto quiet = [&] { // the next note is half as loud
      in.syn.noteOn(1, 81, 1.f);
      Render(20);
      in.capture.Clear();
      Render(BlocksFor(0.25));
      heard = in.capture.Mix();
      in.syn.noteOff(1, 81, 0.f);
      Render(BlocksFor(0.15));
      return Level(heard, Hz(81)) < 0.6 * held;
    };
    CHECK(TestHelpers::pacedUntil(5000, quiet));
    heard = in.Hear(BlocksFor(0.25));
    CHECK(Level(heard, Hz(57)) == doctest::Approx(held).epsilon(0.02));
    CHECK(Step(heard) <= smooth * 1.05f);
    in.syn.noteOff(1, 57, 0.f);
    Render(BlocksFor(0.2));
    CHECK(Peak(in.Hear(4)) == 0.f);
  }

  TEST_CASE("patcherVoice: the engine closes while copies are made (#1480)") {
    for (int wait : {0, 5, 32, 60}) {
      const Rig rig;
      if (!rig.ready) return;
      YSE::patcher patch;
      patch.create(1);
      BuildInstrument(patch);
      YSE::SYNTH::patcherVoice voice(patch);
      YSE::synth syn;
      syn.create().addVoices(voice, 8);
      YSE::sound snd;
      snd.create(syn);
      REQUIRE(BringToReady(syn, 8));
      snd.play();
      syn.noteOn(1, 60, 1.f);
      Render(2);
      patch.CreateObject("~sig");
      std::this_thread::sleep_for(std::chrono::milliseconds(wait));
      Render(1);
      YSE::System().close();
      // Edits go on, and nobody plays them.
      patch.CreateObject("~sig");
      patch.PassData(1.f, "x");
      CHECK(true);
    }
  }

  // close() drops the jobs that the background worker has not reached yet. The
  // copies that one of them had to make or free are for the next session.
  TEST_CASE("patcherVoice: what close() drops is done in the next session (#1480)") {
    using YSE::PATCHER::patcherImplementation;
    using YSE::PATCHER::voiceSource;
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(patch.CreateObject("~sig", "0.25"), 0, dac, 0);
    YSE::SYNTH::patcherVoice prototype(patch);
    const std::unique_ptr<YSE::SYNTH::dspVoice> voice(prototype.clone());
    const auto play = [&] {
      YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      voice->frequency(60.f);
      voice->velocity(1.f);
      voice->process(intent);
      YSE::DSP::buffer& out = voice->samples[0];
      return out.getPtr()[out.getLength() - 1];
    };
    CHECK(play() == doctest::Approx(0.25f));
    // This patcher and the copy of the voice. What the cases before left is freed
    // in this session.
    const auto live = [](std::size_t count) {
      return TestHelpers::pacedPump(
          2000, [count] { return patcherImplementation::LiveCount() == count; }, [] { Render(1); },
          2);
    };
    REQUIRE(live(2));

    auto syn = std::make_unique<YSE::synth>();
    syn->create().addVoices(prototype, 4);
    auto snd = std::make_unique<YSE::sound>();
    snd->create(*syn);
    REQUIRE(BringToReady(*syn, 4));
    CHECK(patcherImplementation::LiveCount() == 2 + 4);
    snd.reset();
    {
      TestHelpers::PoolBlocker blocker;
      REQUIRE(blocker.Park());
      syn.reset();
      TestHelpers::renderAsDevice(20); // an offline render would wait for the worker
      patch.Connect(patch.CreateObject("~sig", "0.5"), 0, dac, 0);
      voiceSource::UpdateAll(voiceSource::clock::now() + std::chrono::seconds(1)); // now due
      TestHelpers::closeDroppingJobs(blocker);
    }
    CHECK(play() == doctest::Approx(0.25f));
    CHECK(patcherImplementation::LiveCount() == 2 + 4);

    REQUIRE(YSE::System().initOffline());
    CHECK(TestHelpers::pacedPump(
        2000, [&] { return play() == doctest::Approx(0.75f); }, [] { Render(1); }, 2));
    CHECK(live(2));
  }

  // Regression test for issue #1684: how many blocks this took depended on the machine.
  // Nothing renders a voice before its note, so System::update() has to take what the
  // background pool made for it, and an offline render does that again when all is done.
  TEST_CASE("patcherVoice: offline, a file and an edit are there for the next note (#1684)") {
    const Rig rig;
    if (!rig.ready) return;
    const TestHelpers::WorkFolder dir("patchervoice_1684");
    const std::string first = dir / "first.txt";
    const std::string second = dir / "second.txt";
    std::ofstream(first) << "1, 1;\n";
    std::ofstream(second) << "60, 0.25;\n";
    std::vector<float> reference;
    for (const int slow : {0, 5, 40}) {
      CAPTURE(slow);
      YSE::patcher patch;
      patch.create(1);
      pHandle* dac = patch.CreateObject("~dac");
      // The level of a note comes from a file that is read once another one has been.
      pHandle* one = patch.CreateObject(".coll");
      pHandle* then = patch.CreateObject(".m", "read " + second);
      pHandle* two = patch.CreateObject(".coll");
      pHandle* key = patch.CreateObject(".i");
      pHandle* level = patch.CreateObject("~sig");
      patch.Connect(patch.CreateObject(".r", "load"), 0, one, 0);
      patch.Connect(one, 3, then, 0);
      patch.Connect(then, 0, two, 0);
      patch.Connect(patch.CreateObject(".voice"), 0, key, 0);
      patch.Connect(key, 0, two, 0);
      patch.Connect(two, 0, level, 0);
      patch.Connect(level, 0, dac, 0);
      Instrument in(patch, 2);

      TestHelpers::PoolDelay files{std::chrono::milliseconds(slow)};
      patch.PassData("read " + first, "load");
      in.syn.noteOn(1, 60, 1.f);
      std::vector<float> heard = in.Hear(1);
      const float before = Peak(heard);
      CHECK(before > 0.f);

      TestHelpers::PoolDelay copies{std::chrono::milliseconds(slow)};
      patch.Connect(patch.CreateObject("~sig", "0.5"), 0, dac, 0);
      in.syn.noteOn(1, 62, 1.f);
      const std::vector<float> more = in.Hear(1);
      CHECK(Peak(more) > 2.f * before);

      heard.insert(heard.end(), more.begin(), more.end());
      if (reference.empty()) reference = heard;
      const bool same = heard == reference;
      CHECK(same);
    }
  }

  // ─── stores with a name ─────────────────────────────────────────────────────

  TEST_CASE("patcherVoice: a message to a synth changes a store with a name once (#1574)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    pHandle* notes = patch.CreateObject(".array", "notes");
    pHandle* shown = patch.CreateObject(".f");
    patch.Connect(patch.CreateObject(".r", "add"), 0, notes, 0);
    patch.Connect(notes, 0, shown, 0);
    pHandle* presets = patch.CreateObject(".coll", "presets");
    pHandle* five = patch.CreateObject(".f", "5");
    patch.Connect(patch.CreateObject(".r", "load"), 0, presets, 0);
    patch.Connect(presets, 3, five, 0);
    patch.Connect(five, 0, patch.CreateObject(".array.push", "notes"), 0);
    Instrument made(patch, 2);
    made.syn.noteOn(1, 60, 1.f); // one voice plays, the other is silent
    Render(2);

    SUBCASE("from a .r") {
      patch.PassData(std::string("append 5"), "add");
      Render(4);
    }
    SUBCASE("after a file was read") {
      const std::string file = TestHelpers::WorkFile("patchervoice_1574.txt");
      std::ofstream(file) << "1, 10;\n";
      patch.PassData("read " + file, "load");
      const auto size = [&] {
        patch.PassData(std::string("getsize"), "add");
        return std::stof(shown->GetGuiValue());
      };
      CHECK(TestHelpers::pacedPump(2000, [&] { return size() > 0.f; }, [] { Render(1); }, 2));
      RenderWithPool(); // the voices read it too
      std::filesystem::remove(file);
    }
    made.syn.noteOn(1, 64, 1.f);
    Render(4);
    patch.PassData(std::string("getvalue"), "add");
    CHECK(std::stof(shown->GetGuiValue()) == doctest::Approx(5.f));
    patch.PassData(std::string("getsize"), "add");
    CHECK(std::stof(shown->GetGuiValue()) == doctest::Approx(1.f));
  }

  TEST_CASE("patcherVoice: a document for a synth is installed once, without a render (#1576)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    pHandle* notes = patch.CreateObject(".array", "notes");
    pHandle* shown = patch.CreateObject(".f");
    patch.Connect(patch.CreateObject(".r", "add"), 0, notes, 0);
    patch.Connect(notes, 0, shown, 0);
    patch.Connect(patch.CreateObject(".r", "json"), 0,
                  patch.CreateObject(".array.deserialize", "notes"), 0);
    const auto size = [&] {
      patch.PassData(std::string("getsize"), "add");
      return std::stof(shown->GetGuiValue());
    };
    const auto arrives = [&](float count) {
      return TestHelpers::pacedPump(
          2000, [&] { return size() == count; }, [] { YSE::System().update(); }, 2);
    };

    patch.PassData(std::string("[1,2]"), "json");
    CHECK(arrives(2.f));

    const std::size_t patchers = YSE::PATCHER::patcherImplementation::LiveCount();
    {
      Instrument made(patch, 2);
      patch.PassData(std::string("[1,2,3]"), "json");
      CHECK(arrives(3.f));
      patch.PassData(std::string("append 4"), "add");
      made.syn.noteOn(1, 60, 1.f);
      RenderWithPool(); // the voices parse it too
      CHECK(size() == doctest::Approx(4.f));
    }
    // The voices go now, and not when the process exits (issue #1578).
    CHECK(TestHelpers::pacedPump(
        2000, [&] { return YSE::PATCHER::patcherImplementation::LiveCount() == patchers; },
        [] { Render(1); }, 2));
  }

  TEST_CASE("patcherVoice: a load and a parameter change the store of a synth once (#1577)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher made;
    made.create(1);
    BuildSine(made);
    pHandle* push = made.CreateObject(".array.push", "notes");
    made.Connect(made.CreateObject(".loadmess", "1"), 0, push, 0);
    made.Connect(made.CreateObject(".param", "x 2 0 100"), 0, push, 0);
    pHandle* notes = made.CreateObject(".array", "notes");
    made.Connect(made.CreateObject(".r", "add"), 0, notes, 0);

    YSE::patcher patch;
    patch.create(1);
    patch.ParseJSON(made.DumpJSON());
    // The loads come in no order of their own.
    const auto sorted = [&] {
      std::vector<float> values;
      for (const auto& object : nlohmann::json::parse(patch.DumpJSON())) {
        if (!object.is_object() || object.value("type", "") != ".array") continue;
        values = object["state"]["contents"].get<std::vector<float>>();
      }
      std::sort(values.begin(), values.end());
      return values;
    };
    REQUIRE(sorted() == std::vector<float>{1.f, 2.f});

    const std::size_t patchers = YSE::PATCHER::patcherImplementation::LiveCount();
    {
      Instrument instrument(patch, 3);
      instrument.syn.noteOn(1, 60, 1.f);
      Render(4);
      CHECK(sorted() == std::vector<float>{1.f, 2.f});

      // An edit gives every voice a new copy.
      patch.CreateObject("~sig");
      RenderEdit();
      for (int note : {62, 64, 65})
        instrument.syn.noteOn(1, note, 1.f);
      Render(4);
      CHECK(sorted() == std::vector<float>{1.f, 2.f});

      CHECK(patch.SetParameter("x", 7.f));
      CHECK(sorted() == std::vector<float>{1.f, 2.f, 7.f});
      Render(4);
      // Over the bus, by the name of the patcher.
      YSE::INTERNAL::Bus().publish("patcher." + std::string(patch.name()) + ".x",
                                   YSE::INTERNAL::BusValue(8.f), YSE::T_GUI);
      Render(4);
      CHECK(sorted() == std::vector<float>{1.f, 2.f, 7.f, 8.f});
    }
    // The voices go before the next case counts them. An earlier one may have left some too.
    CHECK(TestHelpers::pacedPump(
        2000, [&] { return YSE::PATCHER::patcherImplementation::LiveCount() <= patchers; },
        [] { Render(1); }, 2));
  }

  // ─── what a load sends to every voice (issue #1581) ─────────────────────────

  // Hears what `name` of a patcher sends on the bus.
  struct BusEar {
    int count = 0;
    float last = 0.f;
    YSE::INTERNAL::SubHandle handle;
    BusEar(YSE::patcher& patch, const std::string& name)
      : handle(YSE::INTERNAL::Bus().subscribe("patcher." + std::string(patch.name()) + "." + name,
                                              [this](const YSE::INTERNAL::BusValue& v) {
                                                count++;
                                                if (const float* f = std::get_if<float>(&v))
                                                  last = *f;
                                              })) {}
    ~BusEar() {
      YSE::INTERNAL::Bus().unsubscribe(handle);
    }
    BusEar(const BusEar&) = delete;
    BusEar& operator=(const BusEar&) = delete;
    int Take() {
      return std::exchange(count, 0);
    }
  };

  // Counts what a `.print <name>` writes, in the patcher and in every voice. A
  // voice does so whatever made it send, where its `.s` leaves some of it to the
  // patcher (issue #1584).
  struct PrintEar final : YSE::logHandler {
    const std::string mark;
    std::atomic<int> count{0};
    std::atomic<float> last{0.f}; // when it is a number
    explicit PrintEar(const std::string& name) : mark(name + ": ") {
      YSE::INTERNAL::RtLog().drain();
      YSE::Log().setHandler(this);
    }
    ~PrintEar() override {
      YSE::Log().setHandler(nullptr);
    }
    PrintEar(const PrintEar&) = delete;
    PrintEar& operator=(const PrintEar&) = delete;
    PrintEar(PrintEar&&) = delete;
    PrintEar& operator=(PrintEar&&) = delete;
    void AddMessage(const std::string& message) override {
      const std::size_t at = message.find(mark);
      if (at == std::string::npos) return;
      count++;
      last = std::strtof(message.c_str() + at + mark.size(), nullptr);
    }
    int Take() {
      YSE::INTERNAL::RtLog().drain();
      return count.exchange(0);
    }
  };

  std::vector<float> ArrayOf(YSE::patcher & patch) {
    for (const auto& object : nlohmann::json::parse(patch.DumpJSON())) {
      if (!object.is_object() || object.value("type", "") != ".array") continue;
      const auto contents = object.value(nlohmann::json::json_pointer("/state/contents"),
                                         nlohmann::json()); // none when it is empty
      if (contents.is_array()) return contents.get<std::vector<float>>();
    }
    return {};
  }

  TEST_CASE("patcherVoice: a load goes out on the bus once, and every voice has it (#1581)") {
    struct row {
      const char* start; // sends 1 when it is loaded
      const char* startArgs;
      const char* send;
      bool chain; // .r in -> .s x 1
    };
    const std::vector<row> rows = {
        {".loadmess", "1", ".s", false},
        {".loadmess", "1", ".forward", false},
        {".loadbang", "", ".s", false},
        {".param", "level 1 0 10", ".s", false},
        {".param", "level 1 0 10", ".forward", false},
        {".loadmess", "1", ".s", true},
        {".loadmess", "1", ".forward", true},
    };
    for (std::size_t i = 0; i < rows.size(); i++) {
      for (const bool byHand : {false, true}) {
        CAPTURE(i);
        CAPTURE(byHand);
        const row& r = rows[i];
        const Rig rig;
        if (!rig.ready) return;
        YSE::patcher made;
        made.create(1);
        BuildSine(made);
        pHandle* send = made.CreateObject(r.send, "x 1");
        if (r.chain) {
          made.Connect(made.CreateObject(".r", "in"), 0, send, 0);
          send = made.CreateObject(r.send, "in 1");
        }
        pHandle* start = made.CreateObject(r.start, r.startArgs);
        if (std::string(r.start) == ".loadbang") {
          pHandle* one = made.CreateObject(".m", "1");
          made.Connect(start, 0, one, 0);
          start = one;
        }
        made.Connect(start, 0, send, 0);
        // Every .r x in the patcher and in the voices tells here that it had one.
        pHandle* in = made.CreateObject(".r", "x");
        made.Connect(in, 0, made.CreateObject(".print", "heard"), 0);
        made.Connect(in, 0, made.CreateObject(".array.push", "notes"), 0);
        made.CreateObject(".array", "notes");

        YSE::patcher loaded;
        loaded.create(1);
        loaded.name("load_1581");
        YSE::patcher& patch = byHand ? made : loaded;
        BusEar sent(patch, "x");
        PrintEar heard("heard");
        if (!byHand) {
          loaded.ParseJSON(made.DumpJSON());
          CHECK(sent.Take() == 1);
          CHECK(heard.Take() == 1);
          CHECK(ArrayOf(patch) == std::vector<float>{1.f});
        }

        Instrument instrument(patch, 3);
        Render(4);
        // Of a patch that was built by hand the first voice sends it, for the
        // patcher too.
        CHECK(sent.Take() == (byHand ? 1 : 0));
        CHECK(heard.Take() == (byHand ? 4 : 3));
        CHECK(ArrayOf(patch) == std::vector<float>{1.f});

        for (int note : {62, 64, 65})
          instrument.syn.noteOn(1, note, 1.f);
        Render(4);
        for (int edit = 0; edit < 2; edit++) {
          patch.CreateObject("~sig");
          RenderEdit();
          CHECK(sent.Take() == 0);
          CHECK(heard.Take() == 3); // the new copies; not what plays
          CHECK(ArrayOf(patch) == std::vector<float>{1.f});
          for (int note : {70, 72, 74})
            instrument.syn.noteOn(1, note + edit, 1.f);
          Render(4);
        }

        // Another message is another start, and goes out.
        if (std::string(r.start) == ".loadmess") {
          start->SetParams("2");
          if (byHand) {
            RenderEdit();
            CHECK(sent.Take() == 1);
            CHECK(heard.Take() == 4);
            CHECK(ArrayOf(patch) == std::vector<float>{1.f, 2.f});
          }
        }
      }
    }
  }

  TEST_CASE("patcherVoice: a load in a ~poly goes out once per voice of it (#1581)") {
    for (const std::string start : {".loadmess", ".param"}) {
      CAPTURE(start);
      const Rig rig;
      if (!rig.ready) return;
      YSE::patcher made;
      made.create(1);
      BuildSine(made);
      pHandle* poly = made.CreateObject("~poly", "v 2");
      pHandle* from = made.CreateObject(start, start == ".param" ? "level 1 0 10" : "1");
      pHandle* send = made.CreateObject(".s", "x 1");
      made.SetContainer(from, poly);
      made.SetContainer(send, poly);
      made.Connect(from, 0, send, 0);
      made.Connect(made.CreateObject(".r", "x"), 0, made.CreateObject(".print", "heard"), 0);
      YSE::patcher patch;
      patch.create(1);
      patch.name("poly_1581");
      BusEar sent(patch, "x");
      PrintEar heard("heard");
      patch.ParseJSON(made.DumpJSON());
      Render(4);
      CHECK(sent.Take() == 2);
      CHECK(heard.Take() == 2);
      Instrument instrument(patch, 3);
      Render(4);
      CHECK(sent.Take() == 0);
      CHECK(heard.Take() == 6);
      patch.CreateObject("~sig");
      RenderEdit();
      for (int note : {62, 64, 65})
        instrument.syn.noteOn(1, note, 1.f);
      Render(4);
      CHECK(sent.Take() == 0);
      CHECK(heard.Take() == 6);
    }
  }

  TEST_CASE("patcherVoice: a load sets a parameter over the bus once (#1581)") {
    for (const bool byHand : {false, true}) {
      CAPTURE(byHand);
      const Rig rig;
      if (!rig.ready) return;
      YSE::patcher made;
      made.create(1);
      BuildSine(made);
      made.Connect(made.CreateObject(".loadmess", "5"), 0, made.CreateObject(".s", "cutoff 1"), 0);
      made.Connect(made.CreateObject(".param", "cutoff 1 0 100"), 0,
                   made.CreateObject(".print", "told"), 0);
      YSE::patcher loaded;
      loaded.create(1);
      if (!byHand) loaded.ParseJSON(made.DumpJSON());
      YSE::patcher& patch = byHand ? made : loaded;
      const auto held = [&patch] {
        float value = 0.f;
        CHECK(patch.GetParameter("cutoff", value));
        return value;
      };
      Instrument instrument(patch, 2);
      CHECK(held() == 5.f);
      PrintEar told("told");
      CHECK(patch.SetParameter("cutoff", 9.f));
      Render(4);
      told.Take();
      CHECK(told.last == 9.f);
      told.last = 0.f;
      // The new copies start with the value of now, and leave it.
      patch.CreateObject("~sig");
      RenderEdit();
      instrument.syn.noteOn(1, 60, 1.f);
      instrument.syn.noteOn(1, 64, 1.f);
      Render(4);
      CHECK(told.Take() >= 2);
      CHECK(told.last == 9.f);
      CHECK(held() == 9.f);
    }
  }

  TEST_CASE("patcherVoice: a voice made after the patcher has gone gets its load (#1581)") {
    const Rig rig;
    if (!rig.ready) return;
    auto patch = std::make_unique<YSE::patcher>();
    patch->create(1);
    {
      YSE::patcher made;
      made.create(1);
      BuildSine(made);
      made.Connect(made.CreateObject(".loadmess", "1"), 0, made.CreateObject(".s", "x 1"), 0);
      made.Connect(made.CreateObject(".r", "x"), 0, made.CreateObject(".print", "heard"), 0);
      patch->ParseJSON(made.DumpJSON());
    }
    BusEar sent(*patch, "x");
    PrintEar heard("heard");
    YSE::SYNTH::patcherVoice prototype(*patch);
    patch.reset();
    YSE::synth syn;
    syn.create().addVoices(prototype, 2);
    YSE::sound snd;
    snd.create(syn);
    REQUIRE(BringToReady(syn, 2));
    Render(4);
    CHECK(sent.Take() == 0); // the patcher did that
    CHECK(heard.Take() == 2);
  }

  TEST_CASE("patcherVoice: a loop that a load starts through .s <name> 1 ends (#1581)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    pHandle* one = patch.CreateObject(".+", "1");
    pHandle* out = patch.CreateObject(".s", "x 1");
    patch.Connect(patch.CreateObject(".r", "x"), 0, one, 0);
    patch.Connect(one, 0, out, 0);
    patch.Connect(patch.CreateObject(".loadmess", "1"), 0, out, 0);
    BusEar sent(patch, "x");
    Instrument instrument(patch, 3);
    CHECK(sent.Take() > 0);
    Render(30);
    CHECK(sent.Take() == 0);
  }

  // ─── what a message sends to every voice (issue #1583) ──────────────────────

  // `from` into `send` "x 1", and every .r x in the patcher and in the voices
  // tells on "heard" that it had one. It also pushes that into a store.
  void SendToAll(YSE::patcher & patch, pHandle * from, const char* send) {
    patch.Connect(from, 0, patch.CreateObject(send, "x 1"), 0);
    pHandle* in = patch.CreateObject(".r", "x");
    patch.Connect(in, 0, patch.CreateObject(".print", "heard"), 0);
    patch.Connect(in, 0, patch.CreateObject(".array.push", "notes"), 0);
    patch.CreateObject(".array", "notes");
  }

  TEST_CASE("patcherVoice: a message goes out over .s <name> 1 once for all voices (#1583)") {
    enum class By : std::uint8_t { Data, Bus, Loadbang, Parameter, Chain };
    for (const By by : {By::Data, By::Bus, By::Loadbang, By::Parameter, By::Chain}) {
      for (const char* send : {".s", ".forward"}) {
        for (const bool plays : {false, true}) {
          CAPTURE(static_cast<int>(by));
          CAPTURE(send);
          CAPTURE(plays);
          const Rig rig;
          if (!rig.ready) return;
          YSE::patcher patch;
          patch.create(1);
          patch.name("message_1583");
          BuildSine(patch);
          pHandle* loadbang = nullptr;
          pHandle* from = nullptr;
          if (by == By::Loadbang) {
            loadbang = patch.CreateObject(".loadbang");
            from = patch.CreateObject(".f", "5");
            patch.Connect(loadbang, 0, from, 0);
          } else if (by == By::Parameter) {
            from = patch.CreateObject(".param", "go 1 0 10");
          } else {
            from = patch.CreateObject(".r", "go");
          }
          if (by == By::Chain) {
            patch.Connect(from, 0, patch.CreateObject(send, "between 1"), 0);
            from = patch.CreateObject(".r", "between");
          }
          SendToAll(patch, from, send);
          BusEar sent(patch, "x");
          PrintEar heard("heard");
          Instrument instrument(patch, 3);
          if (plays) {
            for (int note : {62, 64, 65})
              instrument.syn.noteOn(1, note, 1.f);
          }
          Render(4);
          sent.Take();
          heard.Take();
          std::vector<float> stored = ArrayOf(patch); // what a load of the .param did

          for (int again = 0; again < 2; again++) {
            switch (by) {
            case By::Data:
            case By::Chain:
              patch.PassData(5.f, "go");
              break;
            case By::Bus:
              YSE::INTERNAL::Bus().publish("patcher.message_1583.go", YSE::INTERNAL::BusValue(5.f),
                                           YSE::T_GUI);
              break;
            case By::Loadbang:
              loadbang->SetBang(0);
              break;
            case By::Parameter:
              CHECK(patch.SetParameter("go", 5.f));
              break;
            }
            Render(6);
            stored.push_back(5.f);
            CHECK(sent.Take() == 1);
            CHECK(sent.last == 5.f);
            CHECK(heard.Take() == 4); // the patcher and three voices
            CHECK(ArrayOf(patch) == stored);
          }
        }
      }
    }
  }

  TEST_CASE("patcherVoice: a note goes out over .s <name> 1 for each voice (#1583)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    SendToAll(patch, patch.CreateObject(".voice"), ".s"); // the pitch
    BusEar sent(patch, "x");
    PrintEar heard("heard");
    Instrument instrument(patch, 3);
    sent.Take();
    heard.Take();
    instrument.syn.noteOn(1, 60, 1.f);
    instrument.syn.noteOn(1, 64, 1.f);
    Render(6);
    CHECK(sent.Take() == 2);
    CHECK(heard.Take() == 2 * 4);
    std::vector<float> stored = ArrayOf(patch);
    std::sort(stored.begin(), stored.end());
    CHECK(stored == std::vector<float>{60.f, 64.f});
  }

  TEST_CASE("patcherVoice: a message that only a voice lets through is not sent on (#1583)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    pHandle* gate = patch.CreateObject(".gate");
    patch.Connect(patch.CreateObject(".voice"), 2, gate, 0);
    patch.Connect(patch.CreateObject(".r", "go"), 0, gate, 1);
    patch.Connect(gate, 0, patch.CreateObject(".s", "passed"), 0);
    SendToAll(patch, gate, ".s");
    BusEar passed(patch, "passed");
    BusEar sent(patch, "x");
    PrintEar heard("heard");
    Instrument instrument(patch, 3);
    instrument.syn.noteOn(1, 60, 1.f);
    Render(4);
    patch.PassData(5.f, "go");
    Render(6);
    CHECK(passed.Take() == 0);
    CHECK(sent.Take() == 0);
    CHECK(heard.Take() == 0);
    CHECK(ArrayOf(patch).empty());
  }

  TEST_CASE("patcherVoice: a value sent three times reaches every voice three times (#1583)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    BuildSine(patch);
    pHandle* thrice = patch.CreateObject(".uzi", "3");
    pHandle* five = patch.CreateObject(".f", "5");
    patch.Connect(patch.CreateObject(".r", "go"), 0, thrice, 0);
    patch.Connect(thrice, 0, five, 0);
    SendToAll(patch, five, ".s");
    BusEar sent(patch, "x");
    PrintEar heard("heard");
    Instrument instrument(patch, 3);
    patch.PassBang("go");
    Render(6);
    CHECK(sent.Take() == 3);
    CHECK(heard.Take() == 3 * 4);
    CHECK(ArrayOf(patch) == std::vector<float>{5.f, 5.f, 5.f});
  }

  TEST_CASE("patcherVoice: a loop by way of another patcher ends (#1583)") {
    // Every voice sends to the other patcher, which sends to every voice.
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher patch;
    patch.create(1);
    patch.name("loop_1583");
    BuildSine(patch);
    patch.Connect(patch.CreateObject(".r", "x"), 0, patch.CreateObject(".s", "there"), 0);
    YSE::patcher other;
    other.create(1);
    other.name("loop_1583");
    other.Connect(other.CreateObject(".r", "there"), 0, other.CreateObject(".s", "x 1"), 0);
    Instrument instrument(patch, 8); // silent, so all of it is on this thread
    BusEar back(patch, "x");
    patch.PassData(1.f, "x");
    Render(30);
    CHECK(back.Take() > 0);
    Render(30);
    CHECK(back.Take() == 0);
  }

  // ─── what the host hears of a .s (issue #1584) ──────────────────────────────

  // The objects that send by name in the patcher, and on the bus for the host.
  constexpr const char* const SENDERS[] = {".s", ".forward", ".bag", ".table"};

  // A bang from `from` has a `type` send something to "x" once.
  void SendForHost(YSE::patcher & patch, pHandle * from, const std::string& type) {
    pHandle* both = patch.CreateObject(".trigger", "b b");
    patch.Connect(from, 0, both, 0);
    pHandle* send = patch.CreateObject(type, type == ".bag" || type == ".table" ? "" : "x");
    std::string last = "5";
    if (type == ".bag") {
      pHandle* fill = patch.CreateObject(".m", "5 1");
      patch.Connect(both, 1, fill, 0);
      patch.Connect(fill, 0, send, 0);
      last = "send x";
    } else if (type == ".table") {
      last = "send x 0";
    }
    pHandle* message = patch.CreateObject(".m", last);
    patch.Connect(both, 0, message, 0);
    patch.Connect(message, 0, send, 0);
    patch.Connect(patch.CreateObject(".r", "x"), 0, patch.CreateObject(".print", "heard"), 0);
  }

  TEST_CASE("patcherVoice: the host hears a load once for all voices (#1584)") {
    for (const std::string type : SENDERS) {
      for (const bool byHand : {false, true}) {
        CAPTURE(type);
        CAPTURE(byHand);
        const Rig rig;
        if (!rig.ready) return;
        YSE::patcher made;
        made.create(1);
        BuildSine(made);
        SendForHost(made, made.CreateObject(".loadbang"), type);
        YSE::patcher loaded;
        loaded.create(1);
        YSE::patcher& patch = byHand ? made : loaded;
        BusEar sent(patch, "x");
        PrintEar heard("heard");
        if (!byHand) {
          loaded.ParseJSON(made.DumpJSON());
          Render(1); // for the .r of a patcher without voices
          CHECK(sent.Take() == 1);
          CHECK(heard.Take() == 1);
        }
        Instrument instrument(patch, 3);
        // A patch that was built by hand never sent it, so the first voice does.
        CHECK(sent.Take() == (byHand ? 1 : 0));
        CHECK(heard.Take() == 3); // the voices, each from itself
        for (int edit = 0; edit < 2; edit++) {
          patch.CreateObject("~sig");
          RenderEdit();
          CHECK(sent.Take() == 0);
          CHECK(heard.Take() == 3);
          for (int note : {62, 64, 65})
            instrument.syn.noteOn(1, note + edit, 1.f);
          Render(4);
        }
      }
    }
  }

  TEST_CASE("patcherVoice: the host hears a parameter and a .loadmess once (#1584)") {
    const Rig rig;
    if (!rig.ready) return;
    YSE::patcher made;
    made.create(1);
    BuildSine(made);
    made.Connect(made.CreateObject(".loadmess", "1"), 0, made.CreateObject(".s", "ready"), 0);
    made.Connect(made.CreateObject(".param", "level 2 0 10"), 0, made.CreateObject(".s", "x"), 0);
    YSE::patcher patch;
    patch.create(1);
    BusEar ready(patch, "ready");
    BusEar level(patch, "x");
    patch.ParseJSON(made.DumpJSON());
    Instrument instrument(patch, 3);
    CHECK(ready.Take() == 1);
    CHECK(level.Take() == 1);
    CHECK(patch.SetParameter("level", 7.f));
    Render(4);
    CHECK(level.Take() == 1);
    CHECK(level.last == 7.f);
    patch.CreateObject("~sig");
    RenderEdit();
    CHECK(ready.Take() == 0);
    CHECK(level.Take() == 0);
  }

  TEST_CASE("patcherVoice: the host hears a message once and a note per voice (#1584)") {
    for (const std::string type : SENDERS) {
      for (const bool plays : {false, true}) {
        CAPTURE(type);
        CAPTURE(plays);
        const Rig rig;
        if (!rig.ready) return;
        YSE::patcher patch;
        patch.create(1);
        BuildSine(patch);
        pHandle* bang = patch.CreateObject(".b");
        patch.Connect(patch.CreateObject(".r", "go"), 0, bang, 0);
        pHandle* on = patch.CreateObject(".sel", "1");
        patch.Connect(patch.CreateObject(".voice"), 2, on, 0);
        patch.Connect(on, 0, bang, 0);
        SendForHost(patch, bang, type);
        BusEar sent(patch, "x");
        PrintEar heard("heard");
        Instrument instrument(patch, 3);
        CHECK(sent.Take() == 0);
        if (plays) {
          for (int note : {62, 64, 65})
            instrument.syn.noteOn(1, note, 1.f);
          Render(4);
          CHECK(sent.Take() == 3);
          CHECK(heard.Take() == 3);
        }
        for (int again = 0; again < 2; again++) {
          patch.PassBang("go");
          Render(6);
          CHECK(sent.Take() == 1);
          CHECK(heard.Take() == 4); // the patcher and three voices
        }
      }
    }
  }

  // ─── tutorial 16 ────────────────────────────────────────────────────────────

  TEST_CASE("tutorials: 16 a patch as an instrument (#1479)") {
    const Rig rig;
    if (!rig.ready) return;
    Capture capture;

    // tutorial:patch-voice-synth:begin
    YSE::patcher patch;
    patch.create(1);
    BuildInstrument(patch);

    YSE::SYNTH::patcherVoice voice(patch);
    YSE::synth synth;
    synth.create().addVoices(voice, 8);

    YSE::sound sound;
    sound.create(synth);
    sound.play();
    // tutorial:patch-voice-synth:end
    sound.setDSP(&capture);
    REQUIRE(BringToReady(synth, 8));

    // tutorial:patch-voice-play:begin
    synth.noteOn(1, 57, 0.8f);
    synth.noteOn(1, 61, 0.8f);
    synth.noteOn(1, 64, 0.8f);
    // tutorial:patch-voice-play:end
    const auto hear = [&capture](double seconds) {
      Render(BlocksFor(0.05));
      capture.Clear();
      Render(BlocksFor(seconds));
      return capture.Mix();
    };
    std::vector<float> heard = hear(0.5);
    for (int note : {57, 61, 64})
      CHECK(Level(heard, Hz(note)) > 0.02);
    CHECK(Level(heard, Hz(59)) < 0.002);
    const double dark = Level(heard, Hz(57 + 48)); // the 16th harmonic

    // tutorial:patch-voice-wheel:begin
    synth.controller(1, 1, 1.f); // the filter opens
    synth.pitchWheel(1, 1.f); // and the chord goes up two semitones
    // tutorial:patch-voice-wheel:end
    heard = hear(0.5);
    for (int note : {59, 63, 66})
      CHECK(Level(heard, Hz(note)) > 0.02);
    CHECK(Level(heard, Hz(59 + 48)) > 1.5 * dark);

    synth.allNotesOff(0);
    Render(BlocksFor(0.4));
    CHECK(Peak(hear(0.05)) == 0.f);
    sound.setDSP(nullptr);
    sound.stop();
    Render(4);
  }

#ifdef YSE_REPO_ROOT
  TEST_CASE("tutorials: 16 the bundled patcher_voice.yap is the patch of the page (#1479)") {
    YSE::patcher built;
    built.create(1);
    BuildInstrument(built);
    std::ifstream in(YSE_REPO_ROOT "/TestResources/patcher_voice.yap");
    const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE_FALSE(json.empty());
    YSE::patcher loaded;
    loaded.create(1);
    loaded.ParseJSON(json);
    CHECK(loaded.DumpJSON() == built.DumpJSON());
  }
#endif

} // TEST_SUITE("patchervoicesynth")
