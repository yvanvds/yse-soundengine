// Render golden test: the mix must be bit-identical for any render worker
// count (issue #857, the correctness oracle of the render-scheduler epic #856).
//
// The render pool is being replaced step by step — park-and-wake workers
// (#858), a task-graph scheduler with worker-owned queues and stealing (#859),
// voice slices with private accumulation (#860). Every one of those changes who
// renders which part of a block and in what order, and the ways that goes wrong
// — a task lost or run twice, a sum taken before its inputs finished, two
// threads accumulating into one buffer — all change the output. None of them
// needs to crash to be wrong. So the oracle is the output itself: render one
// deterministic scene with 0, 1, 2 and N render workers and require every
// block to match the 0-worker (fully serial) render bit for bit.
//
// THE SCENE
//
//   master
//   └── golden.parent            2 voices, post-fader send -> golden.capture
//       ├── golden.leaf0..3      3 voices each
//       ├── golden.leaf4         3 voices
//       │   └── golden.deep      2 voices
//       └── golden.swarm         2 * SLICE_CAPACITY + 7 voices (#860)
//   golden.capture (return)      insert = CaptureInsert
//
// Every render worker gets channel tasks to fight over (six siblings under
// the parent, one of them with a child of its own, so mix tasks run as
// continuations on whichever thread finished a subtree last). The swarm
// channel has enough voices for three voice slices (issue #860): three leaves
// of one channel, rendered on different workers into private buffers and
// summed in slice order by the channel's mix task. And the whole
// subtree reaches the capture through the task graph: each channel's mix task
// sums its children in list order, the parent's post-fader send taps into its
// slot, and the return's mix task — a continuation of the sources — gathers it
// and runs the insert that records the result. The capture therefore sees
// exactly what the subtree contributes to the master, without the rest of the
// master mix, which in the shared unit-test process carries whatever earlier
// suites left behind.
//
// Each voice is a naive sawtooth into a ladder filter whose cutoff steps every
// block: pure functions of the voice's own state, which the test resets from
// this thread before each run (between renderOffline() calls nothing renders,
// and the pool's handoff orders the writes before the workers' reads). The
// engine-side state around the voices — fader, pan gains, channel and send
// ramps — is settled before the first run and constant afterwards, and no
// control tick runs during a capture. Sounds are head-relative with doppler
// off, so neither the listener nor the tick clock can reach the mix.
//
// WHERE IT RUNS
//
// Suite `rendergolden` is part of the monolithic yse_unit_tests entry, and so
// of the dev-push TSan sweep (tests-tsan-full), and has its own ctest entry,
// which the per-PR TSan gate runs. It needs the test thread to be the only
// renderer: a live PortAudio stream would render the same scene concurrently
// (and changing the worker count under a live callback drops its jobs), so in
// a process where an earlier suite started one the case skips with a message.
// That only happens on a machine with an audio device; headless CI never has
// one.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "yse.hpp"
#include "channel/channelImplementation.h"
#include "channel/channelInterface.hpp"
#include "channel/channelManager.h"
#include "channel/channelMessage.h"
#include "dsp/dspObject.hpp"
#include "dsp/filters.hpp"
#include "dsp/ladderFilter.hpp"
#include "internal/denormalGuard.h"
#include "internal/global.h"
#include "sound/soundInterface.hpp"
#include "support/null_device.hpp"
#include "support/pool_blocker.hpp"
#include "support/timer_pacing.hpp"

namespace {

  constexpr int kLeaves = 5;
  constexpr int kVoicesPerLeaf = 3;
  constexpr int kParentVoices = 2;
  constexpr int kDeepVoices = 2;
  // Three voice slices: two full ones and a partial third (issue #860).
  constexpr int kSwarmVoices = 2 * YSE::CHANNEL::SLICE_CAPACITY + 7;
  static_assert(YSE::CHANNEL::MAX_SLICES >= 3, "the swarm channel needs three voice slices");
  constexpr int kVoices =
      kParentVoices + kLeaves * kVoicesPerLeaf + kDeepVoices + kSwarmVoices; // 19 + swarm
  constexpr int kBlocks = 48; // captured blocks per run

  // A deterministic voice: naive saw -> ladder filter with a stepped cutoff.
  // Everything it outputs is a function of state reset() puts back.
  class GoldenVoice : public YSE::DSP::dspSourceObject {
  public:
    void configure(int index) {
      increment = (55.f * static_cast<float>(1 + index % 7) * (1.f + 0.013f * index)) /
                  static_cast<float>(YSE::SAMPLERATE);
      baseCutoff = 400.f + 90.f * static_cast<float>(index);
      filter.setResonance(0.3f + 0.03f * static_cast<float>(index % 5));
    }

    // Test thread, only while nothing renders.
    void reset() {
      phase = 0.f;
      step = 0;
      calls = 0;
      filter.setCutoff(baseCutoff);
      filter.reset();
    }

    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOSTOP || intent == YSE::SS_WANTSTOPAUSE) {
        intent = intent == YSE::SS_WANTSTOSTOP ? YSE::SS_STOPPED : YSE::SS_PAUSED;
        return;
      }
      intent = YSE::SS_PLAYING;

