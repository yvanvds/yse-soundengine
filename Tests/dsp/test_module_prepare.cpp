// dspObject::prepare(channels) sets an insert module up off the audio thread, so
// that its process() allocates nothing, the first block included (issue #1632).
// That the engine calls it in time is in Tests/sound/test_insert_prepare.cpp.
//
// Every module used to set itself up in its first process(): on the audio
// thread. The sizes were up to 4.7 MB (morphingReverb, stereo) and the time up to
// 5 ms (sweepFilter, which computed its wave table there).

#include <doctest/doctest.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "dsp/dspObject.hpp"
#include "dsp/modules/chorus.hpp"
#include "dsp/modules/compressor.hpp"
#include "dsp/modules/delay/basicDelay.hpp"
#include "dsp/modules/delay/feedbackDelay.hpp"
#include "dsp/modules/delay/highpassDelay.hpp"
#include "dsp/modules/delay/lowpassDelay.hpp"
#include "dsp/modules/filters/bandpass.hpp"
#include "dsp/modules/filters/highpass.hpp"
#include "dsp/modules/filters/lowpass.hpp"
#include "dsp/modules/filters/sweep.hpp"
#include "dsp/modules/fm/difference.hpp"
#include "dsp/modules/granulator.hpp"
#include "dsp/modules/morphingReverb.hpp"
#include "dsp/modules/parametricEQ.hpp"
#include "dsp/modules/phaser.hpp"
#include "dsp/modules/plateReverb.hpp"
#include "dsp/modules/ringModulator.hpp"
#include "dsp/modules/saturation.hpp"
#include "dsp/modules/underWater.hpp"
#include "dsp/perChannel.hpp"
#include "headers/constants.hpp"
#include "headers/defines.hpp"
#include "support/alloc_probe.hpp"
#include "utils/misc.hpp"

namespace {

  namespace MODULES = YSE::DSP::MODULES;

  struct SampleRateGuard {
    UInt saved = YSE::SAMPLERATE;
    ~SampleRateGuard() {
      YSE::SAMPLERATE = saved;
    }
  };

  struct Module {
    std::string name;
    std::function<std::unique_ptr<YSE::DSP::dspObject>()> make;
    // Silence in gives silence out in a channel that has heard nothing, whatever
    // the other channels did.
    bool separateChannels;
  };

  template <typename M, typename Set> Module module(const char* name, bool separate, Set set) {
    return {name,
            [set] {
              auto m = std::make_unique<M>();
              set(*m);
              return m;
            },
            separate};
  }

