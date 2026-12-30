// The LFO of an insert, dspObject::lfoType and lfoFrequency, for each module that
// mixes with calculateImpact(). It advances one block for each block of audio,
// whatever the number of channels, and each channel gets the same values (issue
// #1642). It used to advance for each channel. An insert that reads getLFO() as
// well gets that same block (issue #1655).

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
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
#include "dsp/modules/granulator.hpp"
#include "dsp/modules/parametricEQ.hpp"
#include "dsp/modules/phaser.hpp"
#include "dsp/modules/plateReverb.hpp"
#include "dsp/modules/ringModulator.hpp"
#include "dsp/modules/saturation.hpp"
#include "headers/constants.hpp"
#include "headers/defines.hpp"
#include "utils/misc.hpp"

namespace {

  namespace MODULES = YSE::DSP::MODULES;

  struct Module {
    std::string name;
    std::function<std::unique_ptr<YSE::DSP::dspObject>()> make;
  };

  template <typename M, typename Set> Module module(const char* name, Set set) {
    return {name, [set] {
              auto m = std::make_unique<M>();
              set(*m);
              return m;
            }};
  }

  // Each module with an LFO on its mix. With the same signal in all channels, a
  // channel gives what the module gives for that signal alone.
  std::vector<Module> allModules() {
    using D = MODULES::basicDelay;
    return {
        module<MODULES::lowPassFilter>("lowPassFilter", [](auto& m) { m.frequency(800.f); }),
        module<MODULES::highPassFilter>("highPassFilter", [](auto& m) { m.frequency(800.f); }),
        module<MODULES::bandPassFilter>("bandPassFilter",
                                        [](auto& m) { m.frequency(1200.f).setQ(2.f); }),
        module<MODULES::sweepFilter>("sweepFilter",
                                     [](auto& m) { m.speed(1.f).depth(50).frequency(50); }),
        module<MODULES::phaser>("phaser", [](auto& m) { m.frequency(0.3f).range(0.1f); }),
        module<YSE::DSP::ringModulator>("ringModulator", [](auto& m) { m.frequency(300.f); }),
        module<MODULES::basicDelay>("basicDelay", [](auto& m) { m.set(D::FIRST, 5.f, 0.6f); }),
        module<MODULES::lowPassDelay>(
            "lowPassDelay", [](auto& m) { m.frequency(1500.f).set(D::FIRST, 5.f, 0.8f); }),
        module<MODULES::highPassDelay>(
            "highPassDelay", [](auto& m) { m.frequency(1500.f).set(D::FIRST, 5.f, 0.8f); }),
        module<MODULES::feedbackDelay>("feedbackDelay",
                                       [](auto& m) { m.time(5.f).feedback(0.6f).damping(4000.f); }),
        module<MODULES::chorus>("chorus", [](auto& m) { m.spread(0.f); }),
        module<MODULES::parametricEQ>("parametricEQ",
                                      [](auto& m) { m.gain(MODULES::EQ_PEAK_1, 6.f); }),
        module<MODULES::compressor>("compressor", [](auto& m) { m.threshold(-20.f); }),
        module<MODULES::compressor>("compressor, not linked",
                                    [](auto& m) { m.threshold(-20.f).linked(false); }),
        module<MODULES::saturation>("saturation", [](auto& m) { m.drive(24.f); }),
        // Its sides differ, so only the time before the reverb starts is used.
        module<MODULES::plateReverb>("plateReverb", [](auto& m) { m.preDelay(100.f); }),
        // The grains start at random moments, so without them.
        module<MODULES::granulator>("granulator", [](auto& m) { m.gain(0.f); }),
    };
  }

