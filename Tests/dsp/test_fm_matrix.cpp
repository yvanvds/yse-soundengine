// Tests for DSP::fmMatrix (YseEngine/dsp/fm/fmMatrix.hpp), issue #1602: the sidebands of two
// operators, what is in tune with the key, loops, that the length of the blocks makes no
// difference, that nothing clicks, the envelopes, the waves, what folds back, and that only
// the constructors allocate. All at 44.1 and 48 kHz.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "dsp/fm/fmMatrix.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"

using TestHelpers::ScopedSampleRate;
using TestHelpers::Window;
using YSE::DSP::fmMatrix;

namespace {

  constexpr UInt N = YSE::STANDARD_BUFFERSIZE;
  constexpr UInt OPS = fmMatrix::OPERATORS;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};
  constexpr UInt QUALITIES[] = {1, 2, 4};
  using audio = std::vector<float>;

  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }
  std::size_t Samples(double seconds) {
    return static_cast<std::size_t>(seconds * YSE::SAMPLERATE);
  }

  // At full level right away and until the key comes up.
  fmMatrix::settings Steady(float ratio = 1.f) {
    fmMatrix::settings op;
    op.ratio = ratio;
    op.attack = 0.f;
    return op;
  }
  fmMatrix::settings Fixed(float hertz) {
    fmMatrix::settings op = Steady();
    op.fixed = true;
    op.frequency = hertz;
    return op;
  }

  void Add(fmMatrix& fm, audio& to, std::size_t count) {
    while (count > 0) {
      const auto part = static_cast<UInt>(std::min<std::size_t>(count, N));
      const float* const out = fm(part).getPtr();
      to.insert(to.end(), out, out + part);
      count -= part;
    }
  }
  audio Play(fmMatrix& fm, double seconds) {
    audio out;
    Add(fm, out, Samples(seconds));
    return out;
  }

  // Of the last second.
  double Amplitude(const audio& x, double hertz) {
    const std::size_t length = Samples(1.0);
    REQUIRE(x.size() >= length);
    return TestHelpers::toneAmplitude(x.data() + (x.size() - length), length,
                                      hertz / YSE::SAMPLERATE, Window::BLACKMAN_HARRIS);
  }
  // The frequency of the partial near `hertz`, from how its phase goes on.
  double Frequency(const audio& x, double hertz) {
    const std::size_t length = Samples(0.5);
    const std::size_t hop = Samples(0.02);
    REQUIRE(x.size() >= length + hop);
    const double cycles = hertz / YSE::SAMPLERATE;
    const float* const at = x.data() + (x.size() - length - hop);
    const auto first = TestHelpers::toneSum(at, length, cycles, Window::HANN);
    const auto second = TestHelpers::toneSum(at + hop, length, cycles, Window::HANN);
    const double turned = std::arg(second * std::conj(first)) / (2.0 * PI);
    const double expected = cycles * static_cast<double>(hop);
    const double whole = std::round(expected - turned);
    return (whole + turned) / static_cast<double>(hop) * YSE::SAMPLERATE;
  }
  double Cents(double hertz, double wanted) {
    return 1200.0 * std::log2(hertz / wanted);
  }

  float Peak(const audio& x) {
    float peak = 0.f;
    for (const float value : x)
      peak = std::max(peak, std::fabs(value));
    return peak;
  }
  // The largest bend in a signal: a click is a large one.
  double Bend(const audio& x, std::size_t from, std::size_t to) {
    double most = 0.0;
    for (std::size_t i = std::max<std::size_t>(from, 2); i < to; ++i)
      most = std::max(most, std::fabs(static_cast<double>(x[i]) - 2.0 * x[i - 1] + x[i - 2]));
    return most;
  }

  // J_n(x), from its integral. Not std::cyl_bessel_j, which libc++ does not have.
  double Bessel(int n, double x) {
    constexpr int PARTS = 400;
    double sum = 0.0;
    for (int i = 0; i < PARTS; ++i) {
      const double t = PI * (i + 0.5) / PARTS;
      sum += std::cos(n * t - x * std::sin(t));
    }
    return sum / PARTS;
  }

  // The output filter of the class, for the signals below.
  audio WithoutConstant(const std::vector<double>& x) {
    audio out;
    double in = 0.0;
    double before = 0.0;
    for (const double value : x) {
      before = value - in + (1.0 - 2.0 * PI * 5.0 / YSE::SAMPLERATE) * before;
      in = value;
      out.push_back(static_cast<float>(before));
    }
    return out;
  }
  float Difference(const audio& a, const audio& b) {
    REQUIRE(a.size() == b.size());
    float most = 0.f;
    for (std::size_t i = 0; i < a.size(); ++i)
      most = std::max(most, std::fabs(a[i] - b[i]));
    return most;
  }

} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("fmMatrix: two operators give the sidebands of the Bessel functions (#1602)") {
    constexpr double CARRIER = 6000.0;
    constexpr double MODULATOR = 410.0;
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const UInt quality : QUALITIES) {
        for (const float index : {1.f, 3.f, 5.f}) {
          CAPTURE(engine);
          CAPTURE(quality);
          CAPTURE(index);
          fmMatrix fm;
          fm.quality(quality).set(0, Fixed(CARRIER)).set(1, Fixed(MODULATOR));
          fm.modulation(1, 0, index);
          fm.start(440.f);
          const audio out = Play(fm, 1.1);
          int heard = 0;
          for (int n = -14; n <= 14; ++n) {
            const double wanted = std::fabs(Bessel(std::abs(n), index));
            const double is = Amplitude(out, CARRIER + n * MODULATOR);
            CAPTURE(n);
            if (Decibels(wanted) > -60.0) {
              ++heard;
              CHECK(std::fabs(Decibels(is) - Decibels(wanted)) < 0.5);
            } else {
              CHECK(Decibels(is) < -59.0);
            }
          }
          CHECK(heard >= 7);
        }
      }
    }
  }

  TEST_CASE("fmMatrix: a ratio follows the key, and a fixed frequency does not (#1602)") {
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const float key : {55.f, 440.f, 1318.51f}) {
        CAPTURE(engine);
        CAPTURE(key);
        fmMatrix fm;
        fm.set(0, Steady(2.5f)).set(1, Fixed(333.3f));
        fmMatrix::settings fine = Steady(5.f);
        fine.fine = 37.f;
        fm.set(2, fine).output(0, 0.3f).output(1, 0.3f).output(2, 0.3f);
        fm.start(key);
        const audio out = Play(fm, 1.0);
        CHECK(std::fabs(Cents(Frequency(out, 2.5 * key), 2.5 * key)) < 1.0);
        CHECK(std::fabs(Cents(Frequency(out, 333.3), 333.3)) < 1.0);
        const double wanted = 5.0 * key * std::exp2(37.0 / 1200.0);
        CHECK(std::fabs(Cents(Frequency(out, wanted), wanted)) < 1.0);
      }
    }
  }

  TEST_CASE("fmMatrix: a glide takes the ratios along, and leaves what is fixed (#1602)") {
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      CAPTURE(engine);
      fmMatrix fm;
      fm.set(0, Steady(3.f)).set(1, Fixed(250.f)).output(0, 0.4f).output(1, 0.4f);
      fm.start(200.f);
      audio out = Play(fm, 0.5);
      fm.pitch(400.f, static_cast<UInt>(Samples(0.4)));
      Add(fm, out, Samples(0.2)); // half of the way: half an octave
      audio middle(out.end() - static_cast<std::ptrdiff_t>(Samples(0.004)), out.end());
      Add(fm, out, Samples(1.2));
      CHECK(std::fabs(Cents(Frequency(out, 1200.0), 1200.0)) < 1.0);
      CHECK(std::fabs(Cents(Frequency(out, 250.0), 250.0)) < 1.0);
      CHECK(Bend(out, Samples(0.1), out.size()) <
            1.2 * Bend(out, out.size() - Samples(0.5), out.size()));
      CHECK(Peak(middle) > 0.3f);
    }
  }

  TEST_CASE("fmMatrix: only a loop has a delay, of one sample (#1602)") {
    // What the class should do at a quality of 1, written out.
    struct cell {
      UInt from;
      UInt to;
      double index;
      bool late;
    };
    struct wiring {
      std::string name;
      std::vector<cell> cells;
      std::array<UInt, 3> order;
    };
    const std::vector<wiring> all{
        {"down", {{2, 1, 1.5, false}, {1, 0, 2.0, false}}, {2, 1, 0}},
        {"up", {{0, 1, 1.5, false}, {1, 2, 2.0, false}}, {0, 1, 2}},
        {"ring", {{2, 1, 0.7, false}, {1, 0, 0.9, false}, {0, 2, 0.6, true}}, {2, 1, 0}},
        {"pair", {{0, 1, 0.8, true}, {1, 0, 0.7, false}, {0, 2, 1.0, false}}, {1, 0, 2}},
    };
    const std::array<double, 3> hertz{311.0, 470.0, 733.0};
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const wiring& w : all) {
        CAPTURE(engine);
        CAPTURE(w.name);
        fmMatrix fm;
        fm.quality(1);
        std::array<double, 3> feedback{0.0, 0.5, 0.0};
        for (UInt i = 0; i < 3; ++i)
          fm.set(i, Fixed(static_cast<float>(hertz[i]))).output(i, 0.3f);
        fm.modulation(1, 1, 0.5f);
        for (const cell& c : w.cells)
          fm.modulation(c.from, c.to, static_cast<float>(c.index));
        fm.start(440.f);
        const audio out = Play(fm, 0.05);

        std::vector<double> wanted;
        std::array<double, 3> now{};
        std::array<double, 3> last{};
        std::array<double, 3> older{};
        const double attack = 1.0 / (0.0005 * YSE::SAMPLERATE);
        for (std::size_t n = 0; n < out.size(); ++n) {
          double sum = 0.0;
          const double level = std::min(1.0, attack * static_cast<double>(n + 1));
          for (const UInt i : w.order) {
            double phase = 2.0 * PI * std::fmod(hertz[i] * static_cast<double>(n) / engine, 1.0) +
                           feedback[i] * 0.5 * (last[i] + older[i]);
            for (const cell& c : w.cells) {
              if (c.to == i) phase += c.index * (c.late ? last : now)[c.from];
            }
            now[i] = level * std::sin(phase);
            sum += 0.3 * now[i];
          }
          older = last;
          last = now;
          wanted.push_back(sum);
        }
        CHECK(Difference(out, WithoutConstant(wanted)) < 1e-3f);
      }
    }
  }

  TEST_CASE("fmMatrix: loops stay bounded for a minute (#1602)") {
    const auto bounded = [](fmMatrix& fm, double seconds) {
      fm.start(110.f);
      float peak = 0.f;
      bool finite = true;
      double power = 0.0;
      const std::size_t blocks = Samples(seconds) / N;
      for (std::size_t i = 0; i < blocks; ++i) {
        const float* const out = fm().getPtr();
        for (UInt k = 0; k < N; ++k) {
          finite = finite && std::isfinite(out[k]);
          peak = std::max(peak, std::fabs(out[k]));
          power += static_cast<double>(out[k]) * out[k];
        }
      }
      CHECK(finite);
      CHECK(peak < 2.f); // 1, and what the filter of the constant part adds
      CHECK(std::sqrt(power / static_cast<double>(blocks * N)) > 0.05);
    };
    const ScopedSampleRate rate(TestHelpers::rateOfRun());
    fmMatrix ring;
    ring.quality(1).set(0, Steady()).set(1, Steady(2.01f)).set(2, Steady(0.5f));
    ring.modulation(0, 2, 20.f).modulation(2, 1, 20.f).modulation(1, 0, 20.f);
    bounded(ring, 60.0);

    fmMatrix feedback;
    feedback.quality(1);
    for (UInt i = 0; i < OPS; ++i)
      feedback.set(i, Steady(1.f + 0.37f * static_cast<float>(i)))
          .output(i, 1.f / OPS)
          .modulation(i, i, 20.f);
    bounded(feedback, 60.0);

    // Everything into everything, at each quality.
    for (UInt from = 0; from < OPS; ++from) {
      for (UInt to = 0; to < OPS; ++to)
        feedback.modulation(from, to, 20.f);
    }
    for (const UInt quality : QUALITIES) {
      feedback.quality(quality);
      bounded(feedback, 2.0);
    }
  }

  TEST_CASE("fmMatrix: feedback does not flip at each sample (#1602)") {
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      CAPTURE(engine);
      fmMatrix fm;
      fm.quality(1).set(0, Steady()).modulation(0, 0, 1.4f);
      fm.start(110.f);
      const audio out = Play(fm, 1.1);
      const std::vector<double> bins =
          TestHelpers::spectrum(out.data() + 4096, 32768, Window::BLACKMAN_HARRIS);
      const double loudest = *std::max_element(bins.begin(), bins.end());
      const auto top = bins.end() - 32768 / 8; // from three quarters of the range on
      CHECK(Decibels(*std::max_element(top, bins.end()) / loudest) < -50.0);
      // It is a saw, more or less.
      for (int k = 2; k < 8; ++k)
        CHECK(Amplitude(out, 110.0 * k) > 0.5 * Amplitude(out, 110.0) / k);
    }
  }

  // A patch with a loop, and what a host can do with it, at samples that belong to no block.
  audio Session(fmMatrix & fm, const std::function<UInt()>& length) {
    fm.quality(2);
    for (UInt i = 0; i < OPS; ++i) {
      fmMatrix::settings op = Steady(0.5f + 0.75f * static_cast<float>(i));
      op.waveform = static_cast<fmMatrix::WAVEFORM>(i);
      op.delay = 0.0013f * static_cast<float>(i);
      op.attack = 0.003f;
      op.decay = 0.1f;
      op.hold = 0.002f;
      op.sustain = 0.4f;
      op.phase = 0.1f * static_cast<float>(i);
      fm.set(i, op).output(i, 0.15f);
    }
    fm.modulation(1, 0, 2.f).modulation(0, 1, 1.f).modulation(3, 2, 3.f).modulation(4, 4, 1.f);
    fm.start(330.f, 0.8f);

    const std::vector<std::function<void()>> changes{
        [&] { fm.modulation(5, 0, 2.f); },
        [&] { fm.pitch(500.f, 1234); },
        [&] {
          fmMatrix::settings op = fm.get(2);
          op.ratio = 1.7f;
          op.level = 0.f;
          op.waveform = fmMatrix::SQUARE;
          fm.set(2, op);
        },
        [&] { fm.quality(4); },
        [&] { fm.quality(1); }, // while the last one still fades in
        [&] { fm.restart(700.f, 0.5f); },
        [&] { fm.modulation(0, 5, 1.f).modulation(1, 0, 0.f).limitIndex(false); },
        [&] { fm.release(); },
    };
    audio out;
    const auto render = [&](std::size_t count) {
      while (count > 0) {
        const auto part = static_cast<UInt>(std::min<std::size_t>(count, length()));
        const float* const block = fm(part).getPtr();
        out.insert(out.end(), block, block + part);
        count -= part;
      }
    };
    for (const auto& change : changes) {
      render(1999);
      change();
      render(101);
    }
    render(3000);
    return out;
  }

  TEST_CASE("fmMatrix: the length of the blocks makes no difference (#1602)") {
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      CAPTURE(engine);
      const auto session = [](const std::function<UInt()>& length) {
        fmMatrix fm;
        return Session(fm, length);
      };
      const audio whole = session([] { return N; });
      CHECK(Peak(whole) > 0.1f);
      CHECK(session([] { return 1; }) == whole);
      CHECK(session([] { return 33; }) == whole);
      std::mt19937 random(1602); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed)
      // Not a std::uniform_int_distribution: what that gives depends on the standard library.
      CHECK(session([&] { return 1 + static_cast<UInt>(random() % N); }) == whole);
    }
  }

  TEST_CASE("fmMatrix: a setting that moves during a note gives no click (#1602)") {
    using change = std::function<void(fmMatrix&)>;
    const auto edit = [](UInt op, const std::function<void(fmMatrix::settings&)>& how) {
      return [op, how](fmMatrix& fm) {
        fmMatrix::settings now = fm.get(op);
        how(now);
        fm.set(op, now);
      };
    };
    const std::vector<std::pair<std::string, change>> changes{
        {"level down", edit(0, [](auto& s) { s.level = 0.f; })},
        {"level of a modulator", edit(1, [](auto& s) { s.level = 0.f; })},
        {"ratio", edit(0, [](auto& s) { s.ratio = 3.f; })},
        {"ratio of a modulator", edit(1, [](auto& s) { s.ratio = 3.f; })},
        {"fixed", edit(0, [](auto& s) { s.fixed = true; })},
        {"fine", edit(0, [](auto& s) { s.fine = 100.f; })},
        {"wave", edit(0, [](auto& s) { s.waveform = fmMatrix::TRIANGLE; })},
        {"wave of a modulator", edit(1, [](auto& s) { s.waveform = fmMatrix::TRIANGLE; })},
        {"cell", [](fmMatrix& fm) { fm.modulation(1, 0, 6.f); }},
        {"cell to 0", [](fmMatrix& fm) { fm.modulation(1, 0, 0.f); }},
        {"feedback", [](fmMatrix& fm) { fm.modulation(0, 0, 0.8f); }},
        {"a loop closes", [](fmMatrix& fm) { fm.modulation(0, 1, 1.f); }},
        {"output", [](fmMatrix& fm) { fm.output(0, 0.f).output(1, 1.f); }},
        {"another operator", [](fmMatrix& fm) { fm.output(2, 0.8f); }},
        {"quality 4", [](fmMatrix& fm) { fm.quality(4); }},
        {"quality 1", [](fmMatrix& fm) { fm.quality(1); }},
        {"sustain", edit(0, [](auto& s) { s.sustain = 0.2f; })},
        {"restart", [](fmMatrix& fm) { fm.restart(220.f, 0.4f); }},
        {"release", [](fmMatrix& fm) { fm.release(); }},
    };
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const auto& [name, how] : changes) {
        CAPTURE(engine);
        CAPTURE(name);
        fmMatrix fm;
        fmMatrix::settings op = Steady();
        op.velocity = 0.5f;
        op.phase = 0.3f;
        op.decay = 0.03f;
        op.attack = 0.01f;
        fm.set(0, op).set(1, Steady()).set(2, Steady(2.f)).modulation(1, 0, 3.f);
        fm.start(110.f);
        audio out = Play(fm, 0.3);
        const std::size_t at = out.size();
        how(fm);
        Add(fm, out, Samples(0.4));
        const double before = Bend(out, Samples(0.1), at);
        const double after = Bend(out, at + Samples(0.1), out.size());
        // A jump of 0.01 would be a bend of 0.01.
        CHECK(Bend(out, at, at + Samples(0.1)) < 1.25 * std::max(before, after) + 0.005);
      }
    }
  }

  TEST_CASE("fmMatrix: the parts of an envelope (#1602)") {
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      for (const UInt quality : QUALITIES) {
        CAPTURE(engine);
        CAPTURE(quality);
        fmMatrix fm;
        fmMatrix::settings op = Fixed(4000.f);
        op.delay = 0.05f;
        op.attack = 0.1f;
        op.hold = 0.05f;
        op.decay = 0.3f;
        op.sustain = 0.25f;
        op.release = 0.12f;
        fm.quality(quality).set(0, op);
        fm.start(440.f);
        audio out = Play(fm, 0.6);
        fm.release();
        CHECK_FALSE(fm.quiet());
        Add(fm, out, Samples(0.3));
        CHECK(fm.quiet());
        // The peak of a millisecond is that of the envelope.
        const auto level = [&](double seconds) {
          const auto from = out.begin() + static_cast<std::ptrdiff_t>(Samples(seconds));
          return Peak(audio(from, from + static_cast<std::ptrdiff_t>(Samples(0.001))));
        };
        CHECK(level(0.04) < 1e-4f);
        CHECK(level(0.1) == doctest::Approx(0.5).epsilon(0.03));
        CHECK(level(0.16) == doctest::Approx(1.0).epsilon(0.03));
        CHECK(level(0.195) == doctest::Approx(1.0).epsilon(0.03));
        // A tenth of the decay brings it 6 dB closer to the sustain.
        CHECK(level(0.23) == doctest::Approx(0.25 + 0.75 * 0.501).epsilon(0.04));
        CHECK(level(0.55) == doctest::Approx(0.25).epsilon(0.03));
        CHECK(level(0.65) == doctest::Approx(0.25 * std::pow(10.0, -1.25)).epsilon(0.1));
        CHECK(level(0.89) < 1e-4f);
      }
    }
  }

  TEST_CASE("fmMatrix: the index follows the envelope of the modulator (#1602)") {
    const ScopedSampleRate rate(48000);
    fmMatrix fm;
    fmMatrix::settings op = Fixed(300.f);
    op.decay = 0.2f;
    op.sustain = 0.5f;
    fm.set(0, Fixed(5000.f)).set(1, op).modulation(1, 0, 4.f);
    fm.start(440.f);
    audio out = Play(fm, 1.4);
    CHECK(Amplitude(out, 5300.0) == doctest::Approx(std::fabs(Bessel(1, 2.0))).epsilon(0.01));
    op.sustain = 1.f; // up again
    fm.set(1, op);
    out = Play(fm, 1.4);
    CHECK(Amplitude(out, 5300.0) == doctest::Approx(std::fabs(Bessel(1, 4.0))).epsilon(0.01));
    CHECK(Amplitude(out, 5600.0) == doctest::Approx(std::fabs(Bessel(2, 4.0))).epsilon(0.01));
  }

  TEST_CASE("fmMatrix: the level goes by the velocity and the key (#1602)") {
    const ScopedSampleRate rate(48000);
    const auto level = [](const fmMatrix::settings& op, float key, float velocity) {
      fmMatrix fm;
      fm.set(0, op);
      fm.start(key, velocity);
      const audio out = Play(fm, 0.4);
      return Peak(audio(out.end() - 4800, out.end()));
    };
    fmMatrix::settings op = Steady();
    op.level = 0.5f;
    CHECK(level(op, 440.f, 0.2f) == doctest::Approx(0.5).epsilon(0.02));
    op.velocity = 1.f;
    CHECK(level(op, 440.f, 0.2f) == doctest::Approx(0.1).epsilon(0.02));
    op.velocity = 0.5f;
    CHECK(level(op, 440.f, 0.2f) == doctest::Approx(0.3).epsilon(0.02));
    op.velocity = 0.f;
    op.keyTracking = -6.0206f;
    CHECK(level(op, 261.6256f, 1.f) == doctest::Approx(0.5).epsilon(0.02));
    CHECK(level(op, 1046.5f, 1.f) == doctest::Approx(0.125).epsilon(0.02));
    CHECK(level(op, 65.4064f, 1.f) == doctest::Approx(1.0).epsilon(0.02)); // and not 2
  }

  TEST_CASE("fmMatrix: the waves have no constant part and a peak of 1 (#1602)") {
    const ScopedSampleRate rate(48000);
    const auto partials = [](fmMatrix::WAVEFORM wave) {
      fmMatrix fm;
      fmMatrix::settings op = Steady();
      op.waveform = wave;
      fm.quality(4).set(0, op);
      fm.start(500.f);
      const audio out = Play(fm, 1.2);
      CHECK(Peak(audio(out.begin() + 9600, out.end())) == doctest::Approx(1.0).epsilon(0.02));
      std::vector<double> levels;
      for (int k = 1; k <= 32; ++k)
        levels.push_back(Amplitude(out, 500.0 * k));
      return levels;
    };
    const auto sine = partials(fmMatrix::SINE);
    CHECK(sine[0] == doctest::Approx(1.0).epsilon(0.01));
    CHECK(*std::max_element(sine.begin() + 1, sine.end()) < 1e-4);
    const auto half = partials(fmMatrix::HALF_SINE); // the series of this one: 1/2, 2/3pi, 0
    CHECK(half[1] / half[0] == doctest::Approx(4.0 / (3.0 * PI)).epsilon(0.01));
    CHECK(half[2] < 1e-4);
    const auto rectified = partials(fmMatrix::RECTIFIED_SINE);
    CHECK(rectified[0] < 1e-4);
    CHECK(rectified[3] / rectified[1] == doctest::Approx(0.2).epsilon(0.01));
    const auto quarter = partials(fmMatrix::QUARTER_SINE);
    CHECK(quarter[0] < 1e-4);
    CHECK(quarter[3] > 0.2 * quarter[1]);
    const auto triangle = partials(fmMatrix::TRIANGLE);
    CHECK(triangle[1] < 1e-4);
    CHECK(triangle[2] / triangle[0] == doctest::Approx(1.0 / 9.0).epsilon(0.06));
    const auto saw = partials(fmMatrix::SAW);
    CHECK(saw[1] / saw[0] == doctest::Approx(0.5).epsilon(0.03));
    CHECK(saw[2] / saw[0] == doctest::Approx(1.0 / 3.0).epsilon(0.06));
    const auto square = partials(fmMatrix::SQUARE);
    CHECK(square[1] < 1e-4);
    CHECK(square[2] / square[0] == doctest::Approx(1.0 / 3.0).epsilon(0.06));
    for (const auto& soft : {quarter, triangle, saw, square})
      CHECK(*std::max_element(soft.begin() + 16, soft.end()) < 1e-4);
  }

  // The part of the power of a harmonic sound that is not in tune with it, in dB.
  double OutOfTune(const audio& x, double hertz) {
    constexpr std::size_t SIZE = 32768;
    const std::vector<double> bins =
        TestHelpers::spectrum(x.data() + (x.size() - SIZE), SIZE, Window::BLACKMAN_HARRIS);
    double all = 0.0;
    double wrong = 0.0;
    for (std::size_t i = 8; i < bins.size(); ++i) {
      const double at = static_cast<double>(i) * YSE::SAMPLERATE / static_cast<double>(SIZE);
      if (at > 18000.0) break;
      const double off = std::fabs(at - std::round(at / hertz) * hertz);
      all += bins[i] * bins[i];
      if (off > 8.0 * YSE::SAMPLERATE / static_cast<double>(SIZE)) wrong += bins[i] * bins[i];
    }
    return 10.0 * std::log10(wrong / all + 1e-20);
  }

  TEST_CASE("fmMatrix: a higher quality folds less back, and so does the index limit (#1602)") {
    for (const UInt engine : RATES) {
      const ScopedSampleRate rate(engine);
      CAPTURE(engine);
      const auto folded = [](float key, float index, UInt quality, bool limited) {
        fmMatrix fm;
        fm.set(0, Steady()).set(1, Steady(2.f)).modulation(1, 0, index);
        fm.quality(quality).limitIndex(limited).start(key);
        return OutOfTune(Play(fm, 1.0), key);
      };
      const std::array<double, 3> at{folded(2093.f, 5.f, 1, false), folded(2093.f, 5.f, 2, false),
                                     folded(2093.f, 5.f, 4, false)};
      CHECK(at[0] > -30.0);
      CHECK(at[1] < at[0] - 20.0);
      CHECK(at[2] < -70.0);
      CHECK(folded(4186.f, 5.f, 1, true) < folded(4186.f, 5.f, 1, false) - 10.0);

      // Half the index an octave above C6, and all of it at C6.
      fmMatrix fm;
      fm.set(0, Fixed(5000.f)).set(1, Fixed(300.f)).modulation(1, 0, 2.f);
      CHECK(fm.limitIndex());
      fm.start(1046.5f);
      CHECK(Amplitude(Play(fm, 1.1), 5300.0) == doctest::Approx(Bessel(1, 2.0)).epsilon(0.01));
      fm.start(2093.f);
      CHECK(Amplitude(Play(fm, 1.1), 5300.0) == doctest::Approx(Bessel(1, 1.0)).epsilon(0.01));
    }
  }

  TEST_CASE("fmMatrix: what is off or too high changes nothing (#1602)") {
    const ScopedSampleRate rate(48000);
    const auto render = [](const std::function<void(fmMatrix&)>& more) {
      fmMatrix fm;
      fm.set(0, Steady()).set(1, Steady(1.5f)).modulation(1, 0, 2.f);
      more(fm);
      fm.start(440.f);
      return Play(fm, 0.2);
    };
    const audio plain = render([](fmMatrix&) {});
    // An operator without a level, and ones that go nowhere.
    CHECK(render([](fmMatrix& fm) {
            fmMatrix::settings off = Steady(3.f);
            off.level = 0.f;
            fm.set(2, off).modulation(2, 0, 5.f).modulation(2, 1, 5.f).output(2, 1.f);
            fm.modulation(3, 2, 5.f).modulation(4, 5, 5.f).modulation(5, 4, 5.f);
          }) == plain);
    // 64 times 440 Hz is over half the sample rate.
    CHECK(render([](fmMatrix& fm) {
            fm.set(2, Steady(64.f)).modulation(2, 0, 5.f).output(2, 1.f);
          }) == plain);
  }

  TEST_CASE("fmMatrix: starting, stopping and copying (#1602)") {
    const ScopedSampleRate rate(48000);
    fmMatrix fm;
    CHECK(fm.quiet());
    CHECK(Peak(Play(fm, 0.05)) == 0.f);
    fm.release();
    CHECK(fm.quiet());
    fm.start(440.f);
    CHECK_FALSE(fm.quiet());
    const audio first = Play(fm, 0.1);
    CHECK(Peak(first) > 0.9f);
    // A new note is the same one, whatever sounded.
    fm.start(440.f);
    CHECK(Play(fm, 0.1) == first);

    fmMatrix copy(fm);
    CHECK(copy.quiet());
    CHECK(Peak(Play(copy, 0.05)) == 0.f);
    copy.start(440.f);
    CHECK(Play(copy, 0.1) == first);

    fm.clear();
    CHECK(fm.quiet());
    CHECK(Peak(Play(fm, 0.05)) == 0.f);
    // From nothing it is a start.
    fm.restart(440.f);
    CHECK(Play(fm, 0.1) == first);
    // Released during its delay, a note is over.
    fmMatrix::settings op = Steady();
    op.delay = 1.f;
    fm.set(0, op);
    fm.start(440.f);
    Play(fm, 0.1);
    CHECK_FALSE(fm.quiet());
    fm.release();
    CHECK(fm.quiet());
    // The release of a modulator does not keep it.
    fm.set(0, Steady());
    op = Steady();
    op.release = 10.f;
    fm.set(1, op).modulation(1, 0, 1.f);
    fm.start(440.f);
    Play(fm, 0.1);
    fm.release();
    Play(fm, 0.5);
    CHECK(fm.quiet());
  }

  TEST_CASE("fmMatrix: values outside their range (#1602)") {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    const ScopedSampleRate rate(48000);
    fmMatrix fm;
    fmMatrix::settings op;
    op.ratio = 1000.f;
    op.frequency = -1.f;
    op.level = nan;
    op.decay = infinity;
    op.release = -1.f;
    op.waveform = fmMatrix::WAVEFORM_COUNT_;
    fm.set(0, op);
    CHECK(fm.get(0).ratio == fmMatrix::HIGHEST_RATIO);
    CHECK(fm.get(0).frequency == fmMatrix::LOWEST_FREQUENCY);
    CHECK(fm.get(0).level == 1.f);
    CHECK(fm.get(0).decay == 1.f);
    CHECK(fm.get(0).release == 0.f);
    CHECK(fm.get(0).waveform == fmMatrix::SINE);
    fm.set(OPS, op).modulation(OPS, 0, 1.f).modulation(0, OPS, 1.f).output(OPS, 1.f);
    CHECK(fm.modulation(OPS, 0) == 0.f);
    CHECK(fm.modulation(1, 0, 100.f).modulation(1, 0) == fmMatrix::LARGEST_INDEX);
    CHECK(fm.modulation(1, 0, nan).modulation(1, 0) == fmMatrix::LARGEST_INDEX);
    CHECK(fm.output(1, 2.f).output(1) == 1.f);
    CHECK(fm.quality(0).quality() == 1);
    CHECK(fm.quality(3).quality() == 2);
    CHECK(fm.quality(100).quality() == 4);
    fm.set(0, Steady());
    fm.start(nan, nan);
    fm.pitch(infinity);
    fm.pitch(-5.f, 10);
    const audio out = Play(fm, 0.1);
    CHECK(std::all_of(out.begin(), out.end(), [](float x) { return std::isfinite(x); }));
    CHECK(fm(0).getLength() == 1);
    CHECK(fm(1000).getLength() == N);
  }

  TEST_CASE("fmMatrix: only the constructors allocate (#1602)") {
    const ScopedSampleRate rate(48000);
    fmMatrix fm;
    audio out;
    const auto play = [&] {
      const TestHelpers::ProbeScope probe;
      for (UInt i = 0; i < OPS; ++i)
        fm.set(i, Steady(1.f + static_cast<float>(i))).output(i, 0.1f).modulation(i, 0, 1.f);
      fm.start(440.f);
      for (const UInt quality : {4u, 1u, 2u}) {
        fm.quality(quality);
        fm.modulation(0, 5, static_cast<float>(quality));
        for (int i = 0; i < 6; ++i) {
          fm(N);
          fm(17);
        }
      }
      fm.restart(300.f, 0.5f).pitch(500.f, 300);
      fm();
      fm.release();
      fm();
      fm.clear();
      return TestHelpers::g_alloc_count.load();
    };
    CHECK(play() == 0);
  }

} // TEST_SUITE("dsp")
