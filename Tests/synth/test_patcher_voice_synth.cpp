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
#include <cmath>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "yse.hpp"
#include "dsp/dspObject.hpp"
#include "headers/constants.hpp"
#include "internal/namedBus.h"
#include "patcher/pHandle.hpp"
#include "support/timer_pacing.hpp"
#include "synth/patcherVoice.hpp"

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
