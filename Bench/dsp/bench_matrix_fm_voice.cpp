// Microbenchmarks for SYNTH::matrixFmVoice (issue #1602): one voice per block with two, four
// and six operators that each modulate the next, by quality, and one with every cell of the
// matrix in use. BM_FmVoice_* and BM_VaVoice_* are the ones to compare it with.

#include <benchmark/benchmark.h>
#include <string>

#include "headers/constants.hpp"
#include "headers/enums.hpp"
#include "synth/matrixFmVoice.hpp"

namespace {

  void play(benchmark::State& state, YSE::SYNTH::matrixFmVoice& voice) {
    voice.frequency(60.f);
    voice.velocity(0.9f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 40; ++i)
      voice.process(intent); // until nothing moves
    for (auto _ : state) {
      voice.process(intent);
      benchmark::DoNotOptimize(voice.samples[0].getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  void BM_MatrixFmVoice(benchmark::State& state) {
    YSE::SYNTH::matrixFmVoice voice;
    YSE::SYNTH::matrixFmParams& p = voice.parameters();
    p.quality.store(static_cast<int>(state.range(1)));
    for (int i = 1; i < state.range(0); ++i)
      p.modulation[i][i - 1].store(1.f);
    play(state, voice);
  }
  BENCHMARK(BM_MatrixFmVoice)
      ->ArgNames({"operators", "quality"})
      ->ArgsProduct({{1, 2, 4, 6},
                     {YSE::SYNTH::MATRIX_FM_1X, YSE::SYNTH::MATRIX_FM_2X,
                      YSE::SYNTH::MATRIX_FM_4X}});

  // The most there is to do: everything into everything, while the pitch moves.
  void BM_MatrixFmVoice_Full(benchmark::State& state) {
    YSE::SYNTH::matrixFmVoice voice;
    YSE::SYNTH::matrixFmParams& p = voice.parameters();
    p.quality.store(static_cast<int>(state.range(0)));
    for (auto& from : p.modulation) {
      for (auto& cell : from)
        cell.store(1.f);
    }
    play(state, voice);
  }
  BENCHMARK(BM_MatrixFmVoice_Full)
      ->ArgName("quality")
      ->DenseRange(YSE::SYNTH::MATRIX_FM_1X, YSE::SYNTH::MATRIX_FM_4X);

} // namespace
