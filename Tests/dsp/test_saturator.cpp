// Tests for YSE::DSP::saturator (YseEngine/dsp/operators/saturator.hpp, issue #1589): a
// slow signal against the formula of each shape, how far down the tones are that are not in
// tune, the harmonics and the offset, the response to a small signal, two samples that are
// almost equal, input that is not a number, and that only the constructors allocate.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <limits>
#include <random>
#include <vector>
#include "dsp/operators/saturator.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"

using TestHelpers::ScopedSampleRate;
using YSE::DSP::buffer;
using YSE::DSP::saturator;

namespace {
  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr UInt FACTORS[] = {1, 2, 4};
  constexpr saturator::SHAPE SHAPES[] = {saturator::SOFT, saturator::HARD, saturator::ASYMMETRIC,
                                         saturator::FOLD};

  double Factor(double decibels) {
    return std::pow(10.0, decibels / 20.0);
  }
  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }

  // The formulas of the class description.
  double Curve(saturator::SHAPE shape, double v) {
    switch (shape) {
    case saturator::HARD:
      return std::max(-1.0, std::min(1.0, v));
    case saturator::ASYMMETRIC:
      return 9.0 / 8.0 * (std::tanh(v + 0.5 * std::log(2.0)) - 1.0 / 3.0);
    case saturator::FOLD:
      return std::sin(v);
    default:
      return std::tanh(v);
    }
  }
  double Formula(saturator::SHAPE shape, double x, double drive, double bias = 0.0) {
    return Curve(shape, x * Factor(drive) + bias) - Curve(shape, bias);
  }

  using testSignal = std::function<double(std::size_t)>;

  testSignal Sine(double hz, double size) {
    const double rate = YSE::SAMPLERATE;
    return [=](std::size_t i) {
      return size * std::sin(2.0 * PI * std::fmod(hz * static_cast<double>(i) / rate, 1.0));
    };
  }

  // At least `samples` samples of `x` through `saturate`.
  std::vector<float> Render(saturator& saturate, const testSignal& x, std::size_t samples) {
    std::vector<float> out;
    out.reserve(samples + N);
    buffer in(N);
    while (out.size() < samples) {
      for (UInt i = 0; i < N; ++i)
        in.getPtr()[i] = static_cast<float>(x(out.size() + i));
      buffer& y = saturate(in);
      REQUIRE(y.getLength() == N);
      out.insert(out.end(), y.getPtr(), y.getPtr() + N);
    }
    return out;
  }

  // Of the end of x. `hz` times `length` over the sample rate is a whole number.
  double Amplitude(const std::vector<float>& x, double hz, std::size_t length) {
    REQUIRE(x.size() >= length);
    const double both = hz == 0.0 ? 0.5 : 1.0;
    return both *
           TestHelpers::toneAmplitude(x.data() + x.size() - length, length, hz / YSE::SAMPLERATE);
  }

  // The strongest tone that is not a multiple of `hz`, for a tone that comes back after
  // `length` samples. Up to `highest`.
  double OutOfTune(const std::vector<float>& x, double hz, std::size_t length, double highest) {
    const double step = static_cast<double>(YSE::SAMPLERATE) / static_cast<double>(length);
    double most = 0.0;
    for (std::size_t bin = 1; step * static_cast<double>(bin) < highest; ++bin) {
      const double at = step * static_cast<double>(bin);
      if (std::fabs(std::remainder(at, hz)) > 0.5 * step)
        most = std::max(most, Amplitude(x, at, length));
    }
    return most;
  }

  bool Finite(const std::vector<float>& x) {
    return std::all_of(x.begin(), x.end(), [](float s) { return std::isfinite(s); });
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("saturator: settings are held to their range (#1589)") {
    saturator s;
    CHECK(s.shape() == saturator::SOFT);
    CHECK(s.drive() == 0.f);
    CHECK(s.bias() == 0.f);
    CHECK(s.output() == 0.f);
    CHECK(s.oversampling() == 2);
    CHECK(saturator(saturator::FOLD).shape() == saturator::FOLD);

    s.shape(static_cast<saturator::SHAPE>(4)).shape(static_cast<saturator::SHAPE>(-1));
    CHECK(s.shape() == saturator::SOFT);
    CHECK(s.drive(100.f).drive() == 48.f);
    CHECK(s.drive(-100.f).drive() == -24.f);
    CHECK(s.bias(9.f).bias() == 2.f);
    CHECK(s.bias(-9.f).bias() == -2.f);
    CHECK(s.output(100.f).output() == 24.f);
    CHECK(s.output(-100.f).output() == -60.f);
    s.drive(6.f).bias(0.5f).output(-6.f);
    for (const float bad : {std::nanf(""), std::numeric_limits<float>::infinity()}) {
      s.drive(bad).bias(bad).output(bad);
      CHECK(s.drive() == 6.f);
      CHECK(s.bias() == 0.5f);
      CHECK(s.output() == -6.f);
    }
    CHECK(s.oversampling(0).oversampling() == 1);
    CHECK(s.latency() == 4);
    CHECK(s.oversampling(3).oversampling() == 2);
    CHECK(s.latency() == 29);
    CHECK(s.oversampling(99).oversampling() == 4);
    CHECK(s.latency() == 32);
  }

  TEST_CASE("saturator: a slow signal gets the formula of the shape within 0.1 % (#1589)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const saturator::SHAPE shape : SHAPES)
        for (const UInt factor : FACTORS)
          for (const float bias : {0.f, 0.3f})
            for (const float drive : {0.f, 14.f}) {
              CAPTURE(sampleRate);
              CAPTURE(shape);
              CAPTURE(factor);
              CAPTURE(bias);
              CAPTURE(drive);
              // The filter for the offset leaves a tone of 100 Hz alone.
              const bool offset = bias != 0.f || shape == saturator::ASYMMETRIC;
              const double hz = offset ? 100.0 : 5.0;
              const double size = 0.8;
              saturator s(shape);
              s.oversampling(factor).drive(drive).bias(bias).output(-6.f);
              const testSignal x = Sine(hz, size);
              const std::size_t period = static_cast<std::size_t>(sampleRate / hz);
              const std::size_t before = offset ? sampleRate * 3 / 2 : 0;
              const std::vector<float> y = Render(s, x, before + period + 64);
              std::vector<double> expected;
              double mean = 0.0;
              for (std::size_t i = 0; i < period; ++i) {
                expected.push_back(Factor(-6.0) * Formula(shape, x(before + i), drive, bias));
                mean += expected.back() / static_cast<double>(period);
              }
              if (!offset) CHECK(std::fabs(mean) < 1e-6);
              double most = 0.0;
              double worst = 0.0;
              for (std::size_t i = s.latency(); i < period; ++i) {
                // At this speed the sharp corner of HARD has partials above half the sample
                // rate, and those are to go.
                const double v = std::fabs(x(before + i) * Factor(drive) + bias);
                if (shape == saturator::HARD && offset && std::fabs(v - 1.0) < 0.5) continue;
                const double wanted = expected[i] - (offset ? mean : 0.0);
                most = std::max(most, std::fabs(wanted));
                worst = std::max(worst, std::fabs(y[before + i + s.latency()] - wanted));
              }
              CHECK(worst < 1e-3 * most);
            }
    }
  }

  TEST_CASE("saturator: hardly any tones that are not in tune (#1589)") {
    // A sine of 5 kHz with 24 dB of drive. 10 ms hold a whole number of its periods and of
    // those of everything it makes. At 48 kHz its fifth harmonic folds to 23 kHz, where the
    // filters of the oversampler let some of it through: this looks at what can be heard.
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      const std::size_t length = sampleRate / 100;
      const testSignal x = Sine(5000.0, 1.0);
      const double highest = sampleRate == 44100 ? 22050.0 : 20001.0;
      for (const saturator::SHAPE shape : SHAPES) {
        CAPTURE(sampleRate);
        CAPTURE(shape);
        std::vector<float> plain;
        plain.reserve(length);
        for (std::size_t i = 0; i < length; ++i)
          plain.push_back(static_cast<float>(Formula(shape, x(i), 24.0)));
        const double worst = Decibels(OutOfTune(plain, 5000.0, length, highest));
        double found[3] = {};
        for (int i = 0; i < 3; ++i) {
          saturator s(shape);
          s.oversampling(FACTORS[i]).drive(24.f);
          found[i] =
              Decibels(OutOfTune(Render(s, x, sampleRate / 2), 5000.0, length, highest)) - worst;
        }
        CHECK(found[0] < -4.0);
        CHECK(found[1] < -16.0);
        CHECK(found[2] < -25.0);
      }
    }
  }

  TEST_CASE("saturator: harmonics and offset (#1589)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const saturator::SHAPE shape : SHAPES)
        for (const float bias : {0.f, 0.4f}) {
          CAPTURE(sampleRate);
          CAPTURE(shape);
          CAPTURE(bias);
          saturator s(shape);
          s.drive(12.f).bias(bias);
          const std::vector<float> y = Render(s, Sine(500.0, 0.5), 2 * sampleRate);
          const std::size_t length = sampleRate / 10;
          const double first = Amplitude(y, 500.0, length);
          CHECK(first > 0.3);
          CHECK(Amplitude(y, 1500.0, length) > 0.02 * first);
          const double second = Amplitude(y, 1000.0, length);
          if (bias != 0.f || shape == saturator::ASYMMETRIC)
            CHECK(second > 0.05 * first);
          else
            CHECK(second < 1e-5 * first);
          CHECK(Amplitude(y, 0.0, length) < 1e-4 * first);
        }
    }
  }

  TEST_CASE("saturator: a small signal keeps its level, latency() samples later (#1589)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      const std::size_t length = sampleRate / 10;
      for (const saturator::SHAPE shape : SHAPES)
        for (const UInt factor : FACTORS)
          for (const double hz : {200.0, 1000.0, 5000.0, 10000.0, 15000.0, 18000.0}) {
            if (factor == 1 && hz > 15000.0) continue;
            CAPTURE(sampleRate);
            CAPTURE(shape);
            CAPTURE(factor);
            CAPTURE(hz);
            saturator s(shape);
            s.oversampling(factor);
            const std::vector<float> y = Render(s, Sine(hz, 0.001), 6 * length);
            const std::size_t start = y.size() - length;
            const double cycles = hz / sampleRate;
            // The sum of a sine from its start is -j length / 2.
            const std::complex<double> gain =
                TestHelpers::toneSum(y.data() + start, length, cycles) *
                std::polar(1.0, -2.0 * PI *
                                    std::fmod(cycles * (static_cast<double>(start) -
                                                        static_cast<double>(s.latency())),
                                              1.0)) *
                std::complex<double>(0.0, 2.0) / (0.001 * static_cast<double>(length));
            CHECK(std::fabs(Decibels(std::abs(gain))) < (factor == 1 ? 0.3 : 0.1));
            CHECK(std::fabs(std::arg(gain)) < 1e-3);
          }
    }
  }

  TEST_CASE("saturator: samples that are equal or almost equal give no spike (#1589)") {
    const ScopedSampleRate rate(48000);
    for (const saturator::SHAPE shape : SHAPES)
      for (const float level : {0.f, 1e-6f, 0.1f, 0.5f, 1.f, -1.f, 3.f, -40.f}) {
        CAPTURE(shape);
        CAPTURE(level);
        saturator s(shape);
        // Without the filters of the oversampler, that would hide it.
        s.oversampling(1);
        const float next = std::nextafter(level, 100.f);
        // Equal, then one step apart, then a very slow slope, 0.1 seconds each.
        const std::size_t part = 4800;
        const testSignal x = [=](std::size_t i) -> double {
          if (i < part) return level;
          if (i < 2 * part) return i % 2 == 0 ? level : next;
          return level + 1e-6 * static_cast<double>(i - 2 * part);
        };
        const std::vector<float> y = Render(s, x, 3 * part);
        const bool offset = shape == saturator::ASYMMETRIC;
        double worst = 0.0;
        for (std::size_t i = 200; i < y.size(); ++i) {
          // The filter for the offset moves slowly, so it is the steps that tell.
          const double wanted = offset ? y[i - 1] : Formula(shape, x(i - s.latency()), 0.0);
          worst = std::max(worst, std::fabs(y[i] - wanted));
        }
        CHECK(worst < (offset ? 1e-3 : 1e-5));
      }
  }

  TEST_CASE("saturator: silence stays silence, also with a bias that moves (#1589)") {
    const ScopedSampleRate rate(48000);
    for (const saturator::SHAPE shape : SHAPES) {
      CAPTURE(shape);
      saturator s(shape);
      s.drive(30.f).bias(0.7f);
      buffer in = TestHelpers::makeBuffer(N, 0.f);
      buffer bias(N);
      for (UInt i = 0; i < N; ++i)
        bias.getPtr()[i] = 2.f * std::sin(static_cast<float>(i));
      for (int block = 0; block < 8; ++block) {
        if (block == 2) s.bias(-1.3f); // a ramp
        buffer& y = s(in, nullptr, block == 4 ? &bias : nullptr);
        for (UInt i = 0; i < N; ++i)
          REQUIRE(y.getPtr()[i] == 0.f);
      }
      // And after a sound there is nothing left of the offset.
      s.bias(0.5f);
      Render(s, Sine(300.0, 0.5), 24000);
      const std::vector<float> after = Render(s, [](std::size_t) { return 0.0; }, 3 * 48000);
      CHECK(after.back() == 0.f);
    }
  }

  TEST_CASE("saturator: a sample or a setting that is not a number does no harm (#1589)") {
    const ScopedSampleRate rate(48000);
    const float inf = std::numeric_limits<float>::infinity();
    const testSignal clean = Sine(700.0, 0.5);
    for (const saturator::SHAPE shape : SHAPES)
      for (const float bad : {std::nanf(""), inf, -inf, 1e38f}) {
        CAPTURE(shape);
        CAPTURE(bad);
        saturator s(shape);
        saturator reference(shape);
        s.drive(20.f);
        reference.drive(20.f);
        const std::vector<float> y =
            Render(s, [&](std::size_t i) { return i == 500 ? bad : clean(i); }, 1500);
        const std::vector<float> expected = Render(reference, clean, 1500);
        CHECK(Finite(y));
        double worst = 0.0;
        for (std::size_t i = 700; i < y.size(); ++i)
          worst = std::max(worst, std::fabs(static_cast<double>(y[i] - expected[i])));
        CHECK(worst < 1e-2); // of ASYMMETRIC, the filter for the offset heard it
        CHECK(std::all_of(y.begin(), y.end(), [](float v) { return std::fabs(v) < 3.f; }));
      }

    saturator s;
    buffer in = TestHelpers::makeBuffer(N, 0.5f);
    buffer control(N);
    for (UInt i = 0; i < N; ++i)
      control.getPtr()[i] = i % 3 == 0 ? std::nanf("") : (i % 3 == 1 ? inf : -inf);
    for (int block = 0; block < 4; ++block) {
      buffer& y = s(in, &control, &control);
      CHECK(Finite(std::vector<float>(y.getPtr(), y.getPtr() + N)));
    }
    CHECK(Finite(Render(s, Sine(700.0, 0.5), 500)));
  }

  TEST_CASE("saturator: drive and bias as signals, and numbers that move without a click "
            "(#1589)") {
    const ScopedSampleRate rate(48000);
    for (const saturator::SHAPE shape : SHAPES) {
      CAPTURE(shape);
      saturator number(shape);
      saturator signal(shape);
      number.drive(9.f).bias(0.25f);
      buffer in(N);
      buffer drive = TestHelpers::makeBuffer(N, 9.f);
      buffer bias = TestHelpers::makeBuffer(N, 0.25f);
      for (int block = 0; block < 4; ++block) {
        for (UInt i = 0; i < N; ++i)
          in.getPtr()[i] = std::sin(static_cast<float>(block * N + i) * 0.1f);
        CHECK(TestHelpers::buffersNearlyEqual(number(in), signal(in, &drive, &bias), 1e-6f));
      }
      CHECK(signal.drive() == 0.f);
      CHECK(signal.bias() == 0.f);
    }

    // A drive that goes up and down with the sample is read for each sample: on a slow
    // input the output has the sine of the drive in it.
    {
      saturator s;
      buffer in = TestHelpers::makeBuffer(N, 0.1f);
      buffer drive(N);
      std::vector<float> y;
      for (std::size_t block = 0; block < 40; ++block) {
        for (UInt i = 0; i < N; ++i)
          drive.getPtr()[i] = static_cast<float>(
              12.0 * std::sin(2.0 * PI * 1000.0 * static_cast<double>(block * N + i) / 48000.0));
        buffer& out = s(in, &drive);
        y.insert(y.end(), out.getPtr(), out.getPtr() + N);
      }
      double worst = 0.0;
      for (std::size_t i = 200; i < y.size(); ++i) {
        const double at =
            12.0 * std::sin(2.0 * PI * 1000.0 * (static_cast<double>(i) - 29) / 48000.0);
        worst = std::max(worst, std::fabs(y[i] - Formula(saturator::SOFT, 0.1, at)));
      }
      CHECK(worst < 1e-3);
    }

    // Numbers: on a constant input, what they change comes gradually.
    saturator s;
    buffer in = TestHelpers::makeBuffer(N, 0.2f);
    float before = 0.f;
    float jump = 0.f;
    for (int block = 0; block < 40; ++block) {
      if (block == 5) s.drive(18.f);
      if (block == 15) s.bias(-1.f);
      if (block == 25) s.output(-20.f);
      buffer& y = s(in);
      for (UInt i = 0; i < N; ++i) {
        if (block > 2) jump = std::max(jump, std::fabs(y.getPtr()[i] - before));
        before = y.getPtr()[i];
      }
    }
    CHECK(jump > 1e-3f);
    CHECK(jump < 0.03f);
  }

  TEST_CASE("saturator: the length of the blocks makes no difference (#1589)") {
    const ScopedSampleRate rate(48000);
    std::mt19937 random(1589); // NOLINT(bugprone-random-generator-seed,cert-msc51-cpp): the same
                               // noise on every run
    std::uniform_real_distribution<float> noise(-1.f, 1.f);
    std::vector<float> x(4096);
    std::generate(x.begin(), x.end(), [&] { return noise(random); });
    for (const saturator::SHAPE shape : SHAPES)
      for (const UInt factor : FACTORS) {
        CAPTURE(shape);
        CAPTURE(factor);
        const auto render = [&](const std::vector<UInt>& lengths) {
          saturator s(shape);
          s.oversampling(factor).drive(15.f).bias(0.2f);
          std::vector<float> out;
          for (std::size_t n = 0; out.size() < x.size(); ++n) {
            const UInt length =
                std::min(lengths[n % lengths.size()], static_cast<UInt>(x.size() - out.size()));
            buffer in(length);
            std::copy(x.begin() + static_cast<std::ptrdiff_t>(out.size()),
                      x.begin() + static_cast<std::ptrdiff_t>(out.size() + length), in.getPtr());
            buffer& y = s(in);
            REQUIRE(y.getLength() == length);
            out.insert(out.end(), y.getPtr(), y.getPtr() + length);
          }
          return out;
        };
        const std::vector<float> whole = render({N});
        CHECK(render({1, 2, 3, 5, 64, 127, 13}) == whole);
      }
  }

  TEST_CASE("saturator: clear(), a new factor and a copy forget the signal (#1589)") {
    const ScopedSampleRate rate(48000);
    const testSignal x = Sine(900.0, 0.7);
    saturator fresh(saturator::ASYMMETRIC);
    fresh.drive(10.f).bias(0.3f).output(-2.f);
    const std::vector<float> expected = Render(fresh, x, 1000);

    saturator used(saturator::ASYMMETRIC);
    used.drive(10.f).bias(0.3f).output(-2.f);
    Render(used, Sine(3000.0, 1.0), 1000);
    saturator copy(used);
    CHECK(copy.shape() == saturator::ASYMMETRIC);
    CHECK(copy.drive() == 10.f);
    CHECK(copy.bias() == 0.3f);
    CHECK(copy.output() == -2.f);
    CHECK(copy.oversampling() == 2);
    CHECK(Render(copy, x, 1000) == expected);
    used.oversampling(2); // the same: nothing happens
    CHECK(Render(used, x, 1000) != expected);
    used.clear();
    CHECK(Render(used, x, 1000) == expected);
    used.oversampling(4).oversampling(2);
    CHECK(Render(used, x, 1000) == expected);
  }

  TEST_CASE("saturator: the shortest signal decides the length, and the input is kept (#1589)") {
    saturator s;
    s.drive(20.f);
    buffer in = TestHelpers::makeBuffer(N, 0.5f);
    buffer drive = TestHelpers::makeBuffer(60, 3.f);
    buffer bias = TestHelpers::makeBuffer(40, 0.1f);
    CHECK(s(in).getLength() == N);
    CHECK(s(in, &drive).getLength() == 60);
    CHECK(s(in, &drive, &bias).getLength() == 40);
    buffer large = TestHelpers::makeBuffer(4 * N, 0.5f);
    CHECK(s(large).getLength() == N);
    buffer none(0);
    CHECK(s(none).getLength() == 0);
    CHECK(s(in).getLength() == N);
    buffer untouched = TestHelpers::makeBuffer(N, 0.5f);
    CHECK(TestHelpers::buffersNearlyEqual(in, untouched, 0.f));
  }

  TEST_CASE("saturator: only the constructors allocate (#1589)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      saturator s;
      buffer in = TestHelpers::makeBuffer(N, 0.5f);
      buffer small = TestHelpers::makeBuffer(20, 0.5f);
      const TestHelpers::ProbeScope probe;
      for (const saturator::SHAPE shape : SHAPES)
        for (const UInt factor : FACTORS) {
          s.shape(shape).oversampling(factor).drive(12.f).bias(0.2f).output(-3.f);
          s(in);
          s(small);
          s(in, &in, &in);
          s.drive(3.f).bias(0.f).clear();
        }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

} // TEST_SUITE("dsp")
