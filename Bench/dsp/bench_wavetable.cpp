// Microbenchmarks for DSP::wavetableOscillator (issue #1597): one block of 128 samples of one
// oscillator, next to DSP::blSaw.

#include "dsp/buffer.hpp"
#include "dsp/generators/bandLimitedOscillators.hpp"
#include "dsp/generators/wavetableOscillator.hpp"
#include "dsp/generators/wavetableSet.hpp"
#include "headers/constants.hpp"

#include <benchmark/benchmark.h>

namespace {

  using YSE::DSP::wavetableOscillator;
  using YSE::DSP::wavetableSet;

  void BM_BlSaw(benchmark::State& state) {
    YSE::DSP::blSaw saw;
    for (auto _ : state)
      benchmark::DoNotOptimize(saw(220.f).getPtr());
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_BlSaw);

  void run(benchmark::State& state, wavetableOscillator::WARP warp, float amount, float position) {
    wavetableOscillator osc(wavetableSet::builtIn(wavetableSet::SINE_TO_SAW));
    osc.frequency(220.f).position(position).warp(warp).amount(amount);
    for (auto _ : state)
      benchmark::DoNotOptimize(osc().getPtr());
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  void BM_Wavetable_OneFrame(benchmark::State& state) {
    run(state, wavetableOscillator::NONE, 0.f, 1.f);
  }
  BENCHMARK(BM_Wavetable_OneFrame);

  // By the number of the warp: none, bend, sync, mirror, phase.
  void BM_Wavetable_TwoFrames(benchmark::State& state) {
    run(state, static_cast<wavetableOscillator::WARP>(state.range(0)), 0.5f, 0.7f);
  }
  BENCHMARK(BM_Wavetable_TwoFrames)->ArgName("warp")->DenseRange(0, 4);

} // namespace
