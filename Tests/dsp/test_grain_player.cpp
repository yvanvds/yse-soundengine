// Tests for DSP::grainPlayer (YseEngine/dsp/sampling/grainPlayer.hpp), issue #1601: the
// pitch, how many grains start and when, the level, how it goes through the buffer, other
// buffers and odd ones, the random values, and that a block allocates nothing. ~grains is
// tested in Tests/patcher/test_patcher_grains.cpp and the voice in
// Tests/synth/test_granular_voice.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

#include "dsp/generators/whiteSource.hpp"
#include "dsp/sampling/grainPlayer.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "utils/misc.hpp"

namespace {

  using TestHelpers::ScopedSampleRate;
  using YSE::DSP::grainPlayer;
  using YSE::DSP::sampleBuffer;
  using YSE::DSP::sampleBufferReader;

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  using signal = std::vector<float>;

  // A buffer of `seconds` with `at(time)` in each channel.
  std::shared_ptr<sampleBuffer> Make(double rate, double seconds,
                                     const std::function<double(double)>& at, UInt channels = 1) {
    const auto frames = static_cast<UInt>(rate * seconds);
    auto samples = sampleBuffer::create(channels, frames, static_cast<float>(rate));
    signal values(frames);
    for (UInt i = 0; i < frames; ++i)
      values[i] = static_cast<float>(at(static_cast<double>(i) / rate));
    for (UInt c = 0; c < channels; ++c)
      samples->setSamples(c, 0, values.data(), frames);
    return samples;
  }
  std::shared_ptr<sampleBuffer> Constant(float value, double seconds = 2.0) {
    return Make(48000.0, seconds, [value](double) { return value; });
  }
  std::shared_ptr<sampleBuffer> Noise(double seconds) {
    std::uint32_t state = 7;
    return Make(48000.0, seconds,
                [&state](double) { return 0.5 * YSE::DSP::detail::NextWhite(state); });
  }

  int Blocks(double seconds) {
    return static_cast<int>(seconds * YSE::SAMPLERATE / N) + 1;
  }
  // The first output.
  signal Render(grainPlayer& cloud, const sampleBufferReader& reader, double seconds) {
    signal out;
    for (int i = Blocks(seconds); i > 0; --i) {
      const float* const block = cloud(reader.pin()).getPtr();
      out.insert(out.end(), block, block + N);
    }
    return out;
  }

