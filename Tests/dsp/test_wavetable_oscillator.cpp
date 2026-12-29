// Tests for YSE::DSP::wavetableOscillator (YseEngine/dsp/generators/wavetableOscillator.hpp,
// issue #1597): the partials of a saw and what is out of tune, a sweep, the position, each
// warp at 0 and at 1, the phase input, another set while it plays, settings, input that is
// not a number, and that the audio thread allocates and frees nothing.

#include <doctest/doctest.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <thread>
#include <vector>
#include "dsp/generators/wavetableOscillator.hpp"
#include "dsp/generators/wavetableSet.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"

using TestHelpers::ScopedSampleRate;
using YSE::DSP::buffer;
using YSE::DSP::wavetableOscillator;
using YSE::DSP::wavetableSet;

namespace {
  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr wavetableOscillator::WARP WARPS[] = {
      wavetableOscillator::BEND, wavetableOscillator::SYNC, wavetableOscillator::MIRROR,
      wavetableOscillator::PHASE};

  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }

  // A set of frames that are each a sum of sines, given as the amplitudes of the partials.
  wavetableSet::pointer Sines(const std::vector<std::vector<double>>& frames) {
    std::vector<float> samples;
    for (const std::vector<double>& partials : frames)
      for (int i = 0; i < 2048; ++i) {
        double sum = 0.0;
        for (std::size_t k = 0; k < partials.size(); ++k)
          sum += partials[k] * std::sin(2.0 * PI * static_cast<double>(k + 1) * i / 2048.0);
        samples.push_back(static_cast<float>(sum));
      }
    return wavetableSet::create(samples.data(), samples.size(), 2048);
  }

  // As a file has it: a ramp, with everything that 2048 samples can hold.
  wavetableSet::pointer Saw() {
    std::vector<float> ramp(2048);
    for (std::size_t i = 0; i < ramp.size(); ++i)
      ramp[i] = 1.f - static_cast<float>(2 * i + 1) / 2048.f;
    return wavetableSet::create(ramp.data(), ramp.size());
  }

  using testSignal = std::function<double(std::size_t)>;

  struct Signals {
    testSignal frequency;
    testSignal position;
    testSignal amount;
    testSignal phase;
  };

  // At least `samples` samples, in blocks of `block`. The signals count on from `start`.
  std::vector<float> Render(wavetableOscillator& osc, std::size_t samples,
                            const Signals& signals = {}, UInt block = N, std::size_t start = 0) {
    std::vector<float> out;
    const testSignal* const from[4] = {&signals.frequency, &signals.position, &signals.amount,
                                       &signals.phase};
    std::vector<buffer> held(4, buffer(block));
    while (out.size() < samples) {
      buffer* to[4] = {};
      for (std::size_t s = 0; s < 4; ++s) {
        if (!*from[s]) continue;
        to[s] = &held[s];
        for (UInt i = 0; i < block; ++i)
          held[s].getPtr()[i] = static_cast<float>((*from[s])(start + out.size() + i));
      }
      buffer& y = osc(block, to[0], to[1], to[2], to[3]);
      REQUIRE(y.getLength() == block);
      out.insert(out.end(), y.getPtr(), y.getPtr() + block);
    }
    return out;
  }

  constexpr std::size_t SIZE = 65536;

  // The frequency of an odd bin nearest to `hertz`. What is above half the sample rate then
  // folds to bins that are no multiple of it.
  int OddBin(double hertz) {
    const double bin = hertz * static_cast<double>(SIZE) / static_cast<double>(YSE::SAMPLERATE);
    return 2 * static_cast<int>(bin / 2.0) + 1;
  }
  float BinFrequency(int bin) {
    return static_cast<float>(static_cast<double>(bin) * static_cast<double>(YSE::SAMPLERATE) /
                              static_cast<double>(SIZE));
  }

  // The amplitude of each bin at the end of x.
  std::vector<double> Bins(const std::vector<float>& x) {
    REQUIRE(x.size() >= SIZE);
    std::vector<double> bins = TestHelpers::spectrum(x.data() + x.size() - SIZE, SIZE);
    for (double& bin : bins)
      bin *= 2.0 / static_cast<double>(SIZE);
    return bins;
  }

  // The strongest bin that is not a multiple of `bin`, under the strongest that is, in dB.
  double OutOfTune(const std::vector<double>& bins, int bin) {
    double in = 0.0;
    double out = 0.0;
    for (std::size_t i = 1; i < bins.size(); ++i) {
      double& most = i % static_cast<std::size_t>(bin) == 0 ? in : out;
      most = std::max(most, bins[i]);
    }
    CHECK(in > 0.01);
    return Decibels(out / in);
  }

  // The largest step from one sample to the next, in the samples from `from` up to `to`.
  double Step(const std::vector<float>& x, std::size_t from, std::size_t to) {
    double most = 0.0;
    for (std::size_t i = std::max<std::size_t>(from, 1); i < std::min(to, x.size()); ++i)
      most = std::max(most, std::fabs(static_cast<double>(x[i]) - x[i - 1]));
    return most;
  }

  bool Finite(const std::vector<float>& x) {
    return std::all_of(x.begin(), x.end(), [](float s) { return std::isfinite(s); });
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("wavetableOscillator: a saw from 30 Hz to 8 kHz is in tune, and its partials below "
            "10 kHz are those of a saw (#1597)") {
    const wavetableSet::pointer sets[] = {Saw(), wavetableSet::builtIn(wavetableSet::SINE_TO_SAW)};
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const wavetableSet::pointer& set : sets)
        for (const double hertz : {30.0,   41.0,   43.0,   60.0,   85.0,   99.0,   175.0,  260.0,
                                   345.0,  440.0,  700.0,  1000.0, 1300.0, 1375.0, 2000.0, 2600.0,
                                   2757.0, 3300.0, 4500.0, 5400.0, 6000.0, 8000.0}) {
          CAPTURE(sampleRate);
          CAPTURE(hertz);
          const int bin = OddBin(hertz);
          wavetableOscillator osc(set);
          osc.frequency(BinFrequency(bin)).position(1.f);
          const std::vector<double> bins = Bins(Render(osc, SIZE));
          CHECK(OutOfTune(bins, bin) < -60.0);
          const double first = bins[static_cast<std::size_t>(bin)];
          CHECK(first > 0.4);
          for (int n = 2; n * BinFrequency(bin) < 10000.0; ++n) {
            CAPTURE(n);
            CHECK(std::fabs(Decibels(bins[static_cast<std::size_t>(n * bin)] * n / first)) < 1.0);
          }
        }
    }
  }

  TEST_CASE("wavetableOscillator: a slow sweep over five octaves has no jump in level (#1597)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      CAPTURE(sampleRate);
      wavetableOscillator osc(Saw());
      Signals sweep;
      const double samples = 10.0 * sampleRate;
      sweep.frequency = [&](std::size_t i) {
        return 110.0 * std::exp2(5.0 * static_cast<double>(i) / samples);
      };
      const std::vector<float> y = Render(osc, 10 * sampleRate, sweep);
      // The level around a moment, every 10 ms.
      const std::size_t window = sampleRate / 10;
      double before = 0.0;
      double worst = 0.0;
      for (std::size_t at = 0; at + window < y.size(); at += sampleRate / 100) {
        double power = 0.0;
        for (std::size_t i = 0; i < window; ++i) {
          const double part = static_cast<double>(i) / static_cast<double>(window);
          power += static_cast<double>(y[at + i]) * y[at + i] * (1.0 - std::cos(2.0 * PI * part));
        }
        const double level = 0.5 * Decibels(power);
        if (at > 0) worst = std::max(worst, std::fabs(level - before));
        before = level;
      }
      CHECK(worst < 0.1);
      // Nor in the wave: no step is larger than that of the bright frames.
      CHECK(Step(y, 0, y.size()) < 2.1);
    }
  }

  TEST_CASE("wavetableOscillator: position 0, 0.5 and 1 are the first, the middle and the last "
            "frame, and between two it mixes them (#1597)") {
    const ScopedSampleRate rate(48000);
    const wavetableSet::pointer set = Sines({{0.8}, {0.0, 0.8}, {0.0, 0.0, 0.8}});
    const int bin = OddBin(500.0);
    const auto levels = [&](float position, bool asSignal) {
      wavetableOscillator osc(set);
      osc.frequency(BinFrequency(bin));
      Signals signals;
      if (asSignal)
        signals.position = [position](std::size_t) { return position; };
      else
        osc.position(position);
      const std::vector<double> bins = Bins(Render(osc, SIZE, signals));
      const auto first = static_cast<std::size_t>(bin);
      return std::vector<double>{bins[first], bins[2 * first], bins[3 * first]};
    };
    struct {
      float position;
      double expected[3];
    } const cases[] = {
        {0.f, {1.0, 0.0, 0.0}},   {0.5f, {0.0, 1.0, 0.0}}, {1.f, {0.0, 0.0, 1.0}},
        {0.25f, {0.5, 0.5, 0.0}}, {0.9f, {0.0, 0.2, 0.8}}, {-3.f, {1.0, 0.0, 0.0}},
        {40.f, {0.0, 0.0, 1.0}},
    };
    for (const auto& c : cases)
      for (const bool asSignal : {false, true}) {
        CAPTURE(c.position);
        CAPTURE(asSignal);
        const std::vector<double> found = levels(c.position, asSignal);
        for (std::size_t k = 0; k < 3; ++k)
          CHECK(found[k] == doctest::Approx(c.expected[k]).epsilon(0.001).scale(1.0));
      }
  }

  TEST_CASE("wavetableOscillator: a jump in position or amount does not click (#1597)") {
    const ScopedSampleRate rate(48000);
    // The second frame is the first upside down, so without smoothing a jump is one of 2.
    const wavetableSet::pointer set = Sines({{1.0}, {-1.0}});
    const double usual = 2.0 * PI * 100.0 / 48000.0; // the steepest step of the sine
    for (const bool asSignal : {false, true}) {
      CAPTURE(asSignal);
      wavetableOscillator osc(set);
      osc.frequency(100.f);
      Signals signals;
      if (asSignal) signals.position = [](std::size_t i) { return i < 1000 ? 0.0 : 1.0; };
      std::vector<float> y = Render(osc, 960, asSignal ? signals : Signals());
      osc.position(1.f);
      const std::vector<float> after =
          Render(osc, 4800, asSignal ? signals : Signals(), N, y.size());
      y.insert(y.end(), after.begin(), after.end());
      CHECK(Step(y, 0, y.size()) < usual + 2.0 / 128.0 + 1e-3);
      // And it gets there: upside down at the end.
      wavetableOscillator plain(set);
      plain.frequency(100.f);
      const std::vector<float> first = Render(plain, y.size());
      for (std::size_t i = y.size() - 100; i < y.size(); ++i)
        CHECK(y[i] == doctest::Approx(-first[i]).epsilon(1e-4).scale(1.0));
    }
    for (const wavetableOscillator::WARP warp : WARPS) {
      CAPTURE(warp);
      wavetableOscillator osc(set);
      osc.frequency(100.f).warp(warp).phase(0.4f);
      std::vector<float> y = Render(osc, 960);
      osc.amount(1.f);
      const std::vector<float> after = Render(osc, 4800);
      y.insert(y.end(), after.begin(), after.end());
      // No steeper than the fastest warp of the sine, 8 times, and the way there.
      CHECK(Step(y, 0, y.size()) < 8.0 * usual + 2.0 * PI * 8.0 / 128.0);
      CHECK(Step(y, 0, y.size()) < 0.4);
    }
  }

  TEST_CASE("wavetableOscillator: a warp with an amount of 0 is the oscillator without it, bit "
            "for bit (#1597)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      for (const wavetableOscillator::WARP warp : WARPS)
        for (const float hertz : {55.f, 987.f, -300.f}) {
          CAPTURE(sampleRate);
          CAPTURE(warp);
          CAPTURE(hertz);
          const wavetableSet::pointer set = wavetableSet::builtIn(wavetableSet::SINE_TO_SAW);
          wavetableOscillator plain(set);
          plain.frequency(hertz).position(0.7f);
          wavetableOscillator warped(set);
          warped.frequency(hertz).position(0.7f).warp(warp).amount(0.f);
          Signals signals;
          // Its amount of 0 silences this one.
          if (warp == wavetableOscillator::PHASE)
            signals.phase = [](std::size_t i) { return std::sin(static_cast<double>(i) * 0.05); };
          CHECK(Render(plain, 5000) == Render(warped, 5000, signals));
        }
    }
  }

  TEST_CASE("wavetableOscillator: each warp of a sine of 1 kHz at an amount of 1 is in tune "
            "(#1597)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      const int bin = OddBin(1000.0);
      const float hertz = BinFrequency(bin);
      Signals modulated;
      modulated.phase = [bin](std::size_t i) {
        return std::sin(2.0 * PI * static_cast<double>(i * static_cast<std::size_t>(bin) % SIZE) /
                        static_cast<double>(SIZE));
      };
      for (const wavetableOscillator::WARP warp : WARPS)
        for (const float amount : {0.1f, 0.25f, 0.5f, 1.f}) {
          CAPTURE(sampleRate);
          CAPTURE(warp);
          CAPTURE(amount);
          wavetableOscillator osc(Sines({{1.0}}));
          osc.frequency(hertz).warp(warp).amount(amount);
          const bool phase = warp == wavetableOscillator::PHASE;
          const std::vector<double> bins =
              Bins(Render(osc, 2 * SIZE, phase ? modulated : Signals()));
          CHECK(OutOfTune(bins, bin) < -50.0);
          // It does something.
          double others = 0.0;
          for (std::size_t i = 2 * static_cast<std::size_t>(bin); i < bins.size();
               i += static_cast<std::size_t>(bin))
            others = std::max(others, bins[i]);
          CHECK(others > 0.03);
        }
    }
  }

  TEST_CASE("wavetableOscillator: a warp makes the version duller, so a bright set stays in tune "
            "(#1597)") {
    const ScopedSampleRate rate(48000);
    const int bin = OddBin(300.0);
    for (const wavetableOscillator::WARP warp :
         {wavetableOscillator::BEND, wavetableOscillator::SYNC, wavetableOscillator::MIRROR}) {
      CAPTURE(warp);
      wavetableOscillator osc(Saw());
      osc.frequency(BinFrequency(bin)).warp(warp).amount(1.f);
      CHECK(OutOfTune(Bins(Render(osc, SIZE)), bin) < -40.0);
    }
    // Phase modulation at the pitch, by half a cycle.
    Signals signals;
    signals.phase = [bin](std::size_t i) {
      return 0.5 *
             std::sin(2.0 * PI * static_cast<double>(i * static_cast<std::size_t>(bin) % SIZE) /
                      static_cast<double>(SIZE));
    };
    wavetableOscillator osc(Saw());
    osc.frequency(BinFrequency(bin));
    CHECK(OutOfTune(Bins(Render(osc, 2 * SIZE, signals)), bin) < -40.0);
  }

  TEST_CASE("wavetableOscillator: what each warp does to the cycle (#1597)") {
    const ScopedSampleRate rate(48000);
    // 100 samples for a cycle.
    const auto cycle = [](wavetableOscillator::WARP warp, float amount, float phase = 0.f) {
      wavetableOscillator osc(Sines({{1.0}}));
      osc.frequency(480.f).warp(warp).amount(amount).phase(phase);
      const std::vector<float> y = Render(osc, 1000);
      return std::vector<float>(y.end() - 100, y.end());
    };
    // The start of a cycle: 1024 samples were rendered, 24 into one at the end.
    const auto at = [](const std::vector<float>& y, int sample) {
      return static_cast<double>(y[static_cast<std::size_t>((sample + 76) % 100)]);
    };
    // Bent, the first half of the cycle plays more than the first half of the sine.
    const std::vector<float> bent = cycle(wavetableOscillator::BEND, 1.f);
    CHECK(at(bent, 0) == doctest::Approx(0.0).scale(1.0).epsilon(1e-3));
    CHECK(at(bent, 50) < -0.5);
    // In sync, eight times, with a window over the period.
    const std::vector<float> synced = cycle(wavetableOscillator::SYNC, 1.f);
    CHECK(at(synced, 0) == doctest::Approx(0.0).scale(1.0).epsilon(1e-3));
    CHECK(at(synced, 99) == doctest::Approx(0.0).scale(1.0).epsilon(2e-3));
    int crossings = 0;
    for (int i = 5; i < 95; ++i)
      if (at(synced, i) * at(synced, i + 1) < 0.0) ++crossings;
    CHECK(crossings >= 14);
    CHECK(crossings <= 16);
    // Mirrored, the second half is the first one backwards.
    const std::vector<float> mirrored = cycle(wavetableOscillator::MIRROR, 1.f);
    for (int i = 1; i < 50; ++i)
      CHECK(at(mirrored, i) == doctest::Approx(at(mirrored, 100 - i)).scale(1.0).epsilon(1e-3));
    // The phase input: a quarter of a cycle later, or an eighth with half the amount.
    CHECK(at(cycle(wavetableOscillator::PHASE, 1.f, 0.25f), 0) ==
          doctest::Approx(1.0).epsilon(1e-3));
    CHECK(at(cycle(wavetableOscillator::PHASE, 0.5f, 0.25f), 0) ==
          doctest::Approx(std::sqrt(0.5)).epsilon(1e-3));
    CHECK(at(cycle(wavetableOscillator::NONE, 0.5f, 0.25f), 0) ==
          doctest::Approx(1.0).epsilon(1e-3));
  }

  TEST_CASE("wavetableOscillator: another set while it plays fades in, and the audio thread frees "
            "nothing (#1597)") {
    const ScopedSampleRate rate(48000);
    wavetableSet::pointer first = Sines({{1.0}});
    const std::weak_ptr<const wavetableSet> watched = first;
    wavetableOscillator osc(std::move(first));
    osc.frequency(100.f);
    CHECK(osc.set() == watched.lock());
    std::vector<float> y = Render(osc, 960);

    osc.set(Sines({{-1.0}}));
    std::vector<float> after;
    after.reserve(4800 + N);
    {
      const TestHelpers::ProbeScope probe;
      while (after.size() < 4800) {
        buffer& block = osc();
        after.insert(after.end(), block.getPtr(), block.getPtr() + N);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    y.insert(y.end(), after.begin(), after.end());
    CHECK(Step(y, 0, y.size()) < 2.0 * PI * 100.0 / 48000.0 + 2.0 / 512.0 + 1e-3);
    // The old one waits for a control thread.
    CHECK_FALSE(watched.expired());
    CHECK(osc.collectPending());
    osc.collect();
    CHECK(watched.expired());
    CHECK_FALSE(osc.collectPending());

    // Several at once: the last one plays. None is silence, without a click too.
    osc.set(Sines({{0.0, 1.0}}));
    osc.set(nullptr);
    CHECK(osc.set() == nullptr);
    y = Render(osc, 1024);
    CHECK(Step(y, 0, y.size()) < 2.0 * PI * 100.0 / 48000.0 + 1.0 / 512.0 + 1e-3);
    y = Render(osc, 256);
    CHECK(std::all_of(y.begin(), y.end(), [](float s) { return s == 0.f; }));
    // After a reset there is no fade: a note starts with its own set.
    osc.set(Sines({{1.0}}));
    osc.reset(0.25f);
    CHECK(Render(osc, N)[0] == doctest::Approx(1.0).epsilon(1e-3));
  }

  TEST_CASE("wavetableOscillator: sets from another thread while it plays (#1597)") {
    const ScopedSampleRate rate(48000);
    const wavetableSet::pointer sets[] = {Sines({{1.0}}), Sines({{0.0, 1.0}}), nullptr};
    wavetableOscillator osc(sets[0]);
    std::atomic<bool> done{false};
    std::thread control([&] {
      for (std::size_t i = 0; i < 300; ++i) {
        osc.set(sets[i % 3]);
        if (i % 5 == 0) osc.collect();
        std::this_thread::yield();
      }
      done = true;
    });
    bool finite = true;
    while (!done.load()) {
      const float* y = osc().getPtr();
      for (UInt i = 0; i < N; ++i)
        finite = finite && std::fabs(y[i]) < 1.1f;
    }
    control.join();
    CHECK(finite);
  }

  TEST_CASE("wavetableOscillator: settings, a copy and blocks of any length (#1597)") {
    const ScopedSampleRate rate(48000);
    wavetableOscillator osc;
    CHECK(osc.frequency() == 440.f);
    CHECK(osc.warp() == wavetableOscillator::NONE);
    CHECK(osc.position(3.f).position() == 1.f);
    CHECK(osc.position(-3.f).position() == 0.f);
    CHECK(osc.amount(3.f).amount() == 1.f);
    CHECK(osc.amount(-3.f).amount() == 0.f);
    osc.warp(wavetableOscillator::SYNC);
    osc.warp(static_cast<wavetableOscillator::WARP>(5));
    osc.warp(static_cast<wavetableOscillator::WARP>(-1));
    CHECK(osc.warp() == wavetableOscillator::SYNC);
    osc.frequency(200.f).position(0.6f).amount(0.3f).phase(0.2f);
    for (const float bad : {std::nanf(""), std::numeric_limits<float>::infinity()}) {
      osc.frequency(bad).position(bad).amount(bad).phase(bad);
      CHECK(osc.frequency() == 200.f);
      CHECK(osc.position() == 0.6f);
      CHECK(osc.amount() == 0.3f);
      CHECK(osc.phase() == 0.2f);
    }
    // Without a set it is silent.
    const std::vector<float> silent = Render(osc, 300);
    CHECK(std::all_of(silent.begin(), silent.end(), [](float s) { return s == 0.f; }));

    osc.set(wavetableSet::builtIn(wavetableSet::VOWELS));
    osc.reset(0.3f);
    wavetableOscillator copy(osc);
    CHECK(copy.set() == osc.set());
    CHECK(copy.warp() == wavetableOscillator::SYNC);
    wavetableOscillator pieces(osc);
    Signals signals;
    signals.frequency = [](std::size_t i) { return 200.0 + 100.0 * std::sin(i * 0.001); };
    signals.phase = [](std::size_t i) { return 0.2 * std::sin(i * 0.02); };
    std::vector<float> expected = Render(osc, 6000, signals);
    CHECK(Render(copy, 6000, signals) == expected);
    std::vector<float> cut = Render(pieces, 6000, signals, 7);
    expected.resize(6000);
    cut.resize(6000);
    CHECK(cut == expected);

    // The shortest signal sets the length.
    buffer shorter(50);
    shorter = 100.f;
    CHECK(osc(N, &shorter).getLength() == 50);
    CHECK(osc(0).getLength() == 0);
    CHECK(osc(1000).getLength() == N);
  }

  TEST_CASE("wavetableOscillator: any frequency and input that is not a number (#1597)") {
    for (const UInt sampleRate : RATES) {
      const ScopedSampleRate rate(sampleRate);
      CAPTURE(sampleRate);
      const auto half = static_cast<float>(sampleRate) * 0.5f;
      // Backwards is the same backwards.
      wavetableOscillator forward(wavetableSet::builtIn(wavetableSet::SINE_TO_SAW));
      wavetableOscillator back(forward);
      forward.position(1.f).reset();
      back.position(1.f).reset();
      forward.frequency(333.f);
      back.frequency(-333.f);
      const std::vector<float> a = Render(forward, 1000);
      const std::vector<float> b = Render(back, 1000);
      for (std::size_t i = 1; i < 1000; ++i)
        CHECK(b[i] == doctest::Approx(-a[i]).scale(1.0).epsilon(1e-3)); // a saw is odd
      // Silent from half the sample rate, with or without a warp.
      for (const float hertz : {half, 1e9f, -1e9f}) {
        wavetableOscillator osc(Saw());
        osc.frequency(hertz);
        const std::vector<float> y = Render(osc, 1000);
        CHECK(std::all_of(y.begin(), y.end(), [](float s) { return std::fabs(s) < 1e-6f; }));
      }
      const double nan = std::nan("");
      const double infinite = std::numeric_limits<double>::infinity();
      for (const wavetableOscillator::WARP warp : WARPS) {
        CAPTURE(warp);
        wavetableOscillator osc(Saw());
        osc.warp(warp).amount(1.f);
        const testSignal bad = [&](std::size_t i) {
          return i % 5 == 0 ? nan : (i % 7 == 0 ? infinite : (i % 11 == 0 ? -1e30 : 0.5));
        };
        CHECK(Finite(Render(osc, 2000, {bad, bad, bad, bad})));
        const std::vector<float> y = Render(osc, 2000);
        CHECK(Finite(y));
        CHECK(Step(y, 0, y.size()) > 0.0);
      }
    }
  }

  TEST_CASE("wavetableOscillator: a block allocates nothing (#1597)") {
    const ScopedSampleRate rate(48000);
    wavetableOscillator osc(wavetableSet::builtIn(wavetableSet::PULSE_WIDTH));
    const wavetableSet::pointer other = Saw();
    buffer signal(N);
    signal = 0.4f;
    osc();
    osc.set(other);
    const TestHelpers::ProbeScope probe;
    for (int i = 0; i < 40; ++i) {
      osc.warp(static_cast<wavetableOscillator::WARP>(i % 5)).amount(0.7f).position(0.3f);
      osc.frequency(100.f * static_cast<float>(i)).phase(0.1f);
      if (i % 9 == 0) osc.reset(0.5f);
      osc();
      osc(100, nullptr, &signal, &signal, &signal);
    }
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("dsp")
