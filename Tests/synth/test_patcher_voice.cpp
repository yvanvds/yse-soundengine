// SYNTH::patcherVoice (issue #1479, docs/design/patcher_voice.md): a patch as the
// voice of a synth. This file drives one voice block by block, as the synth does,
// without an engine; test_patcher_voice_synth.cpp plays them in a real synth.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "yse.hpp"
#include "dsp/sampling/nameHolder.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "internal/rtLogQueue.h"
#include "patcher/pHandle.hpp"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/voiceSource.h"
#include "support/alloc_probe.hpp"
#include "support/work_file.hpp"
#include "synth/patcherVoice.hpp"

namespace {

  using YSE::pHandle;
  using YSE::SYNTH::dspVoice;
  using YSE::SYNTH::patcherVoice;

  int BlocksFor(double seconds) {
    return static_cast<int>(std::ceil(seconds * YSE::SAMPLERATE / YSE::STANDARD_BUFFERSIZE));
  }

  // One voice of a patch, with what the synth keeps for it.
  struct Voice {
    std::unique_ptr<dspVoice> voice;
    YSE::SOUND_STATUS intent = YSE::SS_STOPPED;
    Flt controllers[128] = {};

    explicit Voice(YSE::patcher& patch) {
      patcherVoice prototype(patch);
      Make(prototype);
    }
    explicit Voice(patcherVoice& prototype) {
      Make(prototype);
    }
    void Make(patcherVoice& prototype) {
      voice.reset(prototype.clone());
      if (auto keyboard = voice->createKeyboardState()) keyboard->startControllers(controllers);
      voice->controllers(controllers);
    }
    void On(float note, float velocity = 1.f) {
      voice->frequency(note);
      voice->velocity(velocity);
      intent = YSE::SS_WANTSTOPLAY;
    }
    void Off() {
      intent = YSE::SS_WANTSTOSTOP;
    }
    YSE::DSP::buffer& Block() {
      voice->process(intent);
      return voice->samples[0];
    }
    float Last() {
      YSE::DSP::buffer& out = Block();
      return out.getPtr()[out.getLength() - 1];
    }
    std::vector<float> Blocks(int count) {
      std::vector<float> all;
      for (int i = 0; i < count; i++) {
        YSE::DSP::buffer& out = Block();
        all.insert(all.end(), out.getPtr(), out.getPtr() + out.getLength());
      }
      return all;
    }
    bool Ended() const {
      return intent == YSE::SS_STOPPED;
    }
    // Blocks until the voice ends, or `most`.
    int BlocksToEnd(int most) {
      int count = 0;
      while (!Ended() && count < most) {
        Block();
        count++;
      }
      return count;
    }
  };

  float Peak(const std::vector<float>& samples) {
    float peak = 0.f;
    for (float s : samples)
      peak = std::max(peak, std::fabs(s));
    return peak;
  }

  // The largest step between two samples.
  float Step(const std::vector<float>& samples) {
    float step = 0.f;
    for (std::size_t i = 1; i < samples.size(); i++)
      step = std::max(step, std::fabs(samples[i] - samples[i - 1]));
    return step;
  }

  double Frequency(const std::vector<float>& samples) {
    int crossings = 0;
    double first = 0.;
    double last = 0.;
    for (std::size_t i = 1; i < samples.size(); i++) {
      if (!(samples[i - 1] < 0.f && samples[i] >= 0.f)) continue;
      const double at = static_cast<double>(i);
      if (crossings == 0) first = at;
      last = at;
      crossings++;
    }
    return crossings > 1 ? (crossings - 1) * static_cast<double>(YSE::SAMPLERATE) / (last - first)
                         : 0.;
  }

  // A sine at the pitch, shaped by an envelope. With `thispoly` the envelope says
  // when the note is over.
  void BuildInstrument(YSE::patcher& patch, const std::string& envelope = "2 0 1 20",
                       bool thispoly = true) {
    pHandle* note = patch.CreateObject(".voice");
    pHandle* mtof = patch.CreateObject(".mtof");
    pHandle* sine = patch.CreateObject("~sine");
    pHandle* env = patch.CreateObject("~adsr", envelope);
    pHandle* level = patch.CreateObject("~*");
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(note, 0, mtof, 0);
    patch.Connect(mtof, 0, sine, 0);
    patch.Connect(note, 2, env, 0);
    patch.Connect(sine, 0, level, 0);
    patch.Connect(env, 0, level, 1);
    patch.Connect(level, 0, dac, 0);
    if (thispoly) patch.Connect(env, 0, patch.CreateObject("~thispoly"), 0);
  }

