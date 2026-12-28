// Microbenchmarks for the string (issue #1594): DSP::stringModel, and one
// SYNTH::stringVoice per block, to read next to BM_VaVoice_* and BM_SineVoice_*.

#include "dsp/physical/stringModel.hpp"
#include "headers/constants.hpp"
#include "headers/enums.hpp"
#include "synth/stringVoice.hpp"

#include <benchmark/benchmark.h>

namespace {

  // One line or two; `moves`: the pitch changes in each block.
  void runModel(benchmark::State& state, float detune, bool moves) {
    YSE::DSP::stringModel string;
    string.frequency(110.f).decay(YSE::DSP::stringModel::LONGEST_DECAY).stiffness(0.3f);
    string.detune(detune).pluck();
    for (int i = 0; i < 50; ++i)
      string();
    bool up = false;
    for (auto _ : state) {
      if (moves) {
        string.frequency(up ? 112.f : 110.f);
        up = !up;
      }
      if (string.quiet()) string.pluck(); // it does not ring for ever
      benchmark::DoNotOptimize(string().getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  void BM_StringModel_OneLine(benchmark::State& state) {
    runModel(state, 0.f, false);
  }
  BENCHMARK(BM_StringModel_OneLine);

  void BM_StringModel_TwoLines(benchmark::State& state) {
    runModel(state, 2.f, false);
  }
  BENCHMARK(BM_StringModel_TwoLines);

  void BM_StringModel_TwoLinesBend(benchmark::State& state) {
    runModel(state, 2.f, true);
  }
  BENCHMARK(BM_StringModel_TwoLinesBend);

  void BM_StringVoice(benchmark::State& state) {
    YSE::SYNTH::stringVoice voice;
    voice.parameters().decay.store(YSE::DSP::stringModel::LONGEST_DECAY);
    voice.frequency(45.f); // a MIDI note: 110 Hz
    voice.velocity(0.9f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 50; ++i)
      voice.process(intent);
    for (auto _ : state) {
      if (intent == YSE::SS_STOPPED) intent = YSE::SS_WANTSTOPLAY;
      voice.process(intent);
      benchmark::DoNotOptimize(voice.samples[0].getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_StringVoice);

} // namespace
