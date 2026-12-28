// Tests for YSE::DSP::oversampler (YseEngine/dsp/oversampling/oversampler.hpp, issue
// #1587): that it is flat and late by a whole number of samples, what it leaves of images
// and of tones that would fold back, that the length of the blocks makes no difference,
// and that only the constructor allocates. The numbers are measured on the output, at
// 44.1 and 48 kHz.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <limits>
#include <random>
#include <vector>
#include "dsp/oversampling/oversampler.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"

using TestHelpers::ScopedSampleRate;
using YSE::DSP::buffer;
using YSE::DSP::oversampler;

namespace {
  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr UInt FACTORS[] = {1, 2, 4, 8};
  constexpr UInt HIGHER[] = {2, 4, 8};

  // The top of the range that has to stay clean.
  constexpr double TOP = 18000.0;

  using work = std::function<void(buffer&)>;
  const work NOTHING = [](buffer&) {};
  void Cube(buffer& b) {
    for (UInt i = 0; i < b.getLength(); ++i)
      b.getPtr()[i] = b.getPtr()[i] * b.getPtr()[i] * b.getPtr()[i];
  }

  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }

  std::vector<float> Sine(double hz, double rate, std::size_t length) {
    std::vector<float> x(length);
    for (std::size_t i = 0; i < length; ++i)
      x[i] = static_cast<float>(
          std::sin(2.0 * PI * std::fmod(hz * static_cast<double>(i) / rate, 1.0)));
    return x;
  }

  std::vector<float> Noise(std::size_t length) {
    std::mt19937 random(1587); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
    std::uniform_real_distribution<float> spread(-1.f, 1.f);
    std::vector<float> x(length);
    for (float& s : x)
      s = spread(random);
    return x;
  }

  void Append(buffer& b, std::vector<float>& to) {
    to.insert(to.end(), b.getPtr(), b.getPtr() + b.getLength());
  }

  // `x` through `over`, in blocks of the lengths that `next` gives, with `inside` at the
  // higher rate. `fast` gets what was there.
  std::vector<float> Run(
      oversampler& over, const std::vector<float>& x, const work& inside,
      const std::function<UInt()>& next = [] { return N; }, std::vector<float>* fast = nullptr) {
    std::vector<float> out;
    for (std::size_t at = 0; at < x.size();) {
      const auto length = static_cast<UInt>(std::min<std::size_t>(next(), x.size() - at));
      buffer in(length);
      std::copy_n(x.begin() + static_cast<std::ptrdiff_t>(at), length, in.getPtr());
      buffer& inner = over.up(in);
      REQUIRE(inner.getLength() == length * over.factor());
      inside(inner);
      if (fast != nullptr) Append(inner, *fast);
      buffer& result = over.down();
      REQUIRE(result.getLength() == length);
      Append(result, out);
      at += length;
    }
    return out;
  }

  // The amplitude of each frequency in the last SIZE samples of `x`, where a sine of 1
  // gives 1. What leaks out of the window (Blackman-Harris) is 92 dB down, from 4 bins
  // beside a tone.
  constexpr std::size_t SIZE = 8192;
  constexpr double BESIDE = 5.0; // bins
  std::vector<double> Spectrum(const std::vector<float>& x) {
    REQUIRE(x.size() >= SIZE);
    std::vector<std::complex<double>> bins(SIZE);
    for (std::size_t i = 0, j = 0; i < SIZE; ++i) {
      const double turn = 2.0 * PI * static_cast<double>(i) / SIZE;
      const double window = 0.35875 - 0.48829 * std::cos(turn) + 0.14128 * std::cos(2.0 * turn) -
                            0.01168 * std::cos(3.0 * turn);
      bins[j] = window * static_cast<double>(x[x.size() - SIZE + i]);
      std::size_t bit = SIZE >> 1;
      for (; (j & bit) != 0; bit >>= 1)
        j ^= bit;
      j |= bit;
    }
    for (std::size_t half = 1; half < SIZE; half *= 2)
      for (std::size_t k = 0; k < half; ++k) {
        const auto turn = std::polar(1.0, -PI * static_cast<double>(k) / static_cast<double>(half));
        for (std::size_t i = k; i < SIZE; i += 2 * half) {
          const auto other = turn * bins[i + half];
          bins[i + half] = bins[i] - other;
          bins[i] += other;
        }
      }
    std::vector<double> size(SIZE / 2 + 1);
    for (std::size_t i = 0; i < size.size(); ++i)
      size[i] = std::abs(bins[i]) * 2.0 / (0.35875 * SIZE);
    return size;
  }

  // The largest amplitude from `low` to `high` Hz, and not beside `but`.
  double Largest(const std::vector<double>& spectrum, double rate, double low, double high,
                 double but = -1e9) {
    const double step = rate / SIZE;
    double most = 0.0;
    for (std::size_t i = 0; i < spectrum.size(); ++i) {
      const double hz = static_cast<double>(i) * step;
      if (hz >= low && hz <= high && std::fabs(hz - but) > BESIDE * step)
        most = std::max(most, spectrum[i]);
    }
    return most;
  }

  // The amplitude of a sine in the last whole second of `x`; `hz` is a whole number.
  double Amplitude(const std::vector<float>& x, double hz) {
    const std::size_t length = YSE::SAMPLERATE;
    REQUIRE(x.size() >= length);
    std::complex<double> sum = 0.0;
    for (std::size_t i = 0; i < length; ++i)
      sum += static_cast<double>(x[x.size() - length + i]) *
             std::polar(1.0, -2.0 * PI * std::fmod(hz * static_cast<double>(i) / length, 1.0));
    return 2.0 * std::abs(sum) / static_cast<double>(length);
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("oversampler: the factor is 1, 2, 4 or 8, up to what the constructor was given") {
    struct expected {
      UInt asked;
      UInt got;
    };
    for (const expected& e : {expected{0, 1},
                              {1, 1},
                              {2, 2},
                              {3, 2},
                              {4, 4},
                              {7, 4},
                              {8, 8},
                              {9, 8},
                              {4000000000U, 8}}) {
      CAPTURE(e.asked);
      const oversampler fresh(e.asked);
      CHECK(fresh.factor() == e.got);
      CHECK(fresh.largestFactor() == e.got);
      oversampler changed(8);
      changed.factor(e.asked);
      CHECK(changed.factor() == e.got);
      CHECK(changed.largestFactor() == 8);
    }
    oversampler small(2);
    CHECK(small.factor(8).factor() == 2);
    CHECK(small.factor(1).factor() == 1);
    CHECK(small.factor(8).factor() == 2);
  }

  TEST_CASE("oversampler: the inner rate follows the sample rate") {
    oversampler over(4);
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      CHECK(over.factor(4).rate() == 4 * rate);
      CHECK(over.factor(1).rate() == rate);
    }
  }

  TEST_CASE("oversampler: a factor of 1 passes every bit, without latency") {
    oversampler over(4);
    over.factor(1);
    CHECK(over.latency() == 0);
    const std::vector<float> x = Noise(1000);
    CHECK(Run(over, x, NOTHING) == x);
  }

  TEST_CASE("oversampler: up and down is the input, latency() samples later") {
    // The numbers in the header.
    CHECK(oversampler(2).latency() == 27);
    CHECK(oversampler(4).latency() == 31);
    CHECK(oversampler(8).latency() == 32);

    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      // Tones from low up to 18 kHz, with phases that have nothing to do with each other.
      std::vector<float> x(8000, 0.f);
      constexpr int TONES = 37;
      for (int t = 0; t < TONES; ++t) {
        const double hz = 20.0 + (TOP - 20.0) * t / (TONES - 1);
        for (std::size_t i = 0; i < x.size(); ++i)
          x[i] += static_cast<float>(
              std::sin(2.0 * PI * hz * static_cast<double>(i) / rate + 1.7 * t * t) / TONES);
      }
      for (const UInt factor : HIGHER) {
        CAPTURE(rate);
        CAPTURE(factor);
        oversampler over(factor);
        const std::vector<float> y = Run(over, x, NOTHING);
        const std::size_t late = over.latency();
        double error = 0.0;
        double power = 0.0;
        // The start of the tones is a corner, which has everything in it.
        for (std::size_t i = 4 * late; i < x.size(); ++i) {
          error += std::pow(static_cast<double>(y[i]) - x[i - late], 2);
          power += std::pow(static_cast<double>(x[i - late]), 2);
        }
        CHECK(Decibels(std::sqrt(error / power)) < -75.0);
      }
    }
  }

  TEST_CASE("oversampler: flat up to 18 kHz") {
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const UInt factor : HIGHER) {
        oversampler over(factor);
        for (int step = 0; step <= 24; ++step) {
          const double hz = std::max(TOP * step / 24.0, 20.0);
          CAPTURE(rate);
          CAPTURE(factor);
          CAPTURE(hz);
          const double level = Amplitude(Run(over, Sine(hz, rate, rate + 256), NOTHING), hz);
          CHECK(std::fabs(Decibels(level)) < 0.01);
        }
      }
    }
  }

  TEST_CASE("oversampler: a tone leaves no image at the inner rate") {
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const UInt factor : HIGHER) {
        oversampler over(factor);
        for (const double hz : {100.0, 1000.0, 4000.0, 8000.0, 12000.0, 15000.0, 17000.0, TOP}) {
          CAPTURE(rate);
          CAPTURE(factor);
          CAPTURE(hz);
          std::vector<float> fast;
          Run(over, Sine(hz, rate, SIZE), NOTHING, [] { return N; }, &fast);
          const double inside = over.rate();
          const std::vector<double> spectrum = Spectrum(fast);
          CHECK(Decibels(Largest(spectrum, inside, hz - 50.0, hz + 50.0)) > -1.0);
          CHECK(Decibels(Largest(spectrum, inside, 0.0, inside, hz)) < -85.0);
        }
      }
    }
  }

  TEST_CASE("oversampler: a tone at the inner rate does not fold back below 18 kHz") {
    const std::vector<float> silence(SIZE, 0.f);
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const UInt factor : HIGHER) {
        oversampler over(factor);
        const double inside = over.rate();
        // Everything that folds back to `hz` lies as far beside a multiple of the rate.
        for (const double hz : {100.0, 1000.0, 5000.0, 10000.0, 14000.0, 16000.0, 17000.0, TOP})
          for (UInt k = 1; k <= factor / 2; ++k)
            for (const double tone :
                 {k * static_cast<double>(rate) - hz, k * static_cast<double>(rate) + hz}) {
              if (tone > inside / 2.0) continue;
              CAPTURE(rate);
              CAPTURE(factor);
              CAPTURE(tone);
              const std::vector<float> x = Sine(tone, inside, SIZE * factor);
              std::size_t at = 0;
              const std::vector<float> y = Run(over, silence, [&](buffer& b) {
                std::copy_n(x.begin() + static_cast<std::ptrdiff_t>(at), b.getLength(), b.getPtr());
                at += b.getLength();
              });
              CHECK(Decibels(Largest(Spectrum(y), rate, 0.0, rate)) < -85.0);
            }
      }
    }
  }

  TEST_CASE("oversampler: the third harmonic of a cubic stage does not fold back") {
    const ScopedSampleRate scoped(44100);
    // 27 kHz comes back as 17.1 kHz.
    const auto folded = [](UInt factor) {
      oversampler over(factor);
      const std::vector<float> y = Run(over, Sine(9000.0, 44100.0, 44100 + 256), Cube);
      CHECK(Decibels(Amplitude(y, 9000.0)) == doctest::Approx(Decibels(0.75)).epsilon(0.01));
      return Decibels(Amplitude(y, 17100.0));
    };
    CHECK(folded(1) == doctest::Approx(Decibels(0.25)).epsilon(0.01));
    CHECK(folded(2) < -80.0);
    CHECK(folded(4) < -80.0);
    CHECK(folded(8) < -80.0);
  }

  TEST_CASE("oversampler: the length of the blocks makes no difference") {
    const std::vector<float> x = Noise(6000);
    for (const UInt factor : FACTORS) {
      CAPTURE(factor);
      oversampler over(factor);
      const std::vector<float> whole = Run(over, x, Cube);
      for (const UInt length : {1U, 2U, 7U, 16U, 17U, 64U, 127U}) {
        CAPTURE(length);
        over.clear();
        CHECK(Run(over, x, Cube, [&] { return length; }) == whole);
      }
      over.clear();
      std::mt19937 random(4); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
      std::uniform_int_distribution<UInt> any(1, N);
      CHECK(Run(over, x, Cube, [&] { return any(random); }) == whole);
    }
  }

  TEST_CASE("oversampler: a new factor and clear() forget the signal, the same factor does not") {
    const std::vector<float> x = Noise(1000);
    for (const UInt factor : FACTORS) {
      CAPTURE(factor);
      oversampler fresh(factor);
      const std::vector<float> expected = Run(fresh, x, NOTHING);

      oversampler over(8);
      Run(over, x, NOTHING);
      over.factor(factor == 1 ? 2 : 1).factor(factor);
      CHECK(over.latency() == fresh.latency());
      CHECK(Run(over, x, NOTHING) == expected);
      CHECK(Run(over.clear(), x, NOTHING) == expected);

      // In two halves, with the factor set again between them.
      over.clear();
      const std::vector<float> start(x.begin(), x.begin() + 500);
      const std::vector<float> end(x.begin() + 500, x.end());
      std::vector<float> halves = Run(over, start, NOTHING);
      over.factor(factor);
      const std::vector<float> rest = Run(over, end, NOTHING);
      halves.insert(halves.end(), rest.begin(), rest.end());
      CHECK(halves == expected);
    }
  }

  TEST_CASE("oversampler: down() without a block gives silence") {
    oversampler over(4);
    const auto silent = [&] {
      buffer& out = over.down();
      return out.getLength() == N && out.isSilent();
    };
    CHECK(silent());
    buffer loud(N);
    loud = 1.f;
    over.up(loud);
    over.factor(2);
    CHECK(silent());
    over.up(loud);
    over.factor(4);
    CHECK(silent());
  }

  TEST_CASE("oversampler: at most one block, and the input is not changed") {
    oversampler over(4);
    buffer in(N + 50);
    in = 0.5f;
    CHECK(over.up(in).getLength() == 4 * N);
    Cube(over.up(in));
    CHECK(over.down().getLength() == N);
    CHECK(in.maxValue() == 0.5f);
    CHECK(in.peakMagnitude() == 0.5f);
    buffer none(0);
    CHECK(over.up(none).getLength() == 0);
    CHECK(over.down().getLength() == 0);
  }

  TEST_CASE("oversampler: NaN and infinity are gone after twice the latency") {
    const std::vector<float> x = Noise(1000);
    for (const UInt factor : HIGHER) {
      for (const float bad :
           {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        CAPTURE(factor);
        CAPTURE(bad);
        oversampler clean(factor);
        oversampler over(factor);
        const std::vector<float> expected = Run(clean, x, NOTHING);
        std::vector<float> spoiled = x;
        spoiled[300] = bad;
        const std::vector<float> y = Run(over, spoiled, NOTHING);
        const auto from = 301 + 2 * static_cast<std::ptrdiff_t>(over.latency());
        CHECK(std::equal(y.begin(), y.begin() + 300, expected.begin()));
        CHECK_FALSE(std::isfinite(y[300 + over.latency()]));
        CHECK(std::equal(y.begin() + from, y.end(), expected.begin() + from));
      }
    }
  }

  TEST_CASE("oversampler: a copy has the same factors and its own signal") {
    const std::vector<float> x = Noise(1000);
    oversampler first(8);
    first.factor(4);
    const std::vector<float> expected = Run(first, x, NOTHING);
    oversampler second(first);
    CHECK(second.factor() == 4);
    CHECK(second.largestFactor() == 8);
    CHECK(second.latency() == first.latency());
    CHECK(Run(second, x, NOTHING) == expected);
  }

  TEST_CASE("oversampler: only the constructor allocates") {
    oversampler original(8);
    buffer whole(N);
    buffer part(3);
    whole = 0.5f;
    part = 0.5f;
    // The copy is made while a short block at the lowest factor is in it.
    original.factor(1).up(part);
    original.down();
    oversampler copy(original);
    int allocations = 0;
    float sum = 0.f;
    {
      const TestHelpers::ProbeScope probe;
      for (oversampler* over : {&original, &copy})
        for (const UInt factor : {1U, 8U, 2U, 4U, 1U, 4U, 8U}) {
          over->factor(factor);
          for (buffer* in : {&part, &whole, &part, &whole}) {
            Cube(over->up(*in));
            sum += over->down().getPtr()[0];
          }
          over->clear();
        }
      allocations = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocations == 0);
    CHECK(std::isfinite(sum));
  }

} // TEST_SUITE("dsp")
