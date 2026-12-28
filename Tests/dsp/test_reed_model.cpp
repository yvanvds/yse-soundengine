// Tests for YSE::DSP::reedModel (YseEngine/dsp/physical/reedModel.hpp), the clarinet
// behind ~reed and SYNTH::reedVoice (issue #1596): the pitch, what the breath does,
// the partials and what is between them, the start, the stop and the slur, that
// nothing makes it run away or click, and that processing allocates nothing. The
// numbers are measured on the output, at 44.1 and 48 kHz.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>
#include "dsp/physical/reedModel.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"

using TestHelpers::ScopedSampleRate;
using YSE::DSP::buffer;
using YSE::DSP::reedModel;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};

  float Midi(int note) {
    return static_cast<float>(440.0 * std::pow(2.0, (note - 69) / 12.0));
  }

  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }

  void Blow(reedModel& reed, double seconds, std::vector<float>& out) {
    const std::size_t end = out.size() + static_cast<std::size_t>(seconds * YSE::SAMPLERATE);
    while (out.size() < end) {
      buffer& block = reed();
      out.insert(out.end(), block.getPtr(), block.getPtr() + block.getLength());
    }
  }

  float Peak(buffer& b) {
    float peak = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  // The peak of `seconds` of `x`, from `start`.
  float Peak(const std::vector<float>& x, double start, double seconds) {
    const auto from = static_cast<std::size_t>(start * YSE::SAMPLERATE);
    const auto to = from + static_cast<std::size_t>(seconds * YSE::SAMPLERATE);
    REQUIRE(to <= x.size());
    float peak = 0.f;
    for (std::size_t i = from; i < to; ++i)
      peak = std::max(peak, std::fabs(x[i]));
    return peak;
  }

  // The level (RMS) over a whole number of periods from each millisecond of `x`.
  std::vector<double> Levels(const std::vector<float>& x, double hz) {
    const double period = YSE::SAMPLERATE / hz;
    const auto length =
        static_cast<std::size_t>(std::lround(period * std::ceil(0.004 * YSE::SAMPLERATE / period)));
    std::vector<double> levels;
    for (std::size_t from = 0; from + length <= x.size(); from += YSE::SAMPLERATE / 1000) {
      double power = 0.0;
      for (std::size_t i = from; i < from + length; ++i)
        power += static_cast<double>(x[i]) * x[i];
      levels.push_back(std::sqrt(power / static_cast<double>(length)));
    }
    return levels;
  }

  // The spectrum of the end of a tone, and what follows from it.
  class Spectrum {
  public:
    static constexpr std::size_t SIZE = 32768;

    Spectrum(const std::vector<float>& x, double hz) {
      REQUIRE(x.size() >= SIZE);
      std::vector<std::complex<double>> bins(SIZE);
      for (std::size_t i = 0; i < SIZE; ++i) {
        // A Blackman-Harris window: what leaks out of a partial is 92 dB down.
        const double turn = 2.0 * PI * static_cast<double>(i) / SIZE;
        const double window = 0.35875 - 0.48829 * std::cos(turn) + 0.14128 * std::cos(2.0 * turn) -
                              0.01168 * std::cos(3.0 * turn);
        bins[i] = window * static_cast<double>(x[x.size() - SIZE + i]);
      }
      Transform(bins);
      for (std::size_t i = 0; i < SIZE / 2; ++i)
        size.push_back(std::abs(bins[i]));
      // The first partial, between two bins by a parabola through the decibels.
      const auto near = static_cast<std::size_t>(hz * 0.8 / Step());
      const auto far = static_cast<std::size_t>(hz * 1.25 / Step());
      const auto at = static_cast<std::size_t>(
          std::max_element(size.begin() + static_cast<std::ptrdiff_t>(near),
                           size.begin() + static_cast<std::ptrdiff_t>(far)) -
          size.begin());
      const double l = std::log(size[at - 1] + 1e-30);
      const double m = std::log(size[at] + 1e-30);
      const double r = std::log(size[at + 1] + 1e-30);
      first = (static_cast<double>(at) + 0.5 * (l - r) / (l - 2.0 * m + r)) * Step();
    }
    // Of the first partial, in Hz.
    double Pitch() const {
      return first;
    }
    double Partial(int n) const {
      const auto at = static_cast<std::size_t>(std::lround(first * n / Step()));
      double most = 0.0;
      for (std::size_t i = at - 2; i <= at + 2 && i < size.size(); ++i)
        most = std::max(most, size[i]);
      return most;
    }
    // The largest thing between the partials up to `top` Hz, in dB over the first one.
    double Between(double top) const {
      double most = 0.0;
      for (std::size_t i = 20; i < size.size() && static_cast<double>(i) * Step() < top; ++i) {
        const double n = static_cast<double>(i) * Step() / first;
        const double off = std::fabs(n - std::max(1.0, std::round(n))) * first / Step();
        if (off > 6.0) most = std::max(most, size[i]);
      }
      return Decibels(most / Partial(1));
    }
    double Centroid() const {
      double sum = 0.0;
      double weighted = 0.0;
      for (std::size_t i = 0; i < size.size(); ++i) {
        sum += size[i] * size[i];
        weighted += size[i] * size[i] * static_cast<double>(i) * Step();
      }
      return weighted / sum;
    }

  private:
    static double Step() {
      return static_cast<double>(YSE::SAMPLERATE) / SIZE;
    }
    static void Transform(std::vector<std::complex<double>>& x) {
      const std::size_t size = x.size();
      for (std::size_t i = 1, j = 0; i < size; ++i) {
        std::size_t bit = size >> 1;
        for (; (j & bit) != 0; bit >>= 1)
          j ^= bit;
        j ^= bit;
        if (i < j) std::swap(x[i], x[j]);
      }
      for (std::size_t length = 2; length <= size; length *= 2) {
        const std::complex<double> turn = std::polar(1.0, -2.0 * PI / static_cast<double>(length));
        for (std::size_t from = 0; from < size; from += length) {
          std::complex<double> w = 1.0;
          for (std::size_t i = from; i < from + length / 2; ++i) {
            const std::complex<double> odd = x[i + length / 2] * w;
            x[i + length / 2] = x[i] - odd;
            x[i] += odd;
            w *= turn;
          }
        }
      }
    }

    std::vector<double> size; // of each bin
    double first = 0.0;
  };

  // The end of a tone without noise that has settled.
  std::vector<float> Tone(float hz, float breath,
                          const std::function<void(reedModel&)>& set = nullptr) {
    reedModel reed;
    reed.frequency(hz).noise(0.f).breath(breath);
    if (set) set(reed);
    std::vector<float> out;
    Blow(reed, 1.0, out);
    return out;
  }

  double CentsOff(const Spectrum& spectrum, double hz) {
    return 1200.0 * std::log2(spectrum.Pitch() / hz);
  }

  bool Finite(buffer& b) {
    return std::all_of(b.getPtr(), b.getPtr() + b.getLength(),
                       [](float sample) { return std::isfinite(sample); });
  }

  // How large the fourth difference of `x` gets from `from` on. A jump of h in the
  // signal is up to 6h in it.
  float Roughness(const std::vector<float>& x, std::size_t from, std::size_t to) {
    float most = 0.f;
    for (std::size_t i = std::max<std::size_t>(from, 4); i < to; ++i)
      most = std::max(
          most, std::fabs(x[i] - 4.f * x[i - 1] + 6.f * x[i - 2] - 4.f * x[i - 3] + x[i - 4]));
    return most;
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("reed: it is in tune from D3 to C6, blown softly and hard (#1596)") {
    double sharpest = 0.0;
    double flattest = 0.0;
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (int note = 50; note <= 84; ++note) {
        for (const float breath : {0.5f, 0.7f, 0.9f}) {
          CAPTURE(sampleRate);
          CAPTURE(note);
          CAPTURE(breath);
          const double cents = CentsOff(Spectrum(Tone(Midi(note), breath), Midi(note)), Midi(note));
          // The issue asks for 8 cents.
          CHECK(std::fabs(cents) < 6.0);
          sharpest = std::max(sharpest, cents);
          flattest = std::min(flattest, cents);
        }
      }
    }
    MESSAGE("from ", flattest, " to ", sharpest, " cents");
  }

  TEST_CASE("reed: it stays in tune with other settings (#1596)") {
    const ScopedSampleRate rate(48000);
    for (const int note : {38, 50, 62, 74, 84}) {
      for (int corner = 0; corner < 8; ++corner) {
        const float stiffness = (corner & 1) != 0 ? 1.f : 0.f;
        const float embouchure = (corner & 2) != 0 ? 1.f : 0.f;
        const float bell = (corner & 4) != 0 ? 1.f : 0.f;
        CAPTURE(note);
        CAPTURE(stiffness);
        CAPTURE(embouchure);
        CAPTURE(bell);
        const std::vector<float> out = Tone(Midi(note), 0.7f, [&](reedModel& reed) {
          reed.stiffness(stiffness).embouchure(embouchure).bell(bell);
        });
        CHECK(Peak(out, 0.8, 0.1) > 0.05f);
        CHECK(std::fabs(CentsOff(Spectrum(out, Midi(note)), Midi(note))) < 8.0);
      }
    }
  }

  TEST_CASE("reed: the lowest note fits at the highest rate, and the highest one at any rate "
            "(#1596)") {
    {
      const ScopedSampleRate rate(reedModel::HIGHEST_SAMPLERATE);
      const std::vector<float> out = Tone(1.f, 0.7f); // is LOWEST_FREQUENCY
      // The time of ten periods, from where the wave matches itself best.
      std::size_t best = 0;
      double least = 1e30;
      for (std::size_t lag = 95000; lag < 97000; lag += 4) {
        double off = 0.0;
        for (std::size_t i = out.size() - 38400; i < out.size(); i += 8)
          off += std::fabs(static_cast<double>(out[i]) - out[i - lag]);
        if (off < least) {
          least = off;
          best = lag;
        }
      }
      CHECK(static_cast<double>(best) == doctest::Approx(96000.0).epsilon(0.002));
    }
    for (const UInt sampleRate : {44100u, 96000u, 384000u}) {
      CAPTURE(sampleRate);
      const ScopedSampleRate rate(sampleRate);
      const std::vector<float> out = Tone(1e9f, 0.7f);
      const double hz = reedModel::HIGHEST_FREQUENCY;
      CHECK(std::fabs(CentsOff(Spectrum(out, hz), hz)) < 8.0);
    }
  }

  TEST_CASE("reed: it sounds with enough breath and not with less, within 150 ms (#1596)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const int note : {50, 60, 67, 74, 84}) {
        CAPTURE(sampleRate);
        CAPTURE(note);
        for (const float breath : {0.05f, 0.1f, 0.15f}) {
          CAPTURE(breath);
          CHECK(Peak(Tone(Midi(note), breath), 0.5, 0.4) < 1e-4f);
        }
        for (const float breath : {0.35f, 0.5f, 0.7f, 1.f}) {
          CAPTURE(breath);
          const std::vector<double> levels = Levels(Tone(Midi(note), breath), Midi(note));
          const double end = levels[900];
          CHECK(end > 0.01);
          // The first millisecond from which it is at half the level or more.
          std::size_t start = 0;
          for (std::size_t i = 0; i < 900; ++i)
            if (levels[i] < 0.5 * end) start = i + 1;
          CHECK(start < 150);
          CHECK(start > 2); // it starts, it does not jump
        }
      }
    }
  }

  TEST_CASE("reed: the odd partials are the strong ones in the low register (#1596)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const int note : {50, 53, 57, 60, 65}) {
        for (const float breath : {0.5f, 0.7f, 0.9f}) {
          CAPTURE(sampleRate);
          CAPTURE(note);
          CAPTURE(breath);
          const Spectrum spectrum(Tone(Midi(note), breath), Midi(note));
          CHECK(Decibels(spectrum.Partial(3) / spectrum.Partial(2)) > 15.0);
          CHECK(spectrum.Partial(1) > spectrum.Partial(2));
        }
      }
    }
  }

  TEST_CASE("reed: more breath is louder and brighter (#1596)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const int note : {50, 60, 70, 84}) {
        double level = 0.0;
        double centroid = 0.0;
        for (const float breath : {0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f, 0.9f, 1.f}) {
          CAPTURE(sampleRate);
          CAPTURE(note);
          CAPTURE(breath);
          const std::vector<float> out = Tone(Midi(note), breath);
          const double now = Levels(out, Midi(note))[900];
          const double middle = Spectrum(out, Midi(note)).Centroid();
          CHECK(now > level * 1.05);
          CHECK(middle > centroid * 1.01);
          level = now;
          centroid = middle;
        }
        CHECK(level > 0.1);
        CHECK(level < 0.3);
      }
    }
  }

  TEST_CASE("reed: there is nothing between the partials (#1596)") {
    for (const UInt sampleRate : {44100u, 48000u, 96000u}) {
      const ScopedSampleRate rate(sampleRate);
      for (const int note : {50, 60, 72, 79, 84}) {
        CAPTURE(sampleRate);
        CAPTURE(note);
        // The issue asks for 50 dB. What there is lies next to half the sample rate,
        // where the filter to the output rate lets a little through.
        const Spectrum spectrum(Tone(Midi(note), 0.7f), Midi(note));
        CHECK(spectrum.Between(1e6) < -55.0);
        CHECK(spectrum.Between(16000.0) < -80.0);
        // And at its brightest.
        const Spectrum bright(
            Tone(Midi(note), 1.f, [](reedModel& reed) { reed.bell(1.f).embouchure(1.f); }),
            Midi(note));
        CHECK(bright.Between(16000.0) < -55.0);
      }
    }
  }

  TEST_CASE("reed: when the breath stops so does the sound, without an offset (#1596)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const int note : {38, 50, 60, 84}) {
        for (const float breath : {0.3f, 0.7f, 1.f}) {
          CAPTURE(sampleRate);
          CAPTURE(note);
          CAPTURE(breath);
          reedModel reed;
          reed.frequency(Midi(note)).breath(breath);
          std::vector<float> out;
          Blow(reed, 1.0, out);
          CHECK_FALSE(reed.quiet());
          const float level = Peak(out, 0.9, 0.09);
          // No offset while it sounds: the mean over whole periods.
          const double period = sampleRate / static_cast<double>(Midi(note));
          const auto length =
              static_cast<std::size_t>(std::lround(period * std::floor(0.4 * Midi(note))));
          double sum = 0.0;
          for (std::size_t i = out.size() - length; i < out.size(); ++i)
            sum += out[i];
          CHECK(std::fabs(sum / static_cast<double>(length)) < 0.005 * level);

          reed.breath(0.f);
          std::vector<float> after;
          Blow(reed, 0.5, after);
          CHECK(Peak(reed()) < 1e-3f * level);
          CHECK(reed.quiet());
          CHECK(Peak(reed()) == 0.f);
          CHECK(Peak(after, 0.0, 0.005) > 0.1f * level); // it dies, it is not cut
        }
      }
    }
  }

  TEST_CASE("reed: a slur has no gap and is in tune (#1596)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      const std::pair<int, int> slurs[] = {{60, 62}, {60, 67}, {55, 79}, {74, 60}, {84, 52}};
      for (const std::pair<int, int>& slur : slurs) {
        const int from = slur.first;
        const int to = slur.second;
        CAPTURE(sampleRate);
        CAPTURE(from);
        CAPTURE(to);
        std::vector<float> out;
        reedModel reed;
        reed.frequency(Midi(from)).noise(0.f).breath(0.7f);
        Blow(reed, 0.5, out);
        reed.frequency(Midi(to));
        Blow(reed, 1.0, out);
        const std::vector<double> levels = Levels(out, Midi(std::min(from, to)));
        const double before = levels[450];
        const double after = levels[1400];
        for (std::size_t i = 450; i < 700; ++i) {
          CAPTURE(i);
          REQUIRE(levels[i] > 0.7 * std::min(before, after)); // -3 dB
          REQUIRE(levels[i] < 1.4 * std::max(before, after));
        }
        CHECK(std::fabs(CentsOff(Spectrum(out, Midi(to)), Midi(to))) < 6.0);
      }
    }
  }

  TEST_CASE("reed: the noise is in the breath, with and without a tone (#1596)") {
    const ScopedSampleRate rate(48000);
    const auto between = [](float noise, float breath) {
      const auto set = [noise](reedModel& reed) { reed.noise(noise); };
      return Spectrum(Tone(Midi(60), breath, set), Midi(60)).Between(16000.0);
    };
    CHECK(between(0.f, 0.7f) < -80.0);
    CHECK(between(0.2f, 0.7f) < between(1.f, 0.7f) - 20.0);
    CHECK(between(1.f, 0.7f) < -30.0);
    CHECK(
        CentsOff(Spectrum(Tone(Midi(60), 0.7f, [](reedModel& reed) { reed.noise(1.f); }), Midi(60)),
                 Midi(60)) == doctest::Approx(0.0).scale(1.0).epsilon(6.0));
    // Below the threshold only the breath is heard.
    const std::vector<float> air = Tone(Midi(60), 0.12f, [](reedModel& r) { r.noise(1.f); });
    CHECK(Peak(air, 0.5, 0.4) > 1e-3f);
    CHECK(Peak(air, 0.5, 0.4) < 0.05f);
  }

  TEST_CASE("reed: a stiff or an open reed needs more breath, and an open one is brighter "
            "(#1596)") {
    const ScopedSampleRate rate(48000);
    // The breath from which it sounds.
    const auto threshold = [](float stiffness, float embouchure) {
      int twentieths = 1;
      for (; twentieths < 20; ++twentieths) {
        const float breath = static_cast<float>(twentieths) / 20.f;
        const std::vector<float> out = Tone(Midi(60), breath, [&](reedModel& reed) {
          reed.stiffness(stiffness).embouchure(embouchure);
        });
        if (Peak(out, 0.8, 0.1) > 0.01f) break;
      }
      return static_cast<float>(twentieths) / 20.f;
    };
    CHECK(threshold(0.f, 0.5f) < threshold(0.5f, 0.5f));
    CHECK(threshold(0.5f, 0.5f) < threshold(1.f, 0.5f));
    CHECK(threshold(0.5f, 0.f) < threshold(0.5f, 0.5f));
    CHECK(threshold(0.5f, 0.5f) < threshold(0.5f, 1.f));
    CHECK(threshold(1.f, 1.f) < 0.6f);

    const auto brightness = [](const std::function<void(reedModel&)>& set) {
      return Spectrum(Tone(Midi(60), 0.7f, set), Midi(60)).Centroid();
    };
    const double middle = brightness(nullptr);
    CHECK(brightness([](reedModel& r) { r.embouchure(1.f); }) > 1.1 * middle);
    CHECK(brightness([](reedModel& r) { r.embouchure(0.f); }) < 0.9 * middle);
    CHECK(brightness([](reedModel& r) { r.stiffness(1.f); }) < 0.97 * middle); // 0.952
    CHECK(brightness([](reedModel& r) { r.bell(1.f); }) > 1.5 * middle);
    CHECK(brightness([](reedModel& r) { r.bell(0.f); }) < 0.7 * middle);
  }

  TEST_CASE("reed: the vibrato is as deep and as fast as asked (#1596)") {
    const ScopedSampleRate rate(48000);
    reedModel reed;
    reed.frequency(440.f).noise(0.f).breath(0.7f).vibratoDepth(50.f).vibratoRate(5.f);
    std::vector<float> out;
    Blow(reed, 2.0, out);
    // The pitch from the time of eight periods, by where the wave goes up through 0.
    std::vector<double> crossings;
    double low = 0.0; // without the high partials
    double lower = 0.0;
    for (std::size_t i = 0; i < out.size(); ++i) {
      const double before = lower;
      low += 0.03 * (out[i] - low);
      lower += 0.03 * (low - lower);
      if (before < 0.0 && lower >= 0.0)
        crossings.push_back(static_cast<double>(i) - lower / (lower - before));
    }
    std::vector<double> cents;
    std::vector<double> times;
    for (std::size_t i = 8; i < crossings.size(); ++i) {
      if (crossings[i] < 0.4 * 48000) continue;
      cents.push_back(1200.0 *
                      std::log2(8.0 * 48000.0 / (crossings[i] - crossings[i - 8]) / 440.0));
      times.push_back((crossings[i] + crossings[i - 8]) / 96000.0);
    }
    // Eight periods are 18 ms, in which a vibrato of 5 Hz is flattened by 1.4 %.
    CHECK(*std::max_element(cents.begin(), cents.end()) == doctest::Approx(50.0).epsilon(0.1));
    CHECK(*std::min_element(cents.begin(), cents.end()) == doctest::Approx(-50.0).epsilon(0.1));
    int turns = 0;
    for (std::size_t i = 1; i < cents.size(); ++i)
      if (cents[i - 1] < 0.0 && cents[i] >= 0.0) ++turns;
    CHECK(turns >= 7);
    CHECK(turns <= 8);
  }

  TEST_CASE("reed: random settings in each block keep it finite and bounded (#1596)") {
    std::mt19937 random(1596); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
    std::uniform_real_distribution<float> unit(0.f, 1.f);
    for (const UInt sampleRate : {8000u, 44100u, 48000u, 96000u, 384000u}) {
      const ScopedSampleRate rate(sampleRate);
      for (const int every : {1, 40}) { // blocks
        for (const bool signals : {false, true}) {
          CAPTURE(sampleRate);
          CAPTURE(every);
          CAPTURE(signals);
          reedModel reed;
          buffer in[4] = {buffer(N), buffer(N), buffer(N), buffer(N)};
          float peak = 0.f;
          bool finite = true;
          for (int block = 0; block < 6000; ++block) {
            if (block % every == 0) {
              reed.frequency(20.f * std::pow(200.f, unit(random))).breath(unit(random));
              reed.stiffness(unit(random)).embouchure(unit(random)).noise(unit(random));
              reed.bell(unit(random)).vibratoDepth(100.f * unit(random));
              reed.vibratoRate(12.f * unit(random));
            }
            if (signals) {
              for (buffer& b : in)
                for (unsigned int i = 0; i < N; ++i)
                  b.getPtr()[i] = 2.f * unit(random) - 0.5f;
              in[1] *= 2000.f;
            }
            buffer& out = signals ? reed(in[0], in[1], in[2], in[3]) : reed();
            finite = finite && Finite(out);
            peak = std::max(peak, Peak(out));
          }
          CHECK(finite);
          CHECK(peak < 2.f);
          CHECK(peak > 0.05f);
        }
      }
    }
    // Samples that are no numbers read as no breath.
    const ScopedSampleRate rate(48000);
    reedModel reed;
    buffer in(N);
    in = std::numeric_limits<float>::quiet_NaN();
    CHECK(Peak(reed(in)) == 0.f);
    CHECK(reed.quiet());
    in = std::numeric_limits<float>::infinity();
    in.getPtr()[5] = -std::numeric_limits<float>::infinity();
    for (int i = 0; i < 100; ++i) {
      buffer& out = reed(in);
      REQUIRE(Finite(out));
      REQUIRE(Peak(out) < 2.f);
    }
  }

  TEST_CASE("reed: a setting that changes while it sounds gives no click (#1596)") {
    struct Case {
      std::string name;
      std::function<void(reedModel&)> change;
    };
    const Case cases[] = {
        {"tone up", [](reedModel& r) { r.frequency(r.frequency() * 1.1225f); }},
        {"tone down", [](reedModel& r) { r.frequency(r.frequency() / 1.1225f); }},
        {"octave up", [](reedModel& r) { r.frequency(r.frequency() * 2.f); }},
        {"octave down", [](reedModel& r) { r.frequency(r.frequency() / 2.f); }},
        {"softer", [](reedModel& r) { r.breath(0.35f); }},
        {"louder", [](reedModel& r) { r.breath(1.f); }},
        {"stop", [](reedModel& r) { r.breath(0.f); }},
        {"soft reed", [](reedModel& r) { r.stiffness(0.f); }},
        {"stiff reed", [](reedModel& r) { r.stiffness(1.f); }},
        {"shut", [](reedModel& r) { r.embouchure(0.f); }},
        {"open", [](reedModel& r) { r.embouchure(1.f); }},
        {"dark", [](reedModel& r) { r.bell(0.f); }},
        {"bright", [](reedModel& r) { r.bell(1.f); }},
        {"vibrato", [](reedModel& r) { r.vibratoDepth(100.f).vibratoRate(12.f); }},
    };
    // A reed has an edge in each period, so compare with that: a change is not rougher
    // than the tone before or after it. An octave up may be up to twice as rough: while
    // the tube gets shorter the edges in it pass faster, for a period or so.
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const int note : {50, 62, 74}) {
        for (const Case& c : cases) {
          CAPTURE(sampleRate);
          CAPTURE(note);
          CAPTURE(c.name);
          reedModel reed;
          reed.frequency(Midi(note)).noise(0.f).breath(0.6f);
          std::vector<float> out;
          Blow(reed, 0.4, out);
          const std::size_t change = out.size();
          c.change(reed);
          Blow(reed, 0.4, out);
          const std::size_t second = sampleRate;
          const float before = Roughness(out, change - second / 10, change);
          const float after = Roughness(out, out.size() - second / 5, out.size());
          const float limit = c.name == "octave up" ? 2.f : 1.5f;
          CHECK(Roughness(out, change, change + second / 5) < limit * std::max(before, after));
        }
      }
    }
  }

  TEST_CASE("reed: the breath and the other settings follow signals (#1596)") {
    const ScopedSampleRate rate(48000);
    reedModel numbers;
    reedModel signal;
    reedModel signals;
    for (reedModel* reed : {&numbers, &signal, &signals})
      reed->noise(0.f);
    numbers.frequency(330.f).stiffness(0.3f).embouchure(0.7f).breath(0.6f);
    signal.frequency(330.f).stiffness(0.3f).embouchure(0.7f);
    buffer breath(N);
    buffer hz(N);
    buffer stiffness(N);
    buffer embouchure(N);
    breath = 0.6f;
    hz = 330.f;
    stiffness = 0.3f;
    embouchure = 0.7f;
    for (int block = 0; block < 100; ++block) {
      buffer& expected = numbers();
      REQUIRE(TestHelpers::buffersNearlyEqual(signal(breath), expected, 0.f));
      REQUIRE(TestHelpers::buffersNearlyEqual(signals(breath, hz, stiffness, embouchure), expected,
                                              0.f));
    }
    CHECK(Peak(numbers()) > 0.05f);
    CHECK(signals.breath() == 0.6f);
    CHECK(signals.frequency() == 330.f);
    CHECK(signals.stiffness() == 0.3f);
    CHECK(signals.embouchure() == 0.7f);

    // A breath that goes up and down within a block is heard: a flutter of 30 Hz.
    std::vector<float> out;
    for (int block = 0; block < 400; ++block) {
      for (unsigned int i = 0; i < N; ++i)
        breath.getPtr()[i] =
            static_cast<float>(0.55 + 0.35 * std::sin(2.0 * PI * 30.0 * (block * N + i) / 48000.0));
      buffer& result = signal(breath);
      out.insert(out.end(), result.getPtr(), result.getPtr() + N);
    }
    const std::vector<double> levels = Levels(out, 330.0);
    const auto range = std::minmax_element(levels.begin() + 500, levels.begin() + 900);
    CHECK(*range.second > 1.5 * *range.first);

    // Also at rest.
    signals.clear();
    breath = 0.f;
    hz = 500.f;
    signals(breath, hz, stiffness, embouchure);
    CHECK(signals.frequency() == 500.f);
    CHECK(signals.breath() == 0.f);
    CHECK(signals.quiet());
  }

  TEST_CASE("reed: settings are held to their range (#1596)") {
    reedModel reed;
    CHECK(reed.quiet());
    CHECK(reed.breath() == 0.f);
    reed.frequency(1e9f).breath(2.f).stiffness(-1.f).embouchure(3.f).noise(7.f).bell(-3.f);
    reed.vibratoDepth(1e4f).vibratoRate(-1.f);
    CHECK(reed.frequency() == reedModel::HIGHEST_FREQUENCY);
    CHECK(reed.breath() == 1.f);
    CHECK(reed.stiffness() == 0.f);
    CHECK(reed.embouchure() == 1.f);
    CHECK(reed.noise() == 1.f);
    CHECK(reed.bell() == 0.f);
    CHECK(reed.vibratoDepth() == reedModel::DEEPEST_VIBRATO);
    CHECK(reed.vibratoRate() == 0.f);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    reed.frequency(nan).breath(nan).stiffness(nan).embouchure(nan).noise(nan).bell(nan);
    reed.vibratoDepth(nan).vibratoRate(nan);
    CHECK(reed.frequency() == reedModel::HIGHEST_FREQUENCY);
    CHECK(reed.breath() == 1.f);
    CHECK(reed.embouchure() == 1.f);
    CHECK(reed.vibratoDepth() == reedModel::DEEPEST_VIBRATO);
    reed.frequency(-5.f).vibratoRate(1e9f);
    CHECK(reed.frequency() == reedModel::LOWEST_FREQUENCY);
    CHECK(reed.vibratoRate() == reedModel::FASTEST_VIBRATO);
  }

  TEST_CASE("reed: the size of the blocks makes little difference, and a new rate starts over "
            "(#1596)") {
    const ScopedSampleRate rate(48000);
    reedModel whole;
    reedModel pieces;
    for (reedModel* reed : {&whole, &pieces})
      reed->frequency(147.f).noise(0.f);
    whole.breath(0.7f);
    std::vector<float> a;
    std::vector<float> b;
    Blow(whole, 0.5, a);
    for (unsigned int size = 1; b.size() < a.size(); size = size % N + 7) {
      buffer in(std::min(size, N));
      in = 0.7f;
      buffer& out = pieces(in);
      REQUIRE(out.getLength() == in.getLength());
      b.insert(b.end(), out.getPtr(), out.getPtr() + out.getLength());
    }
    const double level = Levels(a, 147.0)[450];
    CHECK(Levels(b, 147.0)[450] == doctest::Approx(level).epsilon(0.01));

    YSE::SAMPLERATE = 44100;
    CHECK(Peak(whole()) < 0.2f * Peak(a, 0.4, 0.1)); // from silence, still blown
    std::vector<float> out;
    Blow(whole, 1.0, out);
    CHECK(std::fabs(CentsOff(Spectrum(out, 147.0), 147.0)) < 6.0);
    whole.clear();
    CHECK(whole.quiet());
  }

  TEST_CASE("reed: two of them do not make the same noise (#1596)") {
    const ScopedSampleRate rate(48000);
    reedModel a;
    reedModel b;
    a.breath(0.1f).noise(1.f);
    b.breath(0.1f).noise(1.f);
    for (int i = 0; i < 20; ++i) {
      a();
      b();
    }
    CHECK_FALSE(TestHelpers::buffersNearlyEqual(a(), b(), 1e-5f));
  }

  TEST_CASE("reed: processing allocates nothing (#1596)") {
    const ScopedSampleRate rate(48000);
    reedModel reed;
    buffer in(N);
    buffer hz(N);
    buffer half(N);
    in = 0.8f;
    hz = 180.f;
    half = 0.5f;
    const TestHelpers::ProbeScope probe;
    reed.frequency(60.f).breath(0.9f).stiffness(0.8f).embouchure(0.7f).noise(0.2f).bell(0.9f);
    reed.vibratoDepth(20.f).vibratoRate(6.f);
    for (int block = 0; block < 20; ++block) {
      reed();
      reed(in);
      reed(in, hz, half, half);
    }
    YSE::SAMPLERATE = 96000;
    reed();
    reed.clear();
    reed.breath(0.f);
    reed();
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("dsp")
