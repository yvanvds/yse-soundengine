// Microbenchmarks for SYNTH::wavetableVoice (issue #1598): 16 voices per block, next to
// 16 of SYNTH::vaVoice with the same number of oscillators and the same filter.

#include "dsp/filters/analogFilter.hpp"
#include "headers/constants.hpp"
#include "headers/enums.hpp"
#include "synth/dspVoice.hpp"
#include "synth/vaVoice.hpp"
#include "synth/wavetableVoice.hpp"

#include <benchmark/benchmark.h>
#include <cstddef>
#include <memory>
#include <vector>

namespace {

  constexpr int VOICES = 16;

  // Sixteen held notes, a block of each at a time.
  void runChord(benchmark::State& state, YSE::SYNTH::dspVoice& prototype) {
    std::vector<std::unique_ptr<YSE::SYNTH::dspVoice>> voices;
    std::vector<YSE::SOUND_STATUS> intents(VOICES, YSE::SS_WANTSTOPLAY);
    for (int i = 0; i < VOICES; ++i) {
      voices.emplace_back(prototype.clone());
      voices.back()->frequency(static_cast<float>(40 + 3 * i));
      voices.back()->velocity(0.9f);
    }
    const auto block = [&] {
      for (std::size_t i = 0; i < voices.size(); ++i)
        voices[i]->process(intents[i]);
    };
    for (int i = 0; i < 200; ++i)
      block(); // to the sustain
    for (auto _ : state) {
      block();
      benchmark::DoNotOptimize(voices.back()->samples[0].getPtr());
    }
    state.SetItemsProcessed(state.iterations() * VOICES * YSE::STANDARD_BUFFERSIZE);
  }

  void BM_WavetableVoice_16(benchmark::State& state) {
    YSE::SYNTH::wavetableVoice voice;
    YSE::SYNTH::wavetableParams& p = voice.parameters();
    p.oscLevel[1] = state.range(0) > 1 ? 0.7f : 0.f;
    p.oscPosition[1] = 0.6f;
    p.oscFine[1] = 10.f;
    runChord(state, voice);
  }
  BENCHMARK(BM_WavetableVoice_16)->ArgName("oscillators")->Arg(1)->Arg(2);

  // Everything on: the first modulated by the second, warps, sub, noise, and an LFO on the
  // pitch and the positions.
  void BM_WavetableVoice_16All(benchmark::State& state) {
    YSE::SYNTH::wavetableVoice voice;
    YSE::SYNTH::wavetableParams& p = voice.parameters();
    for (int i = 0; i < YSE::SYNTH::wavetableParams::OSCILLATORS; ++i) {
      p.oscLevel[i] = 0.5f;
      p.oscPosition[i] = 0.4f;
      p.oscLfo[i] = 0.3f;
      p.oscWarp[i] = YSE::DSP::wavetableOscillator::BEND;
      p.oscAmount[i] = 0.4f;
    }
    p.phaseModulation = 0.3f;
    p.ringModulation = 0.3f;
    p.subLevel = 0.3f;
    p.noiseLevel = 0.1f;
    p.lfoPitch = 0.2f;
    runChord(state, voice);
  }
  BENCHMARK(BM_WavetableVoice_16All);

  void BM_VaVoice_16(benchmark::State& state) {
    YSE::SYNTH::vaVoice voice;
    YSE::SYNTH::vaParams& p = voice.parameters();
    p.oscLevel[1] = state.range(0) > 1 ? 0.7f : 0.f;
    p.oscDetune[1] = 0.1f;
    p.filterModel = YSE::SYNTH::VA_TRANSISTOR_LADDER;
    runChord(state, voice);
  }
  BENCHMARK(BM_VaVoice_16)->ArgName("oscillators")->Arg(1)->Arg(2);

} // namespace
