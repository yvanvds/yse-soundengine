// Patches as synth voices (issue #1482, docs/design/patcher_voice.md, "Cost").
//
// Three things decide how many voices of a patch a host can promise:
//   - BM_PatchVoice_Render/<patch>/<voices>  one block of every voice in turn, on
//     one thread. `half_block` is the number of voices that fit in half of the
//     time a block lasts.
//   - BM_Engine_PatchVoiceSynth/<patch>/<voices>  the same in a YSE::synth, with
//     what the synth, the panner and the mix add.
//   - BM_PatchVoice_Copy/<patch>  making 16 copies, as addVoices has the setup
//     thread do. `bytes_per_copy` is the heap memory of one (glibc only, else it is
//     not there).
//
// `va` is SYNTH::vaVoice with one saw and an envelope on its filter, which sounds
// about like `small`: what the same instrument costs without a patch.

#include "yse.hpp"
#include "headers/constants.hpp"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcher.hpp"
#include "sound/soundInterface.hpp"
#include "support/bench_helpers.hpp"
#include "synth/patcherVoice.hpp"
#include "synth/synthInterface.hpp"
#include "synth/vaVoice.hpp"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 33)
#include <malloc.h>
#define YSE_BENCH_HEAP_BYTES 1
#endif
#endif

namespace {

  using YSE::pHandle;

  constexpr int kCopies = 16;
  constexpr int kBlocksPerIter = 64;

  // ── the patches ─────────────────────────────────────────────────────────────