  // Sends `outlet` of a `type` object to the ~dac as a constant level, only when
  // the gate opens: gate * value.
  void BuildAtGate(YSE::patcher& patch, const std::string& type, const std::string& args,
                   int outlet) {
    pHandle* gate = patch.CreateObject(".voice");
    pHandle* value = patch.CreateObject(type, args);
    pHandle* product = patch.CreateObject(".*", "0");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(value, outlet, product, 1);
    patch.Connect(gate, 2, product, 0);
    patch.Connect(product, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
  }

  // `type` with `args`, whose outlet `outlet` is the output level.
  pHandle* BuildLevel(YSE::patcher& patch, const std::string& type, const std::string& args,
                      int outlet) {
    pHandle* value = patch.CreateObject(type, args);
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(value, outlet, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    return value;
  }

  struct LogCapture : YSE::logHandler {
    std::vector<std::string> lines;
    YSE::ERROR_LEVEL level = YSE::Log().getLevel();
    LogCapture() {
      YSE::INTERNAL::RtLog().drain();
      YSE::Log().setHandler(this);
      YSE::Log().setLevel(YSE::EL_WARNING);
    }
    ~LogCapture() override {
      YSE::Log().setHandler(nullptr);
      YSE::Log().setLevel(level);
    }
    void AddMessage(const std::string& message) override {
      lines.push_back(message);
    }
    int Count(const std::string& text) const {
      return static_cast<int>(std::count_if(lines.begin(), lines.end(), [&](const std::string& l) {
        return l.find(text) != std::string::npos;
      }));
    }
  };

} // namespace

TEST_SUITE("patchervoice") {

  // ─── the note ───────────────────────────────────────────────────────────────

  TEST_CASE("patcherVoice: a note sounds at its pitch from its first block (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    BuildInstrument(patch);
    Voice low(patch);
    Voice high(patch);
    low.On(57.f);
    high.On(69.5f);
    CHECK(Peak(low.Blocks(1)) > 0.05f);
    CHECK(Frequency(low.Blocks(BlocksFor(0.5))) == doctest::Approx(220.0).epsilon(0.002));
    CHECK(Frequency(high.Blocks(BlocksFor(0.5))) == doctest::Approx(452.893).epsilon(0.002));
  }

  TEST_CASE("patcherVoice: every value is there before the gate (#1479)") {
    // Pressure comes from the synth only: see test_patcher_voice_synth.cpp.
    struct {
      const char* type;
      const char* args;
      int outlet;
      float expected;
    } const cases[] = {{".voice", "", 0, 61.25f},
                       {".voice", "", 1, 0.5f},
                       {".voice", "", 4, -0.5f},
                       {".voicectl", "7", 0, 0.75f}};
    for (const auto& c : cases) {
      CAPTURE(c.type);
      CAPTURE(c.outlet);
      YSE::patcher patch;
      patch.create(1);
      BuildAtGate(patch, c.type, c.args, c.outlet);
      Voice v(patch);
      v.controllers[7] = 0.75f;
      v.voice->pitchWheel(-0.5f);
      v.On(61.25f, 0.5f);
      CHECK(v.Last() == doctest::Approx(c.expected));
    }
  }

  TEST_CASE("patcherVoice: a value follows while the note sounds (#1479)") {
    YSE::patcher bendPatch;
    bendPatch.create(1);
    BuildLevel(bendPatch, ".voice", "", 4);
    Voice bend(bendPatch);
    bend.On(60.f);
    CHECK(bend.Last() == doctest::Approx(0.f));
    bend.voice->pitchWheel(1.f);
    CHECK(bend.Last() == doctest::Approx(1.f));

    YSE::patcher ctlPatch;
    ctlPatch.create(1);
    BuildLevel(ctlPatch, ".voicectl", "11 0.8", 0);
    Voice ctl(ctlPatch);
    ctl.On(60.f);
    CHECK(ctl.Last() == doctest::Approx(0.8f)); // the start value
    ctl.controllers[11] = 0.3f;
    CHECK(ctl.Last() == doctest::Approx(0.3f));
  }

  TEST_CASE("patcherVoice: a value is sent at the start of a note, then only as it changes "
            "(#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* counter = patch.CreateObject(".counter");
    pHandle* bang = patch.CreateObject(".b");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 4, bang, 0);
    patch.Connect(bang, 0, counter, 0);
    patch.Connect(counter, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    const float once = v.Last();
    CHECK(v.Last() == once);
    v.voice->pitchWheel(0.5f);
    CHECK(v.Last() == doctest::Approx(once + 1.f));
    CHECK(v.Last() == doctest::Approx(once + 1.f));
    v.On(62.f); // the same bend, sent again
    CHECK(v.Last() == doctest::Approx(once + 2.f));
  }

  TEST_CASE("patcherVoice: .voice and .voicectl are silent in an ordinary patch (#1479)") {
    YSE::PATCHER::patcherImplementation patch(1, nullptr);
    pHandle* note = patch.CreateObject(".voice", "");
    pHandle* ctl = patch.CreateObject(".voicectl", "1 0.5");
    pHandle* level = patch.CreateObject("~sig", "0.25");
    pHandle* dac = patch.CreateObject("~dac", "");
    patch.Connect(note, 2, level, 0);
    patch.Connect(ctl, 0, level, 0);
    patch.Connect(level, 0, dac, 0);
    for (int i = 0; i < 4; i++)
      patch.Calculate(YSE::T_DSP);
    CHECK(patch.output[0].getPtr()[0] == doctest::Approx(0.25f));
  }

  TEST_CASE("patcherVoice: starting, playing and ending a note allocates nothing (#1479)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    YSE::patcher patch;
    patch.create(2);
    BuildInstrument(patch);
    pHandle* ctl = patch.CreateObject(".voicectl", "1");
    patch.Connect(ctl, 0, patch.CreateObject("~sig"), 0);
    pHandle* metro = patch.CreateObject(".metro", "3");
    patch.Connect(patch.CreateObject(".loadbang"), 0, metro, 0);
    Voice v(patch);
    int count = 0;
    {
      const TestHelpers::ProbeScope probe;
      for (int n = 0; n < 4; n++) {
        v.On(60.f + static_cast<float>(n));
        for (int i = 0; i < 10; i++)
          v.Block();
        if (n == 2) {
          v.voice->takenAway();
          continue;
        }
        v.Off();
        for (int i = 0; i < 40; i++)
          v.Block();
      }
      count = TestHelpers::g_alloc_count.load();
    }
    CHECK(count == 0);
  }

  TEST_CASE("patcherVoice: the channels are added up (#1479)") {
    YSE::patcher patch;
    patch.create(2);
    pHandle* a = patch.CreateObject("~sig", "0.25");
    pHandle* b = patch.CreateObject("~sig", "0.125");
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(a, 0, dac, 0);
    patch.Connect(b, 0, dac, 1);
    Voice v(patch);
    CHECK(v.voice->samples.size() == 1);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.375f));
  }

