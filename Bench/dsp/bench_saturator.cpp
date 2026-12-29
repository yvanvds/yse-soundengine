// Microbenchmarks for DSP::saturator (issue #1589): one block of 128 samples for each shape
// at the default oversampling, and the soft one at each factor.

#include "dsp/buffer.hpp"
#include "dsp/operators/saturator.hpp"
#include "headers/constants.hpp"

#include <benchmark/benchmark.h>
#include <cmath>

namespace {

  using YSE::DSP::saturator;

  void run(benchmark::State& state, saturator::SHAPE shape, UInt factor) {
    saturator saturate(shape);
    saturate.oversampling(factor).drive(12.f);
    YSE::DSP::buffer in(YSE::STANDARD_BUFFERSIZE);
    for (UInt i = 0; i < in.getLength(); ++i)
      in.getPtr()[i] = std::sin(static_cast<float>(i) * 0.1f);
    for (auto _ : state)
      benchmark::DoNotOptimize(saturate(in).getPtr());
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  // By the number of the shape: soft, hard, asymmetric, fold.
  void BM_Saturator_Shape(benchmark::State& state) {
    run(state, static_cast<saturator::SHAPE>(state.range(0)), saturator::DEFAULT_OVERSAMPLING);
  }
  BENCHMARK(BM_Saturator_Shape)->ArgName("shape")->DenseRange(0, 3);

  void BM_Saturator_Soft(benchmark::State& state) {
    run(state, saturator::SOFT, static_cast<UInt>(state.range(0)));
  }
  BENCHMARK(BM_Saturator_Soft)->ArgName("factor")->Arg(1)->Arg(2)->Arg(4);

} // namespace