  // A saw into a filter, with an envelope on the cutoff and the level: 10 objects.
  void BuildSmall(YSE::patcher& p) {
    pHandle* note = p.CreateObject(".voice");
    pHandle* mtof = p.CreateObject(".mtof");
    pHandle* osc = p.CreateObject(YSE::OBJ::D_SAW);
    pHandle* env = p.CreateObject(YSE::OBJ::D_ADSR, "5 200 0.6 300");
    pHandle* amount = p.CreateObject(YSE::OBJ::D_MULTIPLY, "3000");
    pHandle* cutoff = p.CreateObject(YSE::OBJ::D_ADD, "400");
    pHandle* filter = p.CreateObject(YSE::OBJ::D_SVF, "1000 0.4");
    pHandle* level = p.CreateObject(YSE::OBJ::D_MULTIPLY);
    pHandle* busy = p.CreateObject(YSE::OBJ::D_THISPOLY);
    pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC);
    p.Connect(note, 0, mtof, 0);
    p.Connect(mtof, 0, osc, 0);
    p.Connect(note, 2, env, 0);
    p.Connect(env, 0, amount, 0);
    p.Connect(amount, 0, cutoff, 0);
    p.Connect(osc, 0, filter, 0);
    p.Connect(cutoff, 0, filter, 1);
    p.Connect(filter, 0, level, 0);
    p.Connect(env, 0, level, 1);
    p.Connect(env, 0, busy, 0);
    p.Connect(level, 0, dac, 0);
  }

  // Four detuned chains like that, with vibrato, a slow LFO on the cutoffs,
  // distortion and a second filter: 61 objects.
  void BuildLarge(YSE::patcher& p) {
    pHandle* note = p.CreateObject(".voice");
    pHandle* mtof = p.CreateObject(".mtof");
    pHandle* pitch = p.CreateObject(YSE::OBJ::D_SIG);
    pHandle* wheel = p.CreateObject(".voicectl", "1 0.3");
    pHandle* vibratoLfo = p.CreateObject(YSE::OBJ::D_SINE, "5.5");
    pHandle* vibrato = p.CreateObject(YSE::OBJ::D_MULTIPLY);
    pHandle* slowLfo = p.CreateObject(YSE::OBJ::D_SINE, "0.3");
    pHandle* busy = p.CreateObject(YSE::OBJ::D_THISPOLY);
    pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC);
    p.Connect(note, 0, mtof, 0);
    p.Connect(mtof, 0, pitch, 0);
    p.Connect(vibratoLfo, 0, vibrato, 0);
    p.Connect(wheel, 0, vibrato, 1);

    const std::array<const char*, 4> detune = {"1", "1.004", "0.997", "0.5"};
    for (const char* ratio : detune) {
      pHandle* tuned = p.CreateObject(YSE::OBJ::D_MULTIPLY, ratio);
      pHandle* depth = p.CreateObject(YSE::OBJ::D_MULTIPLY, "4");
      pHandle* frequency = p.CreateObject(YSE::OBJ::D_ADD);
      pHandle* osc = p.CreateObject(YSE::OBJ::D_SAW);
      pHandle* env = p.CreateObject(YSE::OBJ::D_ADSR, "5 200 0.6 300");
      pHandle* amount = p.CreateObject(YSE::OBJ::D_MULTIPLY, "3000");
      pHandle* sweep = p.CreateObject(YSE::OBJ::D_MULTIPLY, "200");
      pHandle* moved = p.CreateObject(YSE::OBJ::D_ADD);
      pHandle* cutoff = p.CreateObject(YSE::OBJ::D_ADD, "600");
      pHandle* filter = p.CreateObject(YSE::OBJ::D_SVF, "1000 0.4");
      pHandle* drive = p.CreateObject(YSE::OBJ::D_OVERDRIVE, "2");
      pHandle* second = p.CreateObject(YSE::OBJ::D_SVF, "1000 0.1");
      pHandle* level = p.CreateObject(YSE::OBJ::D_MULTIPLY);
      p.Connect(pitch, 0, tuned, 0);
      p.Connect(vibrato, 0, depth, 0);
      p.Connect(tuned, 0, frequency, 0);
      p.Connect(depth, 0, frequency, 1);
      p.Connect(frequency, 0, osc, 0);
      p.Connect(note, 2, env, 0);
      p.Connect(env, 0, amount, 0);
      p.Connect(slowLfo, 0, sweep, 0);
      p.Connect(amount, 0, moved, 0);
      p.Connect(sweep, 0, moved, 1);
      p.Connect(moved, 0, cutoff, 0);
      p.Connect(osc, 0, filter, 0);
      p.Connect(cutoff, 0, filter, 1);
      p.Connect(filter, 0, drive, 0);
      p.Connect(drive, 0, second, 0);
      p.Connect(cutoff, 0, second, 1);
      p.Connect(second, 0, level, 0);
      p.Connect(env, 0, level, 1);
      p.Connect(env, 0, busy, 0);
      p.Connect(level, 0, dac, 0);
    }
  }

  // Only for what it takes to have a buffer in a patch.
  void BuildSampler(YSE::patcher& p) {
    p.Connect(p.CreateObject("~groove", "bench.none"), 0, p.CreateObject(YSE::OBJ::D_DAC), 0);
  }

  // The small patch with a scope and a spectroscope to look at while editing.
  void BuildDrawn(YSE::patcher& p) {
    BuildSmall(p);
    pHandle* osc = p.CreateObject(YSE::OBJ::D_SAW, "220");
    p.Connect(osc, 0, p.CreateObject(YSE::OBJ::D_SCOPE), 0);
    p.Connect(osc, 0, p.CreateObject(YSE::OBJ::D_SPECTROSCOPE), 0);
  }

  // One of each object that lets a message wait when two threads meet in it (#1713). Only for
  // the memory they take.
  void BuildNotes(YSE::patcher& p) {
    for (const char* type :
         {YSE::OBJ::M_FLUSH, YSE::OBJ::M_SUSTAIN, YSE::OBJ::M_POLY, YSE::OBJ::M_BORAX,
          YSE::OBJ::M_MIDIFLUSH, YSE::OBJ::M_PARSE, YSE::OBJ::M_FORMAT, YSE::OBJ::M_MPEPARSE,
          YSE::OBJ::M_RPNOUT, YSE::OBJ::M_NRPNOUT, YSE::OBJ::M_XCTLOUT, YSE::OBJ::M_MPECONFIG,
          YSE::OBJ::G_LINE, YSE::OBJ::G_BLINE, YSE::OBJ::G_THRESH, YSE::OBJ::G_QUICKTHRESH,
          YSE::OBJ::G_BONDO, YSE::OBJ::D_POLY})
      p.CreateObject(type);
  }

  void BuildEmpty(YSE::patcher&) {}

  // What a benchmark plays: a voice of the patch, or a vaVoice.
  struct instrument {
    YSE::patcher patch;
    std::unique_ptr<YSE::SYNTH::dspVoice> prototype;

    explicit instrument(void (*build)(YSE::patcher&)) {
      if (build == nullptr) {
        auto va = std::make_unique<YSE::SYNTH::vaVoice>();
        va->parameters().oscWave[0].store(YSE::SYNTH::VA_SAW);
        va->parameters().oscLevel[0].store(0.7f);
        va->parameters().filterEnvAmount.store(2.0f);
        prototype = std::move(va);
        return;
      }
      patch.create(1);
      build(patch);
      prototype = std::make_unique<YSE::SYNTH::patcherVoice>(patch);
    }
  };

  // ── rendering ───────────────────────────────────────────────────────────────

  void Render(benchmark::State& state, void (*build)(YSE::patcher&)) {
    if (!BenchHelpers::engineInitOffline()) {
      state.SkipWithError("YSE::System().initOffline() failed");
      return;
    }
    instrument played(build);

    struct note {
      std::unique_ptr<YSE::SYNTH::dspVoice> voice;
      YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    };
    std::array<Flt, 128> controllers{};
    std::vector<note> notes(static_cast<std::size_t>(state.range(0)));
    float key = 40.f;
    for (note& n : notes) {
      n.voice.reset(played.prototype->clone());
      n.voice->controllers(controllers.data());
      n.voice->frequency(key);
      n.voice->velocity(0.8f);
      key += 1.f;
    }
    const auto block = [&notes] {
      for (note& n : notes) {
        n.voice->process(n.intent);
        benchmark::DoNotOptimize(n.voice->samples[0].getPtr());
      }
    };
    float peak = 0.f;
    for (int i = 0; i < 200; i++) { // past the decay
      block();
      for (note& n : notes)
        peak = std::max(peak, n.voice->samples[0].maxValue());
    }
    if (!(peak > 0.f)) {
      state.SkipWithError("the voices are silent");
      return;
    }

    for (auto _ : state)
      block();

    const double voices = static_cast<double>(notes.size());
    const double halfBlock = 0.5 * YSE::STANDARD_BUFFERSIZE / YSE::SAMPLERATE;
    state.counters["per_voice"] = benchmark::Counter(
        voices, benchmark::Counter::kIsIterationInvariantRate | benchmark::Counter::kInvert);
    state.counters["half_block"] =
        benchmark::Counter(voices * halfBlock, benchmark::Counter::kIsIterationInvariantRate);
  }

