// Every DSP class with a random source of its own starts from a seed of its
// own (issue #1493): two instances never make the same random choices, and
// YSE::RandomSeed() before they are built repeats all of them. What each
// class does with its random numbers is tested in the class's own file.

#include <doctest/doctest.h>
#include <functional>
#include <vector>
#include "dsp/generators/bandLimitedRandom.hpp"
#include "dsp/generators/phasorSubdiv.hpp"
#include "dsp/generators/pinkNoise.hpp"
#include "dsp/generators/sampleHoldMemory.hpp"
#include "dsp/generators/signalStash.hpp"
#include "dsp/generators/snowfall.hpp"
#include "dsp/oscillators.hpp"
#include "dsp/sampling/sampleAccess.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "dsp/sampling/stutter.hpp"
#include "dsp/sampling/tableLookup.hpp"
#include "headers/constants.hpp"
#include "utils/misc.hpp"

using YSE::DSP::buffer;

namespace {

  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;

  void Collect(std::vector<float>& to, buffer& from) {
    to.insert(to.end(), from.getPtr(), from.getPtr() + from.getLength());
  }

  // `make` builds a new generator and returns what its random source made.
  void CheckOwnSequence(const std::function<std::vector<float>()>& make) {
    YSE::RandomSeed(1493);
    const std::vector<float> first = make();
    const std::vector<float> second = make();
    CHECK(first != second);
    YSE::RandomSeed(1493);
    CHECK(make() == first);
    CHECK(make() == second);
    YSE::RandomSeed(1494);
    CHECK(make() != first);
  }

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("generator sequences: noise, pinkNoise and bandLimitedRandom (#1493)") {
    CheckOwnSequence([] {
      YSE::DSP::noise fn;
      std::vector<float> out;
      Collect(out, fn());
      return out;
    });
    CheckOwnSequence([] {
      YSE::DSP::pinkNoise fn;
      std::vector<float> out;
      Collect(out, fn());
      return out;
    });
    CheckOwnSequence([] {
      YSE::DSP::bandLimitedRandom fn;
      std::vector<float> out;
      Collect(out, fn(static_cast<float>(YSE::SAMPLERATE) / 8.f));
      return out;
    });
  }

  TEST_CASE("generator sequences: phasorSubdiv's step chances (#1493)") {
    CheckOwnSequence([] {
      YSE::DSP::phasorSubdiv fn;
      const float half[] = {0.5f};
      fn.div(16).prob(half, 1);
      buffer ramp(N);
      for (unsigned int i = 0; i < N; ++i)
        ramp.getPtr()[i] = static_cast<float>(i) / static_cast<float>(N);
      std::vector<float> out;
      for (int block = 0; block < 8; ++block)
        Collect(out, fn(ramp));
      return out;
    });
  }

  TEST_CASE("generator sequences: snowfall's deviations (#1493)") {
    CheckOwnSequence([] {
      YSE::DSP::snowfall fn;
      fn.initial(0, 0.5f).initialDeviation(0, 0.4f);
      buffer ramp(N);
      ramp = 0.5f;
      std::vector<float> out;
      Collect(out, fn(ramp));
      return out;
    });
  }

  TEST_CASE("generator sequences: the random order of the two memories (#1493)") {
    const std::vector<float> values = {1.f, 2.f, 3.f, 4.f, 5.f, 6.f, 7.f, 8.f};
    CheckOwnSequence([&] {
      YSE::DSP::sampleHoldMemory fn;
      fn.load(values.data(), 8).direction(YSE::DSP::sampleHoldMemory::RANDOM);
      std::vector<float> out;
      out.reserve(64);
      for (int i = 0; i < 64; ++i)
        out.push_back(fn.process(0.f, 0.f, i % 2 == 0 ? 1.f : 0.f));
      return out;
    });
    CheckOwnSequence([&] {
      YSE::DSP::signalStash fn;
      fn.size(8).direction(YSE::DSP::signalStash::RANDOM);
      std::vector<float> out;
      out.reserve(64);
      for (int i = 0; i < 64; ++i) {
        fn.advance();
        out.push_back(static_cast<float>(fn.readPosition()));
      }
      return out;
    });
  }

  TEST_CASE("generator sequences: stutter's gains and tableLookup's draws (#1493)") {
    CheckOwnSequence([] {
      YSE::DSP::stutter fn(100);
      fn.size(1).ampVariation(1.f);
      buffer ones(4);
      ones = 1.f;
      std::vector<float> out;
      out.reserve(32);
      for (int i = 0; i < 32; ++i) {
        fn.trigger();
        fn(ones, 0.f, 0.f);
        out.push_back(fn.gain());
      }
      return out;
    });
    CheckOwnSequence([] {
      const float weights[] = {1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f};
      auto table = YSE::DSP::sampleBuffer::create(1, 8);
      table->setSamples(0, 0, weights, 8);
      YSE::DSP::sampleBufferReader reader(table);
      YSE::DSP::sampleView view = reader.pin();
      YSE::DSP::tableLookup fn;
      std::vector<float> out;
      out.reserve(64);
      for (int i = 0; i < 64; ++i) {
        fn.draw(view);
        out.push_back(static_cast<float>(fn.position(view)));
      }
      return out;
    });
  }

} // TEST_SUITE("dsp")
