// Tests for the insert YSE::DSP::MODULES::saturation (YseEngine/dsp/modules/saturation.hpp,
// issue #1589). The curves are DSP::saturator's and are tested in test_saturator.cpp; these
// show that the dry signal lines up with the saturated one, that each channel is on its own,
// and that nothing allocates once the number of channels is known.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>
#include "dsp/modules/saturation.hpp"
#include "dsp/operators/saturator.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"

using TestHelpers::ScopedSampleRate;
using YSE::DSP::buffer;
using YSE::DSP::saturator;
using YSE::DSP::MODULES::saturation;

namespace {
  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr UInt FACTORS[] = {1, 2, 4};

  // Another sound for each channel.
  float Sample(std::size_t channel, std::size_t i) {
    const auto n = static_cast<double>(i);
    return static_cast<float>(0.6 * std::sin(n * 0.031 * static_cast<double>(channel + 1)) +
                              0.3 * std::sin(n * 0.7));
  }

  using channels = std::vector<std::vector<float>>;

  // `blocks` blocks of `length` samples of Sample() through `insert`.
  channels Render(saturation& insert, std::size_t count, std::size_t blocks, UInt length = N) {
    channels out(count);
    MULTICHANNELBUFFER bus(count);
    for (buffer& b : bus)
      b.resize(length);
    for (std::size_t block = 0; block < blocks; ++block) {
      for (std::size_t ch = 0; ch < count; ++ch)
        for (UInt i = 0; i < length; ++i)
          bus[ch].getPtr()[i] = Sample(ch, block * length + i);
      insert.process(bus);
      for (std::size_t ch = 0; ch < count; ++ch)
        out[ch].insert(out[ch].end(), bus[ch].getPtr(), bus[ch].getPtr() + length);
    }
    return out;
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("saturation: settings are held to their range (#1589)") {
    saturation s;
    CHECK(s.shape() == saturator::SOFT);
    CHECK(s.drive() == 0.f);
    CHECK(s.bias() == 0.f);
    CHECK(s.output() == 0.f);
    CHECK(s.oversampling() == 2);
    CHECK(s.latency() == 29);
    CHECK(s.shape(saturator::FOLD).shape() == saturator::FOLD);
    CHECK(s.shape(static_cast<saturator::SHAPE>(7)).shape() == saturator::FOLD);
    CHECK(s.drive(99.f).drive() == 48.f);
    CHECK(s.drive(-99.f).drive() == -24.f);
    CHECK(s.bias(9.f).bias() == 2.f);
    CHECK(s.bias(-9.f).bias() == -2.f);
    CHECK(s.output(99.f).output() == 24.f);
    CHECK(s.output(-99.f).output() == -60.f);
    s.drive(std::nanf("")).bias(std::nanf("")).output(std::numeric_limits<float>::infinity());
    CHECK(s.drive() == -24.f);
    CHECK(s.bias() == -2.f);
    CHECK(s.output() == -60.f);
    for (const UInt factor : {0U, 1U, 2U, 3U, 4U, 100U}) {
      saturator same;
      same.oversampling(factor);
      s.oversampling(factor);
      CHECK(s.oversampling() == same.oversampling());
      CHECK(s.latency() == same.latency());
    }
  }

  TEST_CASE("saturation: at impact 0 it is the input, latency() samples later (#1589)") {
    for (const UInt factor : FACTORS) {
      CAPTURE(factor);
      saturation s;
      s.drive(30.f).shape(saturator::HARD).oversampling(factor);
      s.impact(0.f);
      const channels y = Render(s, 2, 10);
      for (std::size_t ch = 0; ch < 2; ++ch)
        for (std::size_t i = 0; i < y[ch].size(); ++i)
          REQUIRE(y[ch][i] == (i < s.latency() ? 0.f : Sample(ch, i - s.latency())));
    }
  }

  TEST_CASE("saturation: at impact 0.5 it is flat for a small signal (#1589)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      const std::size_t length = sampleRate / 10;
      for (int shape = saturator::SOFT; shape <= saturator::FOLD; ++shape)
        for (const UInt factor : FACTORS)
          for (const double hz :
               {100.0, 1000.0, 3000.0, 6000.0, 9000.0, 11000.0, 13000.0, 15000.0}) {
            CAPTURE(sampleRate);
            CAPTURE(shape);
            CAPTURE(factor);
            CAPTURE(hz);
            saturation s;
            s.shape(static_cast<saturator::SHAPE>(shape)).oversampling(factor);
            s.impact(0.5f);
            MULTICHANNELBUFFER bus(1);
            bus[0].resize(N);
            std::vector<float> y;
            while (y.size() < 3 * length) {
              for (UInt i = 0; i < N; ++i)
                bus[0].getPtr()[i] = static_cast<float>(
                    0.001 *
                    std::sin(2.0 * 3.14159265358979323846 *
                             std::fmod(hz * static_cast<double>(y.size() + i) / sampleRate, 1.0)));
              s.process(bus);
              y.insert(y.end(), bus[0].getPtr(), bus[0].getPtr() + N);
            }
            const double level =
                TestHelpers::toneAmplitude(y.data() + y.size() - length, length, hz / sampleRate) /
                0.001;
            CHECK(std::fabs(20.0 * std::log10(level)) < 0.5);
          }
    }
  }

  TEST_CASE("saturation: each channel is what a saturator of its own makes (#1589)") {
    saturation s;
    s.shape(saturator::ASYMMETRIC).drive(20.f).bias(0.1f).output(-4.f);
    const channels y = Render(s, 3, 12);
    for (std::size_t ch = 0; ch < 3; ++ch) {
      CAPTURE(ch);
      saturator alone(saturator::ASYMMETRIC);
      alone.drive(20.f).bias(0.1f).output(-4.f);
      buffer in(N);
      for (std::size_t block = 0; block < 12; ++block) {
        for (UInt i = 0; i < N; ++i)
          in.getPtr()[i] = Sample(ch, block * N + i);
        buffer& expected = alone(in);
        for (UInt i = 0; i < N; ++i)
          REQUIRE(y[ch][block * N + i] == expected.getPtr()[i]);
      }
    }
  }

  TEST_CASE("saturation: a longer block is the same in pieces (#1589)") {
    saturation small;
    saturation large;
    for (saturation* s : {&small, &large}) {
      s->shape(saturator::FOLD).drive(18.f);
      s->impact(0.6f);
    }
    // 1000 is not a multiple of 128.
    const channels expected = Render(small, 2, 40, 100);
    CHECK(Render(large, 2, 4, 1000) == expected);
  }

  TEST_CASE("saturation: more or fewer channels, and nothing allocates after that (#1589)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      saturation s;
      s.drive(12.f);
      MULTICHANNELBUFFER none;
      s.process(none);
      Render(s, 2, 3);
      for (const std::size_t count : {std::size_t{6}, std::size_t{1}}) {
        MULTICHANNELBUFFER bus(count);
        for (buffer& b : bus) {
          b.resize(N);
          b = 0.5f;
        }
        s.process(bus);
        {
          const TestHelpers::ProbeScope probe;
          for (const UInt factor : FACTORS) {
            s.oversampling(factor).shape(saturator::ASYMMETRIC).drive(24.f).bias(0.5f);
            s.impact(0.3f);
            s.process(bus);
          }
          CHECK(TestHelpers::g_alloc_count.load() == 0);
        }
        for (buffer& b : bus)
          for (UInt i = 0; i < N; ++i)
            CHECK(std::isfinite(b.getPtr()[i]));
      }
    }
  }

} // TEST_SUITE("dsp")
