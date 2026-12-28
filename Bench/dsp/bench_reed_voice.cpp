// Microbenchmarks for the clarinet (issue #1596): DSP::reedModel, and one
// SYNTH::reedVoice per block, to read next to BM_VaVoice_* and BM_SineVoice_*.

#include "dsp/physical/reedModel.hpp"
#include "headers/constants.hpp"
#include "headers/enums.hpp"
#include "synth/reedVoice.hpp"

#include <benchmark/benchmark.h>

namespace {

  // `moves`: with a vibrato, so that everything is computed again all the time.
  void runModel(benchmark::State& state, bool moves) {
    YSE::DSP::reedModel reed;
    reed.frequency(262.f).breath(0.7f).vibratoDepth(moves ? 20.f : 0.f);
    for (int i = 0; i < 200; ++i)
      reed();
    for (auto _ : state)
      benchmark::DoNotOptimize(reed().getPtr());
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  void BM_ReedModel_Steady(benchmark::State& state) {
    runModel(state, false);
  }
  BENCHMARK(BM_ReedModel_Steady);

  void BM_ReedModel_Vibrato(benchmark::State& state) {
    runModel(state, true);
  }
  BENCHMARK(BM_ReedModel_Vibrato);

  void BM_ReedVoice(benchmark::State& state) {
    YSE::SYNTH::reedVoice voice;
    voice.frequency(60.f); // a MIDI note: 262 Hz
    voice.velocity(0.9f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 200; ++i)
      voice.process(intent);
    for (auto _ : state) {
      voice.process(intent);
      benchmark::DoNotOptimize(voice.samples[0].getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_ReedVoice);

} // namespace
