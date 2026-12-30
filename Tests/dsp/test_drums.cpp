// Tests for the synthesized drums (YseEngine/dsp/drums/), behind ~kick, ~snare, ~tom,
// ~hat and ~clap (issue #1599): how long they ring, their pitch, what the velocity
// does, that a choke and a new hit do not click, that the clip of the kick makes no
// false tones, and that they end in exact silence. The numbers are measured on the
// output, at 44.1 and 48 kHz.
//
// To hear them, set YSE_DRUM_WAV to the path of a file:
//   YSE_DRUM_WAV=/tmp/drums.wav build-tests/bin/yse_tests --test-case="*listening*"

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <random>
#include <sndfile.hh>
#include <string>
#include <vector>
#include "dsp/drums/handClap.hpp"
#include "dsp/drums/hiHat.hpp"
#include "dsp/drums/kickDrum.hpp"
#include "dsp/drums/snareDrum.hpp"
#include "dsp/drums/tomDrum.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "utils/misc.hpp"

using TestHelpers::ScopedSampleRate;
using namespace YSE::DSP;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};

  const std::string NAMES[] = {"kick", "snare", "tom", "hat", "clap"};

  std::unique_ptr<drum> Make(const std::string& name) {
    if (name == "kick") return std::make_unique<kickDrum>();
    if (name == "snare") return std::make_unique<snareDrum>();
    if (name == "tom") return std::make_unique<tomDrum>();
    if (name == "hat") return std::make_unique<hiHat>();
    return std::make_unique<handClap>();
  }

  std::size_t Samples(double seconds) {
    return static_cast<std::size_t>(seconds * YSE::SAMPLERATE);
  }

  // Appends blocks until `to` holds at least `samples`.
  void Append(std::vector<float>& to, drum& d, std::size_t samples) {
    while (to.size() < samples) {
      buffer& block = d.process();
      to.insert(to.end(), block.getPtr(), block.getPtr() + block.getLength());
    }
  }

  std::vector<float> Hit(drum& d, double seconds, float velocity = 1.f) {
    std::vector<float> out;
    d.clear().trigger(velocity);
    Append(out, d, Samples(seconds));
    return out;
  }

  float Peak(const std::vector<float>& x, std::size_t from = 0) {
    float peak = 0.f;
    for (std::size_t i = from; i < x.size(); ++i)
      peak = std::max(peak, std::fabs(x[i]));
    return peak;
  }

  double Rms(const std::vector<float>& x) {
    double sum = 0.0;
    for (const float sample : x)
      sum += static_cast<double>(sample) * static_cast<double>(sample);
    return std::sqrt(sum / static_cast<double>(x.size()));
  }

  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }

  // The seconds in which it falls by 60 dB: from the slope of the level, in windows of
  // `window` seconds from `from` on, as the mean over some hits.
  double DecayOf(drum& d, double expected, double from, double window, int hits) {
    const std::size_t size = Samples(window);
    const std::size_t start = Samples(from);
    std::vector<double> power(static_cast<std::size_t>(1.2 * expected / window) + 1, 0.0);
    for (int hit = 0; hit < hits; ++hit) {
      const std::vector<float> x = Hit(d, from + window * static_cast<double>(power.size() + 1));
      for (std::size_t w = 0; w < power.size(); ++w)
        for (std::size_t i = 0; i < size; ++i) {
          const double sample = x[start + w * size + i];
          power[w] += sample * sample;
        }
    }
    double n = 0.0;
    double sumX = 0.0;
    double sumY = 0.0;
    double sumXX = 0.0;
    double sumXY = 0.0;
    for (std::size_t w = 0; w < power.size(); ++w) {
      const double level = 10.0 * std::log10(power[w] / power[0] + 1e-20);
      if (level < -60.0) break;
      const double at = window * static_cast<double>(w);
      n += 1.0;
      sumX += at;
      sumY += level;
      sumXX += at * at;
      sumXY += at * level;
    }
    REQUIRE(n >= 4.0);
    return -60.0 * (n * sumXX - sumX * sumX) / (n * sumXY - sumX * sumY);
  }

  // The part of `x` at `hz` from `start` on; the phase counts from the first sample of x.
  std::complex<double> At(const std::vector<float>& x, std::size_t start, std::size_t length,
                          double hz) {
    REQUIRE(start + length <= x.size());
    const double cycles = hz / YSE::SAMPLERATE;
    return TestHelpers::toneSum(x.data() + start, length, cycles, TestHelpers::Window::HANN) *
           std::polar(1.0, -2.0 * PI * cycles * static_cast<double>(start));
  }

  // How many cents the tone near `hz` is off it, from the turn of its phase.
  double CentsOff(const std::vector<float>& x, double start, double hz) {
    const std::size_t from = Samples(start);
    const std::size_t size = Samples(0.2);
    double found = hz;
    for (const double apart : {0.002, 0.01, 0.1}) {
      const std::size_t step = Samples(apart);
      const double turned = std::arg(At(x, from + step, size, found) / At(x, from, size, found));
      found += turned * YSE::SAMPLERATE / (2.0 * PI * static_cast<double>(step));
    }
    return 1200.0 * std::log2(found / hz);
  }

  // The frequency of the first cycle, from where it goes through 0.
  double FirstFrequency(const std::vector<float>& x) {
    for (std::size_t i = 1; i + 1 < x.size(); ++i) {
      if (x[i] < 0.f && x[i + 1] >= 0.f) {
        const double part = static_cast<double>(x[i] / (x[i] - x[i + 1]));
        return YSE::SAMPLERATE / (static_cast<double>(i) + part);
      }
    }
    return 0.0;
  }

  // Where the middle of the spectrum is, in Hz, over some hits. Always with the same noise,
  // so that only the settings and the velocity make a difference.
  double Centroid(drum& d, float velocity) {
    d.seed(1599);
    constexpr std::size_t SIZE = 16384;
    double sum = 0.0;
    double weighted = 0.0;
    for (int hit = 0; hit < 4; ++hit) {
      const std::vector<float> x = Hit(d, 0.4, velocity);
      const std::vector<double> bins = TestHelpers::spectrum(x.data(), SIZE);
      for (std::size_t i = 1; i < bins.size(); ++i) {
        sum += bins[i];
        weighted += bins[i] * static_cast<double>(i);
      }
    }
    return weighted / sum * YSE::SAMPLERATE / static_cast<double>(SIZE);
  }

  // The largest second difference: a step or a corner makes it large.
  double Sharpest(const std::vector<float>& x, std::size_t from) {
    double most = 0.0;
    for (std::size_t i = std::max<std::size_t>(from, 2); i < x.size(); ++i)
      most = std::max(most, std::fabs(static_cast<double>(x[i]) - 2.0 * x[i - 1] + x[i - 2]));
    return most;
  }

  // Low sines only, so that a click has nothing to hide behind.
  std::unique_ptr<drum> Smooth(const std::string& name) {
    if (name == "kick") {
      auto kick = std::make_unique<kickDrum>();
      kick->pitch(60.f).decay(2.f).drop(0.f).click(0.f).drive(0.f);
      return kick;
    }
    auto tom = std::make_unique<tomDrum>();
    tom->pitch(80.f).decay(2.f).drop(0.f).noise(0.f);
    return tom;
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("drums: the settings by number and by function (#1599)") {
    for (const std::string& name : NAMES) {
      CAPTURE(name);
      const std::unique_ptr<drum> d = Make(name);
      REQUIRE(d->settings() > drum::FIRST_OWN);
      CHECK(std::string(d->setting(drum::PITCH).name) == "pitch");
      CHECK(std::string(d->setting(drum::DECAY).name) == "decay");
      CHECK(std::string(d->setting(drum::DYNAMICS).name) == "dynamics");
      CHECK(std::string(d->setting(drum::VARIATION).name) == "variation");
      CHECK(d->variation() == 0.f);
      for (UInt i = 0; i < d->settings(); ++i) {
        CAPTURE(i);
        const drumSetting& s = d->setting(i);
        CHECK(s.lowest < s.highest);
        CHECK(d->get(i) == s.initial);
        d->set(i, s.highest + 1.f);
        CHECK(d->get(i) == s.highest);
        d->set(i, s.lowest - 1.f);
        CHECK(d->get(i) == s.lowest);
        d->set(i, std::numeric_limits<float>::quiet_NaN());
        d->set(i, std::numeric_limits<float>::infinity());
        CHECK(d->get(i) == s.lowest);
      }
      d->set(d->settings(), 3.f); // there is none
      CHECK(d->get(d->settings()) == 0.f);
      CHECK(std::string(d->setting(1000).name) == d->setting(d->settings() - 1).name);
    }

    kickDrum kick;
    kick.pitch(61.f).decay(0.7f).drop(12.f).dropTime(0.2f).click(0.1f).drive(0.9f);
    kick.dynamics(0.3f).variation(0.4f);
    CHECK(kick.pitch() == 61.f);
    CHECK(kick.decay() == 0.7f);
    CHECK(kick.drop() == 12.f);
    CHECK(kick.dropTime() == 0.2f);
    CHECK(kick.click() == 0.1f);
    CHECK(kick.drive() == 0.9f);
    CHECK(kick.dynamics() == 0.3f);
    CHECK(kick.variation() == 0.4f);
    CHECK(std::string(kick.setting(kickDrum::DROP_TIME).name) == "drop_time");
    CHECK(kick.get(kickDrum::DRIVE) == 0.9f);

    snareDrum snare;
    snare.pitch(200.f).decay(0.3f).tone(0.1f).snap(0.2f).snapDecay(0.5f).brightness(0.6f);
    CHECK(snare.pitch() == 200.f);
    CHECK(snare.decay() == 0.3f);
    CHECK(snare.tone() == 0.1f);
    CHECK(snare.snap() == 0.2f);
    CHECK(snare.snapDecay() == 0.5f);
    CHECK(snare.brightness() == 0.6f);
    CHECK(std::string(snare.setting(snareDrum::SNAP_DECAY).name) == "snap_decay");

    tomDrum tom;
    tom.pitch(90.f).decay(0.4f).drop(7.f).noise(0.8f);
    CHECK(tom.pitch() == 90.f);
    CHECK(tom.decay() == 0.4f);
    CHECK(tom.drop() == 7.f);
    CHECK(tom.noise() == 0.8f);

    hiHat hat;
    hat.pitch(500.f).decay(0.6f).metal(0.2f).brightness(0.9f);
    CHECK(hat.pitch() == 500.f);
    CHECK(hat.decay() == 0.6f);
    CHECK(hat.metal() == 0.2f);
    CHECK(hat.brightness() == 0.9f);

    handClap clap;
    clap.pitch(900.f).decay(0.2f).spread(0.02f).bursts(2.6f);
    CHECK(clap.pitch() == 900.f);
    CHECK(clap.decay() == 0.2f);
    CHECK(clap.spread() == 0.02f);
    CHECK(clap.bursts() == 3.f); // a whole number
  }

  TEST_CASE("drums: the decay is that of the setting (#1599)") {
    for (const UInt fs : RATES) {
      const ScopedSampleRate rate(fs);
      CAPTURE(fs);
      const auto check = [](drum& d, double seconds, double from, double window, int hits) {
        CAPTURE(seconds);
        CHECK(DecayOf(d, seconds, from, window, hits) == doctest::Approx(seconds).epsilon(0.1));
      };
      for (const float seconds : {0.05f, 0.5f, 5.f}) {
        // Windows of whole cycles; without a drop, which would not fit them.
        for (const float drive : {0.f, 1.f}) {
          CAPTURE(drive);
          kickDrum kick;
          kick.pitch(200.f).decay(seconds).drop(0.f).click(0.f).drive(drive);
          check(kick, seconds, 0.0, 0.005 * std::max(1.0, std::round(seconds * 2.0)), 1);
        }
        tomDrum tom;
        tom.pitch(200.f).decay(seconds).drop(0.f).noise(0.f);
        // From where the second mode has gone.
        check(tom, seconds, 0.2 * seconds, 0.005 * std::max(1.0, std::round(seconds * 2.0)), 1);
      }
      for (const float seconds : {0.03f, 0.2f, 3.f}) {
        snareDrum skin;
        skin.pitch(400.f).decay(seconds).tone(0.f).snap(0.f);
        check(skin, seconds, 0.0, 0.0025 * std::max(1.0, std::round(seconds * 5.0)), 1);
        snareDrum snares;
        snares.pitch(400.f).decay(0.03f).snapDecay(seconds).snap(1.f);
        if (seconds > 0.1f) check(snares, seconds, 0.03, seconds * 0.05, 8);
        handClap clap;
        clap.pitch(3000.f).decay(seconds);
        check(clap, seconds, 3.0 * static_cast<double>(clap.spread()) + 0.001, seconds * 0.05, 8);
      }
      for (const float seconds : {0.02f, 0.08f, 0.6f, 5.f}) {
        for (const float metal : {0.f, 0.7f, 1.f}) {
          CAPTURE(metal);
          hiHat hat;
          hat.metal(metal).decay(seconds);
          check(hat, seconds, 0.0, seconds * 0.05, seconds > 1.f ? 2 : 8);
        }
      }
    }
  }

  TEST_CASE("drums: the kick and the tom fall to their pitch (#1599)") {
    for (const UInt fs : RATES) {
      const ScopedSampleRate rate(fs);
      CAPTURE(fs);
      for (const float hz : {35.f, 50.f, 120.f}) {
        CAPTURE(hz);
        for (const float drive : {0.f, 1.f}) {
          kickDrum kick;
          kick.pitch(hz).decay(3.f).drive(drive);
          CHECK(std::fabs(CentsOff(Hit(kick, 0.5), 0.08, static_cast<double>(hz))) < 1.0);
        }
        tomDrum tom;
        tom.pitch(hz * 2.f).decay(3.f);
        CHECK(std::fabs(CentsOff(Hit(tom, 0.6), 0.25, static_cast<double>(tom.pitch()))) < 1.0);
      }
      // Where the drop starts. The first cycle is short beside the time of the drop.
      kickDrum kick;
      kick.pitch(100.f).drop(36.f).dropTime(0.5f).click(0.f);
      CHECK(FirstFrequency(Hit(kick, 0.05)) == doctest::Approx(800.0).epsilon(0.02));
      kick.drop(0.f);
      CHECK(FirstFrequency(Hit(kick, 0.05)) == doctest::Approx(100.0).epsilon(0.001));
      kick.drop(12.f).dropTime(0.005f); // over in half of the first cycle
      CHECK(std::fabs(CentsOff(Hit(kick, 0.5), 0.006, 100.0)) < 1.0);
      tomDrum tom;
      tom.pitch(400.f).drop(12.f).noise(0.f).dynamics(1.f);
      CHECK(FirstFrequency(Hit(tom, 0.05, 0.1f)) == doctest::Approx(800.0).epsilon(0.03));
    }
  }

  TEST_CASE("drums: a harder hit is louder and brighter (#1599)") {
    for (const UInt fs : RATES) {
      const ScopedSampleRate rate(fs);
      CAPTURE(fs);
      for (const std::string& name : NAMES) {
        CAPTURE(name);
        const std::unique_ptr<drum> d = Make(name);
        double level = 0.0;
        double centroid = 0.0;
        for (const float velocity : {0.2f, 0.45f, 0.7f, 1.f}) {
          CAPTURE(velocity);
          const double louder = Rms(Hit(*d, 0.3, velocity));
          const double brighter = Centroid(*d, velocity);
          CHECK(louder > 1.5 * level);
          CHECK(brighter > 1.02 * centroid);
          level = louder;
          centroid = brighter;
        }
        // Without dynamics only the level changes.
        d->dynamics(0.f);
        CHECK(Centroid(*d, 0.2f) == doctest::Approx(Centroid(*d, 1.f)).epsilon(0.001));
        // With all of them the difference is larger.
        d->dynamics(1.f);
        CHECK(Centroid(*d, 0.2f) < 0.9 * Centroid(*d, 1.f));
      }
    }
  }

  TEST_CASE("drums: hits of the kick are the same, until there is variation (#1599)") {
    const ScopedSampleRate rate(48000);
    kickDrum kick;
    const std::vector<float> first = Hit(kick, 0.3, 0.8f);
    CHECK(first == Hit(kick, 0.3, 0.8f));
    kick.variation(1.f);
    kick.decay(2.f).click(0.f).drive(0.f);
    double lowest = 1e9;
    double highest = -1e9;
    float softest = 1.f;
    float loudest = 0.f;
    for (int i = 0; i < 40; ++i) {
      const std::vector<float> x = Hit(kick, 0.5);
      const double cents = CentsOff(x, 0.1, 50.0);
      lowest = std::min(lowest, cents);
      highest = std::max(highest, cents);
      softest = std::min(softest, Peak(x));
      loudest = std::max(loudest, Peak(x));
    }
    CHECK(lowest > -101.0);
    CHECK(lowest < -50.0);
    CHECK(highest > 50.0);
    CHECK(highest < 101.0);
    CHECK(loudest < 0.86f);
    CHECK(softest < 0.75f * loudest);
    CHECK(softest > 0.55f * loudest);
  }

  TEST_CASE("drums: a choke is silent within 10 ms and does not click (#1599)") {
    for (const UInt fs : RATES) {
      const ScopedSampleRate rate(fs);
      CAPTURE(fs);
      const auto end = static_cast<std::size_t>(0.01 * fs);
      for (const std::string& name : NAMES) {
        CAPTURE(name);
        const std::unique_ptr<drum> d = Make(name);
        d->set(drum::DECAY, 2.f);
        std::vector<float> x = Hit(*d, 0.05);
        const std::size_t choked = x.size();
        const float before = Peak(x, choked - Samples(0.02));
        CHECK(before > 0.1f);
        d->choke();
        CHECK(d->isActive());
        Append(x, *d, choked + 4 * N);
        CHECK_FALSE(d->isActive());
        CHECK(Peak(x, choked + end) == 0.f);
        CHECK(Peak(x, choked) > 0.f);
        CHECK(Peak(x, choked) <= 1.3f * before);
        d->choke(); // nothing sounds
        CHECK_FALSE(d->isActive());
        // One that is choked before it was heard is never heard.
        d->trigger().choke();
        CHECK_FALSE(d->isActive());
        x.clear();
        Append(x, *d, N);
        CHECK(Peak(x) == 0.f);
      }
      // At every place in the cycle. A cut would be a step of up to 0.8.
      for (const std::string name : {"kick", "tom"}) {
        CAPTURE(name);
        for (int blocks = 8; blocks < 20; ++blocks) {
          CAPTURE(blocks);
          const std::unique_ptr<drum> d = Smooth(name);
          std::vector<float> x = Hit(*d, blocks * static_cast<double>(N) / fs);
          const std::size_t choked = x.size();
          d->choke();
          Append(x, *d, choked + 4 * N);
          CHECK(Sharpest(x, choked - 2) < 6e-4);
        }
      }
    }
  }

  TEST_CASE("drums: a hit during a loud one does not click (#1599)") {
    for (const UInt fs : RATES) {
      const ScopedSampleRate rate(fs);
      CAPTURE(fs);
      for (const std::string name : {"kick", "tom"}) {
        CAPTURE(name);
        for (int blocks = 8; blocks < 20; ++blocks) {
          CAPTURE(blocks);
          const std::unique_ptr<drum> d = Smooth(name);
          const std::unique_ptr<drum> choked = Smooth(name);
          const std::unique_ptr<drum> fresh = Smooth(name);
          for (int i = 0; i < blocks; ++i) {
            d->process();
            choked->process();
            if (i == 0) {
              d->trigger();
              choked->trigger();
            }
          }
          // The new one is what it is after silence, and the old one goes as in a choke.
          d->trigger(0.8f);
          choked->choke();
          fresh->trigger(0.8f);
          for (int i = 0; i < 12; ++i) {
            buffer& out = d->process();
            buffer& old = choked->process();
            buffer& now = fresh->process();
            for (unsigned int k = 0; k < N; ++k)
              REQUIRE(out.getPtr()[k] ==
                      doctest::Approx(old.getPtr()[k] + now.getPtr()[k]).epsilon(1e-6).scale(1.0));
          }
          CHECK_FALSE(choked->isActive());
        }
      }
      // A soft hit in a loud one: the loud one is gone within 10 ms.
      for (const std::string& name : NAMES) {
        CAPTURE(name);
        const std::unique_ptr<drum> d = Make(name);
        d->set(drum::DECAY, 2.f);
        std::vector<float> x = Hit(*d, 0.05);
        const std::size_t again = x.size();
        d->trigger(0.01f);
        Append(x, *d, again + 8 * N);
        CHECK(Peak(x, again + static_cast<std::size_t>(0.01 * fs)) < 2e-4f);
        CHECK(Peak(x, again + static_cast<std::size_t>(0.01 * fs)) > 0.f);
      }
      // A roll that is faster than the fade.
      for (const std::string& name : NAMES) {
        CAPTURE(name);
        const std::unique_ptr<drum> d = Make(name);
        std::vector<float> x;
        for (int i = 0; i < 40; ++i) {
          d->trigger();
          buffer& block = d->process(37);
          x.insert(x.end(), block.getPtr(), block.getPtr() + block.getLength());
        }
        CHECK(x.size() == 40 * 37);
        CHECK(Peak(x) < 8.f); // up to eight of them fade out at once
        d->clear();
        CHECK_FALSE(d->isActive());
      }
    }
  }

  TEST_CASE("drums: the kick at full drive makes no false tones (#1599)") {
    constexpr std::size_t SIZE = 32768;
    for (const UInt fs : RATES) {
      const ScopedSampleRate rate(fs);
      CAPTURE(fs);
      for (const float hz : {50.3f, 163.7f, 397.3f}) {
        CAPTURE(hz);
        kickDrum kick;
        kick.pitch(hz).decay(5.f).drive(1.f);
        const std::vector<float> x = Hit(kick, 1.0);
        const std::vector<double> bins = TestHelpers::spectrum(
            x.data() + Samples(0.09), SIZE, TestHelpers::Window::BLACKMAN_HARRIS);
        const double loudest = *std::max_element(bins.begin(), bins.end());
        const double width = static_cast<double>(fs) / static_cast<double>(SIZE);
        double wrong = 0.0;
        double third = 0.0;
        for (std::size_t i = 0; i < bins.size(); ++i) {
          const double partial = static_cast<double>(i) * width / static_cast<double>(hz);
          const double nearest = std::round(partial);
          const bool harmonic =
              nearest > 0.0 && std::fabs(partial - nearest) * static_cast<double>(hz) < 8.0 * width;
          if (!harmonic) wrong = std::max(wrong, bins[i]);
          if (harmonic && nearest == 3.0) third = std::max(third, bins[i]);
        }
        CHECK(Decibels(wrong / loudest) < -60.0);
        CHECK(Decibels(third / loudest) > -14.0); // it does clip
      }
    }
  }

  TEST_CASE("drums: they end, and then there is exact silence (#1599)") {
    for (const UInt fs : RATES) {
      const ScopedSampleRate rate(fs);
      CAPTURE(fs);
      for (const std::string& name : NAMES) {
        CAPTURE(name);
        const std::unique_ptr<drum> d = Make(name);
        CHECK_FALSE(d->isActive());
        d->trigger(0.f).trigger(-1.f).trigger(std::numeric_limits<float>::quiet_NaN());
        CHECK_FALSE(d->isActive());
        d->set(drum::DECAY, 0.3f);
        d->trigger();
        std::vector<float> x;
        while (d->isActive() && x.size() < 2 * fs)
          Append(x, *d, x.size() + N);
        CHECK_FALSE(d->isActive());
        // At -100 dB, so after 100 / 60 of the longest decay. The clap starts late.
        const double seconds = static_cast<double>(x.size()) / fs;
        CHECK(seconds > 0.49);
        CHECK(seconds < 0.56);
        CHECK(Peak(x) > 0.3f);
        CHECK(Peak(x) <= 1.05f);
        CHECK(Peak(x, x.size() - N) < 1e-4f);
        x.clear();
        Append(x, *d, 4 * N);
        CHECK(Peak(x) == 0.f);
      }
    }
  }

  TEST_CASE("drums: there is no constant offset (#1599)") {
    const ScopedSampleRate rate(48000);
    for (const std::string& name : NAMES) {
      CAPTURE(name);
      const std::unique_ptr<drum> d = Make(name);
      d->seed(3);
      d->set(drum::DECAY, 3.f);
      if (name == "kick") d->set(kickDrum::DRIVE, 1.f);
      const std::vector<float> x = Hit(*d, 1.2);
      double sum = 0.0;
      for (std::size_t i = Samples(0.2); i < Samples(1.2); ++i)
        sum += x[i];
      CHECK(std::fabs(sum) / static_cast<double>(Samples(1.0)) < 2e-3);
    }
  }

  TEST_CASE("drums: a full hit peaks near 1 at every setting (#1599)") {
    const ScopedSampleRate rate(TestHelpers::rateOfRun());
    for (const std::string& name : NAMES) {
      CAPTURE(name);
      const std::unique_ptr<drum> d = Make(name);
      float loudest = 0.f;
      // NOLINTNEXTLINE(bugprone-random-generator-seed,cert-msc51-cpp): repeatable, seeded below
      std::mt19937 random;
      for (int hit = 0; hit < 4000; ++hit) {
        CAPTURE(hit);
        if (hit % 200 == 0) {
          const auto seed = static_cast<std::uint32_t>(hit / 200);
          d->seed(seed);
          random.seed(seed);
        }
        // At a corner of its settings, that also move while it sounds.
        for (int part = 0; part < 3; ++part) {
          for (UInt i = 0; i < d->settings(); ++i) {
            const drumSetting& s = d->setting(i);
            // Not a std::uniform_int_distribution: what that gives depends on the standard
            // library, and the generator is the same everywhere.
            const auto where = random() % 4;
            d->set(i, where == 0 ? s.lowest : where == 1 ? s.highest : s.initial);
          }
          if (part == 0) d->clear().trigger();
          std::vector<float> x;
          Append(x, *d, 2 * N);
          REQUIRE(std::all_of(x.begin(), x.end(), [](float s) { return std::isfinite(s); }));
          loudest = std::max(loudest, Peak(x));
        }
      }
      CHECK(loudest > 0.7f);
      CHECK(loudest < 1.6f); // the noise has rare peaks
    }
  }

  TEST_CASE("drums: a seed repeats the output (#1599)") {
    const ScopedSampleRate rate(44100);
    for (const std::string& name : NAMES) {
      CAPTURE(name);
      const auto play = [](drum& d) {
        d.variation(0.5f);
        std::vector<float> x;
        for (const float velocity : {1.f, 0.5f, 0.8f}) {
          d.trigger(velocity);
          Append(x, d, x.size() + 20 * N);
        }
        return x;
      };
      const std::unique_ptr<drum> d = Make(name);
      const std::unique_ptr<drum> other = Make(name);
      d->seed(42);
      other->seed(42);
      const std::vector<float> x = play(*d);
      CHECK(x == play(*other));
      other->clear().seed(43);
      CHECK_FALSE(x == play(*other));
      YSE::RandomSeed(5);
      const std::vector<float> y = play(*Make(name));
      const std::vector<float> z = play(*Make(name)); // another one of the same kind
      CHECK_FALSE(y == z);
      YSE::RandomSeed(5);
      CHECK(y == play(*Make(name)));
      CHECK(z == play(*Make(name)));
    }
  }

  TEST_CASE("drums: the level does not depend on the sample rate or the pitch (#1599)") {
    for (const std::string name : {"snare", "hat", "clap"}) {
      CAPTURE(name);
      const auto level = [name](UInt fs, bool high) {
        const ScopedSampleRate rate(fs);
        const std::unique_ptr<drum> d = Make(name);
        d->seed(11);
        d->set(drum::DECAY, 1.f);
        if (high) d->set(drum::PITCH, 1.5f * d->get(drum::PITCH));
        return Decibels(Rms(Hit(*d, 0.5)));
      };
      const double normal = level(48000, false);
      CHECK(std::fabs(level(44100, false) - normal) < 1.0);
      CHECK(std::fabs(level(96000, false) - normal) < 1.5);
      CHECK(std::fabs(level(192000, false) - normal) < 1.5);
      CHECK(std::fabs(level(48000, true) - normal) < 1.5);
    }
  }

  TEST_CASE("drums: a new sample rate during a hit (#1599)") {
    for (const std::string& name : NAMES) {
      CAPTURE(name);
      const ScopedSampleRate rate(192000);
      const std::unique_ptr<drum> d = Make(name);
      std::vector<float> x = Hit(*d, 0.02);
      d->trigger();
      Append(x, *d, x.size() + N);
      YSE::SAMPLERATE = 22050;
      d->trigger();
      Append(x, *d, x.size() + 8 * N);
      CHECK(std::all_of(x.begin(), x.end(), [](float s) { return std::isfinite(s); }));
      CHECK(Peak(x) < 3.f);
    }
  }

  TEST_CASE("drums: playing allocates nothing (#1599)") {
    const ScopedSampleRate rate(48000);
    std::vector<std::unique_ptr<drum>> all;
    for (const std::string& name : NAMES)
      all.push_back(Make(name));
    const TestHelpers::ProbeScope probe;
    for (const std::unique_ptr<drum>& d : all) {
      d->trigger(0.9f);
      d->process();
      d->process(50);
      d->variation(1.f).set(drum::PITCH, 333.f);
      d->trigger();
      d->process();
      d->process(100000); // no more than a block
      d->choke();
      d->process();
      d->clear();
    }
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

  // Writes nothing without YSE_DRUM_WAV.
  TEST_CASE("drums: a WAV for listening (#1599)") {
    const char* const file = std::getenv("YSE_DRUM_WAV");
    if (file == nullptr) return;
    const ScopedSampleRate rate(48000);
    std::vector<float> out;
    const auto mix = [&out](drum& d, double at, float velocity, double seconds, float gain) {
      std::vector<float> x = Hit(d, seconds, velocity);
      d.choke(); // so that a long one does not end in a click
      Append(x, d, x.size() + Samples(0.01));
      const std::size_t start = Samples(at);
      if (out.size() < start + x.size()) out.resize(start + x.size(), 0.f);
      for (std::size_t i = 0; i < x.size(); ++i)
        out[start + i] += gain * x[i];
    };

    // A pattern of four bars, at 110 BPM in sixteenths.
    kickDrum kick;
    snareDrum snare;
    tomDrum tom;
    hiHat closed;
    hiHat open;
    handClap clap;
    kick.pitch(48.f).decay(0.45f).variation(0.1f);
    snare.variation(0.15f);
    open.decay(0.45f);
    closed.variation(0.2f);
    const double step = 60.0 / 110.0 / 4.0;
    for (int bar = 0; bar < 4; ++bar) {
      const double start = 16.0 * step * bar;
      for (const int s : {0, 6, 10})
        mix(kick, start + s * step, s == 0 ? 1.f : 0.8f, 1.0, 0.5f);
      for (const int s : {4, 12})
        mix(snare, start + s * step, 0.95f, 0.6, 0.4f);
      if (bar % 2 == 1) mix(clap, start + 12 * step, 0.9f, 0.7, 0.4f);
      for (int s = 0; s < 16; ++s) {
        if (s == 14)
          mix(open, start + s * step, 0.8f, 0.2, 0.3f);
        else
          mix(closed, start + s * step, s % 4 == 2 ? 0.9f : 0.5f, 0.2, 0.3f);
      }
      if (bar == 3)
        for (int s = 0; s < 6; ++s) {
          tom.pitch(s < 2 ? 165.f : s < 4 ? 120.f : 85.f);
          mix(tom, start + (10 + s) * step, 0.9f, 0.9, 0.4f);
        }
    }

    // Each setting of each drum, from low to high, while the others keep their default.
    double at = static_cast<double>(out.size()) / YSE::SAMPLERATE + 0.5;
    for (const std::string& name : NAMES) {
      const std::unique_ptr<drum> d = Make(name);
      for (const float velocity : {0.25f, 0.5f, 0.75f, 1.f}) {
        mix(*d, at, velocity, 0.45, 0.6f);
        at += 0.45;
      }
      at += 0.4;
      for (UInt i = 0; i < d->settings(); ++i) {
        if (i == drum::DYNAMICS || i == drum::VARIATION) continue;
        const drumSetting& s = d->setting(i);
        for (int n = 0; n <= 5; ++n) {
          const float part = static_cast<float>(n) / 5.f;
          const bool even = s.lowest > 0.f && !s.whole; // in equal ratios
          d->set(i, even ? s.lowest * std::pow(s.highest / s.lowest, part)
                         : s.lowest + part * (s.highest - s.lowest));
          const double length = i == drum::DECAY && n > 3 ? 1.5 : 0.45;
          mix(*d, at, 1.f, length, 0.6f);
          at += length;
        }
        d->set(i, s.initial);
        at += 0.4;
      }
    }
    CHECK(Peak(out) <= 1.f);
    SndfileHandle wav(file, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_PCM_24, 1, 48000);
    REQUIRE(wav.error() == 0);
    CHECK(wav.writef(out.data(), static_cast<sf_count_t>(out.size())) ==
          static_cast<sf_count_t>(out.size()));
  }

} // TEST_SUITE("dsp")
