// Tests for YSE::DSP::analogFilter (YseEngine/dsp/filters/analogFilter.hpp, issue #1590):
// the response of each model and mode against that of the circuit, the pitch at which the
// low-pass modes sing, that it stays bounded whatever the settings do and dies away after,
// that a moving cutoff does not click, what oversampling takes away of the tones that are
// not in tune, and that only the constructors allocate. All of it is measured on the
// output, at 44.1 and 48 kHz.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <limits>
#include <random>
#include <vector>
#include "dsp/filters/analogFilter.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"

using TestHelpers::ScopedSampleRate;
using YSE::DSP::analogFilter;
using YSE::DSP::buffer;

namespace {
  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr UInt FACTORS[] = {1, 2, 4};

  struct kind {
    analogFilter::MODEL model;
    analogFilter::MODE mode;
  };
  constexpr kind ALL[] = {{analogFilter::TRANSISTOR_LADDER, analogFilter::LOWPASS_24},
                          {analogFilter::TRANSISTOR_LADDER, analogFilter::LOWPASS_12},
                          {analogFilter::TRANSISTOR_LADDER, analogFilter::BANDPASS},
                          {analogFilter::TRANSISTOR_LADDER, analogFilter::HIGHPASS},
                          {analogFilter::DIODE_LADDER, analogFilter::LOWPASS_24},
                          {analogFilter::SALLEN_KEY, analogFilter::LOWPASS_12},
                          {analogFilter::SALLEN_KEY, analogFilter::HIGHPASS},
                          {analogFilter::STATE_VARIABLE, analogFilter::LOWPASS_12},
                          {analogFilter::STATE_VARIABLE, analogFilter::BANDPASS},
                          {analogFilter::STATE_VARIABLE, analogFilter::HIGHPASS},
                          {analogFilter::STATE_VARIABLE, analogFilter::NOTCH}};

