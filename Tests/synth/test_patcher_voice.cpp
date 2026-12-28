// SYNTH::patcherVoice (issue #1479, docs/design/patcher_voice.md): a patch as the
// voice of a synth. This file drives one voice block by block, as the synth does,
// without an engine; test_patcher_voice_synth.cpp plays them in a real synth.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "yse.hpp"
#include "dsp/sampling/nameHolder.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "internal/rtLogQueue.h"
#include "patcher/genericObjects/arrayParser.h"
#include "patcher/genericObjects/dictParser.h"
#include "patcher/pHandle.hpp"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/startWrites.h"
#include "patcher/voiceSource.h"
#include "support/alloc_probe.hpp"
#include "support/work_file.hpp"
#include "synth/patcherVoice.hpp"
#include "utils/json.hpp"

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
    // The next note of a mono line (synth::mono).
    void Restart(float note, float velocity = 1.f) {
      On(note, velocity);
      intent = YSE::SS_WANTSTORESTART;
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

  // The saved contents of a `.array`, `.dict` or `.coll`, as text.
  std::string Contents(YSE::patcher& patch, pHandle* store) {
    const nlohmann::json dump = nlohmann::json::parse(patch.DumpJSON());
    for (const auto& object : dump) {
      if (object.is_object() && object.value("ID", ~0U) == store->GetID())
        return object.value("state", nlohmann::json()).dump();
    }
    return "not in the patch";
  }

  // The saved contents of the first object of `type`.
  std::string ContentsOf(YSE::patcher& patch, const std::string& type) {
    const nlohmann::json dump = nlohmann::json::parse(patch.DumpJSON());
    for (const auto& object : dump) {
      if (object.is_object() && object.value("type", "") == type)
        return object.value("state", nlohmann::json()).dump();
    }
    return "not in the patch";
  }

  // `type` with `args`, and a cord from it into the first inlet of `to`.
  pHandle* Into(YSE::patcher& patch, const std::string& type, const std::string& args,
                pHandle* to) {
    pHandle* made = patch.CreateObject(type, args);
    patch.Connect(made, 0, to, 0);
    return made;
  }

  // What update() does for a patch that nothing renders.
  void TakeDocuments() {
    YSE::PATCHER::ArrayParser().WaitIdle();
    YSE::PATCHER::voiceSource::UpdateAll();
  }

  // To the `.r` called `to`: a bang for "", an int for "#1", else a list.
  void Send(YSE::patcher& patch, const std::string& message, const std::string& to) {
    if (message.empty()) {
      patch.PassBang(to);
    } else if (message[0] == '#') {
      patch.PassData(std::stoi(message.substr(1)), to);
    } else {
      patch.PassData(message, to);
    }
  }

  // What the engine does for the voices once the edits have paused: update() asks
  // for the job, and the pool runs it.
  void BringCopies() {
    using YSE::PATCHER::voiceSource;
    voiceSource::UpdateAll(voiceSource::clock::now() + voiceSource::EDIT_PAUSE);
    voiceSource::FinishJob();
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
    } const cases[] = {{".voice", "", 0, 61.25f},   {".voice", "", 1, 0.5f},
                       {".voice", "", 4, -0.5f},    {".voice", "", 5, 0.5f}, // no timbre received
                       {".voice", "", 6, -1.f}, // two semitones for a full turn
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

  TEST_CASE("patcherVoice: a restart sends a gate of 0 and then 1 (#1588)") {
    YSE::patcher patch;
    patch.create(1);
    // The pitch, plus a tenth for each gate that closes.
    pHandle* note = patch.CreateObject(".voice");
    pHandle* dac = patch.CreateObject("~dac");
    pHandle* closes = patch.CreateObject(".sel", "0");
    pHandle* counter = patch.CreateObject(".counter");
    pHandle* tenths = patch.CreateObject(".*", "0.1");
    pHandle* pitch = patch.CreateObject("~sig");
    pHandle* gates = patch.CreateObject("~sig");
    patch.Connect(note, 0, pitch, 0);
    patch.Connect(pitch, 0, dac, 0);
    patch.Connect(note, 2, closes, 0);
    patch.Connect(closes, 0, counter, 0);
    patch.Connect(counter, 0, tenths, 0);
    patch.Connect(tenths, 0, gates, 0);
    patch.Connect(gates, 0, dac, 0);
    // Which one came last.
    pHandle* last = patch.CreateObject("~sig");
    pHandle* open = patch.CreateObject(".*", "1000");
    patch.Connect(note, 2, open, 0);
    patch.Connect(open, 0, last, 0);
    patch.Connect(last, 0, dac, 0);
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(1060.f));

    // The pitch alone, as a glide or a legato moves it.
    v.voice->frequency(61.5f);
    CHECK(v.Last() == doctest::Approx(1061.5f));
    REQUIRE(v.voice->restarts());
    v.Restart(64.f);
    const std::vector<float> heard = v.Blocks(1);
    CHECK(heard.front() == doctest::Approx(1064.1f)); // it goes on: no fade
    CHECK(heard.back() == doctest::Approx(1064.1f));
    CHECK(v.intent == YSE::SS_PLAYING);

    // After the release the gate is 0 already.
    v.Off();
    CHECK(v.Last() == doctest::Approx(64.2f));
    v.Restart(65.f);
    CHECK(v.Last() == doctest::Approx(1065.2f));
  }

  TEST_CASE("patcherVoice: a restart while the voice fades out goes up from there (#1588)") {
    YSE::patcher patch;
    patch.create(1);
    patch.Connect(patch.CreateObject("~sig", "0.5"), 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    v.Block();
    v.Off();
    std::vector<float> heard = v.Blocks(1);
    CHECK(heard.back() < 0.3f);
    v.Restart(62.f);
    const std::vector<float> after = v.Blocks(BlocksFor(0.005) + 1);
    heard.insert(heard.end(), after.begin(), after.end());
    CHECK(Step(heard) < 0.01f);
    CHECK(heard.back() == doctest::Approx(0.5f));
    CHECK_FALSE(v.Ended());
  }

  TEST_CASE("patcherVoice: a restart waits for a patch that has been edited (#1588)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(patch.CreateObject("~sig", "0.25"), 0, dac, 0);
    Voice v(patch);
    v.On(60.f);
    v.Block();
    CHECK(v.voice->restarts());
    patch.Connect(patch.CreateObject("~sig", "0.5"), 0, dac, 0);
    BringCopies();
    // The next note has to start on the new copy, so the synth fades this one out.
    CHECK_FALSE(v.voice->restarts());
    // Asked too late, the note goes on with what it has.
    v.Restart(62.f);
    CHECK(v.Last() == doctest::Approx(0.25f));
    v.voice->takenAway();
    v.On(62.f);
    v.Blocks(BlocksFor(0.005));
    CHECK(v.Last() == doctest::Approx(0.75f));
    CHECK(v.voice->restarts());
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

  // ─── what a copy does not need (issue #1482) ────────────────────────────────

  TEST_CASE("patcherVoice: a copy has no queue for a handler and no places for whole files "
            "(#1482)") {
    YSE::oscHandler handler;
    YSE::PATCHER::patcherImplementation source(1, nullptr);
    CHECK_FALSE(source.HasOutgoingQueue());
    source.SetHandler(nullptr);
    CHECK_FALSE(source.HasOutgoingQueue());
    source.SetHandler(&handler);
    CHECK(source.HasOutgoingQueue());
    source.CreateObject("~groove", "no_buffer_1482");
    source.CreateObject(".s", "to_the_host_1482");

    const auto definition = source.Voices()->Definition();
    REQUIRE(definition != nullptr);
    YSE::PATCHER::patcherImplementation copy(source.Voices(), *definition);
    copy.LoadDefinition(*definition);
    CHECK(copy.Objects() == 2);
    CHECK_FALSE(copy.HasOutgoingQueue());
    REQUIRE(copy.FileIO() != nullptr);
    CHECK_FALSE(copy.FileIO()->HasLargePlaces());
    source.SetHandler(nullptr);
  }

  TEST_CASE("patcherVoice: what only draws does nothing in a voice, and changes nothing (#1482)") {
    // The host sees the patch itself. Its ~scope has its trace as before.
    const auto play = [](bool drawn) {
      YSE::patcher patch;
      patch.create(1);
      BuildInstrument(patch);
      if (drawn) {
        pHandle* sine = patch.CreateObject("~sine", "440");
        for (const char* type : {"~scope", "~spectroscope", "~plot"}) {
          pHandle* view = patch.CreateObject(type);
          patch.Connect(sine, 0, view, 0);
          CHECK(view->GetGuiValueCount() >= 3);
        }
        // Without a cord, so that its numbers count.
        pHandle* plot = patch.CreateObject("~plot", "8 2");
        patch.Connect(patch.CreateObject(".r", "to_plot"), 0, plot, 1);
      }
      Voice v(patch);
      v.On(60.f);
      std::vector<float> out = v.Blocks(20);
      if (drawn) {
        for (const char* message :
             {"1 2 3", "refer nothing_1482", "numpoints 4", "definerange 0 2"})
          patch.PassData(std::string(message), "to_plot");
        patch.PassData(5, "to_plot");
        patch.PassData(0.5f, "to_plot");
      }
      const std::vector<float> more = v.Blocks(20);
      out.insert(out.end(), more.begin(), more.end());
      return out;
    };
    const std::vector<float> plain = play(false);
    CHECK(Peak(plain) > 0.1f);
    CHECK(play(true) == plain);
  }

  TEST_CASE(
      "patcherVoice: ~scope, ~spectroscope and ~plot in a copy have nothing to show (#1482)") {
    YSE::PATCHER::patcherImplementation source(1, nullptr);
    pHandle* sine = source.CreateObject("~sine", "440");
    pHandle* scope = source.CreateObject("~scope", "2 4");
    pHandle* spectrum = source.CreateObject("~spectroscope", "10 0 256");
    pHandle* plot = source.CreateObject("~plot", "8 2");
    for (pHandle* view : {scope, spectrum, plot})
      source.Connect(sine, 0, view, 0);
    const auto definition = source.Voices()->Definition();
    REQUIRE(definition != nullptr);
    YSE::PATCHER::patcherImplementation copy(source.Voices(), *definition);
    copy.LoadDefinition(*definition);
    for (int i = 0; i < 60; i++) {
      source.Calculate(YSE::T_DSP);
      copy.Calculate(YSE::T_DSP);
    }
    for (pHandle* view : {scope, spectrum, plot}) {
      INFO(view->Type());
      pHandle* copied = copy.GetHandleFromID(view->GetID());
      REQUIRE(copied != nullptr);
      const std::string shown = view->GetGuiValue();
      CHECK(shown.size() > 20);
      const std::string empty = copied->GetGuiValue();
      const auto cells = static_cast<unsigned int>(std::count(empty.begin(), empty.end(), ' ')) + 1;
      CHECK(copied->GetGuiValueCount() == cells);
      for (unsigned int i = 0; i < cells; i++)
        CHECK(copied->GetGuiValueAt(i) == "0");
      CHECK(copied->GetGuiValueAt(cells).empty());
    }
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

  // ─── edits while they play (issue #1480) ────────────────────────────────────

  TEST_CASE("patcherVoice: SetParams with numbers reaches every voice (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* level = patch.CreateObject("~+", "0.25");
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patcherVoice prototype(patch);
    Voice sounding(prototype);
    Voice silent(prototype);
    sounding.On(60.f);
    CHECK(sounding.Last() == doctest::Approx(0.25f));
    level->SetParams("0.5");
    CHECK(sounding.Blocks(1).front() == doctest::Approx(0.5f));
    silent.On(60.f);
    CHECK(silent.Blocks(1).front() == doctest::Approx(0.5f));
    level->SetParams("0.75");
    CHECK(sounding.Last() == doctest::Approx(0.75f));
    CHECK(silent.Last() == doctest::Approx(0.75f));
  }

  TEST_CASE("patcherVoice: every message of the host reaches every voice (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* level = patch.CreateObject("~sig");
    pHandle* number = patch.CreateObject(".f");
    pHandle* counter = patch.CreateObject(".counter");
    patch.Connect(patch.CreateObject(".r", "x"), 0, level, 0);
    patch.Connect(patch.CreateObject(".r", "tick"), 0, counter, 0);
    patch.Connect(counter, 0, level, 0);
    patch.Connect(number, 0, level, 0);
    patch.Connect(patch.CreateObject(".param", "gain 0 0 1"), 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patcherVoice prototype(patch);
    Voice sounding(prototype);
    Voice silent(prototype);
    sounding.On(60.f);
    sounding.Block();
    // The next block of the one that plays, and the first of a note of the other,
    // which fades in after the cut.
    const auto both = [&](float expected) {
      CHECK(sounding.Blocks(1).front() == doctest::Approx(expected));
      silent.On(60.f);
      CHECK(silent.Blocks(4).back() == doctest::Approx(expected));
      silent.voice->takenAway();
      silent.intent = YSE::SS_STOPPED;
    };
    CHECK(patch.PassData(0.5f, "x"));
    both(0.5f);
    CHECK(patch.PassData(2, "x"));
    both(2.f);
    CHECK(patch.PassData(std::string("0.125"), "x"));
    both(0.125f);
    CHECK(patch.PassBang("tick"));
    const float first = sounding.Last();
    CHECK(patch.PassBang("tick"));
    both(first + 1.f);
    number->SetFloatData(0, 0.375f);
    both(0.375f);
    number->SetIntData(0, 3);
    both(3.f);
    level->SetListData(0, "set 0 0.25");
    both(0.25f);
    number->SetBang(0); // sends what it has
    both(3.f);
    CHECK(patch.SetParameter("gain", 0.625f));
    both(0.625f);
    // As a `.s` does it for any name.
    CHECK(patch.PassData(0.875f, "gain"));
    both(0.875f);
  }

  TEST_CASE("patcherVoice: SetParams in a ~poly reaches every voice (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* poly = patch.CreateObject("~poly", "v 2");
    pHandle* sig = patch.CreateObject("~sig", "0.25");
    pHandle* out = patch.CreateObject("~out", "0");
    patch.SetContainer(sig, poly);
    patch.SetContainer(out, poly);
    patch.Connect(sig, 0, out, 0);
    patch.Connect(poly, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.5f));
    sig->SetParams("0.5");
    BringCopies();
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(1.f));
  }

  TEST_CASE("patcherVoice: a silent voice does not lose messages (#1480)") {
    LogCapture log;
    YSE::patcher patch;
    patch.create(1);
    pHandle* sum = patch.CreateObject("~+");
    pHandle* named = patch.CreateObject("~sig");
    pHandle* own = patch.CreateObject("~+", "0");
    pHandle* shown = patch.CreateObject(".f");
    pHandle* named_r = patch.CreateObject(".r", "x");
    patch.Connect(named_r, 0, named, 0);
    patch.Connect(named_r, 0, shown, 0);
    patch.Connect(named, 0, sum, 0);
    patch.Connect(own, 0, sum, 1);
    patch.Connect(sum, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    float scale = 0.f;
    const auto thousand = [&](float by) {
      scale = by;
      for (int i = 1; i <= 1000; i++) {
        CHECK_MESSAGE(patch.PassData(static_cast<float>(i) * scale, "x"), i);
        own->SetParams(std::to_string(i));
      }
    };
    SUBCASE("between two notes") {
      v.On(60.f);
      v.Block();
      v.Off();
      v.BlocksToEnd(BlocksFor(1.));
      REQUIRE(v.Ended());
      thousand(1.f);
      v.On(60.f);
      CHECK(v.Blocks(1).front() == doctest::Approx(2000.f));
    }
    SUBCASE("while the sound of the synth is paused") {
      v.On(60.f);
      v.Block();
      v.voice->suspended();
      thousand(2.f);
      CHECK(v.Blocks(1).front() == doctest::Approx(3000.f)); // the note goes on
    }
    SUBCASE("while nothing calls the voice, and it was not told") {
      v.On(60.f);
      v.Block();
      thousand(3.f);
      v.Block();
      YSE::PATCHER::voiceSource::UpdateAll(); // as before every block
      v.Block();
      YSE::PATCHER::voiceSource::UpdateAll();
      CHECK(v.Last() == doctest::Approx(4000.f));
    }
    // The patcher itself, which nothing renders.
    CHECK(std::stof(shown->GetGuiValue()) == doctest::Approx(1000.f * scale));
    CHECK(log.Count("queue full") == 0);
  }

  TEST_CASE("patcherVoice: ~param starts a note at the value of now, and ramps in a note (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    patch.Connect(patch.CreateObject("~param", "level 0 0 1"), 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.f));
    patch.SetParameter("level", 1.f);
    const std::vector<float> ramp = v.Blocks(1);
    CHECK(ramp.front() < 0.5f);
    CHECK(Step(ramp) < 0.1f);
    v.Off();
    v.BlocksToEnd(BlocksFor(2.));
    REQUIRE(v.Ended());
    patch.SetParameter("level", 0.25f);
    v.On(60.f);
    CHECK(v.Blocks(1).front() == doctest::Approx(0.25f));
  }

  TEST_CASE("patcherVoice: a number goes to the object it was sent to, not to its ID (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* dac = patch.CreateObject("~dac");
    pHandle* old = patch.CreateObject("~+", "0.25");
    patch.Connect(old, 0, dac, 0);
    const unsigned int id = old->GetID();
    Voice v(patch);
    v.On(60.f);
    v.Block();
    patch.DeleteObject(old);
    pHandle* fresh = patch.CreateObject("~+", "0.5");
    patch.Connect(fresh, 0, dac, 0);
    REQUIRE(fresh->GetID() == id);
    fresh->SetParams("0.75");
    fresh->SetFloatData(1, 0.75f);
    CHECK(v.Last() == doctest::Approx(0.25f)); // it plays the one that was there
    BringCopies();
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.75f));
  }

  TEST_CASE("patcherVoice: a new structure is for the next note, a number for both (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* first = patch.CreateObject("~+", "0.25");
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(first, 0, dac, 0);
    Voice v(patch);
    v.On(60.f);
    v.Block();
    pHandle* second = patch.CreateObject("~sig", "0.5");
    patch.Connect(second, 0, dac, 0);
    BringCopies();
    CHECK(v.Last() == doctest::Approx(0.25f));
    first->SetParams("0.125");
    CHECK(v.Last() == doctest::Approx(0.125f));
    v.On(62.f);
    CHECK(v.Last() == doctest::Approx(0.625f));
    // And one object less.
    patch.DeleteObject(first);
    BringCopies();
    CHECK(v.Last() == doctest::Approx(0.625f));
    v.On(62.f);
    CHECK(v.Last() == doctest::Approx(0.5f));
  }

  TEST_CASE("patcherVoice: a note keeps its copy until it ends, through its release (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    BuildInstrument(patch, "5 0 1 200");
    Voice v(patch);
    v.On(69.f);
    v.Blocks(20);
    const float smooth = Step(v.Blocks(20));
    patch.Clear();
    BringCopies();
    std::vector<float> heard = v.Blocks(20);
    v.Off();
    while (!v.Ended() && heard.size() < 200000) {
      YSE::DSP::buffer& out = v.Block();
      heard.insert(heard.end(), out.getPtr(), out.getPtr() + out.getLength());
    }
    REQUIRE(v.Ended()); // it does not hang
    CHECK(heard.size() > static_cast<std::size_t>(YSE::SAMPLERATE / 5));
    CHECK(Step(heard) <= smooth * 1.05f); // and does not click
    v.On(69.f);
    CHECK(Peak(v.Blocks(20)) == 0.f); // the patch is empty now
  }

  TEST_CASE("patcherVoice: new copies wait until the edits pause, for a while (#1480)") {
    using YSE::PATCHER::voiceSource;
    YSE::patcher patch;
    patch.create(1);
    pHandle* dac = patch.CreateObject("~dac");
    Voice v(patch);
    const std::size_t before = YSE::PATCHER::patcherImplementation::LiveCount();
    const auto made = [&](voiceSource::clock::time_point now) {
      voiceSource::UpdateAll(now);
      voiceSource::FinishJob();
      return YSE::PATCHER::patcherImplementation::LiveCount() - before;
    };
    CHECK(made(voiceSource::clock::now() + std::chrono::seconds(1)) == 0); // no edit, no copy
    // Where an object is drawn is no edit, and neither is a number.
    dac->SetGuiProperty("x", "10");
    patch.PassData(1.f, "nobody");
    CHECK(made(voiceSource::clock::now() + std::chrono::seconds(1)) == 0);

    const auto early = voiceSource::clock::now();
    patch.Connect(patch.CreateObject("~sig", "0.5"), 0, dac, 0);
    const auto late = voiceSource::clock::now();
    CHECK(made(early + voiceSource::EDIT_PAUSE - std::chrono::milliseconds(1)) == 0);
    CHECK(made(late + voiceSource::EDIT_PAUSE) == 1);
    CHECK(made(late + std::chrono::seconds(1)) == 1); // once

    // Edits that do not pause: at the latest after EDIT_LIMIT.
    const auto start = voiceSource::clock::now();
    v.On(60.f); // takes the copy
    v.Block();
    CHECK(made(start) == 0); // and the old one is freed
    bool found = false;
    while (!found && voiceSource::clock::now() < start + std::chrono::seconds(5)) {
      patch.DeleteObject(patch.CreateObject("~sig"));
      found = made(voiceSource::clock::now()) == 1;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(found);
  }

  TEST_CASE("patcherVoice: many edits do not pile up copies (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* dac = patch.CreateObject("~dac");
    patcherVoice prototype(patch);
    std::vector<std::unique_ptr<Voice>> voices;
    voices.reserve(4);
    for (int i = 0; i < 4; i++)
      voices.push_back(std::make_unique<Voice>(prototype));
    const std::size_t before = YSE::PATCHER::patcherImplementation::LiveCount();
    for (auto& v : voices) {
      v->On(60.f);
      v->Block();
    }
    std::size_t most = 0;
    for (int i = 0; i < 40; i++) {
      patch.Connect(patch.CreateObject("~sig", "0.01"), 0, dac, 0);
      BringCopies();
      most = std::max(most, YSE::PATCHER::patcherImplementation::LiveCount());
      // One voice plays on, one never does anything, and two start notes.
      voices[0]->Block();
      if (i % 3 == 0) voices[2]->On(60.f);
      voices[2]->Block();
      voices[3]->On(60.f);
      voices[3]->Block();
      most = std::max(most, YSE::PATCHER::patcherImplementation::LiveCount());
    }
    CHECK(most <= before + 2 * voices.size());
    CHECK(voices[0]->Last() == doctest::Approx(0.f));
    CHECK(voices[3]->Last() == doctest::Approx(0.4f));
    voices.clear(); // with copies that wait, and that were given back
    CHECK(YSE::PATCHER::patcherImplementation::LiveCount() == before - 4);
  }

  TEST_CASE("patcherVoice: a new copy starts with the parameter values of now (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* dac = patch.CreateObject("~dac");
    patch.Connect(patch.CreateObject("~param", "level 0.1 0 1"), 0, dac, 0);
    Voice v(patch);
    patch.SetParameter("level", 0.5f);
    patch.Connect(patch.CreateObject("~sig", "0.25"), 0, dac, 0);
    BringCopies();
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.75f));
    // Set after the copy was made, and before it is used.
    patch.CreateObject("~sig");
    BringCopies();
    patch.SetParameter("level", 0.625f);
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.875f));
  }

  TEST_CASE("patcherVoice: a new structure is taken without an allocation (#1480)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    YSE::patcher patch;
    patch.create(1);
    BuildInstrument(patch);
    patch.CreateObject(".param", "gain 0 0 1");
    patch.CreateObject("~param", "level 0 0 1");
    Voice v(patch);
    v.On(60.f);
    v.Block();
    patch.CreateObject("~sig");
    BringCopies();
    patch.SetParameter("level", 1.f);
    int count = 0;
    {
      const TestHelpers::ProbeScope probe;
      v.On(62.f);
      for (int i = 0; i < 10; i++)
        v.Block();
      v.voice->suspended();
      v.Block();
      count = TestHelpers::g_alloc_count.load();
    }
    CHECK(count == 0);
    CHECK(Peak(v.Blocks(4)) > 0.05f);
  }

  TEST_CASE("patcherVoice: the patcher may go right after an edit (#1480)") {
    auto patch = std::make_unique<YSE::patcher>();
    patch->create(1);
    pHandle* dac = patch->CreateObject("~dac");
    patch->Connect(patch->CreateObject("~sig", "0.25"), 0, dac, 0);
    Voice v(*patch);
    v.On(60.f);
    v.Block();
    patch->Connect(patch->CreateObject("~sig", "0.5"), 0, dac, 0);
    patch.reset();
    CHECK(v.Last() == doctest::Approx(0.25f));
    BringCopies(); // from the last definition
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.75f));
  }

  TEST_CASE("patcherVoice: a new .voicectl gives its start value to the synth (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* ctl = BuildLevel(patch, ".voicectl", "11 0.5", 0);
    patcherVoice prototype(patch);
    Voice v(prototype);
    const auto keyboard = v.voice->createKeyboardState();
    REQUIRE(keyboard != nullptr);
    const auto start = [&](int number) {
      Flt values[128];
      std::fill(std::begin(values), std::end(values), -1.f);
      keyboard->startControllers(values);
      return values[number];
    };
    CHECK(start(11) == doctest::Approx(0.5f));
    const std::uint64_t revision = keyboard->startRevision();
    ctl->SetParams("11 0.25");
    CHECK(start(11) == doctest::Approx(0.25f));
    CHECK(keyboard->startRevision() != revision);
    patch.CreateObject(".voicectl", "12 0.75");
    BringCopies();
    CHECK(start(12) == doctest::Approx(0.75f));
  }

  TEST_CASE("patcherVoice: a start value set while a copy is made is the one that stays (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* ctl = BuildLevel(patch, ".voicectl", "11 0", 0);
    patcherVoice prototype(patch);
    Voice first(prototype);
    const auto keyboard = first.voice->createKeyboardState();
    REQUIRE(keyboard != nullptr);
    int value = 0;
    int wrong = 0;
    // What the synth would read, against what was set last.
    const auto check = [&] {
      Flt values[128] = {};
      keyboard->startControllers(values);
      if (std::abs(values[11] - static_cast<float>(value) / 128.f) > 1e-4f) wrong++;
    };
    for (int i = 0; i < 300; i++) {
      std::atomic<bool> made{false};
      std::thread setup([&] {
        const Voice other(prototype);
        made = true;
      });
      for (int sent = 0; !made; sent++) {
        check(); // the copy may be ready since the last one
        if (sent >= 200) continue;
        value = value % 128 + 1;
        ctl->SetParams("11 " + std::to_string(static_cast<float>(value) / 128.f));
      }
      setup.join();
      check();
    }
    CHECK(wrong == 0);
  }

  TEST_CASE("patcherVoice: a thread that sends all the time holds nobody up (#1480)") {
    using clock = std::chrono::steady_clock;
    YSE::patcher patch;
    patch.create(1);
    BuildLevel(patch, ".r", "x", 0);
    patcherVoice prototype(patch);
    std::vector<std::unique_ptr<Voice>> voices;
    voices.reserve(8);
    for (int i = 0; i < 8; i++)
      voices.push_back(std::make_unique<Voice>(prototype));

    std::atomic<int> sent{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> late{false};
    float last = 0.f;
    std::thread sender([&] {
      const auto limit = clock::now() + std::chrono::seconds(5);
      for (int n = 0; !stop && !late; n++) {
        last = static_cast<float>(n % 100) / 128.f;
        patch.PassData(last, "x");
        sent++;
        late = clock::now() > limit;
      }
    });
    // Two: the first may have been on its way already.
    const auto sendsMore = [&] {
      for (const int from = sent; sent < from + 2 && !late;)
        std::this_thread::yield();
    };
    sendsMore();
    const auto end = clock::now() + std::chrono::milliseconds(500);
    while (clock::now() < end)
      YSE::PATCHER::voiceSource::UpdateAll();
    voices.push_back(std::make_unique<Voice>(prototype));
    sendsMore(); // what came before is not in a new copy
    stop = true;
    sender.join();
    CHECK_FALSE(late);

    // And the last value is there after the next update.
    YSE::PATCHER::voiceSource::UpdateAll();
    for (std::size_t i = 0; i < voices.size(); i++) {
      CAPTURE(i);
      voices[i]->On(60.f);
      CHECK(voices[i]->Last() == doctest::Approx(last));
    }
  }

  TEST_CASE("patcherVoice: a patch that sends to itself does not go round for ever (#1480)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* level = patch.CreateObject("~sig");
    pHandle* in = patch.CreateObject(".r", "x");
    patch.Connect(in, 0, level, 0);
    patch.Connect(in, 0, patch.CreateObject(".s", "x"), 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    patch.PassData(0.5f, "x");
    v.On(60.f);
    CHECK(v.Last() == doctest::Approx(0.5f));
  }

  TEST_CASE("patcherVoice: edits and messages from one thread, notes on another (#1480)") {
    // For the sanitizers. Nothing is lost at the end.
    using YSE::PATCHER::voiceSource;
    YSE::patcher patch;
    patch.create(1);
    pHandle* dac = patch.CreateObject("~dac");
    pHandle* named = patch.CreateObject("~sig");
    pHandle* own = patch.CreateObject("~+", "0");
    // A parameter: a copy that is made at the very end has its value too.
    patch.Connect(patch.CreateObject(".param", "x 0 0 1000"), 0, named, 0);
    patch.Connect(patch.CreateObject(".r", "y"), 0, patch.CreateObject(".f"), 0);
    patch.Connect(named, 0, dac, 0);
    patch.Connect(own, 0, dac, 0);
    patch.CreateObject("~param", "level 0 0 1");
    patcherVoice prototype(patch);
    Voice a(prototype);
    Voice b(prototype);
    std::atomic<bool> stop{false};
    std::thread audio([&] {
      int n = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        for (Voice* v : {&a, &b}) {
          if (n % 7 == 0) v->On(60.f);
          if (n % 11 == 0) v->voice->suspended();
          if (n % 13 == 0) {
            v->voice->takenAway();
            v->intent = YSE::SS_STOPPED;
          }
          if (!v->Ended()) v->Block();
          n++;
        }
        std::this_thread::yield();
      }
    });
    std::thread pool([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        voiceSource::UpdateAll(voiceSource::clock::now() + voiceSource::EDIT_PAUSE);
        voiceSource::FinishJob();
        std::this_thread::yield();
      }
    });
    for (int i = 1; i <= 300; i++) {
      patch.PassData(static_cast<float>(i), "x");
      patch.PassData(i, "y");
      own->SetParams(std::to_string(i));
      patch.SetParameter("level", static_cast<float>(i % 2));
      if (i % 5 == 0) {
        pHandle* extra = patch.CreateObject("~sig", "0");
        patch.Connect(extra, 0, dac, 0);
        extra->SetParams("0.0");
        patch.DeleteObject(extra);
      }
      if (i % 50 == 0) patch.name("voices_" + std::to_string(i));
    }
    stop = true;
    audio.join();
    pool.join();
    voiceSource::UpdateAll();
    for (Voice* v : {&a, &b}) {
      v->Block();
      voiceSource::UpdateAll();
      v->On(60.f);
      v->Block();
      CHECK(v->Last() == doctest::Approx(600.f));
    }
  }

  // ─── stores with a name (#1574) ─────────────────────────────────────────────

  TEST_CASE("patcherVoice: a message changes a store with a name once (#1574)") {
    // Each `type args` gets `message`, and `store` is what it changes. Before it the
    // store has what `fill` gives. After it a note in the silent voice sends one of
    // `later` to the store, and only then does the sounding voice take the message:
    // were it to do the change too, that would show in at least one of them.
    struct row {
      std::string type;
      std::string args;
      std::string message;
      std::string store;
    };
    struct family {
      std::string type;
      std::string name;
      std::vector<std::string> fill;
      std::vector<std::string> later;
      std::vector<row> rows;
    };
    const std::vector<family> families = {
        {".array",
         "a",
         {"append 3 1 2 2 40"},
         {"clear", "append 99", "set 0 3", "append 1 1"},
         {{".array", "a", "append 5", "a"},        {".array", "a", "set 0 9", "a"},
          {".array", "a", "insert 1 8 7", "a"},    {".array", "a", "delete 0", "a"},
          {".array", "a", "clear", "a"},           {".array.push", "a", "5 6", "a"},
          {".array.unshift", "a", "5 6", "a"},     {".array.pop", "a", "", "a"},
          {".array.shift", "a", "", "a"},          {".array.insert", "a 1", "5 6", "a"},
          {".array.remove", "a", "#1", "a"},       {".array.stream", "a 6", "5 6", "a"},
          {".array.stream", "a 3", "", "a"},       {".array.reverse", "a", "", "a"},
          {".array.rotate", "a 1", "", "a"},       {".array.scramble", "a 7", "", "a"},
          {".array.shuffle", "a 7", "", "a"},      {".array.sort", "a", "", "a"},
          {".array.indexmap", "a", "1 0 2", "a"},  {".array.indexmap", "a 1 0 2", "", "a"},
          {".array.replace", "a 3 9", "", "a"},    {".array.replace", "a 3 9", "#1", "a"},
          {".array.thin", "a", "", "a"},           {".array.map", "a $i1 + 12", "", "a"},
          {".array.filter", "a $i1 > 2", "", "a"}, {".array.fill", "a 3 7", "", "a"}}},
        {".dict",
         "d",
         {"set v::one 1", "set v::two 2", "set w 3"},
         {"clear", "set v::one 9"},
         {{".dict", "d", "set x 5", "d"},
          {".dict", "d", "delete v::one", "d"},
          {".dict", "d", "clear", "d"},
          {".dict.pack", "d x y", "5", "d"},
          {".dict.strip", "d v", "", "d"},
          {".dict.group", "d other", "", "other"},
          {".dict.slice", "d other rest v", "", "other"},
          {".dict.slice", "d rest other v", "", "other"},
          {".dict.join", "d d other", "", "other"}}},
        {".coll",
         "c",
         {"1 10 20", "2 30", "5 5", "store foo 3"},
         {"clear", "1 10 20", "9 9", "deassoc bar 1", "subsym foo bar"},
         {{".coll", "c", "1 11", "c"},
          {".coll", "c", "store 9 1 2", "c"},
          {".coll", "c", "append 5", "c"},
          {".coll", "c", "insert 1 5", "c"},
          {".coll", "c", "remove 1", "c"},
          {".coll", "c", "delete 1", "c"},
          {".coll", "c", "clear", "c"},
          {".coll", "c", "sub 1 2 7", "c"},
          {".coll", "c", "nsub 1 1 7 8", "c"},
          {".coll", "c", "sort -1", "c"},
          {".coll", "c", "swap 1 2", "c"},
          {".coll", "c", "merge 1 7", "c"},
          {".coll", "c", "separate 2", "c"},
          {".coll", "c", "renumber 1", "c"},
          {".coll", "c", "renumber2", "c"},
          {".coll", "c", "assoc bar 1", "c"},
          {".coll", "c", "nstore bar 1 4", "c"},
          {".coll", "c", "subsym bar foo", "c"}}}};

    for (const family& all : families) {
      for (const row& r : all.rows) {
        for (const std::string& later : all.later) {
          CAPTURE(r.type);
          CAPTURE(r.args);
          CAPTURE(r.message);
          CAPTURE(later);
          struct {
            std::string before, changed, after;
          } plain, voiced;
          for (auto* result : {&plain, &voiced}) {
            YSE::patcher patch;
            patch.create(1);
            pHandle* source = patch.CreateObject(all.type, all.name);
            pHandle* store = patch.CreateObject(all.type, r.store);
            pHandle* change = patch.CreateObject(".m", later);
            pHandle* soft = patch.CreateObject(".sel", "0.5");
            patch.Connect(patch.CreateObject(".r", "fill"), 0, source, 0);
            patch.Connect(patch.CreateObject(".r", "in"), 0, patch.CreateObject(r.type, r.args), 0);
            patch.Connect(patch.CreateObject(".r", "later"), 0, change, 0);
            patch.Connect(patch.CreateObject(".voice"), 1, soft, 0);
            patch.Connect(soft, 0, change, 0);
            patch.Connect(change, 0, store, 0);
            for (const std::string& message : all.fill)
              Send(patch, message, "fill");
            result->before = Contents(patch, store);
            if (result == &plain) {
              Send(patch, r.message, "in");
              result->changed = Contents(patch, store);
              patch.PassBang("later");
              result->after = Contents(patch, store);
              continue;
            }
            patcherVoice prototype(patch);
            Voice sounding(prototype); // takes messages in its next block
            Voice silent(prototype); // takes them at once
            sounding.On(60.f);
            sounding.Block();
            Send(patch, r.message, "in");
            result->changed = Contents(patch, store);
            silent.On(60.f, 0.5f);
            silent.Block();
            sounding.Block();
            result->after = Contents(patch, store);
          }
          CHECK(plain.changed != plain.before); // or the row tests nothing
          CHECK(voiced.before == plain.before);
          CHECK(voiced.changed == plain.changed);
          CHECK(voiced.after == plain.after);
        }
      }
    }
  }

  TEST_CASE("patcherVoice: a .value keeps what came last (#1574)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* value = patch.CreateObject(".value", "x");
    pHandle* shown = patch.CreateObject(".f");
    patch.Connect(patch.CreateObject(".r", "in"), 0, value, 0);
    patch.Connect(patch.CreateObject(".r", "ask"), 0, value, 0);
    patch.Connect(patch.CreateObject(".voice"), 1, value, 0);
    patch.Connect(value, 0, shown, 0);
    patcherVoice prototype(patch);
    Voice sounding(prototype);
    Voice next(prototype);
    sounding.On(60.f, 0.25f);
    sounding.Block();
    for (const std::string sent : {"#3", "4.5", "5 6"}) {
      CAPTURE(sent);
      Send(patch, sent, "in");
      next.On(60.f, 0.5f); // leaves its velocity
      next.Block();
      sounding.Block(); // hears of the message only now
      patch.PassBang("ask");
      CHECK(std::stof(shown->GetGuiValue()) == doctest::Approx(0.5f));
    }
  }

  TEST_CASE("patcherVoice: a note changes a store with a name in each voice (#1574)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* notes = patch.CreateObject(".array", "notes");
    patch.Connect(patch.CreateObject(".voice"), 0, patch.CreateObject(".array.push", "notes"), 0);
    patcherVoice prototype(patch);
    Voice a(prototype);
    Voice b(prototype);
    a.On(60.f);
    a.Block();
    b.On(64.f);
    b.Block();
    a.On(67.f);
    a.Block();
    CHECK(Contents(patch, notes) == R"({"contents":[60.0,64.0,67.0]})");
  }

  TEST_CASE("patcherVoice: every voice has its own store without a name (#1574)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* own = patch.CreateObject(".array");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(patch.CreateObject(".r", "in"), 0, own, 0);
    patch.Connect(own, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    patcherVoice prototype(patch);
    Voice a(prototype);
    Voice b(prototype);
    Send(patch, "append 5 6", "in");
    Send(patch, "getsize", "in");
    for (Voice* v : {&a, &b}) {
      v->On(60.f);
      CHECK(v->Last() == doctest::Approx(2.f));
    }
  }

  TEST_CASE("patcherVoice: what follows the change of a store goes on in a voice (#1574)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* notes = patch.CreateObject(".array", "notes");
    pHandle* level = patch.CreateObject("~sig");
    patch.Connect(patch.CreateObject(".r", "fill"), 0, notes, 0);
    pHandle* in = patch.CreateObject(".r", "in");
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    SUBCASE("the reference") {
      pHandle* push = patch.CreateObject(".array.push", "notes");
      pHandle* length = patch.CreateObject(".array.length", "notes");
      patch.Connect(in, 0, push, 0);
      patch.Connect(push, 0, length, 0);
      patch.Connect(length, 0, level, 0);
      Voice v(patch);
      v.On(60.f);
      v.Block();
      Send(patch, "#5", "in");
      CHECK(v.Last() == doctest::Approx(1.f));
      Send(patch, "#5", "in");
      CHECK(v.Last() == doctest::Approx(2.f));
    }
    SUBCASE("the entry that sub changed") {
      pHandle* coll = patch.CreateObject(".coll", "presets");
      patch.Connect(in, 0, coll, 0);
      patch.Connect(coll, 0, level, 0);
      Voice v(patch);
      v.On(60.f);
      v.Block();
      Send(patch, "1 0.25", "in");
      Send(patch, "sub 1 1 0.5", "in");
      CHECK(v.Last() == doctest::Approx(0.5f));
    }
    SUBCASE("not the element that the patcher took out") {
      pHandle* pop = patch.CreateObject(".array.pop", "notes");
      patch.Connect(in, 0, pop, 0);
      patch.Connect(pop, 0, level, 0);
      patch.Connect(pop, 0, patch.CreateObject(".s", "taken 1"), 0);
      pHandle* shown = patch.CreateObject(".f");
      patch.Connect(pop, 0, shown, 0);
      Voice v(patch);
      v.On(60.f);
      v.Block();
      Send(patch, "append 3 4", "fill");
      Send(patch, "", "in");
      CHECK(v.Last() == doctest::Approx(0.f));
      CHECK(std::stof(shown->GetGuiValue()) == doctest::Approx(4.f));
    }
  }

  // ─── documents for a store with a name (#1576) ──────────────────────────────

  // `.r json` into a `load` object, whose reference has a `count` object send the
  // number of elements to the output. `.r add` goes into the store.
  struct Documents {
    YSE::patcher patch;
    pHandle* store = nullptr;

    explicit Documents(const std::string& family) {
      patch.create(1);
      store = patch.CreateObject("." + family, "notes");
      pHandle* load = patch.CreateObject("." + family + ".deserialize", "notes");
      pHandle* length = patch.CreateObject(".array.length", "notes");
      pHandle* level = patch.CreateObject("~sig");
      patch.Connect(patch.CreateObject(".r", "add"), 0, store, 0);
      patch.Connect(patch.CreateObject(".r", "json"), 0, load, 0);
      patch.Connect(load, 0, length, 0);
      patch.Connect(length, 0, level, 0);
      patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    }
    static void Update() {
      YSE::PATCHER::ArrayParser().WaitIdle();
      YSE::PATCHER::DictParser().WaitIdle();
      YSE::PATCHER::voiceSource::UpdateAll();
    }
  };

  TEST_CASE("patcherVoice: the patcher installs a document once (#1576)") {
    std::string family;
    std::string document;
    std::string later;
    std::string result;
    SUBCASE("array") {
      family = "array";
      document = "[1,2,3]";
      later = "append 4";
      result = R"({"contents":[1,2,3,4]})";
    }
    SUBCASE("dict") {
      family = "dict";
      document = R"({"a":1})";
      later = "set b 2";
      result = R"({"contents":{"a":1,"b":2},"order":["a","b"]})";
    }
    Documents made(family);
    patcherVoice prototype(made.patch);
    Voice sounding(prototype);
    Voice silent(prototype);
    sounding.On(60.f);
    sounding.Block();

    Send(made.patch, document, "json");
    Documents::Update();
    Send(made.patch, later, "add");
    // Neither the voice that plays, nor the one that has its next block now.
    for (int i = 0; i < 3; i++) {
      Documents::Update();
      sounding.Block();
    }
    silent.On(64.f);
    silent.Block();
    CHECK(Contents(made.patch, made.store) == result);
  }

  TEST_CASE("patcherVoice: a voice sends the reference once the document is there (#1576)") {
    Documents made("array");
    patcherVoice prototype(made.patch);
    Voice sounding(prototype);
    Voice silent(prototype);
    sounding.On(60.f);
    sounding.Block();

    Send(made.patch, "[1,2,3]", "json");
    YSE::PATCHER::ArrayParser().WaitIdle();
    // Parsed, but the patcher has not had a chance to install it.
    CHECK(sounding.Last() == doctest::Approx(0.f));
    Documents::Update();
    CHECK(sounding.Last() == doctest::Approx(3.f));
    silent.On(64.f);
    CHECK(silent.Last() == doctest::Approx(3.f));

    // Of two at once the patcher refuses the second, and so does every voice.
    {
      Send(made.patch, "[1]", "json");
      Send(made.patch, "[1,2]", "json");
      Documents::Update();
      const std::string kept = Contents(made.patch, made.store);
      const bool first = kept == R"({"contents":[1]})";
      CHECK((first || kept == R"({"contents":[1,2]})"));
      Documents::Update();
      CHECK(sounding.Last() == doctest::Approx(first ? 1.f : 2.f));
    }
    // One that cannot be read changes nothing, and the next one does.
    Send(made.patch, "[1,", "json");
    Documents::Update();
    Send(made.patch, "[1,2,3,4]", "json");
    Documents::Update();
    CHECK(sounding.Last() == doctest::Approx(4.f));
  }

  TEST_CASE("patcherVoice: a document sent right before the patcher goes is not lost (#1576)") {
    auto made = std::make_unique<Documents>("array");
    patcherVoice prototype(made->patch);
    Voice v(prototype);
    v.On(60.f);
    v.Block();
    Send(made->patch, "[1,2,3]", "json");
    made.reset();
    CHECK(v.Last() == doctest::Approx(3.f));
  }

  TEST_CASE("patcherVoice: documents from one thread, voices on another (#1576)") {
    // For the sanitizers. The last one arrives in the store and in every voice.
    Documents made("array");
    patcherVoice prototype(made.patch);
    Voice sounding(prototype);
    Voice silent(prototype);
    sounding.On(60.f);
    std::atomic<bool> stop{false};
    std::thread audio([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        sounding.Block();
        std::this_thread::yield();
      }
    });
    for (int i = 0; i < 300; i++) {
      Send(made.patch, i % 2 == 0 ? "[1,2]" : "[3]", "json");
      if (i % 3 == 0) YSE::PATCHER::voiceSource::UpdateAll();
      if (i % 5 == 0) Send(made.patch, "append 4", "add");
    }
    stop = true;
    audio.join();
    Documents::Update();
    Send(made.patch, "[1,2,3,4,5]", "json");
    Documents::Update();
    CHECK(Contents(made.patch, made.store) == R"({"contents":[1,2,3,4,5]})");
    CHECK(sounding.Last() == doctest::Approx(5.f));
    silent.On(64.f);
    CHECK(silent.Last() == doctest::Approx(5.f));
  }

  TEST_CASE("patcherVoice: a note in a voice still loads a document itself (#1576)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* notes = patch.CreateObject(".array", "notes");
    pHandle* text = patch.CreateObject(".m", "[5,6]");
    pHandle* bang = patch.CreateObject(".trigger", "b");
    patch.Connect(patch.CreateObject(".voice"), 0, bang, 0);
    patch.Connect(bang, 0, text, 0);
    patch.Connect(text, 0, patch.CreateObject(".array.deserialize", "notes"), 0);
    Voice v(patch);
    v.On(60.f);
    v.Block();
    YSE::PATCHER::ArrayParser().WaitIdle();
    v.Block();
    CHECK(Contents(patch, notes) == R"({"contents":[5,6]})");
  }

  // ─── what a patch sends by itself, to a store with a name (#1577) ───────────

  TEST_CASE("patcherVoice: a load changes a store with a name once (#1577)") {
    struct row {
      std::string type; // of the store
      void (*build)(YSE::patcher&);
    };
    const std::vector<row> rows = {
        {".array",
         [](YSE::patcher& p) {
           Into(p, ".loadmess", "append 1", p.CreateObject(".array", "notes"));
         }},
        {".array",
         [](YSE::patcher& p) {
           Into(p, ".loadbang", "", Into(p, ".m", "append 1", p.CreateObject(".array", "notes")));
         }},
        // Two changes, by way of a name.
        {".array",
         [](YSE::patcher& p) {
           Into(p, ".r", "in", p.CreateObject(".array", "notes"));
           pHandle* both = p.CreateObject(".trigger", "b b");
           pHandle* send = p.CreateObject(".s", "in");
           p.Connect(both, 1, Into(p, ".m", "append 1", send), 0);
           p.Connect(both, 0, Into(p, ".m", "append 2", send), 0);
           Into(p, ".loadbang", "", both);
         }},
        {".array",
         [](YSE::patcher& p) {
           p.CreateObject(".array", "notes");
           Into(p, ".param", "x 1 0 100", p.CreateObject(".array.push", "notes"));
         }},
        // The parameter sends once for its load and once for the message.
        {".array",
         [](YSE::patcher& p) {
           p.CreateObject(".array", "notes");
           Into(p, ".loadmess", "5",
                Into(p, ".param", "x 1 0 100", p.CreateObject(".array.push", "notes")));
         }},
        {".array",
         [](YSE::patcher& p) {
           p.CreateObject(".array", "notes");
           Into(p, ".param", "x 1 0 100", p.CreateObject(".array.push", "notes"));
           Into(p, ".loadmess", "5", p.CreateObject(".s", "x"));
         }},
        {".coll",
         [](YSE::patcher& p) {
           Into(p, ".loadmess", "append 5", p.CreateObject(".coll", "presets"));
         }},
        {".dict",
         [](YSE::patcher& p) { Into(p, ".loadmess", "set a 5", p.CreateObject(".dict", "d")); }},
    };
    for (std::size_t i = 0; i < rows.size(); i++) {
      CAPTURE(i);
      const std::string& type = rows[i].type;
      YSE::patcher made;
      made.create(1);
      rows[i].build(made);
      const std::string empty = ContentsOf(made, type);
      YSE::patcher loaded;
      loaded.create(1);
      loaded.ParseJSON(made.DumpJSON());
      const std::string expected = ContentsOf(loaded, type);
      CHECK(expected != empty);

      // The patcher that was loaded has done it. In the one that was built by hand
      // the first voice does.
      for (YSE::patcher* patch : {&loaded, &made}) {
        CAPTURE(patch == &loaded);
        patcherVoice prototype(*patch);
        Voice a(prototype);
        CHECK(ContentsOf(*patch, type) == expected);
        Voice b(prototype);
        CHECK(ContentsOf(*patch, type) == expected);
        for (int edit = 0; edit < 2; edit++) { // new copies for both
          patch->CreateObject("~sig");
          BringCopies();
          for (Voice* v : {&a, &b}) {
            v->On(60.f);
            v->Block();
          }
          YSE::PATCHER::voiceSource::UpdateAll();
          CHECK(ContentsOf(*patch, type) == expected);
        }
      }
    }
  }

  TEST_CASE("patcherVoice: a load in a ~poly changes a store once per voice of it (#1577)") {
    YSE::patcher made;
    made.create(1);
    made.CreateObject(".array", "notes");
    pHandle* poly = made.CreateObject("~poly", "v 3");
    pHandle* push = made.CreateObject(".array.push", "notes");
    pHandle* start = made.CreateObject(".loadmess", "1");
    made.SetContainer(push, poly);
    made.SetContainer(start, poly);
    made.Connect(start, 0, push, 0);
    YSE::patcher patch;
    patch.create(1);
    patch.ParseJSON(made.DumpJSON());
    CHECK(ContentsOf(patch, ".array") == R"({"contents":[1,1,1]})");
    patcherVoice prototype(patch);
    Voice a(prototype);
    Voice b(prototype);
    CHECK(ContentsOf(patch, ".array") == R"({"contents":[1,1,1]})");
  }

  TEST_CASE("patcherVoice: a .value that a load sets keeps what a note left (#1577)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* last = patch.CreateObject(".value", "last");
    pHandle* shown = patch.CreateObject(".f");
    patch.Connect(last, 0, shown, 0);
    Into(patch, ".loadmess", "0.25", last);
    Into(patch, ".r", "ask", last);
    patch.Connect(patch.CreateObject(".voice"), 1, last, 0);
    const auto value = [&] {
      patch.PassBang("ask");
      return std::stof(shown->GetGuiValue());
    };
    Voice v(patch);
    CHECK(value() == doctest::Approx(0.25f)); // built by hand, so this is new
    v.On(60.f, 0.5f);
    v.Block();
    patch.CreateObject("~sig");
    BringCopies();
    Voice another(patch);
    CHECK(value() == doctest::Approx(0.5f));
  }

  TEST_CASE("patcherVoice: a start added to a patch that plays arrives once (#1577)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* notes = patch.CreateObject(".array", "notes");
    patcherVoice prototype(patch);
    Voice a(prototype);
    Voice b(prototype);
    // One edit at a time, with new copies after each: the first of them send
    // into nothing.
    pHandle* start = patch.CreateObject(".loadmess", "append 1");
    BringCopies();
    pHandle* through = patch.CreateObject(".trigger", "l");
    BringCopies();
    patch.Connect(start, 0, through, 0);
    BringCopies();
    CHECK(Contents(patch, notes) == "null");
    patch.Connect(through, 0, notes, 0);
    BringCopies();
    CHECK(Contents(patch, notes) == R"({"contents":[1]})");
    patch.CreateObject("~sig");
    BringCopies();
    CHECK(Contents(patch, notes) == R"({"contents":[1]})");
    // Another message is another start.
    start->SetParams("append 2");
    BringCopies();
    CHECK(Contents(patch, notes) == R"({"contents":[1,2]})");
  }

  TEST_CASE("patcherVoice: a bang to a .loadbang starts the patch for the voices too (#1577)") {
    for (const bool bang : {true, false}) {
      CAPTURE(bang);
      YSE::patcher patch;
      patch.create(1);
      pHandle* notes = patch.CreateObject(".array", "notes");
      pHandle* start = bang ? Into(patch, ".loadbang", "", Into(patch, ".m", "append 1", notes))
                            : Into(patch, ".loadmess", "append 1", notes);
      start->SetBang(0);
      CHECK(Contents(patch, notes) == R"({"contents":[1]})");
      patcherVoice prototype(patch);
      Voice a(prototype);
      Voice b(prototype);
      CHECK(Contents(patch, notes) == R"({"contents":[1]})");
      // By hand again: once more, for all.
      start->SetBang(0);
      CHECK(Contents(patch, notes) == R"({"contents":[1,1]})");
    }
  }

  TEST_CASE("patcherVoice: a parameter changes a store with a name once (#1577)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* notes = patch.CreateObject(".array", "notes");
    pHandle* param = Into(patch, ".param", "x 0 0 100", patch.CreateObject(".array.push", "notes"));
    SUBCASE("set before there are voices") {
      CHECK(patch.SetParameter("x", 7.f));
      patcherVoice prototype(patch);
      Voice a(prototype);
      Voice b(prototype);
      CHECK(Contents(patch, notes) == R"({"contents":[7.0]})");
    }
    SUBCASE("set while they play") {
      patcherVoice prototype(patch);
      Voice sounding(prototype);
      Voice silent(prototype);
      sounding.On(60.f);
      sounding.Block();
      CHECK(Contents(patch, notes) == R"({"contents":[0.0]})"); // the load
      std::string result = R"({"contents":[0.0,7.0]})";
      SUBCASE("SetParameter") {
        CHECK(patch.SetParameter("x", 7.f));
      }
      SUBCASE("PassData") {
        CHECK(patch.PassData(7.f, "x"));
      }
      SUBCASE("the inlet") {
        param->SetFloatData(0, 7.f);
      }
      SUBCASE("a new default, in an edit") {
        param->SetParams("x 7 0 100");
        BringCopies();
      }
      SUBCASE("a new range, which sends nothing") {
        param->SetParams("x 0 0 200");
        BringCopies();
        result = R"({"contents":[0.0]})";
      }
      CHECK(Contents(patch, notes) == result);
      for (int i = 0; i < 2; i++) {
        sounding.Block();
        silent.On(60.f);
        silent.Block();
        YSE::PATCHER::voiceSource::UpdateAll();
      }
      CHECK(Contents(patch, notes) == result);
    }
  }

  TEST_CASE("patcherVoice: a note sets a parameter of its voice, and the store with it (#1577)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* notes = patch.CreateObject(".array", "notes");
    Into(patch, ".param", "x 0 0 100", patch.CreateObject(".array.push", "notes"));
    patch.Connect(patch.CreateObject(".voice"), 0, patch.CreateObject(".s", "x"), 0);
    patcherVoice prototype(patch);
    Voice a(prototype);
    Voice b(prototype);
    a.On(60.f);
    a.Block();
    CHECK(patch.SetParameter("x", 7.f)); // a gets it in its next block
    b.On(64.f);
    b.Block();
    a.Block();
    CHECK(Contents(patch, notes) == R"({"contents":[0.0,60.0,7.0,64.0]})");
  }

  TEST_CASE("patcherVoice: a parameter still reaches what is private to a voice (#1577)") {
    YSE::patcher patch;
    patch.create(1);
    pHandle* push = patch.CreateObject(".array.push", "notes");
    pHandle* length = patch.CreateObject(".array.length", "notes");
    pHandle* level = patch.CreateObject("~sig");
    patch.CreateObject(".array", "notes");
    Into(patch, ".param", "x 0 0 100", push);
    patch.Connect(push, 0, length, 0);
    patch.Connect(length, 0, level, 0);
    patch.Connect(level, 0, patch.CreateObject("~dac"), 0);
    Voice v(patch);
    v.On(60.f);
    v.Block();
    CHECK(patch.SetParameter("x", 7.f));
    CHECK(v.Last() == doctest::Approx(2.f)); // the load and this
  }

  TEST_CASE("patcherVoice: a document that a load sends is installed once (#1577)") {
    YSE::patcher made;
    made.create(1);
    pHandle* load = made.CreateObject(".array.deserialize", "notes");
    pHandle* length = made.CreateObject(".array.length", "notes");
    pHandle* level = made.CreateObject("~sig");
    pHandle* notes = made.CreateObject(".array", "notes");
    Into(made, ".loadmess", "[1,2,3]", load);
    Into(made, ".r", "add", notes);
    made.Connect(load, 0, length, 0);
    made.Connect(length, 0, level, 0);
    made.Connect(level, 0, made.CreateObject("~dac"), 0);
    YSE::patcher patch;
    patch.create(1);
    bool loaded = false;
    SUBCASE("by the patch") {
      loaded = true;
      patch.ParseJSON(made.DumpJSON());
      TakeDocuments();
    }
    SUBCASE("by the first voice") {}
    YSE::patcher& used = loaded ? patch : made;
    patcherVoice prototype(used);
    Voice a(prototype);
    Voice b(prototype);
    TakeDocuments();
    used.PassData(std::string("append 4"), "add");
    for (int i = 0; i < 3; i++) {
      TakeDocuments();
      a.On(60.f);
      a.Block();
      b.On(60.f);
      b.Block();
    }
    CHECK(ContentsOf(used, ".array") == R"({"contents":[1,2,3,4]})");
    // Each of them has sent the reference on.
    CHECK(a.Last() >= 3.f);
    CHECK(b.Last() >= 3.f);
  }

  TEST_CASE("patcherVoice: the store stays when the patcher goes before the copies (#1577)") {
    YSE::patcher made;
    made.create(1);
    Into(made, ".loadmess", "append 1", made.CreateObject(".array", "notes"));
    pHandle* length = made.CreateObject(".array.length", "notes");
    pHandle* level = made.CreateObject("~sig");
    pHandle* bang = made.CreateObject(".trigger", "b");
    made.Connect(made.CreateObject(".voice"), 0, bang, 0);
    made.Connect(bang, 0, length, 0);
    made.Connect(length, 0, level, 0);
    made.Connect(level, 0, made.CreateObject("~dac"), 0);
    auto patch = std::make_unique<YSE::patcher>();
    patch->create(1);
    patch->ParseJSON(made.DumpJSON());
    patcherVoice prototype(*patch);
    patch.reset();
    Voice a(prototype);
    Voice b(prototype);
    a.On(60.f);
    b.On(60.f);
    CHECK(a.Last() == doctest::Approx(1.f));
    CHECK(b.Last() == doctest::Approx(1.f));
  }

  TEST_CASE("patcherVoice: a parameter from one thread, voices on another (#1577)") {
    // For the sanitizers. The store has each value once: a voice adds none.
    YSE::patcher patch;
    patch.create(1);
    pHandle* notes = patch.CreateObject(".array", "notes");
    Into(patch, ".r", "do", notes);
    Into(patch, ".param", "x 0 0 1000", patch.CreateObject(".array.push", "notes"));
    patcherVoice prototype(patch);
    Voice sounding(prototype);
    Voice silent(prototype);
    sounding.On(60.f);
    std::atomic<bool> stop{false};
    std::thread audio([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        sounding.Block();
        std::this_thread::yield();
      }
    });
    for (int i = 0; i < 200; i++) {
      CHECK(patch.SetParameter("x", static_cast<float>(i)));
      if (i % 40 == 0) {
        patch.CreateObject("~sig");
        BringCopies();
      }
    }
    stop = true;
    audio.join();
    sounding.Block();
    std::string expected = "0.0"; // the load
    for (int i = 0; i < 200; i++)
      expected += "," + std::to_string(i) + ".0";
    CHECK(Contents(patch, notes) == R"({"contents":[)" + expected + "]}");
  }

  TEST_CASE("startWrites: one patcher makes the changes of an object (#1577)") {
    YSE::PATCHER::startWrites starts;
    CHECK(starts.Claim(10, 1));
    CHECK(starts.Claim(10, 1)); // its next change
    CHECK_FALSE(starts.Claim(10, 2));
    CHECK(starts.Claim(11, 2)); // another object
    CHECK(starts.Claim(10, YSE::PATCHER::startWrites::PATCH));
    CHECK_FALSE(starts.Claim(10, 1));
    // When it is full it forgets the oldest, and no other.
    for (std::uint64_t i = 2; i < YSE::PATCHER::startWrites::CAPACITY; i++)
      CHECK(starts.Claim(10 + i, 3));
    CHECK_FALSE(starts.Claim(11, 1));
    CHECK(starts.Claim(1000, 1));
    CHECK_FALSE(starts.Claim(11, 1));
    CHECK_FALSE(starts.Claim(1000, 2));
    CHECK(starts.Claim(10, 1));
  }

} // TEST_SUITE("patchervoice")
