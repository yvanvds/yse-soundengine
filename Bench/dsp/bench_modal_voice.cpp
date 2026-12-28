// Microbenchmarks for the modal resonator (issue #1595): DSP::modalResonator, and
// one SYNTH::modalVoice per block, for 16, 32 and 64 modes, to read next to
// BM_VaVoice_*. Every mode is below 0.45 times the sample rate and rings on, so
// this is the most that so many modes take.

#include "dsp/physical/modalResonator.hpp"
#include "headers/constants.hpp"
#include "headers/enums.hpp"
#include "synth/modalVoice.hpp"

#include <benchmark/benchmark.h>

namespace {

  using YSE::DSP::modalResonator;

  // `driven`: with a signal at the input; `moves`: the pitch changes in each block.
  void runResonator(benchmark::State& state, bool driven, bool moves, float spread) {
    modalResonator resonator;
    resonator.table(YSE::DSP::MODAL_STRING).frequency(110.f).brightness(1.f).position(0.13f);
    resonator.decay(modalResonator::LONGEST_DECAY).spread(spread);
    resonator.modes(static_cast<UInt>(state.range(0))).strike();
    YSE::DSP::buffer in(YSE::STANDARD_BUFFERSIZE);
    for (UInt i = 0; i < in.getLength(); ++i)
      in.getPtr()[i] = i % 7 < 3 ? 0.1f : -0.1f;
    bool up = false;
    for (auto _ : state) {
      if (moves) {
        resonator.frequency(up ? 112.f : 110.f);
        up = !up;
      }
      if (resonator.quiet()) resonator.strike(); // it does not ring for ever
      benchmark::DoNotOptimize((driven ? resonator(in) : resonator()).getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }

  void BM_ModalResonator_Rings(benchmark::State& state) {
    runResonator(state, false, false, 0.f);
  }
  BENCHMARK(BM_ModalResonator_Rings)->Arg(16)->Arg(32)->Arg(64);

  void BM_ModalResonator_Driven(benchmark::State& state) {
    runResonator(state, true, false, 0.f);
  }
  BENCHMARK(BM_ModalResonator_Driven)->Arg(16)->Arg(32)->Arg(64);

  void BM_ModalResonator_DrivenBendStereo(benchmark::State& state) {
    runResonator(state, true, true, 0.5f);
  }
  BENCHMARK(BM_ModalResonator_DrivenBendStereo)->Arg(16)->Arg(32)->Arg(64);

  void BM_ModalVoice(benchmark::State& state) {
    YSE::SYNTH::modalVoice voice;
    voice.parameters().table.store(YSE::DSP::MODAL_STRING);
    voice.parameters().decay.store(modalResonator::LONGEST_DECAY);
    voice.parameters().brightness.store(1.f);
    voice.parameters().modes.store(static_cast<float>(state.range(0)));
    voice.frequency(45.f); // a MIDI note: 110 Hz
    voice.velocity(0.9f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (auto _ : state) {
      if (intent == YSE::SS_STOPPED) intent = YSE::SS_WANTSTOPLAY;
      voice.process(intent);
      benchmark::DoNotOptimize(voice.samples[0].getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_ModalVoice)->Arg(16)->Arg(32)->Arg(64);

} // namespace
