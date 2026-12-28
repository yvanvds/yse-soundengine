// SYNTH::componentDrift (issue #1593): the deviations of the parts of a voice stay
// within their ranges, move slowly, and are repeated by a seed.

#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "synth/componentDrift.hpp"

namespace {

  using YSE::SYNTH::componentDrift;

  // The engine rate for one test.
  struct ScopedRate {
    UInt saved = YSE::SAMPLERATE;
    explicit ScopedRate(UInt rate) {
      YSE::SAMPLERATE = rate;
    }
    ~ScopedRate() {
      YSE::SAMPLERATE = saved;
    }
    ScopedRate(const ScopedRate&) = delete;
    ScopedRate& operator=(const ScopedRate&) = delete;
  };

  constexpr std::size_t PARTS =
      static_cast<std::size_t>(2 * componentDrift::OSCILLATORS + componentDrift::ENVELOPES) + 3;

  // Every deviation, as a part of its range.
  std::array<float, PARTS> deviations(const componentDrift& d) {
    std::array<float, PARTS> all{};
    std::size_t i = 0;
    for (int o = 0; o < componentDrift::OSCILLATORS; ++o) {
      all[i++] = d.pitch(o) / componentDrift::PITCH;
      all[i++] = d.width(o) / componentDrift::WIDTH;
    }
    for (int e = 0; e < componentDrift::ENVELOPES; ++e)
      all[i++] = (d.time(e) - 1.f) / componentDrift::TIME;
    all[i++] = d.cutoff() / componentDrift::CUTOFF;
    all[i++] = d.resonance() / componentDrift::RESONANCE;
    all[i++] = 20.f * std::log10(d.level()) / componentDrift::LEVEL;
    return all;
  }

} // namespace

TEST_SUITE("synth") {

  TEST_CASE("component drift: ten minutes stay within the ranges and move slowly (#1593)") {
    for (const UInt rate : {44100u, 48000u}) {
      const ScopedRate scoped(rate);
      const float block = static_cast<float>(YSE::STANDARD_BUFFERSIZE) / static_cast<float>(rate);
      const int blocks = static_cast<int>(600.f / block);
      for (const UInt seed : {1u, 2u, 1593u}) {
        CAPTURE(rate);
        CAPTURE(seed);
        componentDrift drift(seed);
        std::array<float, PARTS> low;
        std::array<float, PARTS> high;
        std::array<float, PARTS> last{};
        std::array<float, PARTS> direction{};
        std::array<int, PARTS> turns{};
        low.fill(10.f);
        high.fill(-10.f);
        float fastest = 0.f;
        for (int i = 0; i < blocks; ++i) {
          drift.advance(1.f, YSE::STANDARD_BUFFERSIZE);
          const auto now = deviations(drift);
          for (std::size_t p = 0; p < PARTS; ++p) {
            low[p] = std::min(low[p], now[p]);
            high[p] = std::max(high[p], now[p]);
            const float step = i > 0 ? now[p] - last[p] : 0.f;
            fastest = std::max(fastest, std::fabs(step));
            // The rounding of 1 + a little is no movement.
            if (std::fabs(step) > 1e-5f) {
              if (step * direction[p] < 0.f) ++turns[p];
              direction[p] = step;
            }
          }
          last = now;
        }
        for (std::size_t p = 0; p < PARTS; ++p) {
          CAPTURE(p);
          CHECK(low[p] >= -1.0001f);
          CHECK(high[p] <= 1.0001f);
          // It is not only a fixed deviation. The movement has 0.3 to either side.
          CHECK(high[p] - low[p] > 0.4f);
          CHECK(high[p] - low[p] < 0.6001f);
          // Two turns are once up and down. A leg can go on in the same direction, so
          // there are fewer turns than legs.
          const float hertz = static_cast<float>(turns[p]) / 2.f / 600.f;
          CHECK(hertz > 0.1f);
          CHECK(hertz < 0.5f);
        }
        // From one end to the other in a second at the fastest, which no one hears as a step.
        CHECK(fastest < 0.6f * 1.5f * block * 1.01f);
      }
    }
  }

  TEST_CASE("component drift: another seed is another voice, the same one repeats it (#1593)") {
    componentDrift one(7);
    componentDrift same(7);
    componentDrift other(8);
    bool repeats = true;
    int alike = 0;
    for (int i = 0; i < 20000; ++i) {
      for (componentDrift* d : {&one, &same, &other})
        d->advance(0.8f, YSE::STANDARD_BUFFERSIZE);
      repeats = repeats && deviations(one) == deviations(same);
      if (i == 0) {
        const auto a = deviations(one);
        const auto b = deviations(other);
        for (std::size_t p = 0; p < PARTS; ++p)
          alike += std::fabs(a[p] - b[p]) < 1e-3f ? 1 : 0;
      }
    }
    CHECK(repeats);
    CHECK(alike <= 1);

    // Over many voices the deviations are on both sides and of every size.
    int up = 0;
    float largest = 0.f;
    for (UInt seed = 0; seed < 400; ++seed) {
      componentDrift voice(seed);
      voice.advance(1.f, YSE::STANDARD_BUFFERSIZE);
      up += voice.pitch(0) > 0.f ? 1 : 0;
      largest = std::max(largest, std::fabs(voice.pitch(0)));
    }
    CHECK(up > 150);
    CHECK(up < 250);
    CHECK(largest > 0.7f * componentDrift::PITCH);
  }

  TEST_CASE("component drift: the amount scales it, and 0 is exactly none (#1593)") {
    const std::array<float, PARTS> none{};
    componentDrift drift(3);
    CHECK(deviations(drift) == none);
    drift.advance(0.f, YSE::STANDARD_BUFFERSIZE);
    CHECK(deviations(drift) == none);

    componentDrift half(3);
    drift.advance(1.f, YSE::STANDARD_BUFFERSIZE);
    half.advance(0.5f, YSE::STANDARD_BUFFERSIZE);
    CHECK(drift.pitch(0) != 0.f);
    CHECK(half.pitch(0) == doctest::Approx(0.5f * drift.pitch(0)));
    CHECK(half.cutoff() == doctest::Approx(0.5f * drift.cutoff()));

    // More than 1 is 1.
    componentDrift more(3);
    more.advance(100.f, YSE::STANDARD_BUFFERSIZE);
    CHECK(more.pitch(0) == drift.pitch(0));

    for (const float off : {0.f, -1.f, std::numeric_limits<float>::quiet_NaN()}) {
      drift.advance(1.f, YSE::STANDARD_BUFFERSIZE);
      drift.advance(off, YSE::STANDARD_BUFFERSIZE);
      CHECK(deviations(drift) == none);
      CHECK(drift.level() == 1.f);
      CHECK(drift.time(1) == 1.f);
    }
  }

  TEST_CASE("component drift: advance() does not allocate (#1593)") {
    componentDrift drift(5);
    const TestHelpers::ProbeScope probe;
    for (int i = 0; i < 5000; ++i)
      drift.advance(1.f, YSE::STANDARD_BUFFERSIZE);
    const int allocated = TestHelpers::g_alloc_count.load();
    CHECK(allocated == 0);
  }

} // TEST_SUITE("synth")
