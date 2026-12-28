// Self-test for support/spectrum (issue #1623): the numbers of the DSP tests rest on it.
// Each function against the sum that it stands for, written out.

#include <doctest/doctest.h>
#include <cmath>
#include <complex>
#include <cstddef>
#include <random>
#include <vector>
#include "support/spectrum.hpp"

using TestHelpers::Window;

namespace {

  constexpr double TWO_PI = 6.283185307179586;
  constexpr Window WINDOWS[] = {Window::NONE, Window::HANN, Window::BLACKMAN_HARRIS};

  std::vector<float> Noise(std::size_t length) {
    std::mt19937 random(1623); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
    std::uniform_real_distribution<float> spread(-1.f, 1.f);
    std::vector<float> x(length);
    for (float& sample : x)
      sample = spread(random);
    return x;
  }

  std::complex<double> WrittenOut(const std::vector<float>& x, double cycles, Window window) {
    std::complex<double> sum = 0.0;
    for (std::size_t i = 0; i < x.size(); ++i) {
      const double at = TWO_PI * static_cast<double>(i) / static_cast<double>(x.size());
      double weight = 1.0;
      if (window == Window::HANN) weight = 0.5 - 0.5 * std::cos(at);
      if (window == Window::BLACKMAN_HARRIS)
        weight = 0.35875 - 0.48829 * std::cos(at) + 0.14128 * std::cos(2.0 * at) -
                 0.01168 * std::cos(3.0 * at);
      sum += weight * static_cast<double>(x[i]) *
             std::polar(1.0, -TWO_PI * cycles * static_cast<double>(i));
    }
    return sum;
  }

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("test spectrum: the sum for a tone is the one written out (#1623)") {
    // Also lengths that the loop does not divide.
    for (const std::size_t length : {1u, 7u, 8u, 9u, 100u, 12007u}) {
      const std::vector<float> x = Noise(length);
      for (const Window window : WINDOWS) {
        for (const double cycles : {0.0, 0.001, 0.123456, 0.5}) {
          CAPTURE(length);
          CAPTURE(window);
          CAPTURE(cycles);
          const std::complex<double> sum = TestHelpers::toneSum(x.data(), x.size(), cycles, window);
          CHECK(std::abs(sum - WrittenOut(x, cycles, window)) < 1e-9);
        }
      }
    }
  }

  TEST_CASE("test spectrum: each bin is the sum at its frequency (#1623)") {
    const std::vector<float> x = Noise(512);
    for (const Window window : WINDOWS) {
      CAPTURE(window);
      const std::vector<double> bins = TestHelpers::spectrum(x.data(), x.size(), window);
      REQUIRE(bins.size() == 257);
      for (std::size_t i = 0; i < bins.size(); ++i) {
        CAPTURE(i);
        const double expected = std::abs(WrittenOut(x, static_cast<double>(i) / 512.0, window));
        CHECK(std::fabs(bins[i] - expected) < 1e-9);
      }
    }
  }

  TEST_CASE("test spectrum: the amplitude of a sine is that of the sine (#1623)") {
    std::vector<float> x(4800);
    for (std::size_t i = 0; i < x.size(); ++i)
      x[i] = static_cast<float>(0.25 * std::sin(TWO_PI * 0.0123 * static_cast<double>(i) + 1.0));
    for (const Window window : {Window::HANN, Window::BLACKMAN_HARRIS}) {
      CAPTURE(window);
      CHECK(TestHelpers::toneAmplitude(x.data(), x.size(), 0.0123, window) ==
            doctest::Approx(0.25).epsilon(1e-5));
      CHECK(TestHelpers::toneAmplitude(x.data(), x.size(), 0.1, window) < 1e-5);
    }
  }

} // TEST_SUITE("dsp")