  // ─── how it ends ────────────────────────────────────────────────────────────

  TEST_CASE("patcherVoice: ~thispoly ends the voice after the release (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    BuildInstrument(patch, "2 0 1 50");
    Voice v(patch);
    v.On(69.f);
    v.Blocks(20);
    CHECK_FALSE(v.Ended());
    v.Off();
    const int blocks = v.BlocksToEnd(1000);
    CHECK(blocks >= BlocksFor(0.045));
    CHECK(blocks <= BlocksFor(0.06));
    // And it can play again.
    v.On(69.f);
    CHECK(Peak(v.Blocks(4)) > 0.3f);
  }

  TEST_CASE("patcherVoice: ~thispoly can end the voice before the note-off (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    // A drum: no sustain.
    BuildInstrument(patch, "1 30 0 0");
    Voice v(patch);
    for (int n = 0; n < 2; n++) {
      CAPTURE(n);
      // The second note has to open a gate that is still open.
      v.On(69.f);
      CHECK(Peak(v.Blocks(4)) > 0.3f);
      const int blocks = v.BlocksToEnd(1000);
      CHECK(blocks < BlocksFor(0.2));
    }
  }

  TEST_CASE("patcherVoice: a message to ~thispoly ends the voice too (#1479)") {
    const std::pair<const char*, const char*> cases[] = {{"busy 1", "busy 0"},
                                                         {"busy 1", "mute 1"}};
    for (const auto& c : cases) {
      CAPTURE(c.second);
      YSE::patcher patch;
      patch.create(1);
      patch.Connect(patch.CreateObject("~sig", "0.5"), 0, patch.CreateObject("~dac"), 0);
      pHandle* poly = patch.CreateObject("~thispoly");
      pHandle* note = patch.CreateObject(".voice");
      pHandle* select = patch.CreateObject(".sel", "1 0");
      pHandle* on = patch.CreateObject(".m", c.first);
      pHandle* off = patch.CreateObject(".m", c.second);
      patch.Connect(note, 2, select, 0);
      patch.Connect(select, 0, on, 0);
      patch.Connect(select, 1, off, 0);
      patch.Connect(on, 0, poly, 0);
      patch.Connect(off, 0, poly, 0);
      Voice v(patch);
      v.On(60.f);
      v.Blocks(100);
      REQUIRE_FALSE(v.Ended());
      v.Off();
      // The last block still sounds, faded over its length.
      const std::vector<float> last = v.Blocks(1);
      CHECK(v.Ended());
      CHECK(last.front() > 0.4f);
      CHECK(last.back() == doctest::Approx(0.f));
      CHECK(Step(last) < 0.01f);
    }
  }

