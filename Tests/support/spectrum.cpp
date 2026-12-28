#include "support/spectrum.hpp"

#include <array>
#include <cmath>
#include <utility>

namespace {

  constexpr double TWO_PI = 6.28318530717958647693;
  constexpr std::size_t LANES = 8;

  // e^(j 2 pi cycles i) for LANES samples in a row, and then for the next ones.
  struct Turning {
    std::array<double, LANES> re{};
    std::array<double, LANES> im{};
    double stepRe;
    double stepIm;

    explicit Turning(double cycles)
      : stepRe(std::cos(TWO_PI * cycles * LANES)), stepIm(std::sin(TWO_PI * cycles * LANES)) {
      for (std::size_t l = 0; l < LANES; ++l) {
        re[l] = std::cos(TWO_PI * cycles * static_cast<double>(l));
        im[l] = std::sin(TWO_PI * cycles * static_cast<double>(l));
      }
    }
    void next() {
      for (std::size_t l = 0; l < LANES; ++l) {
        const double r = re[l] * stepRe - im[l] * stepIm;
        im[l] = re[l] * stepIm + im[l] * stepRe;
        re[l] = r;
      }
    }
  };

  // The window where its angle, from 0 to 2 pi, has cosine `c`.
  double weight(TestHelpers::Window window, double c) {
    switch (window) {
    case TestHelpers::Window::HANN:
      return 0.5 - 0.5 * c;
    case TestHelpers::Window::BLACKMAN_HARRIS: // cos(2a) and cos(3a) from cos(a)
      return 0.35875 - 0.48829 * c + 0.14128 * (2.0 * c * c - 1.0) -
             0.01168 * (4.0 * c * c - 3.0) * c;
    case TestHelpers::Window::NONE:
      break;
    }
    return 1.0;
  }

  template <TestHelpers::Window WINDOW>
  std::complex<double> sum(const float* x, std::size_t length, double cycles) {
    Turning tone(cycles);
    Turning shape(1.0 / static_cast<double>(length));
    std::array<double, LANES> re{};
    std::array<double, LANES> im{};
    const auto add = [&](const float* from, std::size_t count) {
      for (std::size_t l = 0; l < count; ++l) {
        const double value = weight(WINDOW, shape.re[l]) * static_cast<double>(from[l]);
        re[l] += value * tone.re[l];
        im[l] -= value * tone.im[l];
      }
    };
    std::size_t i = 0;
    for (; i + LANES <= length; i += LANES) {
      add(x + i, LANES);
      tone.next();
      if (WINDOW != TestHelpers::Window::NONE) shape.next();
    }
    add(x + i, length - i);
    std::complex<double> all;
    for (std::size_t l = 0; l < LANES; ++l)
      all += std::complex<double>(re[l], im[l]);
    return all;
  }

} // namespace

namespace TestHelpers {

  double windowMean(Window window) {
    return window == Window::HANN ? 0.5 : window == Window::BLACKMAN_HARRIS ? 0.35875 : 1.0;
  }

  std::complex<double> toneSum(const float* x, std::size_t length, double cycles, Window window) {
    switch (window) {
    case Window::HANN:
      return sum<Window::HANN>(x, length, cycles);
    case Window::BLACKMAN_HARRIS:
      return sum<Window::BLACKMAN_HARRIS>(x, length, cycles);
    case Window::NONE:
      break;
    }
    return sum<Window::NONE>(x, length, cycles);
  }

  double toneAmplitude(const float* x, std::size_t length, double cycles, Window window) {
    return 2.0 * std::abs(toneSum(x, length, cycles, window)) /
           (windowMean(window) * static_cast<double>(length));
  }

  std::vector<double> spectrum(const float* x, std::size_t size, Window window) {
    std::vector<std::complex<double>> bins(size);
    for (std::size_t i = 0, j = 0; i < size; ++i) {
      const double angle = TWO_PI * static_cast<double>(i) / static_cast<double>(size);
      bins[j] = weight(window, std::cos(angle)) * static_cast<double>(x[i]);
      std::size_t bit = size >> 1; // j is i with its bits the other way round
      for (; (j & bit) != 0; bit >>= 1)
        j ^= bit;
      j |= bit;
    }
    for (std::size_t half = 1; half < size; half *= 2)
      for (std::size_t k = 0; k < half; ++k) {
        const double angle = -0.5 * TWO_PI * static_cast<double>(k) / static_cast<double>(half);
        const double re = std::cos(angle);
        const double im = std::sin(angle);
        for (std::size_t i = k; i < size; i += 2 * half) {
          const std::complex<double> b = bins[i + half];
          const std::complex<double> other(re * b.real() - im * b.imag(),
                                           re * b.imag() + im * b.real());
          bins[i + half] = bins[i] - other;
          bins[i] += other;
        }
      }
    std::vector<double> magnitudes(size / 2 + 1);
    for (std::size_t i = 0; i < magnitudes.size(); ++i)
      magnitudes[i] = std::abs(bins[i]);
    return magnitudes;
  }

} // namespace TestHelpers