  bool IsLowpass(const kind& which) {
    return which.mode == analogFilter::LOWPASS_24 || which.mode == analogFilter::LOWPASS_12;
  }

  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }

  using testSignal = std::function<double(std::size_t)>;

  // `blocks` blocks of `x` through `filter`. `before` runs before each block.
  std::vector<float> Render(
      analogFilter& filter, const testSignal& x, std::size_t blocks,
      const std::function<void(std::size_t)>& before = [](std::size_t) {}) {
    std::vector<float> out;
    out.reserve(blocks * N);
    buffer in(N);
    for (std::size_t block = 0; block < blocks; ++block) {
      before(block);
      for (UInt i = 0; i < N; ++i)
        in.getPtr()[i] = static_cast<float>(x(block * N + i));
      buffer& y = filter(in);
      REQUIRE(y.getLength() == N);
      out.insert(out.end(), y.getPtr(), y.getPtr() + N);
    }
    return out;
  }

  testSignal Sine(double hz, double size) {
    const double rate = YSE::SAMPLERATE;
    return [=](std::size_t i) {
      return size * std::sin(2.0 * PI * std::fmod(hz * static_cast<double>(i) / rate, 1.0));
    };
  }

  testSignal Impulse(double size) {
    return [=](std::size_t i) { return i == 0 ? size : 0.0; };
  }

  double Peak(const std::vector<float>& x, std::size_t from = 0) {
    double most = 0.0;
    for (std::size_t i = from; i < x.size(); ++i)
      most = std::max(most, std::fabs(static_cast<double>(x[i])));
    return most;
  }

  bool Finite(const std::vector<float>& x) {
    return std::all_of(x.begin(), x.end(), [](float s) { return std::isfinite(s); });
  }

  // The sum of x[i] e^(-j 2 pi hz i / rate), from sample `from`.
  std::complex<double> At(const std::vector<float>& x, double hz, std::size_t from = 0) {
    return TestHelpers::toneSum(x.data() + from, x.size() - from, hz / YSE::SAMPLERATE);
  }

  // The amplitude of a tone in the last quarter of a second; `hz` is a multiple of 4.
  double Amplitude(const std::vector<float>& x, double hz) {
    const std::size_t length = YSE::SAMPLERATE / 4;
    REQUIRE(x.size() > length);
    return 2.0 * std::abs(At(x, hz, x.size() - length)) / static_cast<double>(length);
  }

  // What the circuit does to a small sine. `feedback` as in the class: at a resonance of 1
  // it is 3 % more than what makes the circuit oscillate, which is 4, 17, 2 and 2.
  double Circuit(const kind& which, double hz, double cutoff, double resonance) {
    const std::complex<double> s(0.0, hz / cutoff);
    const std::complex<double> one = 1.0 + s;
    if (which.model == analogFilter::TRANSISTOR_LADDER) {
      const std::complex<double> under = 4.12 * resonance + std::pow(one, 4);
      switch (which.mode) {
      case analogFilter::LOWPASS_12:
        return std::abs(one * one / under);
      case analogFilter::BANDPASS:
        return std::abs(4.0 * s * s / under);
      case analogFilter::HIGHPASS:
        return std::abs(s * s * s * s / under);
      default:
        return std::abs(1.0 / under);
      }
    }
    if (which.model == analogFilter::DIODE_LADDER) {
      // Zavalishin (5.29); it resonates at 1 / sqrt(2) of the frequency of its stages.
      const std::complex<double> stage = 1.0 + s / std::sqrt(2.0);
      return std::abs(1.0 /
                      (8.0 * std::pow(stage, 4) - 8.0 * stage * stage + 1.0 + 17.51 * resonance));
    }
    const std::complex<double> under = 1.0 + (2.0 - 2.06 * resonance) * s + s * s;
    switch (which.mode) {
    case analogFilter::BANDPASS:
      return std::abs(2.0 * s / under);
    case analogFilter::HIGHPASS:
      return std::abs(s * s / under);
    case analogFilter::NOTCH:
      return std::abs((1.0 + s * s) / under);
    default:
      return std::abs(1.0 / under);
    }
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("analogFilter: the models have the modes that are documented") {
    int count = 0;
    for (int model = 0; model < 4; ++model)
      for (int mode = 0; mode < 5; ++mode)
        if (analogFilter::Has(static_cast<analogFilter::MODEL>(model),
                              static_cast<analogFilter::MODE>(mode)))
          ++count;
    CHECK(count == 11);
    for (const kind& which : ALL) {
      CAPTURE(which.model);
      CAPTURE(which.mode);
      CHECK(analogFilter::Has(which.model, which.mode));
      analogFilter filter(which.model);
      filter.mode(which.mode);
      CHECK(filter.model() == which.model);
      CHECK(filter.mode() == which.mode);
    }
  }

  TEST_CASE("analogFilter: settings are held to their range") {
    analogFilter filter;
    CHECK(filter.model() == analogFilter::TRANSISTOR_LADDER);
    CHECK(filter.mode() == analogFilter::LOWPASS_24);
    CHECK(filter.cutoff() == 1000.f);
    CHECK(filter.resonance() == 0.f);
    CHECK(filter.drive() == 0.f);
    CHECK_FALSE(filter.makeup());
    CHECK(filter.oversampling() == analogFilter::DEFAULT_OVERSAMPLING);
    CHECK(filter.latency() == 27);

    CHECK(filter.cutoff(5.f).cutoff() == 20.f);
    CHECK(filter.cutoff(1e6f).cutoff() == 20000.f);
    CHECK(filter.resonance(-1.f).resonance() == 0.f);
    CHECK(filter.resonance(2.f).resonance() == 1.f);
    CHECK(filter.drive(-100.f).drive() == -24.f);
    CHECK(filter.drive(100.f).drive() == 48.f);
    CHECK(filter.makeup(true).makeup());
    for (const float odd :
         {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
      filter.cutoff(odd).resonance(odd).drive(odd);
      CHECK(filter.cutoff() == 20000.f);
      CHECK(filter.resonance() == 1.f);
      CHECK(filter.drive() == 48.f);
    }

    // A mode that the model does not have is ignored, and a model without the current mode
    // is a low-pass.
    filter.mode(analogFilter::NOTCH);
    CHECK(filter.mode() == analogFilter::LOWPASS_24);
    filter.model(analogFilter::STATE_VARIABLE);
    CHECK(filter.mode() == analogFilter::LOWPASS_12);
    filter.mode(analogFilter::HIGHPASS).model(analogFilter::SALLEN_KEY);
    CHECK(filter.mode() == analogFilter::HIGHPASS);
    filter.model(analogFilter::DIODE_LADDER);
    CHECK(filter.mode() == analogFilter::LOWPASS_24);

    CHECK(filter.oversampling(0).oversampling() == 1);
    CHECK(filter.latency() == 0);
    CHECK(filter.oversampling(3).oversampling() == 2);
    CHECK(filter.oversampling(100).oversampling() == 4);
    CHECK(filter.latency() == 31);
  }

  TEST_CASE("analogFilter: a small signal gets the response of the circuit") {
    // Up to 10 kHz, as far as the circuit lets 1/10000 through. The notch is left out where
    // it is deeper than 25 dB: a cent beside it is a lot of dB there.
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const kind& which : ALL)
        for (const double cutoff : {100.0, 1000.0, 8000.0})
          for (const double resonance : {0.1, 0.9}) {
            CAPTURE(rate);
            CAPTURE(which.model);
            CAPTURE(which.mode);
            CAPTURE(cutoff);
            CAPTURE(resonance);
            analogFilter filter(which.model);
            filter.mode(which.mode)
                .cutoff(static_cast<float>(cutoff))
                .resonance(static_cast<float>(resonance));
            // Long enough for a low one to die away.
            const std::size_t blocks = cutoff < 500.0 ? 256 : 64;
            const std::vector<float> y = Render(filter, Impulse(1e-3), blocks);
            const double least = which.mode == analogFilter::NOTCH ? -25.0 : -80.0;
            double worst = 0.0;
            for (int i = 0; i <= 30; ++i) {
              const double hz = 30.0 * std::pow(10000.0 / 30.0, i / 30.0);
              const double expected = Decibels(Circuit(which, hz, cutoff, resonance));
              if (expected < least) continue;
              worst = std::max(worst, std::fabs(Decibels(std::abs(At(y, hz)) * 1e3) - expected));
            }
            CHECK(worst < 1.0);
          }
    }
  }

  TEST_CASE("analogFilter: at a resonance of 1 a low-pass sings at the cutoff") {
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const kind& which : ALL) {
        if (!IsLowpass(which)) continue;
        for (const double cutoff : {50.0, 200.0, 1000.0, 3000.0, 8000.0}) {
          CAPTURE(rate);
          CAPTURE(which.model);
          CAPTURE(which.mode);
          CAPTURE(cutoff);
          analogFilter filter(which.model);
          filter.mode(which.mode).cutoff(static_cast<float>(cutoff)).resonance(1.f);
          // It gets there in a number of periods.
          const double seconds = std::max(cutoff < 100.0 ? 6.0 : 400.0 / cutoff, 0.2);
          const auto blocks = static_cast<std::size_t>(seconds * rate / N);
          const std::vector<float> y = Render(filter, Impulse(1.0), blocks);

          const std::size_t third = y.size() / 3;
          double first = 0.0;
          double last = 0.0;
          int periods = -1;
          for (std::size_t i = 2 * third; i < y.size(); ++i)
            if (y[i - 1] < 0.f && y[i] >= 0.f) {
              last = static_cast<double>(i) -
                     static_cast<double>(y[i]) / (static_cast<double>(y[i]) - y[i - 1]);
              if (++periods == 0) first = last;
            }
          REQUIRE(periods > 10);
          const double cents = 1200.0 * std::log2(periods * rate / (last - first) / cutoff);
          CHECK(std::fabs(cents) < 13.0);

          const double before =
              Peak(std::vector<float>(y.begin() + static_cast<std::ptrdiff_t>(third),
                                      y.begin() + static_cast<std::ptrdiff_t>(2 * third)));
          const double after = Peak(y, 2 * third);
          CHECK(after > 0.05);
          CHECK(after < 0.5);
          CHECK(std::fabs(Decibels(after / before)) < 0.1);
        }
      }
    }
  }

  TEST_CASE("analogFilter: just below the top of the resonance it dies away") {
    const ScopedSampleRate scoped(48000);
    for (const kind& which : ALL) {
      CAPTURE(which.model);
      CAPTURE(which.mode);
      analogFilter filter(which.model);
      filter.mode(which.mode).cutoff(1000.f).resonance(0.95f);
      const std::vector<float> y = Render(filter, Impulse(1.0), 400);
      CHECK(Peak(y) > 0.003);
      CHECK(Peak(y, y.size() - N) < 1e-6);
    }
  }

  TEST_CASE("analogFilter: loud noise with settings that jump about stays bounded") {
    std::mt19937 random(1590); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
    std::uniform_real_distribution<float> spread(0.f, 1.f);
    const UInt rate = TestHelpers::rateOfRun();
    const ScopedSampleRate scoped(rate);
    for (const UInt factor : FACTORS)
      for (const kind& which : ALL) {
        CAPTURE(rate);
        CAPTURE(factor);
        CAPTURE(which.model);
        CAPTURE(which.mode);
        analogFilter filter(which.model);
        filter.mode(which.mode).oversampling(factor);
        const auto noise = [&](std::size_t) { return 200.0 * spread(random) - 100.0; };
        const auto jump = [&](std::size_t block) {
          const float at = block % 7 == 0 ? static_cast<float>(block % 2) : spread(random);
          filter.cutoff(20.f * std::pow(1000.f, at));
          filter.resonance(block % 3 == 0 ? 1.f : spread(random));
          filter.drive(-24.f + 72.f * spread(random));
        };
        // As many steps of the circuit at each factor. Without oversampling it gets the
        // loudest.
        const std::vector<float> y = Render(filter, noise, 1500 / factor, jump);
        CHECK(Finite(y));
        CHECK(Peak(y) < (factor == 1 ? 20.0 : 8.0));

        filter.cutoff(1000.f).resonance(0.5f);
        const std::vector<float> rest =
            Render(filter, [](std::size_t) { return 0.0; }, rate / 4 / N);
        CHECK(Peak(rest, rest.size() - N) < 1e-6);
      }
  }

  TEST_CASE("analogFilter: a number moves in a straight line, like that line as a signal") {
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const kind& which : ALL) {
        CAPTURE(which.model);
        CAPTURE(which.mode);
        analogFilter byNumber(which.model);
        byNumber.mode(which.mode).cutoff(200.f).resonance(0.2f).drive(0.f);
        analogFilter bySignal(byNumber);
        buffer cutoff(N);
        buffer resonance(N);
        buffer drive(N);
        buffer in(N);
        const testSignal x = Sine(330.0, 0.5);
        std::size_t at = 0;
        double difference = 0.0;
        double size = 0.0;
        const auto block = [&] {
          for (UInt i = 0; i < N; ++i)
            in.getPtr()[i] = static_cast<float>(x(at++));
          buffer& expected = bySignal(in, &cutoff, &resonance, &drive);
          buffer& y = byNumber(in);
          for (UInt i = 0; i < N; ++i) {
            difference = std::max(
                difference, static_cast<double>(std::fabs(expected.getPtr()[i] - y.getPtr()[i])));
            size = std::max(size, static_cast<double>(std::fabs(y.getPtr()[i])));
          }
        };
        cutoff = 200.f;
        resonance = 0.2f;
        drive = 0.f;
        block();
        // The drive is a line in amplitude, not in dB.
        byNumber.cutoff(3000.f).resonance(0.8f).drive(12.f);
        for (UInt i = 0; i < N; ++i) {
          const float part = static_cast<float>(i + 1) / N;
          cutoff.getPtr()[i] = 200.f + 2800.f * part;
          resonance.getPtr()[i] = 0.2f + 0.6f * part;
          drive.getPtr()[i] = 20.f * std::log10(1.f + (std::pow(10.f, 0.6f) - 1.f) * part);
        }
        block();
        cutoff = 3000.f;
        resonance = 0.8f;
        drive = 12.f;
        for (int i = 0; i < 20; ++i)
          block();
        CHECK(size > 0.05);
        CHECK(difference < 1e-3 * size);
      }
    }
  }

  TEST_CASE("analogFilter: a fast sweep set once a block jumps no more than one per sample") {
    // Five octaves up and down four times in a second.
    const auto hertz = [](double seconds) {
      return 300.0 * std::pow(2.0, 2.5 + 2.5 * std::sin(2.0 * PI * 4.0 * seconds));
    };
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const kind& which : ALL) {
        CAPTURE(rate);
        CAPTURE(which.model);
        CAPTURE(which.mode);
        analogFilter byBlock(which.model);
        byBlock.mode(which.mode).resonance(0.8f).cutoff(static_cast<float>(hertz(0.0)));
        analogFilter bySample(byBlock);
        const testSignal x = Sine(220.0, 0.5);
        buffer in(N);
        buffer cutoff(N);
        // The largest second difference: a corner or a jump shows in it, a sine hardly.
        double jumps[2] = {0.0, 0.0};
        double now[2][3] = {};
        for (std::size_t block = 0; block < rate / N; ++block) {
          for (UInt i = 0; i < N; ++i) {
            const std::size_t at = block * N + i;
            in.getPtr()[i] = static_cast<float>(x(at));
            cutoff.getPtr()[i] = static_cast<float>(hertz(static_cast<double>(at + 1) / rate));
          }
          byBlock.cutoff(cutoff.getPtr()[N - 1]);
          buffer* const y[2] = {&byBlock(in), &bySample(in, &cutoff)};
          for (int which2 = 0; which2 < 2; ++which2)
            for (UInt i = 0; i < N; ++i) {
              double* const z = now[which2];
              z[0] = z[1];
              z[1] = z[2];
              z[2] = y[which2]->getPtr()[i];
              if (block > 1)
                jumps[which2] = std::max(jumps[which2], std::fabs(z[0] - 2.0 * z[1] + z[2]));
            }
        }
        CHECK(jumps[1] > 0.0);
        CHECK(jumps[0] < 1.05 * jumps[1]);
      }
    }
  }

  TEST_CASE("analogFilter: oversampling takes away most of what is not in tune") {
    // A sine of about 5 kHz at 24 dB of drive with the filter open: a low-pass at the top
    // and the others at the bottom of the range. The partials that fold back are compared
    // with the sine. This does not hold for a low-pass far below the sine, see
    // analogFilter::oversampling().
    constexpr double HZ = 5004.0;
    for (const UInt rate : RATES) {
      const ScopedSampleRate scoped(rate);
      for (const kind& which : ALL) {
        if (which.mode == analogFilter::BANDPASS) continue; // never open
        CAPTURE(rate);
        CAPTURE(which.model);
        CAPTURE(which.mode);
        double strongest[3] = {};
        for (int at = 0; at < 3; ++at) {
          analogFilter filter(which.model);
          filter.mode(which.mode).oversampling(FACTORS[at]).drive(24.f);
          filter.cutoff(IsLowpass(which) ? 20000.f : 20.f);
          const std::vector<float> y = Render(filter, Sine(HZ, 1.0), rate / 2 / N);
          double most = 0.0;
          for (int partial = 2; partial < 120; ++partial) {
            double hz = std::fmod(partial * HZ, static_cast<double>(rate));
            hz = std::min(hz, rate - hz);
            // Those below half the sample rate, and what lands on them or on 0, are in tune.
            const double beside = std::fmod(hz, HZ);
            if (hz == partial * HZ || hz < 20.0 || hz > 20000.0 ||
                std::min(beside, HZ - beside) < 8.0)
              continue;
            most = std::max(most, Amplitude(y, hz));
          }
          strongest[at] = Decibels(most / Amplitude(y, HZ));
        }
        CAPTURE(strongest[0]);
        CAPTURE(strongest[1]);
        CAPTURE(strongest[2]);
        CHECK(analogFilter::DEFAULT_OVERSAMPLING == FACTORS[1]);
        CHECK(strongest[0] - strongest[1] >= 15.0);
        CHECK(strongest[1] < -40.0);
        CHECK(strongest[2] < strongest[1]);
      }
    }
  }

  TEST_CASE("analogFilter: drive makes it warmer, then brighter, and not much louder") {
    const ScopedSampleRate scoped(48000);
    const auto third = [](double size, float drive) {
      analogFilter filter(analogFilter::SALLEN_KEY);
      filter.cutoff(20000.f).drive(drive);
      const std::vector<float> y = Render(filter, Sine(400.0, size), 200);
      CHECK(Peak(y) < 1.6);
      return Decibels(Amplitude(y, 1200.0) / Amplitude(y, 400.0));
    };
    CHECK(third(0.3, 0.f) < -45.0);
    CHECK(third(1.0, 0.f) > -40.0);
    CHECK(third(1.0, 0.f) < -20.0);
    CHECK(third(1.0, 24.f) > -12.0);
    CHECK(third(1.0, -24.f) < -60.0);
  }

  TEST_CASE("analogFilter: makeup brings back the level that a ladder loses") {
    const ScopedSampleRate scoped(48000);
    for (const kind& which : ALL) {
      if (!IsLowpass(which)) continue;
      CAPTURE(which.model);
      CAPTURE(which.mode);
      const auto level = [&](float resonance, bool makeup) {
        analogFilter filter(which.model);
        filter.mode(which.mode).cutoff(16000.f).resonance(resonance).makeup(makeup);
        return Decibels(Amplitude(Render(filter, Sine(60.0, 0.01), 200), 60.0) / 0.01);
      };
      double loss = 0.0;
      if (which.model == analogFilter::TRANSISTOR_LADDER) loss = Decibels(1.0 + 0.8 * 4.12);
      if (which.model == analogFilter::DIODE_LADDER) loss = Decibels(1.0 + 0.8 * 17.51);
      CHECK(std::fabs(level(0.f, false)) < 0.05);
      CHECK(std::fabs(level(0.8f, false) + loss) < 0.05);
      CHECK(std::fabs(level(0.f, true)) < 0.05);
      CHECK(std::fabs(level(0.8f, true)) < 0.05);
    }
  }

  TEST_CASE("analogFilter: the length of the blocks makes no difference") {
    const ScopedSampleRate scoped(44100);
    for (const UInt factor : FACTORS)
      for (const kind& which : ALL) {
        CAPTURE(factor);
        CAPTURE(which.model);
        CAPTURE(which.mode);
        analogFilter whole(which.model);
        whole.mode(which.mode).oversampling(factor).cutoff(900.f).resonance(0.9f).drive(12.f);
        analogFilter cut(whole);
        const std::vector<float> expected = Render(whole, Sine(150.0, 0.7), 6);
        const testSignal x = Sine(150.0, 0.7);
        std::vector<float> y;
        for (const UInt length : {1U, 127U, 60U, 3U, 128U, 128U, 65U, 128U, 128U}) {
          buffer in(length);
          for (UInt i = 0; i < length; ++i)
            in.getPtr()[i] = static_cast<float>(x(y.size() + i));
          buffer& out = cut(in);
          REQUIRE(out.getLength() == length);
          y.insert(y.end(), out.getPtr(), out.getPtr() + length);
        }
        REQUIRE(y.size() == expected.size());
        CHECK(y == expected);
      }
  }

  TEST_CASE("analogFilter: a new model, mode or factor and clear() forget the signal") {
    const ScopedSampleRate scoped(48000);
    const std::function<void(analogFilter&)> changes[] = {
        [](analogFilter& f) { f.clear(); },
        [](analogFilter& f) { f.model(analogFilter::STATE_VARIABLE); },
        [](analogFilter& f) { f.mode(analogFilter::BANDPASS); },
        [](analogFilter& f) { f.oversampling(4); },
    };
    for (const auto& change : changes) {
      analogFilter used;
      used.cutoff(500.f).resonance(0.9f);
      Render(used, Sine(300.0, 1.0), 4);
      // This one would move there, but after a change it begins there.
      used.cutoff(700.f).drive(6.f);
      change(used);
      const analogFilter& settings = used;
      analogFilter other(settings);
      CHECK(Render(used, Sine(200.0, 0.5), 4) == Render(other, Sine(200.0, 0.5), 4));
    }

    // The same value again is not a change.
    analogFilter used;
    used.resonance(0.9f);
    Render(used, Sine(300.0, 1.0), 4);
    used.model(analogFilter::TRANSISTOR_LADDER)
        .mode(analogFilter::LOWPASS_24)
        .mode(analogFilter::NOTCH)
        .oversampling(2);
    CHECK(Peak(Render(used, [](std::size_t) { return 0.0; }, 1)) > 0.01);
  }

  TEST_CASE("analogFilter: a copy has the settings and not the signal") {
    const ScopedSampleRate scoped(48000);
    analogFilter original(analogFilter::STATE_VARIABLE);
    original.mode(analogFilter::HIGHPASS).cutoff(321.f).resonance(0.4f).drive(7.f);
    original.makeup(true).oversampling(4);
    Render(original, Sine(300.0, 1.0), 4);
    analogFilter copy(original);
    CHECK(copy.model() == analogFilter::STATE_VARIABLE);
    CHECK(copy.mode() == analogFilter::HIGHPASS);
    CHECK(copy.cutoff() == 321.f);
    CHECK(copy.resonance() == 0.4f);
    CHECK(copy.drive() == 7.f);
    CHECK(copy.makeup());
    CHECK(copy.oversampling() == 4);
    CHECK(Peak(Render(copy, [](std::size_t) { return 0.0; }, 2)) == 0.0);
  }

  TEST_CASE("analogFilter: a sample or a setting that is not a number does no harm") {
    const ScopedSampleRate scoped(48000);
    const float odd[] = {
        std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::max()};
    for (const kind& which : ALL) {
      CAPTURE(which.model);
      CAPTURE(which.mode);
      analogFilter filter(which.model);
      filter.mode(which.mode).resonance(0.5f);
      buffer in(N);
      buffer setting(N);
      bool finite = true;
      double last = 0.0;
      for (int block = 0; block < 60; ++block) {
        in = 0.f;
        setting = 1000.f;
        if (block < 10)
          for (UInt i = 0; i < N; i += 5) {
            in.getPtr()[i] = odd[(i / 5) % 4];
            setting.getPtr()[i] = odd[(i / 5 + 1) % 4];
          }
        buffer& y = block < 10 ? filter(in, &setting, &setting, &setting) : filter(in);
        last = 0.0;
        for (UInt i = 0; i < N; ++i) {
          finite = finite && std::isfinite(y.getPtr()[i]);
          last = std::max(last, static_cast<double>(std::fabs(y.getPtr()[i])));
        }
      }
      CHECK(finite);
      CHECK(last < 1e-6);
    }
  }

  TEST_CASE("analogFilter: the shortest signal decides the length, and the input is kept") {
    analogFilter filter;
    buffer in(N);
    in = 0.25f;
    buffer few(10);
    few = 500.f;
    CHECK(filter(in, &few).getLength() == 10);
    CHECK(filter(in, nullptr, nullptr, &few).getLength() == 10);
    CHECK(filter(in).getLength() == N);
    buffer longer(3 * N);
    longer = 0.f;
    CHECK(filter(longer).getLength() == N);
    for (UInt i = 0; i < N; ++i)
      REQUIRE(in.getPtr()[i] == 0.25f);
  }

  TEST_CASE("analogFilter: only the constructors allocate") {
    analogFilter original;
    buffer whole(N);
    buffer part(3);
    buffer cutoff(N);
    whole = 0.5f;
    part = 0.5f;
    cutoff = 800.f;
    // The copy is made while a short block is in it.
    original(part);
    analogFilter copy(original);
    int allocations = 0;
    float sum = 0.f;
    {
      const TestHelpers::ProbeScope probe;
      for (analogFilter* filter : {&original, &copy})
        for (const kind& which : ALL)
          for (const UInt factor : FACTORS) {
            filter->model(which.model).mode(which.mode).oversampling(factor);
            filter->cutoff(300.f).resonance(0.7f).drive(12.f).makeup(true);
            sum += (*filter)(part).getPtr()[0];
            filter->cutoff(900.f);
            sum += (*filter)(whole).getPtr()[0];
            sum += (*filter)(whole, &cutoff).getPtr()[0];
            filter->clear();
          }
      allocations = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocations == 0);
    CHECK(std::isfinite(sum));
  }

} // TEST_SUITE("dsp")