  // The same tone in each channel, in blocks of this length. Returns what each
  // channel gives.
  std::vector<std::vector<float>> render(YSE::DSP::dspObject& m, std::size_t channels, UInt length,
                                         UInt samples) {
    std::vector<std::vector<float>> out(channels);
    MULTICHANNELBUFFER buffer(channels, YSE::DSP::buffer(length));
    const float step = 6.2831853f * 440.f / static_cast<float>(YSE::SAMPLERATE);
    for (UInt at = 0; at + length <= samples; at += length) {
      for (std::size_t ch = 0; ch < channels; ++ch) {
        Flt* const p = buffer[ch].getPtr();
        for (UInt i = 0; i < length; ++i)
          p[i] = 0.5f * std::sin(step * static_cast<float>(at + i));
      }
      m.process(buffer);
      for (std::size_t ch = 0; ch < channels; ++ch)
        out[ch].insert(out[ch].end(), buffer[ch].getPtr(), buffer[ch].getPtr() + length);
    }
    return out;
  }

  // An insert of one's own that reads the LFO, and mixes silence into the signal.
  struct Reader : YSE::DSP::dspObject {
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      const UInt length = buffer[0].getLength();
      if (reads) {
        YSE::DSP::buffer& block = getLFO(length);
        lfo.insert(lfo.end(), block.getPtr(), block.getPtr() + length);
        // To scale it is of no effect on the mix.
        block *= 0.25f;
      }
      if (!mixes) return;
      for (std::size_t ch = 0; ch < buffer.size(); ++ch) {
        YSE::DSP::buffer wet(length);
        calculateImpact(buffer[ch], wet, ch);
      }
    }
    bool reads = true;
    bool mixes = true;
    std::vector<float> lfo;
  };

  // Ones through the insert: each channel comes out as 1 minus the gain of the mix.
  std::vector<std::vector<float>> mixOnes(YSE::DSP::dspObject& m, std::size_t channels, UInt length,
                                          int blocks) {
    std::vector<std::vector<float>> out(channels);
    MULTICHANNELBUFFER buffer(channels, YSE::DSP::buffer(length));
    for (int i = 0; i < blocks; ++i) {
      for (YSE::DSP::buffer& b : buffer)
        b = 1.f;
      m.process(buffer);
      for (std::size_t ch = 0; ch < channels; ++ch)
        out[ch].insert(out[ch].end(), buffer[ch].getPtr(), buffer[ch].getPtr() + length);
    }
    return out;
  }

  // Longer than the pieces that the saturation and the compressor work in, too.
  constexpr UInt LENGTHS[] = {YSE::STANDARD_BUFFERSIZE, 300};
  // Less than the pre-delay of the reverb at 44.1 kHz.
  constexpr UInt SAMPLES = 4200;

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("insert LFO: its frequency is in Hz on any number of channels (#1642)") {
    for (const std::size_t channels : {1u, 2u, 6u}) {
      CAPTURE(channels);
      // Without grains: 1 comes out as 1 minus the LFO.
      MODULES::granulator m(4800, 1);
      m.gain(0.f);
      m.lfoType(YSE::DSP::LFO_SAW).lfoFrequency(1.f);
      MULTICHANNELBUFFER buffer(channels);
      const UInt quarter = YSE::SAMPLERATE / 4;
      UInt at = 0;
      for (int part = 1; part < 4; ++part) {
        CAPTURE(part);
        while (at < static_cast<UInt>(part) * quarter) {
          for (YSE::DSP::buffer& b : buffer)
            b = 1.f;
          m.process(buffer);
          at += YSE::STANDARD_BUFFERSIZE;
        }
        // The saw falls from 1 to 0 in a second.
        for (YSE::DSP::buffer& b : buffer)
          CHECK(1.f - b.getBack() ==
                doctest::Approx(1.f - 0.25f * static_cast<float>(part)).epsilon(0.02));
      }
    }
  }

  TEST_CASE("insert LFO: each channel gets what one channel gets, in each module (#1642)") {
    using namespace YSE::DSP;
    for (const Module& kind : allModules()) {
      CAPTURE(kind.name);
      for (const LFO_TYPE type :
           {LFO_NONE, LFO_SAW, LFO_SAW_REVERSED, LFO_TRIANGLE, LFO_SINE, LFO_SQUARE}) {
        CAPTURE(type);
        for (const UInt length : LENGTHS) {
          CAPTURE(length);
          const auto play = [&](std::size_t channels) {
            auto m = kind.make();
            m->impact(0.8f).lfoType(type).lfoFrequency(40.f);
            return render(*m, channels, length, SAMPLES);
          };
          const std::vector<float> one = play(1)[0];
          for (const std::size_t channels : {2u, 6u})
            for (const std::vector<float>& channel : play(channels))
              CHECK(channel == one);
        }
      }
    }
  }

  TEST_CASE("insert LFO: the channels share the random values, in each module (#1642)") {
    for (const Module& kind : allModules()) {
      CAPTURE(kind.name);
      for (const UInt length : LENGTHS) {
        CAPTURE(length);
        auto m = kind.make();
        m->lfoType(YSE::DSP::LFO_RANDOM).lfoFrequency(40.f);
        const auto out = render(*m, 6, length, SAMPLES);
        for (const std::vector<float>& channel : out)
          CHECK(channel == out[0]);
      }
    }
  }

  TEST_CASE("insert LFO: getLFO() and the mix get the same block, once for each block (#1655)") {
    using namespace YSE::DSP;
    constexpr int BLOCKS = 40;
    for (const LFO_TYPE type :
         {LFO_NONE, LFO_SAW, LFO_SAW_REVERSED, LFO_TRIANGLE, LFO_SINE, LFO_SQUARE, LFO_RANDOM}) {
      CAPTURE(type);
      for (const UInt length : LENGTHS) {
        CAPTURE(length);
        for (const std::size_t channels : {1u, 2u, 6u}) {
          CAPTURE(channels);
          Reader both;
          both.impact(0.8f).lfoType(type).lfoFrequency(20.f);
          const auto out = mixOnes(both, channels, length, BLOCKS);

          REQUIRE(both.lfo.size() == out[0].size());
          float most = 0.f;
          for (const std::vector<float>& channel : out)
            for (std::size_t i = 0; i < channel.size(); ++i)
              most = std::max(most, std::abs(channel[i] - (1.f - 0.8f * both.lfo[i])));
          CHECK(most < 1e-6f);

          if (type == LFO_RANDOM) continue;
          // The rate is that of an LFO on its own, and of an insert that only mixes.
          YSE::DSP::lfo plain;
          std::vector<float> expected;
          for (int i = 0; i < BLOCKS; ++i) {
            const Flt* const p = plain(type, 20.f, length).getPtr();
            expected.insert(expected.end(), p, p + length);
          }
          CHECK(both.lfo == expected);
          Reader mixer;
          mixer.reads = false;
          mixer.impact(0.8f).lfoType(type).lfoFrequency(20.f);
          CHECK(mixOnes(mixer, channels, length, BLOCKS) == out);
        }
      }
    }
  }

  TEST_CASE("insert LFO: an insert that reads or mixes in some blocks only (#1655)") {
    constexpr UInt LENGTH = YSE::STANDARD_BUFFERSIZE;
    YSE::DSP::lfo plain;
    Reader m;
    m.lfoType(YSE::DSP::LFO_SAW).lfoFrequency(20.f);
    // One that never mixes gets the next block at each call.
    m.mixes = false;
    mixOnes(m, 2, LENGTH, 3);
    for (int i = 0; i < 3; ++i)
      CHECK(m.lfo[static_cast<std::size_t>(i) * LENGTH] ==
            plain(YSE::DSP::LFO_SAW, 20.f).getPtr()[0]);

    // Read and mixed, only mixed, and read and mixed again: one block each.
    m.mixes = true;
    for (const bool reads : {true, false, true}) {
      CAPTURE(reads);
      m.reads = reads;
      const float expected = plain(YSE::DSP::LFO_SAW, 20.f).getPtr()[0];
      const auto out = mixOnes(m, 2, LENGTH, 1);
      for (const std::vector<float>& channel : out)
        CHECK(channel[0] == doctest::Approx(1.f - expected));
      if (reads) CHECK(m.lfo[m.lfo.size() - LENGTH] == expected);
    }
  }

} // TEST_SUITE("dsp")
