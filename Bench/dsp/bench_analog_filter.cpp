// Microbenchmarks for DSP::analogFilter (issue #1590): one block of 128 samples for each
// model and for the transistor ladder at each oversampling factor. The default factor
// was chosen from these numbers: with it, the transistor ladder is not to cost more than
// a whole vaVoice (BM_VaVoice_SingleSaw). BM_LadderFilter is the older ladder; it does
// 1024 samples at a time.

#include "dsp/buffer.hpp"
#include "dsp/filters/analogFilter.hpp"
#include "headers/constants.hpp"

#include <benchmark/benchmark.h>

namespace {

  using YSE::DSP::analogFilter;

  void run(benchmark::State& state, analogFilter::MODEL model, UInt factor) {
    analogFilter filter(model);
    filter.oversampling(factor).cutoff(1200.f).resonance(0.7f);
    YSE::DSP::buffer in(YSE::STANDARD_BUFFERSIZE);
    for (UInt i = 0; i < in.getLength(); ++i)
      in.getPtr()[i] = i % 64 < 32 ? 0.3f : -0.3f;
    for (auto _ : state)
      benchmark::DoNotOptimize(filter(in).getPtr());
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  void BM_AnalogFilter_TransistorLadder(benchmark::State& state) {
    run(state, analogFilter::TRANSISTOR_LADDER, static_cast<UInt>(state.range(0)));
  }
  BENCHMARK(BM_AnalogFilter_TransistorLadder)->ArgName("factor")->Arg(1)->Arg(2)->Arg(4);

  void BM_AnalogFilter_DiodeLadder(benchmark::State& state) {
    run(state, analogFilter::DIODE_LADDER, analogFilter::DEFAULT_OVERSAMPLING);
  }
  BENCHMARK(BM_AnalogFilter_DiodeLadder);

  void BM_AnalogFilter_SallenKey(benchmark::State& state) {
    run(state, analogFilter::SALLEN_KEY, analogFilter::DEFAULT_OVERSAMPLING);
  }
  BENCHMARK(BM_AnalogFilter_SallenKey);

  void BM_AnalogFilter_StateVariable(benchmark::State& state) {
    run(state, analogFilter::STATE_VARIABLE, analogFilter::DEFAULT_OVERSAMPLING);
  }
  BENCHMARK(BM_AnalogFilter_StateVariable);

} // namespace