      float* p = samples[0].getPtr();
      const UInt n = samples[0].getLength();
      for (UInt i = 0; i < n; ++i) {
        p[i] = 0.2f * (2.f * phase - 1.f);
        phase += increment;
        if (phase >= 1.f) phase -= 1.f;
      }
      filter.setCutoff(baseCutoff * (1.f + 0.25f * static_cast<float>(step % 8)));
      filter(samples[0]);
      ++step;
      ++calls;
    }

    void frequency(Flt) override {}

    // Blocks rendered since the last reset(). Read by the test thread after
    // renderOffline() returns, which joins every job of the block.
    int renderedBlocks() const {
      return calls;
    }

  private:
    YSE::DSP::ladderFilter filter;
    float increment = 0.f;
    float phase = 0.f;
    float baseCutoff = 1000.f;
    unsigned step = 0;
    int calls = 0;
  };

  // Records the return bus's summed input, block by block, into storage sized
  // before the run — no allocation on the render path.
  class CaptureInsert : public YSE::DSP::dspObject {
  public:
    void create() override {}

    // Test thread, only while nothing renders.
    void arm(std::size_t channels) {
      width = channels;
      data.assign(static_cast<std::size_t>(kBlocks) * channels * YSE::STANDARD_BUFFERSIZE, 0.f);
      block = 0;
      armed = true;
    }
    void disarm() {
      armed = false;
    }

    void process(MULTICHANNELBUFFER& buffer) override {
      createIfNeeded();
      if (!armed || block >= kBlocks) return;
      for (std::size_t c = 0; c < width && c < buffer.size(); ++c) {
        const UInt n = std::min<UInt>(buffer[c].getLength(), YSE::STANDARD_BUFFERSIZE);
        std::memcpy(slot(block, c), buffer[c].getPtr(), n * sizeof(float));
      }
      ++block;
    }

    int capturedBlocks() const {
      return block;
    }
    const std::vector<float>& samples() const {
      return data;
    }

  private:
    float* slot(int b, std::size_t c) {
      return data.data() + (static_cast<std::size_t>(b) * width + c) * YSE::STANDARD_BUFFERSIZE;
    }

    std::vector<float> data;
    std::size_t width = 0;
    int block = 0;
    bool armed = false;
  };

  // Records the loudest sample its channel's insert chain sees, per run.
  class PeakInsert : public YSE::DSP::dspObject {
  public:
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      createIfNeeded();
      for (auto& b : buffer) {
        const float* p = b.getPtr();
        for (UInt i = 0; i < b.getLength(); ++i)
          peak = std::max(peak, std::fabs(p[i]));
      }
    }
    // Test thread, only while nothing renders.
    void reset() {
      peak = 0.f;
    }
    float seen() const {
      return peak;
    }

  private:
    float peak = 0.f;
  };

  // A golden voice that can also take its time, without a change to its output.
  class UnevenVoice : public GoldenVoice {
  public:
    // Test thread, only while nothing renders.
    void cost(std::chrono::microseconds time) {
      spin = time;
    }
    void process(YSE::SOUND_STATUS& intent) override {
      const auto until = std::chrono::steady_clock::now() + spin;
      GoldenVoice::process(intent);
      while (std::chrono::steady_clock::now() < until) {}
    }

  private:
    std::chrono::microseconds spin{0};
  };

  // One impulse into a low-pass filter, whose tail decays into denormals within
  // a run.
  class TailVoice : public YSE::DSP::dspSourceObject {
  public:
    void configure(int index) {
      cutoff = 250.f + 20.f * static_cast<float>(index);
      reset();
    }
    // Test thread, only while nothing renders.
    void reset() {
      filter = std::make_unique<YSE::DSP::lowPass>();
      filter->setFrequency(cutoff);
      impulse = true;
    }
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOSTOP || intent == YSE::SS_WANTSTOPAUSE) {
        intent = intent == YSE::SS_WANTSTOSTOP ? YSE::SS_STOPPED : YSE::SS_PAUSED;
        return;
      }
      intent = YSE::SS_PLAYING;
      samples[0] = 0.f;
      if (impulse) samples[0].getPtr()[0] = 1.f;
      impulse = false;
      samples[0] = (*filter)(samples[0]);
    }
    void frequency(Flt) override {}

  private:
    std::unique_ptr<YSE::DSP::lowPass> filter;
    float cutoff = 250.f;
    bool impulse = true;
  };

  // True when this thread's arithmetic gives 0 in place of a denormal.
  bool threadFlushes() {
    volatile float smallest = std::numeric_limits<float>::min();
    volatile float half = smallest * 0.5f;
    float result = half;
    std::uint32_t pattern = 0;
    std::memcpy(&pattern, &result, sizeof pattern);
    return pattern == 0;
  }

  // A voice that burns a fixed time per block and counts the blocks it has
  // rendered — the master-slice case below checks the count from the
  // master's insert.
  class CountingVoice : public YSE::DSP::dspSourceObject {
  public:
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOSTOP || intent == YSE::SS_WANTSTOPAUSE) {
        intent = intent == YSE::SS_WANTSTOSTOP ? YSE::SS_STOPPED : YSE::SS_PAUSED;
        return;
      }
      intent = YSE::SS_PLAYING;
      const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(15);
      while (std::chrono::steady_clock::now() < until) {}
      samples[0] = 0.01f;
      blocks.fetch_add(1, std::memory_order_release);
    }
    void frequency(Flt) override {}
    std::atomic<int> blocks{0};
  };

  // The master's insert, run by the master's mix task: every voice on the
  // master must already have rendered this block, or the mix did not wait for
  // all of the master's voice slices.
  //
  // Counts are compared relative to `base`, each voice's count when the check
  // was armed (issue #981). The absolute counts differ by however many blocks
  // apart the voices started: the slow pool sets sounds up one by one, and an
  // update() that lands mid-setup promotes only the finished ones, so the rest
  // start rendering a block or more later. Comparing absolute counts read that
  // start offset as an early mix on every block.
  class MasterSliceCheck : public YSE::DSP::dspObject {
  public:
    void create() override {}
    void process(MULTICHANNELBUFFER&) override {
      createIfNeeded();
      if (!armed.load(std::memory_order_acquire)) return;
      int lo = -1;
      int hi = -1;
      for (std::size_t i = 0; i < voices.size(); ++i) {
        const int b = voices[i]->blocks.load(std::memory_order_acquire) - base[i];
        if (lo < 0 || b < lo) lo = b;
        if (b > hi) hi = b;
      }
      if (lo != hi) early.fetch_add(1, std::memory_order_relaxed);
      checked.fetch_add(1, std::memory_order_relaxed);
    }
    // Test thread, only while nothing renders: the release store to `armed`
    // publishes `base` to the render threads.
    void arm() {
      base.clear();
      for (auto* v : voices)
        base.push_back(v->blocks.load(std::memory_order_acquire));
      armed.store(true, std::memory_order_release);
    }
    // Test thread, after the run: blocks each voice rendered while armed.
    int renderedSinceArm(std::size_t i) const {
      return voices[i]->blocks.load(std::memory_order_acquire) - base[i];
    }
    std::vector<CountingVoice*> voices;
    std::vector<int> base;
    std::atomic<bool> armed{false};
    std::atomic<int> early{0};
    std::atomic<int> checked{0};
  };

  // File scope: a dspSourceObject / dspObject must outlive its sound's (or
  // return's) slow-pool teardown, which completes after the case returns.
  std::array<GoldenVoice, kVoices> g_voices;
  CaptureInsert g_capture;
  GoldenVoice g_busVoice;
  PeakInsert g_busInsert;

  void pump(int iterations) {
    for (int i = 0; i < iterations; ++i) {
      YSE::System().update();
      YSE::System().renderOffline(1);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  struct RunResult {
    std::vector<float> samples;
    int captured = 0;
    int minVoiceBlocks = 0;
    int maxVoiceBlocks = 0;
    int serialBlocks = 0; // blocks rendered on the test thread alone
    bool allParked = true; // pinned runs: every block started from parked workers
  };

  // Render kBlocks with `workers` render workers from freshly reset voices.
  //
  // With `pinnedWakeNs` > 0 the gate's decision depends on the scene only, not
  // on how fast this machine wakes a thread just now (issue #1437): every block
  // starts with that wake and open cost, and with all workers parked after a
  // pause longer than their spin window. Without the pause a block the gate
  // holds light would still open, to workers that are spinning anyway, and
  // could not be told from a heavy one.
  RunResult renderWith(int workers, std::size_t width, float pinnedWakeNs = 0.f) {
    auto& renderer = YSE::INTERNAL::Global().renderer();
    YSE::INTERNAL::Global().setRenderWorkerCount(workers);
    for (auto& v : g_voices)
      v.reset();
    g_capture.arm(width);
    RunResult r;
    for (int b = 0; b < kBlocks; ++b) {
      if (pinnedWakeNs > 0.f) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        r.allParked = r.allParked && TestHelpers::pacedUntil(3000, [&renderer, workers] {
                        return renderer.parkedWorkers() == workers;
                      });
        renderer.setWakeCost(pinnedWakeNs);
      }
      YSE::System().renderOffline(1);
      if (renderer.lastBlockSerial()) ++r.serialBlocks;
    }
    g_capture.disarm();

    r.samples = g_capture.samples();
    r.captured = g_capture.capturedBlocks();
    r.minVoiceBlocks = kBlocks * 2;
    r.maxVoiceBlocks = 0;
    for (const auto& v : g_voices) {
      r.minVoiceBlocks = std::min(r.minVoiceBlocks, v.renderedBlocks());
      r.maxVoiceBlocks = std::max(r.maxVoiceBlocks, v.renderedBlocks());
    }
    return r;
  }

  // Index of the first sample whose bit pattern differs, or -1.
  long firstDifference(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) return 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
      std::uint32_t x = 0;
      std::uint32_t y = 0;
      std::memcpy(&x, &a[i], sizeof x);
      std::memcpy(&y, &b[i], sizeof y);
      if (x != y) return static_cast<long>(i);
    }
    return -1;
  }

} // namespace

