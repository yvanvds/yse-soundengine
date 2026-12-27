// Microbenchmarks for the SFZ sampler voice (issue #174):
//   - a single-layer sampler render block (looping, pitch-shifted), and
//   - a 4-layer render block (worst-case per-voice cost),
//   - one layer through a filter, at a fixed cutoff and with every envelope and
//     LFO moving it (issue #1473),
//   - a mono and a stereo sample in a voice with two outputs, without and with a
//     filter (issue #1521), and
//   - the stereo sample as a 16-bit and a 24-bit file is kept (issue #1570), and
//     each format two octaves up, where a block needs four times the frames,
// each next to the reference sineVoice so the sampler's per-voice cost is
// tracked relative to the cheapest voice (acceptance: "sampler voice vs sine
// voice cost"). A regression in the cubic read / loop / envelope inner loop is
// then visible against a stable baseline.

#include "dsp/buffer.hpp"
#include "headers/constants.hpp"
#include "headers/enums.hpp"
#include "synth/samplerVoice.hpp"
#include "synth/sineVoice.hpp"

#include <benchmark/benchmark.h>

#include <cmath>
#include <cstdint>
#include <memory>

namespace {

  // Build an N-layer sampler instrument: N overlapping full-range regions each
  // playing a resident, looping sine so the render path exercises the cubic
  // read + loop wrap + amp EG for every layer.
  std::shared_ptr<YSE::SYNTH::samplerInstrument> makeInst(int layers) {
    auto inst = std::make_shared<YSE::SYNTH::samplerInstrument>();
    const long frames = 4096;
    const float sr = static_cast<float>(YSE::SAMPLERATE);
    for (int k = 0; k < layers; ++k) {
      YSE::SYNTH::residentSample rs;
      YSE::DSP::fileBuffer buf;
      buf.resize(static_cast<UInt>(frames));
      float* p = buf.getPtr();
      for (long i = 0; i < frames; ++i)
        p[i] = std::sin(2.0f * 3.14159265358979f * 220.0f * static_cast<float>(i) / sr);
      rs.frames = frames;
      rs.loaded = true;
      rs.channels.push_back(buf);
      inst->samples.push_back(std::move(rs));

      YSE::DSP::sfzRegion r;
      r.sampleIndex = k;
      r.pitchKeycenter = 60;
      r.egSustain = 1.0f;
      r.ampVeltrack = 0.0f;
      r.loopMode = YSE::DSP::SFZ_LOOP_CONTINUOUS;
      r.loopStart = 0;
      r.loopEnd = frames - 1;
      inst->model.regions.push_back(r);
    }
    inst->model.valid = true;
    return inst;
  }

  // The same with a second channel for every sample, a quarter period behind.
  std::shared_ptr<YSE::SYNTH::samplerInstrument> makeStereoInst(int layers) {
    auto inst = makeInst(layers);
    for (auto& rs : inst->samples) {
      YSE::DSP::fileBuffer buf;
      buf.resize(static_cast<UInt>(rs.frames));
      float* p = buf.getPtr();
      const float sr = static_cast<float>(YSE::SAMPLERATE);
      for (long i = 0; i < rs.frames; ++i)
        p[i] = std::cos(2.0f * 3.14159265358979f * 220.0f * static_cast<float>(i) / sr);
      rs.channels.push_back(buf);
    }
    return inst;
  }

  // The stereo instrument with its samples in integers, as load() keeps those of
  // a 16-bit or 24-bit file.
  std::shared_ptr<YSE::SYNTH::samplerInstrument> makePackedInst(YSE::SYNTH::sampleFormat format) {
    auto inst = makeStereoInst(1);
    const int bytes = format == YSE::SYNTH::SAMPLE_INT16 ? 2 : 3;
    for (auto& rs : inst->samples) {
      for (long i = 0; i < rs.frames; ++i) {
        for (auto& channel : rs.channels) {
          const auto value = static_cast<std::int32_t>(channel.getPtr()[i] * 8388607.0f);
          for (int b = 3 - bytes; b < 3; ++b)
            rs.data.push_back(static_cast<std::uint8_t>(value >> (8 * b)));
        }
      }
      rs.format = format;
      rs.dataChannels = 2;
      rs.channels.clear();
    }
    return inst;
  }

  // By default a few semitones off the keycenter, 60.
  void runInstrument(benchmark::State& state,
                     const std::shared_ptr<YSE::SYNTH::samplerInstrument>& inst, int outputs = 1,
                     float note = 64.0f) {
    YSE::SYNTH::samplerVoice v(outputs);
    v.setInstrument(inst);
    v.frequency(note);
    v.velocity(0.9f);

    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 8; ++i)
      v.process(intent);

