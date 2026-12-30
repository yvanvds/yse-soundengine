// Microbenchmarks for SYNTH::drumVoice (issue #1600): 16 voices per block in a synth, of
// which some sound, and the blocks in which a synth has the most to do.

#include "dsp/drums/kickDrum.hpp"
#include "headers/constants.hpp"
#include "headers/enums.hpp"
#include "synth/drumVoice.hpp"
#include "synth/synthImplementation.h"
#include "synth/synthMessage.h"

#include <array>
#include <benchmark/benchmark.h>
#include <cstddef>
#include <string>

namespace {

  constexpr int VOICES = 16;
  constexpr int KICK = 36;
  constexpr int OPEN_HAT = 46;
  constexpr int CLOSED_HAT = 42;
  // A kick, a snare, an open hat and a tom.
  constexpr std::array<int, 4> KIT = {KICK, 38, OPEN_HAT, 45};

  // A synth with a kit whose drums ring for as long as they can.
  struct kitSynth {
    YSE::SYNTH::drumVoice kit;
    YSE::SYNTH::implementationObject synth{nullptr};

    explicit kitSynth(int voices = VOICES) {
      for (const char* const drum : {"kick", "snare", "hat_open", "tom"})
        kit.parameterList()->set(std::string(drum) + "_decay", 5.f);
      kit.parameterList()->set("snare_snap_decay", 3.f);
      synth.addVoiceGroup(&kit, voices, 0, 0, 127);
      synth.setup();
      YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      synth.getOutputSource().process(intent);
    }
    void hit(int note) {
      YSE::SYNTH::messageObject m;
      m.ID = YSE::SYNTH::NOTE_ON;
      m.noteOn = {1, note, 1.f};
      synth.sendMessage(m);
    }
    void silence() {
      YSE::SYNTH::messageObject m;
      m.ID = YSE::SYNTH::ALL_NOTES_OFF;
      m.allOff = {0};
      synth.sendMessage(m);
      for (int i = 0; i < 4; ++i)
        block();
    }
    void block() {
      YSE::SOUND_STATUS intent = YSE::SS_PLAYING;
      synth.getOutputSource().process(intent);
      benchmark::DoNotOptimize(synth.getOutputSource().samples[0].getPtr());
    }
  };

  // Of the 16 voices `sounding` have a hit. With 0 it is what the idle ones cost.
  void BM_DrumVoice_16(benchmark::State& state) {
    kitSynth kit;
    int left = 0; // blocks until the hits are struck again
    for (auto _ : state) {
      if (left == 0) {
        state.PauseTiming();
        kit.silence();
        for (int i = 0; i < state.range(0); ++i)
          kit.hit(KIT[static_cast<std::size_t>(i) % KIT.size()]);
        kit.block();
        left = 200;
        state.ResumeTiming();
      }
      kit.block();
      --left;
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_DrumVoice_16)->ArgName("sounding")->Arg(0)->Arg(1)->Arg(4)->Arg(16);

  // Only the block in which a closed hat stops 4 open ones: each renders the 6 ms of its
  // fade at once.
  void BM_DrumVoice_Choke4(benchmark::State& state) {
    kitSynth kit;
    for (auto _ : state) {
      state.PauseTiming();
      kit.silence();
      for (int i = 0; i < 4; ++i)
        kit.hit(OPEN_HAT);
      for (int i = 0; i < 4; ++i)
        kit.block();
      kit.hit(CLOSED_HAT);
      state.ResumeTiming();
      kit.block();
    }
  }
  BENCHMARK(BM_DrumVoice_Choke4)->Iterations(20000);

  // A roll on 4 voices, with a hit in every fourth block, so that each one takes the voice
  // of another that sounds.
  void BM_DrumVoice_Roll(benchmark::State& state) {
    kitSynth kit(4);
    int block = 0;
    for (auto _ : state) {
      if (block++ % 4 == 0) kit.hit(38);
      kit.block();
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_DrumVoice_Roll);

  // The drum alone, next to one voice that sounds.
  void BM_KickDrum(benchmark::State& state) {
    YSE::DSP::kickDrum kick;
    kick.decay(5.f);
    int left = 0;
    for (auto _ : state) {
      if (left-- == 0) {
        kick.clear().trigger(1.f);
        left = 200;
      }
      benchmark::DoNotOptimize(kick.process().getPtr());
    }
    state.SetItemsProcessed(state.iterations() * YSE::STANDARD_BUFFERSIZE);
  }
  BENCHMARK(BM_KickDrum);

} // namespace