  double Rms(const signal& x, std::size_t from = 0) {
    double sum = 0.0;
    for (std::size_t i = from; i < x.size(); ++i)
      sum += static_cast<double>(x[i]) * x[i];
    return std::sqrt(sum / static_cast<double>(x.size() - from));
  }
  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio);
  }
  float LargestStep(const signal& x) {
    float most = 0.f;
    for (std::size_t i = 1; i < x.size(); ++i)
      most = std::max(most, std::fabs(x[i] - x[i - 1]));
    return most;
  }

  // The frequency of a sine whose level moves, over the whole signal: the mean by its
  // power, from x[n-1] + x[n+1] = 2 cos(w) x[n].
  double Frequency(const signal& x) {
    double both = 0.0;
    double one = 0.0;
    for (std::size_t i = 1; i + 1 < x.size(); ++i) {
      both += (static_cast<double>(x[i - 1]) + x[i + 1]) * x[i];
      one += 2.0 * x[i] * x[i];
    }
    return std::acos(both / one) * YSE::SAMPLERATE / (2.0 * PI);
  }

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("grainPlayer: a sine keeps its pitch, at every place and speed (#1601)") {
    constexpr double HZ = 2000.0;
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const double recorded : {44100.0, 48000.0, 32000.0}) {
        const auto sine =
            Make(recorded, 3.0, [](double t) { return 0.5 * std::sin(2.0 * PI * HZ * t); });
        const sampleBufferReader reader(sine);
        struct Case {
          float position, speed, semitones, reverse;
        };
        const Case cases[] = {{0.f, 0.f, 0.f, 0.f},   {0.37f, 0.f, 7.f, 0.f},
                              {1.f, 0.f, -12.f, 0.f}, {0.5f, 0.3f, 0.f, 0.5f},
                              {0.2f, 1.f, 12.f, 0.f}, {0.9f, -1.f, 0.f, 1.f}};
        for (const Case& c : cases) {
          CAPTURE(engine);
          CAPTURE(recorded);
          CAPTURE(c.position);
          CAPTURE(c.speed);
          grainPlayer cloud(1);
          cloud.seed(1601).position(c.position).speed(c.speed).pitch(c.semitones);
          cloud.reverse(c.reverse).size(200.f).density(40.f);
          const signal out = Render(cloud, reader, 5.0);
          CHECK(Rms(out) > 0.1);
          const double wanted = HZ * std::exp2(c.semitones / 12.0);
          CHECK(std::fabs(1200.0 * std::log2(Frequency(out) / wanted)) < 3.0);
        }
      }
    }
  }

  TEST_CASE("grainPlayer: the density is the number of grains (#1601)") {
    const auto samples = Constant(1.f);
    const sampleBufferReader reader(samples);
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const float density : {10.f, 73.f, 500.f, 1000.f}) {
        for (const float jitter : {0.f, 0.4f, 1.f}) {
          CAPTURE(engine);
          CAPTURE(density);
          CAPTURE(jitter);
          grainPlayer cloud(1);
          cloud.size(5.f).density(density).jitter(jitter);
          for (int i = Blocks(10.0); i > 0; --i)
            cloud(reader.pin());
          const double wanted = density * Blocks(10.0) * static_cast<double>(N) / engine;
          CHECK(std::fabs(static_cast<double>(cloud.started()) - wanted) <= 2.0);
        }
      }
    }
  }

  TEST_CASE("grainPlayer: the length of a block makes no difference (#1601)") {
    // So a grain starts where it should and not at the start of a block.
    const ScopedSampleRate rate(48000);
    const auto samples = Noise(2.0);
    const sampleBufferReader reader(samples);
    const auto render = [&reader](UInt length) {
      grainPlayer cloud;
      cloud.seed(3).position(0.2f).speed(0.5f).size(12.f).density(700.f).spray(50.f);
      cloud.randomPitch(3.f).reverse(0.3f).spread(1.f).jitter(0.7f).window(0.4f);
      signal out;
      while (out.size() < 20000) {
        cloud(reader.pin(), length);
        REQUIRE(cloud.out(1).getLength() == length);
        const float* const block = cloud.out(1).getPtr();
        out.insert(out.end(), block, block + length);
      }
      out.resize(20000);
      return out;
    };
    const signal whole = render(N);
    CHECK(Rms(whole) > 0.05);
    for (const UInt length : {1u, 37u, 100u}) {
      CAPTURE(length);
      const signal parts = render(length);
      float most = 0.f;
      for (std::size_t i = 0; i < whole.size(); ++i)
        most = std::max(most, std::fabs(whole[i] - parts[i]));
      CHECK(most < 1e-3f);
    }
  }

  TEST_CASE("grainPlayer: a steady cloud is level and does not hum at the block rate (#1601)") {
    const auto samples = Constant(0.5f);
    const sampleBufferReader reader(samples);
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      // Eight deep: long grains, and so many that several start in one block.
      for (const float density : {50.f, 800.f}) {
        for (const float window : {1.f, 0.5f, 0.f}) {
          for (const float jitter : {0.f, 1.f}) {
            CAPTURE(engine);
            CAPTURE(density);
            CAPTURE(window);
            CAPTURE(jitter);
            grainPlayer cloud(1);
            cloud.size(8000.f / density).density(density).window(window).jitter(jitter);
            Render(cloud, reader, 0.3);
            const signal out = Render(cloud, reader, 2.0);
            double mean = 0.0;
            for (const float x : out)
              mean += x;
            mean /= static_cast<double>(out.size());
            if (jitter == 0.f) {
              const auto ends = std::minmax_element(out.begin(), out.end());
              CHECK(Decibels(*ends.second / mean) < 1.0);
              CHECK(Decibels(*ends.first / mean) > -1.0);
              if (window == 1.f) CHECK(Decibels(*ends.second / *ends.first) < 0.1);
            }
            if (jitter == 1.f && density > 50.f) continue; // noise, with something everywhere
            for (int k = 1; k <= 4; ++k) {
              CAPTURE(k);
              const double hum =
                  TestHelpers::toneAmplitude(out.data(), out.size(), static_cast<double>(k) / N,
                                             TestHelpers::Window::BLACKMAN_HARRIS);
              CHECK(Decibels(hum / mean) < -60.0);
            }
          }
        }
      }
    }
  }

  TEST_CASE("grainPlayer: a denser cloud is not much louder (#1601)") {
    const auto samples = Noise(3.0);
    const sampleBufferReader reader(samples);
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const float jitter : {0.f, 1.f}) {
        for (const float window : {0.f, 1.f}) {
          CAPTURE(engine);
          CAPTURE(jitter);
          CAPTURE(window);
          const auto level = [&](float size, float density) {
            grainPlayer cloud(1);
            cloud.seed(5).position(0.3f).size(size).density(density).jitter(jitter);
            cloud.window(window);
            Render(cloud, reader, 1.0);
            return Rms(Render(cloud, reader, 4.0));
          };
          const double thin = level(200.f, 10.f);
          const double thick = level(200.f, 200.f);
          CHECK(std::fabs(Decibels(thick / thin)) < 3.0);
          CHECK(std::fabs(Decibels(level(20.f, 200.f) / thick)) < 3.0);
          // About as loud as the recording itself.
          CHECK(std::fabs(Decibels(thick / (0.5 / std::sqrt(3.0)))) < 3.0);
        }
      }
    }
  }

  TEST_CASE("grainPlayer: speed 1 goes through the buffer in its own time, and 0 stays (#1601)") {
    constexpr double SECONDS = 2.0;
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const double recorded : {44100.0, 48000.0, 22050.0}) {
        CAPTURE(engine);
        CAPTURE(recorded);
        // Each sample says where it is.
        const auto ramp = Make(recorded, SECONDS, [](double t) { return t / SECONDS; });
        const sampleBufferReader reader(ramp);
        // Two deep and in step: the bells add up to 1, so the recording comes back.
        const auto play = [&](float position, float speed, double seconds, signal& out) {
          grainPlayer cloud(1);
          cloud.size(100.f).density(20.f).jitter(0.f).position(position).speed(speed);
          out = Render(cloud, reader, seconds);
          return cloud.position();
        };
        signal out;
        const float end = play(0.f, 1.f, 1.8, out);
        const double seconds = static_cast<double>(out.size()) / engine;
        CHECK(end == doctest::Approx(seconds / SECONDS).epsilon(0.001));
        for (const double t : {0.1, 0.5, 1.0, 1.7}) {
          CAPTURE(t);
          CHECK(out[static_cast<std::size_t>(t * engine)] ==
                doctest::Approx(t / SECONDS).epsilon(0.01));
        }
        // Round the end, and backward.
        CHECK(play(0.f, 1.f, 2.5, out) == doctest::Approx(0.25).epsilon(0.01));
        CHECK(play(1.f, -0.5f, 1.0, out) == doctest::Approx(0.75).epsilon(0.01));
        CHECK(play(0.f, -1.f, 0.5, out) == doctest::Approx(0.75).epsilon(0.01));

        CHECK(play(0.4f, 0.f, 3.0, out) == 0.4f);
        const auto late = static_cast<std::size_t>(engine);
        const signal held(out.begin() + static_cast<std::ptrdiff_t>(late), out.end());
        const auto ends = std::minmax_element(held.begin(), held.end());
        CHECK(*ends.first > 0.4f - 0.001f);
        CHECK(*ends.second < 0.4f + 0.06f); // a grain is a twentieth of the buffer
      }
    }
  }

  TEST_CASE("grainPlayer: with a full pool a new grain is left out (#1601)") {
    const ScopedSampleRate rate(48000);
    const auto samples = Constant(0.5f, 4.0);
    const sampleBufferReader reader(samples);
    grainPlayer cloud(1);
    cloud.size(1000.f).density(100.f).jitter(0.f);
    const signal out = Render(cloud, reader, 3.0);
    CHECK(cloud.grains() == grainPlayer::MOST_GRAINS);
    CHECK(cloud.started() < 220); // of 300
    CHECK(LargestStep(out) < 0.01f); // none was cut
    CHECK(Rms(out) > 0.5);
  }

  TEST_CASE("grainPlayer: another buffer, none, an empty one and a short one (#1601)") {
    const ScopedSampleRate rate(48000);
    auto first = Constant(0.5f);
    const auto second = Constant(-0.5f, 0.7);
    const auto none = sampleBuffer::create(1, 0);
    const sampleBufferReader a(first);
    const sampleBufferReader b(second);
    const sampleBufferReader empty(none);
    const sampleBufferReader unbound;

    grainPlayer cloud;
    cloud.size(80.f).density(100.f).position(0.6f);
    signal out;
    const auto play = [&](const sampleBufferReader& reader, int blocks) {
      for (int i = 0; i < blocks; ++i) {
        const float* const block = cloud(reader.pin()).getPtr();
        out.insert(out.end(), block, block + N);
      }
      return out.back();
    };
    CHECK(play(empty, 2) == 0.f);
    CHECK(play(unbound, 2) == 0.f);
    CHECK(cloud.started() == 0);
    CHECK(play(a, 60) > 0.3f);
    CHECK(play(b, 60) < -0.3f);
    CHECK(play(a, 1) != 0.f); // in the middle of the fade
    CHECK(play(b, 1) != 0.f);
    CHECK(play(a, 60) > 0.3f);
    // The host lets go of it and changes it.
    sampleBuffer* const kept = first.get();
    first.reset();
    kept->fill(0.4f);
    kept->collect();
    CHECK(play(a, 40) > 0.2f);
    kept->setSize(2000); // shorter than a grain
    CHECK(std::isfinite(play(a, 40)));
    CHECK(cloud.grains() > 0);
    kept->setSize(1);
    CHECK(play(a, 4) == 0.f); // no grain fits
    kept->setSize(96000);
    kept->fill(0.4f);
    CHECK(play(a, 40) > 0.2f);
    kept->setSize(0);
    CHECK(play(a, 1) != 0.f); // fading
    CHECK(play(a, 2) == 0.f);
    CHECK(cloud.grains() == 0);
    // None of that clicked: the levels are up to 2 apart.
    CHECK(LargestStep(out) < 0.03f);

    // A long grain high up in a short buffer.
    const auto tiny = Make(48000.0, 0.01, [](double t) { return std::sin(2.0 * PI * 400.0 * t); });
    const sampleBufferReader c(tiny);
    cloud.clear().size(1000.f).pitch(48.f).spray(10000.f).speed(16.f).reverse(0.5f);
    out.clear();
    play(c, 200);
    CHECK(std::all_of(out.begin(), out.end(), [](float x) { return std::fabs(x) < 3.f; }));
  }

  TEST_CASE("grainPlayer: a change is heard in the next grain and does not click (#1601)") {
    const ScopedSampleRate rate(48000);
    const auto samples = Constant(0.5f);
    const sampleBufferReader reader(samples);
    grainPlayer cloud;
    cloud.size(100.f).density(80.f);
    signal out;
    const std::function<void()> changes[] = {
        [&] { cloud.density(400.f); }, [&] { cloud.size(30.f); },   [&] { cloud.spread(1.f); },
        [&] { cloud.position(0.9f); }, [&] { cloud.window(0.6f); }, [&] { cloud.pitch(12.f); },
        [&] { cloud.density(0.f); },
    };
    for (const auto& change : changes) {
      for (int i = 0; i < 30; ++i) {
        const float* const block = cloud(reader.pin()).getPtr();
        out.insert(out.end(), block, block + N);
      }
      change();
    }
    CHECK(LargestStep(out) < 0.02f);
    Render(cloud, reader, 0.2);
    CHECK(cloud.grains() == 0); // at density 0

    // A grain that sounds keeps its pitch.
    const auto sine =
        Make(48000.0, 2.0, [](double t) { return 0.5 * std::sin(2.0 * PI * 1000.0 * t); });
    const sampleBufferReader tone(sine);
    grainPlayer one(1);
    one.size(1000.f).density(1.f).jitter(0.f);
    Render(one, tone, 0.2);
    one.pitch(12.f);
    CHECK(Frequency(Render(one, tone, 0.5)) == doctest::Approx(1000.0).epsilon(0.001));
    Render(one, tone, 0.5);
    CHECK(Frequency(Render(one, tone, 0.5)) == doctest::Approx(2000.0).epsilon(0.001));
  }

  TEST_CASE("grainPlayer: channels, spread and reversed grains (#1601)") {
    const ScopedSampleRate rate(48000);
    auto stereo = Make(48000.0, 1.0, [](double) { return 0.5; }, 2);
    stereo->setSamples(1, 0, signal(48000, -0.25f).data(), 48000);
    const sampleBufferReader reader(stereo);
    grainPlayer cloud;
    grainPlayer mono(1);
    CHECK(cloud.channels() == 2);
    CHECK(mono.channels() == 1);
    CHECK(&mono.out(1) == &mono.out(0));
    for (grainPlayer* g : {&cloud, &mono})
      g->size(100.f).density(20.f).jitter(0.f);
    Render(cloud, reader, 0.3);
    CHECK(cloud.out(0).getPtr()[7] == doctest::Approx(0.5f).epsilon(0.001));
    CHECK(cloud.out(1).getPtr()[7] == doctest::Approx(-0.25f).epsilon(0.001));
    CHECK(Render(mono, reader, 0.3).back() == doctest::Approx(0.125f).epsilon(0.001));

    // Grains that do not overlap, each somewhere between the outputs with the same power.
    const auto flat = Constant(0.5f);
    const sampleBufferReader level(flat);
    cloud.clear().size(10.f).density(50.f).spread(0.f);
    cloud(level.pin());
    CHECK(TestHelpers::buffersNearlyEqual(cloud.out(0), cloud.out(1), 1e-6f));
    cloud.clear().spread(1.f);
    double farLeft = 1.0;
    double farRight = 0.0;
    for (int i = 0; i < 2000; ++i) {
      cloud(level.pin());
      const double l = cloud.out(0).getPtr()[60];
      const double r = cloud.out(1).getPtr()[60];
      const double power = l * l + r * r;
      if (power < 1e-3) continue;
      CHECK(power < 0.5001);
      farLeft = std::min(farLeft, r * r / power);
      farRight = std::max(farRight, r * r / power);
    }
    CHECK(farLeft < 0.01);
    CHECK(farRight > 0.99);

    // In a ramp a grain rises, or falls when it is reversed.
    const auto ramp = Make(48000.0, 1.0, [](double t) { return t; });
    const sampleBufferReader rising(ramp);
    for (const float share : {0.f, 0.3f, 1.f}) {
      CAPTURE(share);
      grainPlayer one(1);
      one.seed(11).size(5.f).density(100.f).jitter(0.f).reverse(share).spray(50.f).position(0.5f);
      const signal out = Render(one, rising, 5.0);
      int back = 0;
      const std::size_t period = 480;
      const std::size_t grains = out.size() / period;
      for (std::size_t g = 0; g < grains; ++g)
        back += out[g * period + 60] / out[g * period + 180] > 1.f ? 1 : 0;
      CHECK(back / static_cast<double>(grains) == doctest::Approx(share).epsilon(0.06));
    }
  }

  TEST_CASE("grainPlayer: a seed repeats the cloud (#1601)") {
    const ScopedSampleRate rate(48000);
    const auto samples = Noise(1.0);
    const sampleBufferReader reader(samples);
    const auto render = [&reader](grainPlayer& cloud) {
      cloud.spray(300.f).randomPitch(5.f).reverse(0.5f).spread(1.f).position(0.5f);
      return Render(cloud, reader, 0.5);
    };
    YSE::RandomSeed(16);
    grainPlayer first;
    grainPlayer second;
    YSE::RandomSeed(16);
    grainPlayer third;
    const signal out = render(first);
    CHECK(out != render(second));
    CHECK(out == render(third));
    first.clear().seed(8);
    second.clear().seed(8);
    CHECK(render(first) == render(second));
  }

  TEST_CASE("grainPlayer: values are held to their range (#1601)") {
    struct Setting {
      grainPlayer& (grainPlayer::*set)(Flt);
      Flt (grainPlayer::*get)() const;
      Flt lowest, highest;
    };
    const Setting settings[] = {
        {&grainPlayer::position, &grainPlayer::position, 0.f, 1.f},
        {&grainPlayer::speed, &grainPlayer::speed, -16.f, 16.f},
        {&grainPlayer::size, &grainPlayer::size, 5.f, 1000.f},
        {&grainPlayer::density, &grainPlayer::density, 0.f, 1000.f},
        {&grainPlayer::spray, &grainPlayer::spray, 0.f, 10000.f},
        {&grainPlayer::pitch, &grainPlayer::pitch, -120.f, 120.f},
        {&grainPlayer::randomPitch, &grainPlayer::randomPitch, 0.f, 24.f},
        {&grainPlayer::reverse, &grainPlayer::reverse, 0.f, 1.f},
        {&grainPlayer::jitter, &grainPlayer::jitter, 0.f, 1.f},
        {&grainPlayer::window, &grainPlayer::window, 0.f, 1.f},
        {&grainPlayer::spread, &grainPlayer::spread, 0.f, 1.f},
    };
    grainPlayer cloud;
    for (const Setting& s : settings) {
      CAPTURE(s.highest);
      const Flt initial = (cloud.*s.get)();
      CHECK(initial >= s.lowest);
      CHECK(initial <= s.highest);
      (cloud.*s.set)(std::numeric_limits<Flt>::quiet_NaN());
      (cloud.*s.set)(std::numeric_limits<Flt>::infinity());
      CHECK((cloud.*s.get)() == initial);
      (cloud.*s.set)(1e9f);
      CHECK((cloud.*s.get)() == s.highest);
      (cloud.*s.set)(-1e9f);
      CHECK((cloud.*s.get)() == s.lowest);
    }
  }

  TEST_CASE("grainPlayer: a block allocates nothing (#1601)") {
    const auto first = Noise(1.0);
    const auto second = Noise(0.4);
    const sampleBufferReader a(first);
    const sampleBufferReader b(second);
    grainPlayer cloud;
    int allocations = -1;
    {
      const TestHelpers::ProbeScope probe;
      cloud.size(300.f).density(300.f).spray(500.f).spread(1.f);
      for (int i = 0; i < 100; ++i) {
        cloud.position(static_cast<Flt>(i) * 0.01f).seed(static_cast<std::uint32_t>(i));
        cloud(i % 20 < 10 ? a.pin() : b.pin(), i % 3 == 0 ? 50 : N);
      }
      cloud.clear();
      allocations = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocations == 0);
  }

} // TEST_SUITE("dsp")