  TEST_CASE("patcherVoice: ~thispoly reports the voice and the size of its group (#1479)") {
    for (int outlet : {0, 2}) {
      YSE::patcher patch;
      patch.create(1);
      pHandle* poly = BuildLevel(patch, "~thispoly", "", outlet);
      pHandle* bang = patch.CreateObject(".b");
      patch.Connect(patch.CreateObject(".voice"), 2, bang, 0);
      patch.Connect(bang, 0, poly, 0);
      Voice v(patch);
      v.voice->place(3, 8);
      v.On(60.f);
      CHECK(v.Last() == doctest::Approx(outlet == 0 ? 3.f : 8.f));
    }
  }

  TEST_CASE("patcherVoice: without ~thispoly it ends after 100 ms of silence, once released "
            "(#1479)") {
    YSE::patcher patch;
    patch.create(1);
    BuildInstrument(patch, "2 20 0 0", false);
    Voice v(patch);
    v.On(69.f);
    // Silent for a second with the key down: the patch may be waiting.
    v.Blocks(BlocksFor(1.0));
    CHECK_FALSE(v.Ended());
    v.Off();
    const int blocks = v.BlocksToEnd(1000);
    CHECK(blocks >= BlocksFor(0.1));
    CHECK(blocks <= BlocksFor(0.1) + 2);
  }

  TEST_CASE("patcherVoice: a patch without a gate fades out at the release (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    patch.Connect(patch.CreateObject("~sig", "0.5"), 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.5f));
    v.Off();
    const std::vector<float> tail = v.Blocks(BlocksFor(0.005));
    CHECK(v.Ended());
    CHECK(tail.front() > 0.45f);
    CHECK(tail.back() == 0.f);
    CHECK(Step(tail) < 0.01f);
  }

  TEST_CASE("patcherVoice: the release limit ends a voice that never gets silent (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* hears = patch.CreateObject(".i");
    patch.Connect(note, 2, hears, 0);
    patch.Connect(patch.CreateObject("~sig", "0.5"), 0, patch.CreateObject("~dac"), 0);
    patcherVoice prototype(patch);
    CHECK(prototype.releaseLimit() == 30.f);

    SUBCASE("30 seconds by default") {
      Voice v(prototype);
      v.On(60.f);
      v.Block();
      v.Off();
      const int blocks = v.BlocksToEnd(BlocksFor(40.0));
      CHECK(v.Ended());
      CHECK(blocks == doctest::Approx(BlocksFor(30.005)).epsilon(0.001));
    }
    SUBCASE("set") {
      prototype.releaseLimit(0.5f);
      Voice v(prototype);
      v.On(60.f);
      v.Block();
      v.Off();
      const int blocks = v.BlocksToEnd(BlocksFor(2.0));
      CHECK(blocks >= BlocksFor(0.5));
      CHECK(blocks <= BlocksFor(0.51));
    }
    SUBCASE("off") {
      prototype.releaseLimit(0.f);
      Voice v(prototype);
      v.On(60.f);
      v.Block();
      v.Off();
      v.BlocksToEnd(BlocksFor(35.0));
      CHECK_FALSE(v.Ended());
    }
  }