  // Every insert module, with settings that use all of it.
  std::vector<Module> allModules() {
    using D = MODULES::basicDelay;
    std::vector<Module> all = {
        module<MODULES::lowPassFilter>("lowPassFilter", true, [](auto& m) { m.frequency(800.f); }),
        module<MODULES::highPassFilter>("highPassFilter", true,
                                        [](auto& m) { m.frequency(800.f); }),
        module<MODULES::bandPassFilter>("bandPassFilter", true,
                                        [](auto& m) { m.frequency(1200.f).setQ(2.f); }),
        module<MODULES::phaser>("phaser", true, [](auto& m) { m.frequency(0.3f).range(0.1f); }),
        module<YSE::DSP::ringModulator>("ringModulator", true, [](auto& m) { m.frequency(300.f); }),
        module<MODULES::difference>("difference", false, [](auto& m) { m.frequency(300.f); }),
        module<MODULES::basicDelay>(
            "basicDelay", true,
            [](auto& m) {
              m.set(D::FIRST, 5.f, 0.6f).set(D::SECOND, 9.f, 0.5f).set(D::THIRD, 12.f, 0.4f);
            }),
        module<MODULES::lowPassDelay>(
            "lowPassDelay", true, [](auto& m) { m.frequency(1500.f).set(D::FIRST, 5.f, 0.8f); }),
        module<MODULES::highPassDelay>(
            "highPassDelay", true, [](auto& m) { m.frequency(1500.f).set(D::FIRST, 5.f, 0.8f); }),
        module<MODULES::feedbackDelay>("feedbackDelay", true,
                                       [](auto& m) { m.time(5.f).feedback(0.6f).damping(4000.f); }),
        module<MODULES::chorus>("chorus", true, [](auto& m) { m.spread(0.5f); }),
        module<MODULES::chorus>("flanger", true,
                                [](auto& m) { m.mode(MODULES::MODE_FLANGER).feedback(0.7f); }),
        module<MODULES::parametricEQ>("parametricEQ", true,
                                      [](auto& m) { m.gain(MODULES::EQ_PEAK_1, 6.f); }),
        module<MODULES::plateReverb>("plateReverb", false, [](auto& m) { m.decay(0.8f); }),
        module<MODULES::morphingReverb>("morphingReverb", true,
                                        [](auto& m) {
                                          YSE::REVERB::presetValues v = m.presetB();
                                          v.modFrequency = 4.f; // the modulated path as well
                                          v.modWidth = 2.f;
                                          m.presetA(v).presetB(v);
                                        }),
        module<MODULES::saturation>("saturation", true,
                                    [](auto& m) { m.drive(24.f).oversampling(4); }),
        module<MODULES::compressor>("compressor", true, [](auto& m) { m.threshold(-20.f); }),
        module<MODULES::granulator>("granulator", false,
                                    [](auto& m) { m.grainFrequency(20).grainLength(2000, 100); }),
        module<MODULES::underWater>("underWater", false, [](auto& m) { m.depth(3.f); }),
    };
    for (auto shape :
         {MODULES::sweepFilter::TRIANGLE, MODULES::sweepFilter::SAW, MODULES::sweepFilter::SQUARE})
      all.push_back({"sweepFilter",
                     [shape] {
                       auto m = std::make_unique<MODULES::sweepFilter>(shape);
                       m->speed(1.f).depth(50).frequency(50);
                       return m;
                     },
                     true});
    return all;
  }

  // Blocks of a tone, another one in each channel.
  struct Blocks {
    explicit Blocks(std::size_t channels) : buffer(channels) {}

    void tone() {
      for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
        const float step = 6.2831853f * (250.f + 311.f * static_cast<float>(ch)) /
                           static_cast<float>(YSE::SAMPLERATE);
        Flt* const p = buffer[ch].getPtr();
        for (UInt i = 0; i < buffer[ch].getLength(); ++i)
          p[i] = 0.5f * std::sin(step * static_cast<float>(at + i));
      }
      at += YSE::STANDARD_BUFFERSIZE;
    }

