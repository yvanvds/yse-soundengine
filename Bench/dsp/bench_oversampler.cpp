// Microbenchmarks for DSP::oversampler (issue #1587): up and down for one block of 128
// samples, with nothing in between, to add to the cost of the code that runs inside.
// The filter models of #1465 use them to choose their default factor.

#include "dsp/buffer.hpp"
#include "dsp/oversampling/oversampler.hpp"
#include "headers/constants.hpp"

#include <benchmark/benchmark.h>

namespace {

  void BM_Oversampler(benchmark::State& state) {
    YSE::DSP::oversampler over(static_cast<UInt>(state.range(0)));
    YSE::DSP::buffer in(YSE::STANDARD_BUFFERSIZE);
    for (UInt i = 0; i < in.getLength(); ++i)
      in.getPtr()[i] = i % 32 < 16 ? 0.5f : -0.5f;
    for (auto _ : state) {
      benchmark::DoNotOptimize(over.up(in).getPtr());
      benchmark::ClobberMemory();
      benchmark::DoNotOptimize(over.down().getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_Oversampler)->ArgName("factor")->Arg(2)->Arg(4)->Arg(8);

} // namespace