  TEST_CASE("patcherVoice: a note after a cut starts from a closed gate and fades in (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    BuildInstrument(patch, "5 0 1 500");
    Voice v(patch);
    v.On(69.f);
    v.Blocks(20);
    v.voice->takenAway();
    v.On(69.f);
    const std::vector<float> start = v.Blocks(2);
    // 440 Hz at full level makes steps of 0.058; a click would be more.
    CHECK(std::fabs(start.front()) < 0.01f);
    CHECK(Step(start) < 0.06f);
    CHECK(Peak(v.Blocks(10)) > 0.9f);
  }

  TEST_CASE("patcherVoice: a cut voice sends a gate of 0 before the 1 (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    // Counts the gates that close.
    pHandle* note = patch.CreateObject(".voice");
    pHandle* select = patch.CreateObject(".sel", "0");
    pHandle* counter = patch.CreateObject(".counter");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 2, select, 0);
    patch.Connect(select, 0, counter, 0);
    patch.Connect(counter, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == 0.f);
    v.voice->takenAway();
    v.On(60.f);
    v.Blocks(3); // the fade-in
    CHECK(v.Last() >= 1.f);
  }

  // ─── the copy ───────────────────────────────────────────────────────────────

  TEST_CASE("patcherVoice: the patcher may go before the copies are made (#1479)") {
    auto patch = std::make_unique<YSE::patcher>();
    patch->create(1);
    BuildInstrument(*patch);
    patcherVoice prototype(*patch);
    SUBCASE("before") {
      patch.reset();
      Voice v(prototype);
      v.On(69.f);
      CHECK(Peak(v.Blocks(10)) > 0.5f);
    }
    SUBCASE("while it plays") {
      Voice v(prototype);
      v.On(69.f);
      v.Block();
      patch.reset();
      CHECK(Peak(v.Blocks(10)) > 0.5f);
    }
  }

  TEST_CASE("patcherVoice: a patcher that was not created gives a silent voice (#1479)") {
    YSE::patcher patch;
    LogCapture log;
    patcherVoice prototype(patch);
    CHECK(log.Count("patcherVoice") == 1);
    std::unique_ptr<dspVoice> v(prototype.clone());
    v->samples[0] = 1.f;
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v->process(intent);
    CHECK(intent == YSE::SS_STOPPED);
    CHECK(v->samples[0].maxValue() == 0.f);
  }

  TEST_CASE("patcherVoice: a copy keeps the IDs, and a definition its revision (#1479)") {
    YSE::PATCHER::patcherImplementation patch(1, nullptr);
    pHandle* gone = patch.CreateObject("~sig", "0.1");
    pHandle* kept = patch.CreateObject("~sig", "0.5");
    patch.Connect(kept, 0, patch.CreateObject("~dac", ""), 0);
    patch.DeleteObject(gone);
    const unsigned int id = kept->GetID();
    REQUIRE(id == 1);

    const auto first = patch.Voices()->Definition();
    CHECK(patch.Voices()->Definition()->revision == first->revision);
    YSE::PATCHER::patcherImplementation copy(patch.Voices(), *first);
    copy.LoadDefinition(*first);
    CHECK(copy.Objects() == 2);
    REQUIRE(copy.GetHandleFromID(id) != nullptr);
    CHECK(std::string(copy.GetHandleFromID(id)->Type()) == "~sig");
    CHECK(copy.Name() == patch.Name());
    CHECK(copy.BusOrigin() == patch.BusOrigin());

    // Where an object is drawn makes no difference to a voice.
    patch.SetObjectGuiProperty(kept, "x", "10");
    CHECK(patch.Voices()->Definition()->revision == first->revision);
    patch.CreateObject("~sig", "1");
    CHECK(patch.Voices()->Definition()->revision == first->revision + 1);
  }

  TEST_CASE("patcherVoice: a copy starts with the parameter values of now (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    BuildLevel(patch, ".param", "level 0.25 0 1", 0);
    REQUIRE(patch.SetParameter("level", 0.75f));
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.75f));
  }

  TEST_CASE("patcherVoice: a ~poly inside a patch keeps its own ~thispoly (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* poly = patch.CreateObject("~poly", "v 2");
    pHandle* sig = patch.CreateObject("~sig", "0.25");
    pHandle* out = patch.CreateObject("~out", "0");
    pHandle* gate = patch.CreateObject(".voice");
    pHandle* inner = patch.CreateObject("~thispoly");
    for (pHandle* object : {sig, out, gate, inner})
      patch.SetContainer(object, poly);
    patch.Connect(sig, 0, out, 0);
    // Busy at the start, free at the release: this is for the ~poly only.
    patch.Connect(gate, 2, inner, 0);
    patch.Connect(poly, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.5f));
    v.Off();
    v.Blocks(20);
    // The .voice inside the ~poly hears the gate, so nothing ends it.
    CHECK_FALSE(v.Ended());
  }

  // ─── names and files ────────────────────────────────────────────────────────

  TEST_CASE("patcherVoice: ~send and .s stay within a voice (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* sig = patch.CreateObject("~sig");
    patch.Connect(note, 1, patch.CreateObject(".s", "level"), 0);
    patch.Connect(patch.CreateObject(".r", "level"), 0, sig, 0);
    patch.Connect(sig, 0, patch.CreateObject("~send", "wire"), 0);
    patch.Connect(patch.CreateObject("~receive", "wire"), 0, patch.CreateObject("~dac"), 0);
    Voice a(patch);
    Voice b(patch);
    a.On(60.f, 0.5f);
    b.On(60.f, 0.25f);
    for (int i = 0; i < 4; i++) {
      a.Block();
      b.Block();
    }
    CHECK(a.Last() == doctest::Approx(0.5f));
    CHECK(b.Last() == doctest::Approx(0.25f));
  }

  TEST_CASE("patcherVoice: a named store is one for all voices (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    // Each note sends what the note before it left, then leaves its own.
    pHandle* note = patch.CreateObject(".voice");
    pHandle* order = patch.CreateObject(".trigger", "b b");
    pHandle* last = patch.CreateObject(".value", "last 0.125");
    pHandle* own = patch.CreateObject(".f");
    pHandle* store = patch.CreateObject(".value", "last");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 1, own, 1);
    patch.Connect(note, 2, order, 0);
    patch.Connect(order, 1, last, 0);
    patch.Connect(last, 0, level, 0);
    patch.Connect(order, 0, own, 0);
    patch.Connect(own, 0, store, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice a(patch);
    Voice b(patch);
    a.On(60.f, 0.5f);
    CHECK(a.Last() == doctest::Approx(0.125f));
    b.On(60.f, 0.75f);
    CHECK(b.Last() == doctest::Approx(0.5f));
  }

  TEST_CASE("patcherVoice: a ~buffer is loaded once, by the patcher, and shared (#1479)") {
    const TestHelpers::WorkFolder folder("patchervoice_buffer");
    const std::string file = folder / "level.wav";
    {
      auto made = YSE::DSP::sampleBuffer::create();
      made->setSize(1000);
      made->fill(0.5f);
      REQUIRE(made->write(file.c_str()));
    }
    auto patch = std::make_unique<YSE::patcher>();
    patch->create(1);
    patch->CreateObject("~buffer", "voice_1479 " + file);
    pHandle* peek = patch->CreateObject("~index", "voice_1479");
    patch->Connect(patch->CreateObject("~sig", "10"), 0, peek, 0);
    patch->Connect(peek, 0, patch->CreateObject("~dac"), 0);
    auto buffer = YSE::DSP::nameHolder::host().findBuffer("voice_1479");
    REQUIRE(buffer != nullptr);
    REQUIRE(buffer->frames() == 1000);

    patcherVoice prototype(*patch);
    // A copy that loaded the file again would put the 0.5 back.
    buffer->fill(0.25f);
    Voice a(prototype);
    a.On(60.f);
    a.Block();
    CHECK(a.Last() == doctest::Approx(0.25f).epsilon(0.001));

    SUBCASE("one release frees the name for all") {
      patch->ReleaseSharedNames();
      CHECK(YSE::DSP::nameHolder::host().findBuffer("voice_1479") == nullptr);
    }
    SUBCASE("a voice made after the patcher has gone still has the samples") {
      buffer.reset();
      patch.reset();
      CHECK(YSE::DSP::nameHolder::host().findBuffer("voice_1479") == nullptr);
      Voice b(prototype);
      b.On(60.f);
      b.Block();
      CHECK(b.Last() == doctest::Approx(0.25f).epsilon(0.001));
    }
    CHECK(a.Last() == doctest::Approx(0.25f).epsilon(0.001));
  }

  TEST_CASE("patcherVoice: what reaches outside does nothing, and the log says it once (#1479)") {
    const TestHelpers::WorkFolder folder("patchervoice_files");
    const std::string text = folder / "coll.txt";
    const std::string wave = folder / "buffer.wav";
    const std::string recording = folder / "record.wav";
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* bang = patch.CreateObject(".b");
    patch.Connect(note, 2, bang, 0);
    const auto onNote = [&](const std::string& message, pHandle* target) {
      pHandle* m = patch.CreateObject(".m", message);
      patch.Connect(bang, 0, m, 0);
      patch.Connect(m, 0, target, 0);
    };
    onNote("write " + text, patch.CreateObject(".coll"));
    onNote("write " + wave, patch.CreateObject("~buffer", "voice_1479_files 10"));
    onNote("open " + recording, patch.CreateObject("~sfrecord"));
#if YSE_ENABLE_MIDI_DEVICE
    onNote("144 60 100", patch.CreateObject(".midiout"));
    patch.CreateObject(".notein");
#endif
    patch.CreateObject("~adc");
    LogCapture log;
    {
      patcherVoice prototype(patch);
      Voice a(prototype);
      Voice b(prototype);
      a.On(60.f);
      b.On(60.f);
      a.Blocks(4);
      b.Blocks(4);
      YSE::INTERNAL::RtLog().drain();
    }
    for (const std::string& line : log.lines)
      INFO(line);
    CHECK(log.Count("these objects do nothing in a synth voice") == 1);
    CHECK(log.Count("~sfrecord") == 1);
    CHECK(log.Count("~adc") == 1);
#if YSE_ENABLE_MIDI_DEVICE
    CHECK(log.Count(".midiout") == 1);
    CHECK(log.Count(".notein") == 1);
#endif
    CHECK(log.Count("a synth voice does not write files") == 1);
    CHECK_FALSE(std::filesystem::exists(text));
    CHECK_FALSE(std::filesystem::exists(wave));
    CHECK_FALSE(std::filesystem::exists(recording));
  }

  // ─── time ───────────────────────────────────────────────────────────────────

  TEST_CASE("patcherVoice: .metro in ms runs on the blocks of the voice (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* metro = patch.CreateObject(".metro", "10");
    pHandle* counter = patch.CreateObject(".counter", "-1");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 2, metro, 0);
    patch.Connect(metro, 0, counter, 0);
    patch.Connect(counter, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == 0.f); // the bang of the start
    // Ten seconds, in no time at all: 1000 ticks, without drift.
    v.Blocks(BlocksFor(10.0) - 1);
    CHECK(v.Last() == doctest::Approx(1000.f).epsilon(0.0011));
  }

  TEST_CASE("patcherVoice: a .metro shorter than a block ticks as often as it should (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* metro = patch.CreateObject(".metro", "1");
    pHandle* counter = patch.CreateObject(".counter", "-1");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 2, metro, 0);
    patch.Connect(metro, 0, counter, 0);
    patch.Connect(counter, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    v.Blocks(BlocksFor(1.0));
    CHECK(v.Last() == doctest::Approx(1000.f).epsilon(0.006));
    // The release stops it.
    v.Off();
    const float stopped = v.Last();
    v.Blocks(10);
    CHECK(v.Last() == stopped);
  }

  TEST_CASE("patcherVoice: a new period counts from the last tick (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* metro = patch.CreateObject(".metro", "1000");
    pHandle* counter = patch.CreateObject(".counter", "-1");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 2, metro, 0);
    pHandle* period = patch.CreateObject(".*", "1000");
    patch.Connect(patch.CreateObject(".voicectl", "1 1"), 0, period, 0);
    patch.Connect(period, 0, metro, 1);
    patch.Connect(metro, 0, counter, 0);
    patch.Connect(counter, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    v.Blocks(BlocksFor(0.5));
    CHECK(v.Last() == 0.f);
    v.controllers[1] = 0.1f; // 100 ms: past already, so once and at once
    v.Blocks(2);
    CHECK(v.Last() == 1.f);
    v.Blocks(BlocksFor(1.0) - 1);
    CHECK(v.Last() == doctest::Approx(11.f));
  }

  TEST_CASE("patcherVoice: .clocker tells the time the voice has rendered (#1479)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* note = patch.CreateObject(".voice");
    pHandle* clocker = patch.CreateObject(".clocker", "20");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(note, 2, clocker, 0);
    patch.Connect(clocker, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    v.Blocks(BlocksFor(2.0));
    CHECK(v.Last() == doctest::Approx(2000.f).epsilon(0.012));
  }

} // TEST_SUITE("patchervoice")
