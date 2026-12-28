#pragma once
#include <complex>
#include <cstddef>
#include <vector>

// How much of a frequency is in a signal, and its whole spectrum.
//
// The DSP cases spend most of their own time in these loops, over millions of
// samples. So use these instead of a loop in the test: spectrum.cpp is compiled
// with optimization in a Debug build too, and without coverage counters (see
// Tests/CMakeLists.txt, issue #1623).

namespace TestHelpers {

  enum class Window {
    NONE,
    HANN,
    BLACKMAN_HARRIS, // four terms: what leaks is 92 dB down, from 4 bins beside a tone
  };

  // The mean of the window: a sine of amplitude 1 gives a sum of half this times the
  // length.
  double windowMean(Window window);

  // The sum of w[i] x[i] e^(-j 2 pi cycles i) over `length` samples. `cycles` is the
  // frequency over the sample rate, w a periodic window of `length` samples.
  std::complex<double> toneSum(const float* x, std::size_t length, double cycles,
                               Window window = Window::NONE);

  // The amplitude of a sine at that frequency: 1 for a sine of 1.
  double toneAmplitude(const float* x, std::size_t length, double cycles,
                       Window window = Window::NONE);

  // The same sum for each bin, 0 to `size` / 2 with that one, as a magnitude. `size` is a
  // power of 2.
  std::vector<double> spectrum(const float* x, std::size_t size, Window window = Window::NONE);

} // namespace TestHelpers
