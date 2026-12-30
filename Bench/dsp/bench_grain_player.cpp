// Microbenchmarks for DSP::grainPlayer (issue #1601): a block of a cloud that is 16 or 64
// grains deep, with one and two outputs, and a block in which many grains start.

#include "dsp/sampling/grainPlayer.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"

#include <benchmark/benchmark.h>
#include <memory>

namespace {

  std::shared_ptr<YSE::DSP::sampleBuffer> Recording() {
    auto samples = YSE::DSP::sampleBuffer::create(1, 480000, 48000.f);
    samples->fillSine(4400.f);
    return samples;
  }

  // Grains of 500 ms, `grains` deep, over the whole buffer.
  void BM_GrainPlayer(benchmark::State& state) {
    const YSE::DSP::sampleBufferReader reader(Recording());
    YSE::DSP::grainPlayer cloud(static_cast<UInt>(state.range(1)));
    cloud.position(0.5f).spray(4000.f).size(500.f).spread(1.f).jitter(0.f);
    cloud.density(static_cast<Flt>(state.range(0)) * 2.f);
    for (int i = 0; i < 400; ++i)
      cloud(reader.pin());
    for (auto _ : state) {
      cloud(reader.pin());
      benchmark::DoNotOptimize(cloud.out(0).getPtr());
    }
    state.counters["grains"] = static_cast<double>(cloud.grains());
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_GrainPlayer)
      ->ArgNames({"grains", "outputs"})
      ->Args({16, 1})
      ->Args({64, 1})
      ->Args({16, 2})
      ->Args({64, 2});

  // 1000 short grains per second: two or three start in each block.
  void BM_GrainPlayer_Dense(benchmark::State& state) {
    const YSE::DSP::sampleBufferReader reader(Recording());
    YSE::DSP::grainPlayer cloud;
    cloud.position(0.5f).spray(4000.f).size(10.f).density(1000.f).spread(1.f);
    for (auto _ : state) {
      cloud(reader.pin());
      benchmark::DoNotOptimize(cloud.out(0).getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_GrainPlayer_Dense);

} // namespace