    for (auto _ : state) {
      v.process(intent); // one STANDARD_BUFFERSIZE block, PLAYING
      benchmark::DoNotOptimize(v.samples[0].getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  void runSampler(benchmark::State& state, int layers) {
    runInstrument(state, makeInst(layers));
  }

  void BM_SamplerVoice_1Layer(benchmark::State& s) {
    runSampler(s, 1);
  }
  BENCHMARK(BM_SamplerVoice_1Layer);

  void BM_SamplerVoice_4Layer(benchmark::State& s) {
    runSampler(s, 4);
  }
  BENCHMARK(BM_SamplerVoice_4Layer);

  void BM_SamplerVoice_Filter(benchmark::State& s) {
    auto inst = makeInst(1);
    inst->model.regions[0].cutoff = 1000.0f;
    runInstrument(s, inst);
  }
  BENCHMARK(BM_SamplerVoice_Filter);

  void BM_SamplerVoice_FilterModulated(benchmark::State& s) {
    auto inst = makeInst(1);
    YSE::DSP::sfzRegion& r = inst->model.regions[0];
    r.cutoff = 1000.0f;
    r.filterEg.depth = 1200.0f;
    r.pitchEg.depth = 10.0f;
    r.ampLfo.depth = 3.0f;
    r.filterLfo.depth = 600.0f;
    r.pitchLfo.depth = 20.0f;
    r.ampLfo.freq = r.filterLfo.freq = r.pitchLfo.freq = 5.0f;
    runInstrument(s, inst);
  }
  BENCHMARK(BM_SamplerVoice_FilterModulated);

  void BM_SamplerVoice_MonoTwoOutputs(benchmark::State& s) {
    runInstrument(s, makeInst(1), 2);
  }
  BENCHMARK(BM_SamplerVoice_MonoTwoOutputs);

  void BM_SamplerVoice_MonoTwoOutputsFilter(benchmark::State& s) {
    auto inst = makeInst(1);
    inst->model.regions[0].cutoff = 1000.0f;
    runInstrument(s, inst, 2);
  }
  BENCHMARK(BM_SamplerVoice_MonoTwoOutputsFilter);

  void BM_SamplerVoice_StereoSummed(benchmark::State& s) {
    runInstrument(s, makeStereoInst(1));
  }
  BENCHMARK(BM_SamplerVoice_StereoSummed);

  void BM_SamplerVoice_Stereo(benchmark::State& s) {
    runInstrument(s, makeStereoInst(1), 2);
  }
  BENCHMARK(BM_SamplerVoice_Stereo);

  void BM_SamplerVoice_StereoFilter(benchmark::State& s) {
    auto inst = makeStereoInst(1);
    inst->model.regions[0].cutoff = 1000.0f;
    runInstrument(s, inst, 2);
  }
  BENCHMARK(BM_SamplerVoice_StereoFilter);

  void BM_SamplerVoice_Stereo16Bit(benchmark::State& s) {
    runInstrument(s, makePackedInst(YSE::SYNTH::SAMPLE_INT16), 2);
  }
  BENCHMARK(BM_SamplerVoice_Stereo16Bit);

  void BM_SamplerVoice_Stereo24Bit(benchmark::State& s) {
    runInstrument(s, makePackedInst(YSE::SYNTH::SAMPLE_INT24), 2);
  }
  BENCHMARK(BM_SamplerVoice_Stereo24Bit);

  void BM_SamplerVoice_StereoHigh(benchmark::State& s) {
    runInstrument(s, makeStereoInst(1), 2, 84.0f);
  }
  BENCHMARK(BM_SamplerVoice_StereoHigh);

  void BM_SamplerVoice_Stereo16BitHigh(benchmark::State& s) {
    runInstrument(s, makePackedInst(YSE::SYNTH::SAMPLE_INT16), 2, 84.0f);
  }
  BENCHMARK(BM_SamplerVoice_Stereo16BitHigh);

  void BM_SamplerVoice_Stereo24BitHigh(benchmark::State& s) {
    runInstrument(s, makePackedInst(YSE::SYNTH::SAMPLE_INT24), 2, 84.0f);
  }
  BENCHMARK(BM_SamplerVoice_Stereo24BitHigh);

  // Reference baseline: the cheapest voice, same block, same warm-up.
  void BM_SineVoice_Reference(benchmark::State& state) {
    YSE::SYNTH::sineVoice v;
    v.frequency(64.0f);
    v.velocity(0.9f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 8; ++i)
      v.process(intent);
    for (auto _ : state) {
      v.process(intent);
      benchmark::DoNotOptimize(v.samples[0].getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_SineVoice_Reference);

} // namespace