TEST_SUITE("rendergolden") {

  TEST_CASE("rendergolden: the mix is bit-identical for 0, 1, 2 and N render workers (#857)") {
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process, so the test thread is not the "
              "only renderer. The golden render needs to be the sole driver of the mix; it runs "
              "in its own process (yse_tests_rendergolden) and on headless CI.");
      return;
    }

    // Every voice must render regardless of what else is alive in the
    // process: lift the virtual-sound limit for the case, the same way the
    // #857 heavy-voice benchmarks do.
    const int previousMaxSounds = YSE::System().maxSounds();
    YSE::System().maxSounds(4096);
    // The scene's slice layout must be the one described above — three swarm
    // slices, whatever this machine measures — so the case pins #860's count
    // policy instead of the cost-driven one (issue #861). Slice membership is
    // fixed during the captured runs either way (it only changes on control
    // ticks); what the pin buys is a known number of parallel slices.
    YSE::CHANNEL::Manager().setSlicePolicy(YSE::CHANNEL::slicePolicy::byCount);

    for (int v = 0; v < kVoices; ++v)
      g_voices[v].configure(v);

    YSE::channel capture;
    capture.makeReturn("golden.capture");
    capture.setDSP(&g_capture);

    YSE::channel parent;
    parent.create("golden.parent", YSE::ChannelMaster());
    std::array<YSE::channel, kLeaves> leaves;
    for (int l = 0; l < kLeaves; ++l)
      leaves[l].create(("golden.leaf" + std::to_string(l)).c_str(), parent);
    YSE::channel deep;
    deep.create("golden.deep", leaves[kLeaves - 1]);
    YSE::channel swarm;
    swarm.create("golden.swarm", parent);
    pump(8); // channels live before sounds attach to them

    std::vector<std::unique_ptr<YSE::sound>> sounds;
    auto attach = [&sounds](GoldenVoice& voice, YSE::channel& ch) {
      auto s = std::make_unique<YSE::sound>();
      s->create(voice, &ch, 0.8f);
      s->relative(true);
      s->doppler(false);
      s->play();
      sounds.push_back(std::move(s));
    };
    int next = 0;
    for (int i = 0; i < kParentVoices; ++i)
      attach(g_voices[next++], parent);
    for (int l = 0; l < kLeaves; ++l)
      for (int i = 0; i < kVoicesPerLeaf; ++i)
        attach(g_voices[next++], leaves[l]);
    for (int i = 0; i < kDeepVoices; ++i)
      attach(g_voices[next++], deep);
    for (int i = 0; i < kSwarmVoices; ++i)
      attach(g_voices[next++], swarm);
    REQUIRE(next == kVoices);

    parent.send(0, capture, 1.0f);

    const bool allPlaying = TestHelpers::pacedPump(
        3000,
        [&sounds] {
          for (const auto& s : sounds)
            if (!s->isPlaying()) return false;
          return true;
        },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
    REQUIRE(allPlaying);

    // Settle every engine-side ramp (sound faders, pan gains, channel volumes,
    // the send level), then leave no control work pending: a manager update
    // inside a captured run would be the one thing in the render path not
    // driven by the voices.
    pump(4);
    YSE::System().renderOffline(64);
    YSE::INTERNAL::Global().takeUpdate();

    const std::size_t width = static_cast<std::size_t>(capture.getNumOutputs());
    REQUIRE(width > 0);

    const int n = std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 3, 8);
    // Parallel runs must be parallel: with serial gating on (issue #861), a
    // machine fast enough to render the scene in less than a wake would run
    // every "N worker" block on the test thread alone.
    auto& renderer = YSE::INTERNAL::Global().renderer();
    renderer.setSerialGating(false);
    const RunResult reference = renderWith(0, width);

    // The reference must be a real mix of every voice, or matching it proves
    // nothing: every block captured, every voice rendered once per block, and
    // audible signal in the capture.
    CHECK(reference.captured == kBlocks);
    CHECK(reference.minVoiceBlocks == kBlocks);
    CHECK(reference.maxVoiceBlocks == kBlocks);
    float peak = 0.f;
    for (float s : reference.samples)
      peak = std::max(peak, std::fabs(s));
    CHECK(peak > 0.05f);

    // The worker counts under test, ending on 0 again: the serial render must
    // also reproduce itself after the pool has been cycled.
    const int counts[] = {1, 2, n, 0};
    for (int workers : counts) {
      const RunResult run = renderWith(workers, width);
      const long diff = firstDifference(reference.samples, run.samples);
      INFO("render workers: " << workers);
      INFO("first differing sample: "
           << diff << " (block "
           << (diff < 0 ? -1 : diff / static_cast<long>(width * YSE::STANDARD_BUFFERSIZE)) << ")");
      CHECK(run.captured == kBlocks);
      CHECK(run.minVoiceBlocks == kBlocks); // no voice skipped...
      CHECK(run.maxVoiceBlocks == kBlocks); // ...and none rendered twice
      CHECK(diff == -1);
    }

    // Gating back on (issue #861): whatever the gate decides block by block —
    // serial or fanned out — the mix is the same. On the costs measured here
    // either decision can be right: workers that start late on a loaded machine
    // raise the open cost (issue #1437).
    renderer.setSerialGating(true);
    {
      const RunResult run = renderWith(n, width);
      INFO("gated run, render workers: " << n << ", serial blocks: " << run.serialBlocks);
      CHECK(run.captured == kBlocks);
      CHECK(run.minVoiceBlocks == kBlocks);
      CHECK(run.maxVoiceBlocks == kBlocks);
      CHECK(firstDifference(reference.samples, run.samples) == -1);
    }

    // And a scene of this weight (~90 filtered voices) is worth opening: with
    // the cost of doing so pinned to a fast wake, the gate opens every block
    // but solo samples (issue #1399). Those are sampled blocks: one per sample
    // period, the first one after the graph was rebuilt for `n` workers, and
    // one more if that sample rebalances the graph.
    {
      const float previousWakeNs = renderer.wakeCost();
      const RunResult run = renderWith(n, width, 5000.f);
      INFO("pinned gated run, render workers: " << n << ", serial blocks: " << run.serialBlocks
                                                << ", block cost ns: " << renderer.blockCost()
                                                << ", saving ns: " << renderer.parallelSaving());
      renderer.setWakeCost(previousWakeNs);
      CHECK(run.allParked);
      CHECK(run.captured == kBlocks);
      CHECK(run.minVoiceBlocks == kBlocks);
      CHECK(run.maxVoiceBlocks == kBlocks);
      CHECK(firstDifference(reference.samples, run.samples) == -1);
      constexpr int kPeriod = static_cast<int>(YSE::INTERNAL::renderScheduler::COST_SAMPLE_PERIOD);
      CHECK(run.serialBlocks <= kBlocks / kPeriod + 2);
    }

    // Tear down: auto-sized pool and the process's virtual-sound limit back,
    // every source stopped, the capture detached before the return goes away.
    YSE::INTERNAL::Global().setRenderWorkerCount(-1);
    YSE::CHANNEL::Manager().setSlicePolicy(YSE::CHANNEL::slicePolicy::automatic);
    YSE::System().maxSounds(previousMaxSounds);
    for (auto& s : sounds)
      s->stop();
    parent.clearSend(0);
    capture.setDSP(nullptr);
    pump(8);
    sounds.clear();
    pump(8);
  }

  TEST_CASE("rendergolden: a bus insert processes its subchannels, mixer order (#859 D3)") {
    // D3 on issue #859: a channel folds its children first, then runs its
    // insert chain. Before the task graph a bus's insert ran over the bus's own
    // sounds only, while its children were still rendering, and the children
    // were summed in afterwards — so an insert on a group bus with no sounds of
    // its own processed silence. Here the bus has none; its only signal comes
    // from a subchannel, and the insert must see it at every worker count.
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process (see the golden test above).");
      return;
    }
    const int previousMaxSounds = YSE::System().maxSounds();
    YSE::System().maxSounds(4096);

    g_busVoice.configure(3);
    g_busInsert.reset();

    YSE::channel bus;
    bus.create("d3.bus", YSE::ChannelMaster());
    YSE::channel child;
    child.create("d3.child", bus);
    bus.setDSP(&g_busInsert);
    pump(8);

    YSE::sound voice;
    voice.create(g_busVoice, &child, 0.8f);
    voice.relative(true);
    voice.doppler(false);
    voice.play();
    const bool playing = TestHelpers::pacedPump(
        3000, [&voice] { return voice.isPlaying(); },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
    REQUIRE(playing);
    pump(4);

    for (int workers : {0, 2}) {
      INFO("render workers: " << workers);
      YSE::INTERNAL::Global().setRenderWorkerCount(workers);
      g_busInsert.reset();
      YSE::System().renderOffline(16);
      CHECK(g_busInsert.seen() > 0.01f); // the subchannel's signal reached the bus insert
    }

    YSE::INTERNAL::Global().setRenderWorkerCount(-1);
    YSE::System().maxSounds(previousMaxSounds);
    voice.stop();
    bus.setDSP(nullptr);
    pump(8);
  }

  TEST_CASE("rendergolden: the master's mix waits for every one of its voice slices (#861)") {
    // The master's mix task used to be given one dependency for its own
    // sounds, however many voice slices it had, so with a second slice it
    // could run — summing, inserting, fading — while that slice was still
    // writing `out`. The count policy is pinned so the master gets three
    // slices; slices 1 and 2 hold enough 15 us voices that a mix started
    // after slice 0 alone certainly overtakes them.
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process (see the golden test above).");
      return;
    }
    const int previousMaxSounds = YSE::System().maxSounds();
    YSE::System().maxSounds(4096);
    YSE::CHANNEL::Manager().setSlicePolicy(YSE::CHANNEL::slicePolicy::byCount);

    constexpr int kMasterVoices = 2 * YSE::CHANNEL::SLICE_CAPACITY + 8;
    static std::array<CountingVoice, kMasterVoices> voices; // outlive the slow-pool deletes
    static MasterSliceCheck check;
    check.voices.clear();
    for (auto& v : voices)
      check.voices.push_back(&v);

    std::vector<std::unique_ptr<YSE::sound>> sounds;
    for (auto& v : voices) {
      // Start the second half of the voices a few blocks after the first, on
      // purpose: the staggered start the slow pool produces under load (issue
      // #981), made deterministic, so every run exercises the check's baseline.
      if (&v == &voices[kMasterVoices / 2]) pump(2);
      auto s = std::make_unique<YSE::sound>();
      s->create(v, &YSE::ChannelMaster(), 0.1f);
      s->relative(true);
      s->doppler(false);
      s->play();
      sounds.push_back(std::move(s));
    }
    const bool allPlaying = TestHelpers::pacedPump(
        3000,
        [&sounds] {
          for (const auto& s : sounds)
            if (!s->isPlaying()) return false;
          return true;
        },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        2);
    REQUIRE(allPlaying);
    pump(4);
    YSE::INTERNAL::Global().takeUpdate();

    YSE::ChannelMaster().setDSP(&check);
    pump(2); // the insert attaches on the audio thread
    YSE::INTERNAL::Global().takeUpdate();

    auto& renderer = YSE::INTERNAL::Global().renderer();
    renderer.setSerialGating(false);
    YSE::INTERNAL::Global().setRenderWorkerCount(3);
    check.arm();
    YSE::System().renderOffline(24);
    check.armed.store(false, std::memory_order_release);
    CHECK(check.checked.load() == 24);
    CHECK(check.early.load() == 0);
    // Every voice rendered every block: none was skipped, so an equal count
    // at each mix means the mix waited, not that the voices sat still.
    int minRendered = 24;
    int maxRendered = 24;
    for (std::size_t i = 0; i < check.voices.size(); ++i) {
      minRendered = std::min(minRendered, check.renderedSinceArm(i));
      maxRendered = std::max(maxRendered, check.renderedSinceArm(i));
    }
    CHECK(minRendered == 24);
    CHECK(maxRendered == 24);

    renderer.setSerialGating(true);
    YSE::INTERNAL::Global().setRenderWorkerCount(-1);
    YSE::ChannelMaster().setDSP(nullptr);
    YSE::CHANNEL::Manager().setSlicePolicy(YSE::CHANNEL::slicePolicy::automatic);
    YSE::System().maxSounds(previousMaxSounds);
    for (auto& s : sounds)
      s->stop();
    pump(8);
    sounds.clear();
    pump(8);
  }

  TEST_CASE("rendergolden: a render does not depend on how long its sounds take (#1678)") {
    // With measured costs in charge, a sound joins the cheapest voice slice and
    // control ticks move it to another one. The order in which the sounds are
    // added follows from that, and so do the last bits of the mix. The scene is
    // built and rendered twice, as a host does it, with other sounds the slow
    // ones the second time.
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process (see the golden test above).");
      return;
    }
    const int previousMaxSounds = YSE::System().maxSounds();
    YSE::System().maxSounds(4096);

    constexpr int kUneven = 40;
    static std::array<UnevenVoice, kUneven> voices; // outlive the slow-pool deletes
    for (int v = 0; v < kUneven; ++v)
      voices[v].configure(v);

    YSE::channel capture;
    capture.makeReturn("uneven.capture");
    capture.setDSP(&g_capture);
    YSE::channel parent;
    parent.create("uneven.parent", YSE::ChannelMaster());
    parent.send(0, capture, 1.0f);
    pump(8);
    const std::size_t width = static_cast<std::size_t>(capture.getNumOutputs());
    REQUIRE(width > 0);

    auto render = [&](bool firstHalfSlow) {
      for (int v = 0; v < kUneven; ++v)
        voices[v].cost(std::chrono::microseconds((v < kUneven / 2) == firstHalfSlow ? 60 : 0));
      YSE::channel ch;
      ch.create("uneven", parent);
      pump(8);
      std::vector<std::unique_ptr<YSE::sound>> sounds;
      for (auto& v : voices) {
        auto s = std::make_unique<YSE::sound>();
        s->create(v, &ch, 0.8f);
        s->relative(true);
        s->doppler(false);
        s->play();
        sounds.push_back(std::move(s));
      }
      pump(4);
      for (const auto& s : sounds)
        REQUIRE(s->isPlaying());
      YSE::System().renderOffline(64); // every ramp of the engine has settled

      for (auto& v : voices)
        v.reset();
      g_capture.arm(width);
      for (int b = 0; b < kBlocks; ++b) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      g_capture.disarm();
      CHECK(g_capture.capturedBlocks() == kBlocks);
      std::vector<float> result = g_capture.samples();
      sounds.clear();
      pump(16); // the voices are free for the next run
      return result;
    };

    const std::vector<float> first = render(true);
    const std::vector<float> second = render(false);
    float peak = 0.f;
    for (float s : first)
      peak = std::max(peak, std::fabs(s));
    CHECK(peak > 0.05f);
    CHECK(firstDifference(first, second) == -1);

    YSE::System().maxSounds(previousMaxSounds);
    parent.clearSend(0);
    capture.setDSP(nullptr);
    pump(8);
  }

  TEST_CASE("rendergolden: a render does not depend on how long its sounds take to set up "
            "(#1680)") {
    // The background pool sets a new sound up. The render went on meanwhile, so the
    // block in which a sound started, and the order in which the sounds joined their
    // channel, depended on the speed of the machine. Here the pool is busy for a while
    // before it comes to them, for longer in each run.
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process (see the golden test above).");
      return;
    }
    const int previousMaxSounds = YSE::System().maxSounds();
    YSE::System().maxSounds(4096);

    constexpr int kNew = 40;
    constexpr int kFirst = 30; // that start in the first block
    constexpr int kLateBlock = 8; // in which the others start
    static std::array<GoldenVoice, kNew> voices; // outlive the slow-pool deletes
    for (int v = 0; v < kNew; ++v)
      voices[v].configure(v);

    YSE::channel capture;
    capture.makeReturn("setup.capture");
    capture.setDSP(&g_capture);
    YSE::channel parent;
    parent.create("setup.parent", YSE::ChannelMaster());
    parent.send(0, capture, 1.0f);
    pump(8);
    const std::size_t width = static_cast<std::size_t>(capture.getNumOutputs());
    REQUIRE(width > 0);

    auto render = [&](std::chrono::milliseconds delay) {
      for (auto& v : voices)
        v.reset();
      g_capture.arm(width);
      std::array<YSE::channel, 2> channels;
      std::vector<std::unique_ptr<YSE::sound>> sounds;
      const auto start = [&](YSE::channel& ch, int from, int to) {
        ch.create("setup", parent);
        for (int v = from; v < to; ++v) {
          auto s = std::make_unique<YSE::sound>();
          s->create(voices[v], &ch, 0.8f);
          s->relative(true);
          s->doppler(false);
          s->play();
          sounds.push_back(std::move(s));
        }
      };
      const TestHelpers::PoolDelay first(delay);
      start(channels[0], 0, kFirst);
      for (int b = 0; b < kLateBlock; ++b) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      const TestHelpers::PoolDelay late(delay);
      start(channels[1], kFirst, kNew);
      for (int b = kLateBlock; b < kBlocks; ++b) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      g_capture.disarm();
      CHECK(g_capture.capturedBlocks() == kBlocks);
      // Each of them started in the block after it was made.
      for (int v = 0; v < kNew; ++v) {
        CAPTURE(v);
        CHECK(voices[v].renderedBlocks() == (v < kFirst ? kBlocks : kBlocks - kLateBlock));
      }
      std::vector<float> result = g_capture.samples();
      sounds.clear();
      pump(16); // the voices are free for the next run
      return result;
    };

    render(std::chrono::milliseconds(0)); // the send fades in here
    const std::vector<float> reference = render(std::chrono::milliseconds(0));
    float peak = 0.f;
    for (float s : reference)
      peak = std::max(peak, std::fabs(s));
    CHECK(peak > 0.05f);
    for (const int delay : {5, 20}) {
      CAPTURE(delay);
      CHECK(firstDifference(reference, render(std::chrono::milliseconds(delay))) == -1);
    }

    YSE::System().maxSounds(previousMaxSounds);
    parent.clearSend(0);
    capture.setDSP(nullptr);
    pump(8);
  }

  TEST_CASE("rendergolden: a tail that decays into denormals is the same on every thread "
            "(#1744)") {
    // The render workers flush denormals to zero. The thread that calls
    // renderOffline() did not, so the end of a tail depended on who rendered it.
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process (see the golden test above).");
      return;
    }
    const int previousMaxSounds = YSE::System().maxSounds();
    YSE::System().maxSounds(4096);

    constexpr int kChannels = 6;
    constexpr int kTails = 2 * kChannels;
    static std::array<TailVoice, kTails> voices; // outlive the slow-pool deletes
    for (int v = 0; v < kTails; ++v)
      voices[v].configure(v);

    YSE::channel capture;
    capture.makeReturn("tail.capture");
    capture.setDSP(&g_capture);
    YSE::channel parent;
    parent.create("tail.parent", YSE::ChannelMaster());
    parent.send(0, capture, 1.0f);
    std::array<YSE::channel, kChannels> channels;
    for (auto& ch : channels)
      ch.create("tail", parent);
    pump(8);
    std::vector<std::unique_ptr<YSE::sound>> sounds;
    for (int v = 0; v < kTails; ++v) {
      auto s = std::make_unique<YSE::sound>();
      s->create(voices[v], &channels[v % kChannels], 0.8f);
      s->relative(true);
      s->doppler(false);
      s->play();
      sounds.push_back(std::move(s));
    }
    pump(4);
    for (const auto& s : sounds)
      REQUIRE(s->isPlaying());
    YSE::System().renderOffline(64); // every ramp of the engine has settled
    YSE::INTERNAL::Global().takeUpdate();
    const std::size_t width = static_cast<std::size_t>(capture.getNumOutputs());
    REQUIRE(width > 0);

    auto render = [&](int workers) {
      YSE::INTERNAL::Global().setRenderWorkerCount(workers);
      for (auto& v : voices)
        v.reset();
      g_capture.arm(width);
      YSE::System().renderOffline(kBlocks);
      g_capture.disarm();
      CHECK(g_capture.capturedBlocks() == kBlocks);
      return g_capture.samples();
    };

    auto& renderer = YSE::INTERNAL::Global().renderer();
    renderer.setSerialGating(false);
    const std::vector<float> alone = render(0);
    float peak = 0.f;
    float smallest = 1.f;
    int denormals = 0;
    for (float s : alone) {
      const float size = std::fabs(s);
      peak = std::max(peak, size);
      if (size > 0.f) smallest = std::min(smallest, size);
      if (std::fpclassify(s) == FP_SUBNORMAL) ++denormals;
    }
    CHECK(peak > 0.001f);
    CHECK(smallest < 1e-36f); // the tails did get there
    CHECK(alone.back() == 0.f);
    CHECK(denormals == 0);
    for (int run = 0; run < 4; ++run) {
      CAPTURE(run);
      CHECK(firstDifference(alone, render(2)) == -1);
    }

    // The thread is the host's: it has its own mode back, whichever that was.
    CHECK_FALSE(threadFlushes());
    bool flushed = false;
    {
      const YSE::INTERNAL::flushToZeroScope host;
      YSE::System().renderOffline(1);
      flushed = threadFlushes();
    }
    CHECK(flushed);
    CHECK_FALSE(threadFlushes());

    renderer.setSerialGating(true);
    YSE::INTERNAL::Global().setRenderWorkerCount(-1);
    YSE::System().maxSounds(previousMaxSounds);
    for (auto& s : sounds)
      s->stop();
    parent.clearSend(0);
    capture.setDSP(nullptr);
    pump(8);
    sounds.clear();
    pump(8);
  }

  TEST_CASE("rendergolden: sounds churn through voice slices while rendering in parallel (#860)") {
    // The acceptance gate for voice slices under the sanitizers (issue #860):
    // one thread renders blocks back to back with two render workers, so a
    // swarm channel's slices run on three threads at once, while a control
    // thread creates, moves and destroys sounds at a high rate. The count on
    // the swarm channel swings across several slice boundaries, so slices open
    // and close (graph rebuilds) as well as fill and drain (no rebuild); the
    // audio thread applies every connect/disconnect between blocks, and the
    // slow pool sets up and frees the impls concurrently. A race or a
    // use-after-free is the sanitizer aborting; a plain build must not crash,
    // hang, or reach a non-finite sample. doctest macros stay on this thread.
    if (!TestHelpers::engineInit()) return;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process (see the golden test above).");
      return;
    }
    const int previousMaxSounds = YSE::System().maxSounds();
    YSE::System().maxSounds(4096);

    constexpr int kChurnVoices = 4 * YSE::CHANNEL::SLICE_CAPACITY + 8;
    static std::array<GoldenVoice, kChurnVoices> churnVoices; // outlive the slow-pool deletes
    for (int v = 0; v < kChurnVoices; ++v)
      churnVoices[v].configure(v);

    YSE::channel swarmA;
    swarmA.create("churn.swarmA", YSE::ChannelMaster());
    YSE::channel swarmB;
    swarmB.create("churn.swarmB", YSE::ChannelMaster());
    pump(8);

    YSE::INTERNAL::Global().setRenderWorkerCount(2);
    std::atomic<bool> stop{false};
    std::atomic<long> blocks{0};
    std::thread render([&stop, &blocks] {
      while (!stop.load(std::memory_order_relaxed)) {
        YSE::System().renderOffline(1);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    // The churn starts once a block has rendered: one renders at least once,
    // however the threads are scheduled (#1293).
    while (blocks.load(std::memory_order_relaxed) == 0)
      std::this_thread::yield();

    {
      // Control thread (this one): waves of creation and destruction. Every
      // slot is a voice; a live sound in slot v plays churnVoices[v].
      std::array<std::unique_ptr<YSE::sound>, kChurnVoices> live;
      // A voice object must not feed two sounds at once. A destroyed sound's
      // impl renders until the audio thread's next update releases it, so a
      // slot rests for a few rendered blocks before its voice is handed to a
      // new sound (counted in blocks, not rounds: under a sanitizer a block
      // can outlast many rounds).
      std::array<long, kChurnVoices> restUntilBlock{};
      unsigned rng = 12345u;
      auto next = [&rng] {
        rng = rng * 1664525u + 1013904223u;
        return rng >> 8;
      };
      for (int round = 0; round < 1200; ++round) {
        // Grow towards full in the first half of each 60-round wave, shrink
        // towards empty in the second: swarmA sweeps across every slice
        // boundary up to five slices and back. A few sounds hop to swarmB and
        // back (a MOVE: disconnect from one channel's slice, connect to the
        // other's).
        const bool growing = (round % 60) < 30;
        for (int k = 0; k < 16; ++k) {
          const int v = static_cast<int>(next() % kChurnVoices);
          if (growing && !live[v]) {
            if (blocks.load(std::memory_order_relaxed) < restUntilBlock[v]) continue;
            live[v] = std::make_unique<YSE::sound>();
            live[v]->create(churnVoices[v], &swarmA, 0.1f);
            live[v]->relative(true);
            live[v]->doppler(false);
            live[v]->play();
          } else if (!growing && live[v]) {
            live[v].reset();
            restUntilBlock[v] = blocks.load(std::memory_order_relaxed) + 4;
          } else if (live[v] && (next() % 8u) == 0u) {
            live[v]->moveTo((next() & 1u) ? swarmA : swarmB);
          }
        }
        YSE::System().update();
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
      // `live` goes out of scope here, destroying whatever is still playing
      // while the render thread keeps going.
    }
    for (int i = 0; i < 20; ++i) {
      YSE::System().update();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    stop.store(true, std::memory_order_relaxed);
    render.join();
    CHECK(blocks.load() > 0);

    YSE::INTERNAL::Global().setRenderWorkerCount(-1);
    pump(8);
    CHECK(std::isfinite(YSE::ChannelMaster().getPeakLinearPost()));
    CHECK(std::isfinite(swarmA.getPeakLinearPost()));
    YSE::System().maxSounds(previousMaxSounds);
  }

} // TEST_SUITE("rendergolden")