    MULTICHANNELBUFFER buffer;
    std::size_t at = 0;
  };

  // How many times the first `blocks` blocks of this size allocate.
  int allocationsIn(YSE::DSP::dspObject& m, Blocks& blocks, int count = 1) {
    int allocations = 0;
    for (int b = 0; b < count; ++b) {
      blocks.tone();
      const TestHelpers::ProbeScope probe;
      m.process(blocks.buffer);
      allocations += TestHelpers::g_alloc_count.load();
    }
    return allocations;
  }

  std::vector<float> render(YSE::DSP::dspObject& m, Blocks& blocks, int count) {
    std::vector<float> out;
    for (int b = 0; b < count; ++b) {
      blocks.tone();
      m.process(blocks.buffer);
      const Flt* const p = blocks.buffer[0].getPtr();
      out.insert(out.end(), p, p + blocks.buffer[0].getLength());
    }
    return out;
  }

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("prepare: the first block of a prepared module allocates nothing (#1632)") {
    for (const Module& kind : allModules()) {
      CAPTURE(kind.name);
      for (UInt channels : {1u, 2u, 6u}) {
        CAPTURE(channels);
        auto m = kind.make();
        m->prepare(channels);
        Blocks blocks(channels);
        CHECK(allocationsIn(*m, blocks) == 0);
        CHECK(allocationsIn(*m, blocks, 20) == 0);
      }
    }
  }

  TEST_CASE("prepare: any number of channels up to the prepared one allocates nothing (#1632)") {
    for (const Module& kind : allModules()) {
      CAPTURE(kind.name);
      auto m = kind.make();
      m->prepare(6);
      for (std::size_t channels : {2u, 6u, 1u, 4u, 6u}) {
        CAPTURE(channels);
        Blocks blocks(channels);
        CHECK(allocationsIn(*m, blocks, 4) == 0);
      }
    }
  }

  TEST_CASE("prepare: a module attached again after a new sample rate allocates nothing (#1632)") {
    const SampleRateGuard guard;
    for (const Module& kind : allModules()) {
      CAPTURE(kind.name);
      YSE::SAMPLERATE = 44100;
      auto m = kind.make();
      m->prepare(2);
      Blocks blocks(2);
      allocationsIn(*m, blocks, 4);
      YSE::SAMPLERATE = 96000;
      m->prepare(2);
      CHECK(allocationsIn(*m, blocks, 4) == 0);
    }
  }

  TEST_CASE("prepare: preparing a playing module again does not change what it plays (#1632)") {
    for (const Module& kind : allModules()) {
      CAPTURE(kind.name);
      std::vector<float> heard[2];
      for (bool again : {false, true}) {
        YSE::RandomSeed(1632); // the reverb and the granulator draw
        auto m = kind.make();
        m->prepare(1);
        Blocks blocks(1);
        heard[again] = render(*m, blocks, 20);
        if (again) {
          m->prepare(1);
          m->prepare(6);
          m->prepare(2);
        }
        const std::vector<float> rest = render(*m, blocks, 20);
        heard[again].insert(heard[again].end(), rest.begin(), rest.end());
      }
      CHECK(heard[0] == heard[1]);
    }
  }

  TEST_CASE("prepare: more channels can be prepared while the module plays (#1632)") {
    // A new output layout, or a module that moves to a wider sound before the
    // audio thread has let go of it. The TSan run looks for a race.
    for (const Module& kind : allModules()) {
      CAPTURE(kind.name);
      std::vector<float> heard[2];
      for (bool meanwhile : {false, true}) {
        YSE::RandomSeed(1632);
        auto m = kind.make();
        m->prepare(2);
        std::atomic<int> played{0};
        std::thread audio([&] {
          Blocks blocks(2);
          for (int b = 0; b < 60; ++b) {
            const std::vector<float> out = render(*m, blocks, 1);
            heard[meanwhile].insert(heard[meanwhile].end(), out.begin(), out.end());
            played = b + 1;
          }
        });
        if (meanwhile) {
          while (played.load() < 5)
            std::this_thread::yield();
          for (UInt channels = 3; channels <= 8; ++channels)
            m->prepare(channels);
        }
        audio.join();
      }
      CHECK(heard[0] == heard[1]);
    }
  }

  TEST_CASE("prepare: a channel that comes back starts from silence (#1632)") {
    // Its memory stays, so what it held when the channel went away must not.
    for (const Module& kind : allModules()) {
      if (!kind.separateChannels) continue;
      CAPTURE(kind.name);
      auto m = kind.make();
      m->prepare(2);
      Blocks two(2);
      render(*m, two, 60);
      Blocks one(1);
      render(*m, one, 2);

      float loudest = 0.f;
      int allocations = 0;
      for (int b = 0; b < 60; ++b) {
        two.tone();
        two.buffer[1] = 0.f;
        {
          const TestHelpers::ProbeScope probe;
          m->process(two.buffer);
          allocations += TestHelpers::g_alloc_count.load();
        }
        const Flt* const p = two.buffer[1].getPtr();
        for (UInt i = 0; i < two.buffer[1].getLength(); ++i)
          loudest = std::fmax(loudest, std::fabs(p[i]));
      }
      CHECK(loudest < 1e-6f);
      CHECK(allocations == 0);
    }
  }

  TEST_CASE("prepare: all sweep filters of one shape share its table (#1632)") {
    // The tables were 192 kB in each module, and computing one took milliseconds.
    for (auto shape : {MODULES::sweepFilter::TRIANGLE, MODULES::sweepFilter::SAW,
                       MODULES::sweepFilter::SQUARE}) {
      MODULES::sweepFilter first(shape);
      first.prepare(1);
      MODULES::sweepFilter second(shape);
      {
        const TestHelpers::ProbeScope probe;
        second.prepare(1);
      }
      CHECK(TestHelpers::detail::probeLargest() < 16384);
    }
  }

  // ---- perChannel --------------------------------------------------------------------

  TEST_CASE("perChannel: reserve makes states, ensure uses them without allocating (#1632)") {
    struct state {
      int value = 1;
      int prepared = 0;
      void clear() {
        value = 1;
      }
    };
    YSE::DSP::perChannel<state> states;
    CHECK(states.empty());
    CHECK(states.prepared() == 0);

    const auto init = [](state& s) { s.prepared++; };
    CHECK(states.reserve(4, init));
    CHECK(states.empty());
    CHECK(states.prepared() == 4);
    CHECK_FALSE(states.reserve(4, init));
    CHECK_FALSE(states.reserve(2, init));

    {
      const TestHelpers::ProbeScope probe;
      CHECK_FALSE(states.ensure(0, init));
      states.ensure(3, init);
      states.ensure(1, init);
      states.ensure(4, init);
    }
    CHECK(TestHelpers::g_alloc_count.load() == 0);
    CHECK(states.size() == 4);
    for (std::size_t i = 0; i < 4; ++i)
      CHECK(states[i].prepared == 1);

    // More than was reserved is made there and then.
    CHECK(states.ensure(5, init));
    CHECK(states.size() == 5);
    CHECK(states[4].prepared == 1);
  }

  TEST_CASE("perChannel: a state keeps its place and its history while others come (#1632)") {
    struct state {
      int value = 1;
      void clear() {
        value = 1;
      }
    };
    YSE::DSP::perChannel<state> states;
    states.ensure(2);
    state* const first = &states[0];
    first->value = 7;
    states[1].value = 8;

    states.reserve(6);
    states.ensure(6);
    CHECK(&states[0] == first);
    CHECK(first->value == 7);
    CHECK(states[1].value == 8);

    // Out of use and back: a new start.
    states.ensure(1);
    states.ensure(2);
    CHECK(states[0].value == 7);
    CHECK(states[1].value == 1);
  }

  TEST_CASE("perChannel: a state without clear() is constructed again (#1632)") {
    struct state {
      int value = 1;
      int length = 0;
    };
    const auto init = [](state& s) { s.length = 9; };
    YSE::DSP::perChannel<state> states;
    states.ensure(2, init);
    states[1].value = 8;
    states[1].length = 3;
    states.ensure(1, init);
    states.ensure(2, init);
    CHECK(states[1].value == 1);
    CHECK(states[1].length == 9);
  }

  TEST_CASE("perChannel: reserve is safe while another thread uses the states (#1632)") {
    // For the TSan run. The audio thread plays a module while the control thread
    // prepares it for a wider sound or layout.
    struct state {
      std::vector<float> line = std::vector<float>(16, 1.f);
      void clear() {
        line.assign(line.size(), 1.f);
      }
    };
    YSE::DSP::perChannel<state> states;
    states.reserve(2);
    std::atomic<bool> playing{false};
    std::atomic<bool> stop{false};
    std::atomic<int> wrong{0};
    std::thread audio([&] {
      std::size_t count = 1;
      while (!stop.load()) {
        states.ensure(count);
        for (std::size_t i = 0; i < states.size(); ++i)
          for (float& x : states[i].line) {
            x += 1.f;
            if (x < 2.f) wrong++;
          }
        count = 3 - count;
        playing = true;
      }
    });
    while (!playing.load())
      std::this_thread::yield();
    for (std::size_t count = 3; count <= 64; ++count)
      states.reserve(count);
    stop = true;
    audio.join();
    CHECK(wrong.load() == 0);
    CHECK(states.prepared() == 64);
  }

} // TEST_SUITE("dsp")