#define RENDER_VOICES(name, build)                                                                 \
  BENCHMARK_CAPTURE(Render, name, build)                                                           \
      ->Name("BM_PatchVoice_Render/" #name)                                                        \
      ->Arg(1)                                                                                     \
      ->Arg(8)                                                                                     \
      ->Arg(16)                                                                                    \
      ->Arg(32)
  RENDER_VOICES(small, BuildSmall);
  RENDER_VOICES(large, BuildLarge);
  RENDER_VOICES(va, nullptr);
  BENCHMARK_CAPTURE(Render, drawn, BuildDrawn)->Name("BM_PatchVoice_Render/drawn")->Arg(16);

  void InSynth(benchmark::State& state, void (*build)(YSE::patcher&)) {
    if (!BenchHelpers::engineInitOffline()) {
      state.SkipWithError("YSE::System().initOffline() failed");
      return;
    }
    const int voices = static_cast<int>(state.range(0));
    {
      instrument played(build);
      YSE::synth synth;
      synth.create().addVoices(*played.prototype, voices);
      YSE::sound sound;
      sound.create(synth);
      if (!BenchHelpers::pumpUntil(
              [&] { return sound.isReady() && synth.getNumVoices() == voices; })) {
        state.SkipWithError("the synth did not get its voices");
        return;
      }
      sound.play();
      for (int i = 0; i < voices; i++)
        synth.noteOn(1, 40 + i, 0.8f);
      if (!BenchHelpers::pumpUntil([&] { return sound.isPlaying(); })) {
        state.SkipWithError("the notes did not start");
        return;
      }
      YSE::System().renderOffline(200); // past the decay
      BenchHelpers::settleControlPlane();

      for (auto _ : state) {
        YSE::System().renderOffline(kBlocksPerIter);
        benchmark::ClobberMemory();
      }
      state.counters["per_voice"] = benchmark::Counter(
          static_cast<double>(voices) * kBlocksPerIter,
          benchmark::Counter::kIsIterationInvariantRate | benchmark::Counter::kInvert);

      synth.allNotesOff();
      sound.stop();
      BenchHelpers::settleControlPlane();
    }
    for (int i = 0; i < 32; i++) // the deletes
      BenchHelpers::settleControlPlane();
  }

#define VOICES_IN_SYNTH(name, build)                                                               \
  BENCHMARK_CAPTURE(InSynth, name, build)                                                          \
      ->Name("BM_Engine_PatchVoiceSynth/" #name)                                                   \
      ->Arg(1)                                                                                     \
      ->Arg(8)                                                                                     \
      ->Arg(16)                                                                                    \
      ->Arg(32)                                                                                    \
      ->UseRealTime()
  VOICES_IN_SYNTH(small, BuildSmall);
  VOICES_IN_SYNTH(large, BuildLarge);
  VOICES_IN_SYNTH(va, nullptr);

  // ── making the copies ───────────────────────────────────────────────────────

#ifdef YSE_BENCH_HEAP_BYTES
  double HeapBytes() {
    const struct mallinfo2 info = mallinfo2();
    return static_cast<double>(info.uordblks) + static_cast<double>(info.hblkhd);
  }
#endif

  void Copy(benchmark::State& state, void (*build)(YSE::patcher&)) {
    if (!BenchHelpers::engineInitOffline()) {
      state.SkipWithError("YSE::System().initOffline() failed");
      return;
    }
    instrument played(build);
    using batch = std::array<std::unique_ptr<YSE::SYNTH::dspVoice>, kCopies>;
    const auto make = [&played](batch& voices) {
      for (auto& voice : voices)
        voice.reset(played.prototype->clone());
    };
    {
      // The memory of the second batch while the first is there: the first one fills
      // tables that all share, and what was freed before is not counted as new.
      batch first;
      batch second;
      make(first);
#ifdef YSE_BENCH_HEAP_BYTES
      const double before = HeapBytes();
      make(second);
      state.counters["bytes_per_copy"] = (HeapBytes() - before) / kCopies;
#endif
    }

    batch voices;
    for (auto _ : state) {
      make(voices);
      state.PauseTiming();
      for (auto& voice : voices)
        voice.reset();
      state.ResumeTiming();
    }
    state.counters["per_copy"] = benchmark::Counter(
        kCopies, benchmark::Counter::kIsIterationInvariantRate | benchmark::Counter::kInvert);
  }

#define COPIES(name, build) BENCHMARK_CAPTURE(Copy, name, build)->Name("BM_PatchVoice_Copy/" #name)
  COPIES(empty, BuildEmpty);
  COPIES(small, BuildSmall);
  COPIES(large, BuildLarge);
  COPIES(sampler, BuildSampler);
  COPIES(drawn, BuildDrawn);
  COPIES(notes, BuildNotes);
  COPIES(va, nullptr);

} // namespace
