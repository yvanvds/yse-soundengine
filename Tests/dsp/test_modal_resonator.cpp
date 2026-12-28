// Tests for YSE::DSP::modalResonator (YseEngine/dsp/physical/modalResonator.hpp), the
// resonances behind ~modal and SYNTH::modalVoice (issue #1595): the modes of each
// table, their decay, what the position and the mallet do, a signal through it as a
// body, that nothing makes it run away or click, and that processing allocates
// nothing. The numbers are measured on the output, at 44.1 and 48 kHz.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <functional>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <vector>
#include "dsp/physical/modalResonator.hpp"
#include "dsp/physical/stringModel.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"

using TestHelpers::ScopedSampleRate;
using namespace YSE::DSP;

namespace {
  constexpr unsigned int N = YSE::STANDARD_BUFFERSIZE;
  constexpr double PI = 3.14159265358979323846;
  constexpr UInt RATES[] = {44100, 48000};

  void Append(std::vector<float>& to, buffer& block) {
    to.insert(to.end(), block.getPtr(), block.getPtr() + block.getLength());
  }

  std::vector<float> Ring(modalResonator& resonator, double seconds) {
    const auto samples = static_cast<std::size_t>(seconds * YSE::SAMPLERATE);
    std::vector<float> out;
    out.reserve(samples + N);
    while (out.size() < samples)
      Append(out, resonator());
    return out;
  }

  // The part of `x` at `hz`, in a Hann window of `length` samples from `start`.
  std::complex<double> At(const std::vector<float>& x, std::size_t start, std::size_t length,
                          double hz) {
    REQUIRE(start + length <= x.size());
    const std::complex<double> turn = std::polar(1.0, -2.0 * PI * hz / YSE::SAMPLERATE);
    const std::complex<double> window = std::polar(1.0, 2.0 * PI / static_cast<double>(length));
    std::complex<double> phase = std::polar(1.0, -2.0 * PI * hz * static_cast<double>(start) /
                                                     static_cast<double>(YSE::SAMPLERATE));
    std::complex<double> w = 1.0;
    std::complex<double> sum = 0.0;
    for (std::size_t i = 0; i < length; ++i) {
      sum += static_cast<double>(x[start + i]) * (0.5 - 0.5 * w.real()) * phase;
      phase *= turn;
      w *= window;
    }
    return sum * (4.0 / static_cast<double>(length));
  }

  double Level(const std::vector<float>& x, double start, double length, double hz) {
    return std::abs(At(x, static_cast<std::size_t>(start * YSE::SAMPLERATE),
                       static_cast<std::size_t>(length * YSE::SAMPLERATE), hz));
  }

  double Decibels(double ratio) {
    return 20.0 * std::log10(ratio + 1e-20);
  }

  // How many cents the partial near `hz` is off it: from the turn of its phase
  // between two windows, first close together and then further apart.
  double CentsOff(const std::vector<float>& x, double start, double length, double hz) {
    const auto from = static_cast<std::size_t>(start * YSE::SAMPLERATE);
    const auto size = static_cast<std::size_t>(length * YSE::SAMPLERATE);
    double found = hz;
    for (const double apart : {0.01, 0.05, 0.25}) {
      const auto step = static_cast<std::size_t>(apart * YSE::SAMPLERATE);
      const double turned = std::arg(At(x, from + step, size, found) / At(x, from, size, found));
      found += turned * YSE::SAMPLERATE / (2.0 * PI * static_cast<double>(step));
    }
    return 1200.0 * std::log2(found / hz);
  }

  // The seconds in which the partial at `hz` falls by 60 dB, from its level in two
  // windows.
  double DecayOf(const std::vector<float>& x, double first, double second, double length,
                 double hz) {
    return 60.0 * (second - first) /
           Decibels(Level(x, first, length, hz) / Level(x, second, length, hz));
  }

  float Peak(buffer& b) {
    float peak = 0.f;
    for (unsigned int i = 0; i < b.getLength(); ++i)
      peak = std::max(peak, std::fabs(b.getPtr()[i]));
    return peak;
  }

  bool Finite(buffer& b) {
    return std::all_of(b.getPtr(), b.getPtr() + b.getLength(),
                       [](float sample) { return std::isfinite(sample); });
  }

  double Rms(const std::vector<float>& x, std::size_t start, std::size_t length) {
    REQUIRE(start + length <= x.size());
    double sum = 0.0;
    for (std::size_t i = start; i < start + length; ++i)
      sum += static_cast<double>(x[i]) * static_cast<double>(x[i]);
    return std::sqrt(sum / static_cast<double>(length));
  }

  // One mode of its own, at `hz` and as loud as a full strike makes it.
  void Single(modalResonator& resonator, float hz) {
    resonator.table(MODAL_OWN).mode(0, {1.f, 1.f, 1.f}).modes(1).frequency(hz).hardness(1.f);
  }

  // Checks that the modes of the table are in `x`, where the table has them. Skips a
  // mode that hardly moves at this place, and one so close to the next that a window
  // of 0.4 s sees them as one. Returns how many it checked.
  int CheckModes(const std::vector<float>& x, MODAL_TABLE table, double hz, double place,
                 UInt modes) {
    int checked = 0;
    for (UInt i = 0; i < modes; ++i) {
      const modalMode mode = modalResonator::tableMode(table, i);
      const double at = hz * mode.ratio;
      if (at > 0.42 * YSE::SAMPLERATE) break;
      const float level = mode.level * modalResonator::shape(table, i, static_cast<float>(place));
      if (std::fabs(level) < 0.01f) continue;
      const auto near = [&](UInt other) {
        return std::fabs(hz * modalResonator::tableMode(table, other).ratio - at) < 25.0;
      };
      if ((i > 0 && near(i - 1)) || (i + 1 < modalResonator::MAX_MODES && near(i + 1))) continue;
      CAPTURE(i);
      CAPTURE(at);
      // The issue asks for 5 cents.
      CHECK(std::fabs(CentsOff(x, 0.1, 0.4, at)) < 0.5);
      // A peak: higher than what is a little beside it.
      const double height = Level(x, 0.1, 0.4, at);
      CHECK(height > 4.0 * Level(x, 0.1, 0.4, at - 12.0));
      CHECK(height > 4.0 * Level(x, 0.1, 0.4, at + 12.0));
      ++checked;
    }
    return checked;
  }

  // Where the middle of the spectrum is, of the modes of an ideal string.
  double Centroid(const std::vector<float>& x, double hz) {
    double sum = 0.0;
    double weighted = 0.0;
    for (int n = 1; n <= 40; ++n) {
      const double level = Level(x, 0.02, 0.1, hz * n);
      sum += level;
      weighted += level * n * hz;
    }
    return weighted / sum;
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("modal: the tables have the ratios of the literature (#1595)") {
    const auto check = [](MODAL_TABLE table, const std::vector<double>& ratios) {
      for (std::size_t i = 0; i < ratios.size(); ++i) {
        CAPTURE(table);
        CAPTURE(i);
        CHECK(modalResonator::tableMode(table, static_cast<UInt>(i)).ratio ==
              doctest::Approx(ratios[i]).epsilon(0.0005));
      }
    };
    check(MODAL_STRING, {1, 2, 3, 4, 5});
    check(MODAL_BAR, {1, 2.7565, 5.4039, 8.9330, 13.3443}); // a free bar
    check(MODAL_MARIMBA, {1, 4, 10});
    check(MODAL_BELL, {0.5, 1, 1.2, 1.5, 2, 3}); // hum, prime, tierce, quint, nominal, twelfth
    check(MODAL_PLATE, {1, 5.7 / 2.7, 7.8 / 2.7, 10.7 / 2.7, 10.8 / 2.7});
    check(MODAL_MEMBRANE, {1, 1.5933, 2.1355, 2.2954, 2.6531, 2.9173, 3.1555, 3.5001});
    check(MODAL_GLASS, {1, 2.2913, 4.2553, 6.8283});
    check(MODAL_BOX, {1, 2, 2 * 3.28 / 1.57});
    for (int t = 0; t < MODAL_OWN; ++t) {
      CAPTURE(t);
      const auto table = static_cast<MODAL_TABLE>(t);
      for (UInt i = 0; i < modalResonator::MAX_MODES; ++i) {
        CAPTURE(i);
        const modalMode mode = modalResonator::tableMode(table, i);
        CHECK(mode.level > 0.f);
        CHECK(mode.level < 1.f);
        CHECK(mode.decay > 0.f);
        CHECK(mode.decay <= 2.f);
        if (i > 0) CHECK(mode.ratio > modalResonator::tableMode(table, i - 1).ratio);
        for (int place = 0; place <= 100; ++place) {
          const float shape = modalResonator::shape(table, i, static_cast<float>(place) * 0.01f);
          REQUIRE(std::fabs(shape) < 1.01f);
        }
      }
    }
    CHECK(modalResonator::tableMode(MODAL_OWN, 0).level == 0.f);
    CHECK(modalResonator::tableMode(MODAL_BAR, 64).level == 0.f);
    CHECK(modalResonator::shape(MODAL_BAR, 64, 0.f) == 0.f);
    // A bar moves most at its ends, and its even modes are still in the middle. A plain
    // bar rests where its first mode does not move, at 22.4 % of the length.
    CHECK(modalResonator::shape(MODAL_BAR, 0, 0.f) == doctest::Approx(1.f).epsilon(0.001));
    CHECK(modalResonator::shape(MODAL_BAR, 1, 1.f) == doctest::Approx(-1.f).epsilon(0.001));
    CHECK(std::fabs(modalResonator::shape(MODAL_BAR, 1, 0.5f)) < 1e-4f);
    CHECK(std::fabs(modalResonator::shape(MODAL_BAR, 0, 0.2242f)) < 1e-3f);
    // A skin that is struck in the middle only has the modes without a nodal diameter.
    CHECK(modalResonator::shape(MODAL_MEMBRANE, 0, 0.5f) == doctest::Approx(1.f));
    CHECK(std::fabs(modalResonator::shape(MODAL_MEMBRANE, 1, 0.5f)) < 1e-4f);
    CHECK(std::fabs(modalResonator::shape(MODAL_MEMBRANE, 0, 0.f)) < 1e-4f);
  }

  TEST_CASE("modal: a strike, and an impulse at the input, ring at the modes of the table "
            "(#1595)") {
    for (const UInt sampleRate : RATES) {
      ScopedSampleRate rate(sampleRate);
      for (int t = 0; t < MODAL_OWN; ++t) {
        for (const bool struck : {true, false}) {
          CAPTURE(sampleRate);
          CAPTURE(t);
          CAPTURE(struck);
          const auto table = static_cast<MODAL_TABLE>(t);
          const float hz = table == MODAL_BELL ? 440.f : 220.f;
          modalResonator resonator;
          resonator.table(table).frequency(hz).decay(20.f).brightness(1.f).hardness(1.f);
          resonator.position(0.17f).modes(32);
          std::vector<float> out;
          if (struck) {
            resonator.strike();
          } else {
            buffer in(N);
            in = 0.f;
            in.getPtr()[5] = 100.f;
            Append(out, resonator(in));
          }
          const std::vector<float> rest = Ring(resonator, 0.8);
          out.insert(out.end(), rest.begin(), rest.end());
          CHECK(CheckModes(out, table, hz, 0.17, 32) >= 6);
        }
      }
    }
  }

  TEST_CASE("modal: a mode falls by 60 dB in the time that is set, from 20 ms to 20 s "
            "(#1595)") {
    struct Case {
      float decay;
      float hz;
    };
    const Case cases[] = {{0.02f, 2000.f}, {0.02f, 9000.f}, {0.2f, 200.f},
                          {0.2f, 6000.f},  {2.f, 60.f},     {2.f, 5000.f},
                          {20.f, 60.f},    {20.f, 1000.f},  {20.f, 12000.f}};
    for (const UInt sampleRate : {44100u, 48000u, 192000u}) {
      ScopedSampleRate rate(sampleRate);
      for (const Case& c : cases) {
        CAPTURE(sampleRate);
        CAPTURE(c.decay);
        CAPTURE(c.hz);
        modalResonator resonator;
        Single(resonator, c.hz);
        resonator.decay(c.decay).strike();
        const double window = std::max(0.2 * c.decay, 4.0 / c.hz) / (c.decay > 10.f ? 10.0 : 1.0);
        const double apart = c.decay * (c.decay > 10.f ? 0.15 : 0.5);
        const std::vector<float> out = Ring(resonator, 0.002 + apart + window + 0.01);
        // The issue asks for 5 %.
        CHECK(DecayOf(out, 0.002, 0.002 + apart, window, c.hz) ==
              doctest::Approx(c.decay).epsilon(0.02));
      }
    }
  }

  TEST_CASE("modal: the high modes die by the formula of the brightness (#1595)") {
    ScopedSampleRate rate(48000);
    for (const float brightness : {0.3f, 0.6f, 1.f}) {
      CAPTURE(brightness);
      modalResonator resonator;
      resonator.table(MODAL_STRING).frequency(200.f).decay(2.f).brightness(brightness);
      resonator.modes(6).hardness(1.f).strike();
      const std::vector<float> out = Ring(resonator, 0.6);
      const double tilt = std::pow(10.0, 1.0 - 5.0 * brightness);
      for (const int n : {1, 2, 4}) {
        CAPTURE(n);
        const double expected = 2.0 * (1.0 + tilt) / (1.0 + tilt * n * n);
        CHECK(DecayOf(out, 0.01, 0.25, 0.1, 200.0 * n) == doctest::Approx(expected).epsilon(0.03));
      }
    }
  }

  TEST_CASE("modal: the position leaves out the modes that do not move there (#1595)") {
    ScopedSampleRate rate(44100);
    for (const bool struck : {true, false}) {
      CAPTURE(struck);
      modalResonator resonator;
      resonator.table(MODAL_STRING).frequency(200.f).decay(3.f).brightness(1.f).hardness(1.f);
      resonator.position(0.5f);
      buffer in(N);
      in = 0.f;
      if (struck) {
        resonator.strike();
      } else {
        in.getPtr()[0] = 100.f;
      }
      std::vector<float> out;
      Append(out, resonator(in));
      const std::vector<float> rest = Ring(resonator, 0.4);
      out.insert(out.end(), rest.begin(), rest.end());
      for (const int even : {2, 4, 6, 8}) {
        CAPTURE(even);
        CHECK(Level(out, 0.05, 0.3, 200.0 * even) <
              0.001 * Level(out, 0.05, 0.3, 200.0 * (even - 1)));
      }
    }
  }

  TEST_CASE("modal: a softer mallet and a softer strike are duller (#1595)") {
    for (const UInt sampleRate : RATES) {
      ScopedSampleRate rate(sampleRate);
      const auto centroid = [](float hardness, float velocity) {
        modalResonator resonator;
        resonator.table(MODAL_STRING).frequency(220.f).brightness(1.f).hardness(hardness);
        resonator.strike(velocity);
        return Centroid(Ring(resonator, 0.15), 220.0);
      };
      const double middle = centroid(0.5f, 1.f);
      CHECK(centroid(0.f, 1.f) < 0.7 * middle);
      CHECK(centroid(1.f, 1.f) > 1.4 * middle);
      CHECK(centroid(0.5f, 0.2f) < 0.9 * middle);
      CHECK(centroid(0.5f, 0.6f) < middle);
      CHECK(centroid(0.5f, 0.6f) > centroid(0.5f, 0.2f));
    }
  }

  TEST_CASE("modal: the level of a strike, for each table over the whole range (#1595)") {
    ScopedSampleRate rate(48000);
    for (int t = 0; t < MODAL_OWN; ++t) {
      for (const float hz : {50.f, 300.f, 2000.f}) {
        for (const float hardness : {0.f, 1.f}) {
          CAPTURE(t);
          CAPTURE(hz);
          CAPTURE(hardness);
          modalResonator resonator;
          resonator.table(static_cast<MODAL_TABLE>(t)).frequency(hz).hardness(hardness).strike();
          float peak = 0.f;
          for (int i = 0; i < 20; ++i)
            peak = std::max(peak, Peak(resonator()));
          CHECK(peak > 0.05f);
          CHECK(peak < 1.1f);
        }
      }
    }
    // A mode of level 1 swings to 1, and a strike at half the velocity to half.
    modalResonator one;
    Single(one, 300.f);
    one.decay(20.f).strike();
    CHECK(Level(Ring(one, 0.2), 0.05, 0.1, 300.0) == doctest::Approx(1.0).epsilon(0.03));
    one.clear().strike(0.5f);
    CHECK(Level(Ring(one, 0.2), 0.05, 0.1, 300.0) == doctest::Approx(0.5).epsilon(0.03));

    modalResonator resonator;
    resonator.strike(0.f).strike(-1.f).strike(std::numeric_limits<float>::quiet_NaN());
    CHECK(resonator.quiet());
    CHECK(Peak(resonator()) == 0.f);
  }

  TEST_CASE("modal: a strike adds to what rings, and never gets louder than LOUDEST (#1595)") {
    ScopedSampleRate rate(48000);
    modalResonator both;
    modalResonator first;
    modalResonator second;
    for (modalResonator* resonator : {&both, &first, &second})
      resonator->table(MODAL_BELL).frequency(330.f).decay(5.f).strike(0.5f);
    second.clear();
    float together = 0.f;
    for (int block = 0; block < 60; ++block) {
      if (block == 20) {
        both.strike(0.7f);
        second.strike(0.7f);
      }
      if (block == 21) { // the mallet of the last one may still be there
        both.strike(0.3f);
        second.strike(0.3f);
      }
      buffer& sum = both();
      buffer& a = first();
      buffer& b = second();
      for (unsigned int i = 0; i < N; ++i)
        together = std::max(together, std::fabs(sum.getPtr()[i] - a.getPtr()[i] - b.getPtr()[i]));
    }
    CHECK(together < 1e-5f);

    both.decay(60.f);
    float peak = 0.f;
    for (int block = 0; block < 400; ++block) {
      both.strike().strike().strike().strike().strike().strike();
      buffer& out = both();
      REQUIRE(Finite(out));
      peak = std::max(peak, Peak(out));
    }
    CHECK(peak > 0.7f * modalResonator::LOUDEST);
    CHECK(peak <= modalResonator::LOUDEST);
  }

  TEST_CASE("modal: modes over 0.45 times the sample rate are silent, not folded back "
            "(#1595)") {
    for (const UInt sampleRate : RATES) {
      CAPTURE(sampleRate);
      ScopedSampleRate rate(sampleRate);
      const auto hz = static_cast<float>(0.3 * sampleRate);
      modalResonator resonator;
      resonator.table(MODAL_STRING).brightness(1.f).hardness(1.f).decay(60.f);
      resonator.frequency(hz).strike();
      const std::vector<float> out = Ring(resonator, 0.3);
      const double heard = Level(out, 0.05, 0.2, hz);
      CHECK(heard > 0.01);
      CHECK(Rms(out, 2000, 8000) == doctest::Approx(heard / std::sqrt(2.0)).epsilon(0.001));

      // One that goes there while it rings fades out.
      modalResonator single;
      Single(single, 3000.f);
      single.decay(20.f).strike();
      Ring(single, 0.1);
      single.mode(0, {20.f, 1.f, 1.f});
      Ring(single, 0.1);
      CHECK(single.quiet());
    }
    ScopedSampleRate rate(44100);
    modalResonator resonator;
    resonator.frequency(20000.f).strike();
    CHECK(Peak(resonator()) == 0.f);
  }

  TEST_CASE("modal: a signal through it keeps its pitch, and is as loud as the mode (#1595)") {
    for (const UInt sampleRate : RATES) {
      ScopedSampleRate rate(sampleRate);
      const auto play = [](modalResonator& body, double hz) {
        buffer in(N);
        std::vector<float> out;
        for (unsigned int k = 0; out.size() < 0.8 * YSE::SAMPLERATE; ++k) {
          for (unsigned int i = 0; i < N; ++i)
            in.getPtr()[i] =
                static_cast<float>(0.5 * std::sin(2.0 * PI * hz * (k * N + i) / YSE::SAMPLERATE));
          Append(out, body(in));
        }
        return out;
      };
      for (const double hz : {110.0, 330.0, 1234.5}) {
        CAPTURE(sampleRate);
        CAPTURE(hz);
        modalResonator box;
        box.table(MODAL_BOX).frequency(100.f).decay(0.3f);
        const std::vector<float> out = play(box, hz);
        CHECK(std::fabs(CentsOff(out, 0.3, 0.2, hz)) < 0.01);
        const double level = Level(out, 0.3, 0.4, hz);
        CHECK(level > 0.001);
        CHECK(level < 0.5);
        // Nothing else comes out.
        const auto start = static_cast<std::size_t>(0.4 * YSE::SAMPLERATE);
        CHECK(Rms(out, start, start / 2) == doctest::Approx(level / std::sqrt(2.0)).epsilon(0.02));
      }
      // At the frequency of a mode it comes out at the level of the mode.
      for (const float decay : {0.05f, 0.3f}) {
        CAPTURE(decay);
        modalResonator one;
        Single(one, 400.f);
        one.decay(decay);
        CHECK(Level(play(one, 400.0), 0.5, 0.2, 400.0) == doctest::Approx(0.5).epsilon(0.03));
        one.clear();
        CHECK(Level(play(one, 4000.0), 0.5, 0.2, 4000.0) < 0.05);
        one.clear();
        CHECK(Level(play(one, 40.0), 0.5, 0.2, 40.0) < 0.05);
      }
    }
  }

  TEST_CASE("modal: a string through the box is in tune, and sounds like the box (#1595)") {
    for (const UInt sampleRate : RATES) {
      CAPTURE(sampleRate);
      ScopedSampleRate rate(sampleRate);
      stringModel string;
      string.frequency(196.f).decay(4.f).brightness(0.8f).pluck();
      modalResonator box;
      box.table(MODAL_BOX).frequency(98.f).decay(0.3f);
      std::vector<float> dry;
      std::vector<float> out;
      while (out.size() < 0.8 * sampleRate) {
        buffer& played = string();
        Append(dry, played);
        Append(out, box(played));
      }
      std::vector<double> gains;
      for (const int n : {1, 2, 3, 4, 5}) {
        CAPTURE(n);
        // What the string itself is off its formula does not count.
        const double off = CentsOff(dry, 0.1, 0.4, 196.0 * n);
        CHECK(std::fabs(CentsOff(out, 0.1, 0.4, 196.0 * n) - off) < 0.5);
        gains.push_back(Level(out, 0.1, 0.4, 196.0 * n) / Level(dry, 0.1, 0.4, 196.0 * n));
      }
      // The first partial is on the second mode of the box. The body does not treat
      // all of them the same.
      const auto [least, most] = std::minmax_element(gains.begin(), gains.end());
      CHECK(*most > 2.0 * *least);
      CHECK(Rms(out, 5000, 10000) > 0.01);
    }
  }

  TEST_CASE("modal: a setting that changes while it rings gives no click (#1595)") {
    using Change = std::function<void(modalResonator&, int)>; // at each block
    struct Case {
      std::string name;
      Change change;
    };
    const auto once = [](const std::function<void(modalResonator&)>& set) {
      return [set](modalResonator& resonator, int block) {
        if (block == 0) set(resonator);
      };
    };
    const Case cases[] = {
        {"bend up", once([](modalResonator& r) { r.frequency(r.frequency() * 1.1225f); })},
        {"bend down", once([](modalResonator& r) { r.frequency(r.frequency() / 1.1225f); })},
        {"octave up", once([](modalResonator& r) { r.frequency(r.frequency() * 2.f); })},
        {"octave down", once([](modalResonator& r) { r.frequency(r.frequency() / 2.f); })},
        {"glide",
         [](modalResonator& r, int block) {
           if (block < 100) r.frequency(r.frequency() * std::exp2(0.01f));
         }},
        {"structure", once([](modalResonator& r) { r.structure(1.f); })},
        {"morph",
         [](modalResonator& r, int block) { r.structure(static_cast<float>(block) * 0.01f); }},
        {"table", once([](modalResonator& r) { r.table(MODAL_GLASS); })},
        {"position", once([](modalResonator& r) { r.position(0.5f); })},
        {"longer", once([](modalResonator& r) { r.decay(60.f); })},
        {"bright", once([](modalResonator& r) { r.brightness(1.f); })},
        {"decay", once([](modalResonator& r) { r.decay(0.1f); })},
        {"dull", once([](modalResonator& r) { r.brightness(0.f); })},
        {"damping", once([](modalResonator& r) { r.damping(1.f); })},
        {"modes", once([](modalResonator& r) { r.modes(1); })},
        {"spread", once([](modalResonator& r) { r.spread(1.f); })},
    };
    // The fourth difference takes away the low modes that are left after a second, and
    // leaves a click: a jump of h in the signal is 3h in it.
    const auto roughness = [](const std::vector<float>& x) {
      float most = 0.f;
      for (std::size_t i = 4; i < x.size(); ++i)
        most = std::max(
            most, std::fabs(x[i] - 4.f * x[i - 1] + 6.f * x[i - 2] - 4.f * x[i - 3] + x[i - 4]));
      return most;
    };
    for (const UInt sampleRate : RATES) {
      ScopedSampleRate rate(sampleRate);
      for (const MODAL_TABLE table : {MODAL_BAR, MODAL_BELL, MODAL_MEMBRANE}) {
        for (const float hz : {110.f, 440.f}) {
          for (const Case& c : cases) {
            CAPTURE(sampleRate);
            CAPTURE(table);
            CAPTURE(hz);
            CAPTURE(c.name);
            modalResonator resonator;
            resonator.table(table).frequency(hz).decay(12.f).brightness(0.3f).hardness(0.2f);
            resonator.modes(16).strike();
            std::vector<float> left = Ring(resonator, 1.0);
            const std::size_t start = left.size();
            std::vector<float> right = left;
            const float level = *std::max_element(
                left.end() - static_cast<std::ptrdiff_t>(sampleRate / 20), left.end());
            REQUIRE(level > 0.03f);
            for (int block = 0; block < 100; ++block) {
              c.change(resonator, block);
              Append(left, resonator());
              Append(right, resonator.right());
            }
            for (const std::vector<float>* side : {&left, &right}) {
              const std::vector<float> after(side->begin() + static_cast<std::ptrdiff_t>(start) - 4,
                                             side->end());
              // Less than that of a jump of 1 % of the level, which is -40 dB.
              CHECK(roughness(after) < 3.f * 0.01f * level);
            }
          }
        }
      }
    }
  }

  TEST_CASE("modal: what rings keeps its energy when a setting changes (#1595)") {
    const std::function<void(modalResonator&)> changes[] = {
        [](modalResonator& r) { r.frequency(r.frequency() * 2.f); },
        [](modalResonator& r) { r.frequency(r.frequency() / 2.f); },
        [](modalResonator& r) { r.structure(1.f); },
        [](modalResonator& r) { r.table(MODAL_GLASS); },
        [](modalResonator& r) { r.position(0.7f); },
        [](modalResonator& r) { r.decay(50.f); },
        [](modalResonator& r) { r.brightness(0.8f); },
    };
    for (const UInt sampleRate : RATES) {
      ScopedSampleRate rate(sampleRate);
      for (const MODAL_TABLE table : {MODAL_BAR, MODAL_BELL, MODAL_MEMBRANE}) {
        for (std::size_t i = 0; i < std::size(changes); ++i) {
          CAPTURE(sampleRate);
          CAPTURE(table);
          CAPTURE(i);
          // The low modes, next to one that does not change. They die slowly, but not
          // all as slowly in one table as in the next.
          modalResonator resonator;
          modalResonator same;
          for (modalResonator* one : {&resonator, &same}) {
            one->table(table).frequency(300.f).decay(60.f).brightness(1.f).modes(4).strike();
            Ring(*one, 0.35);
          }
          changes[i](resonator);
          const std::size_t window = sampleRate / 4;
          for (int k = 0; k < 2; ++k) {
            const double level = Rms(Ring(resonator, 0.25), 0, window);
            const double expected = Rms(Ring(same, 0.25), 0, window);
            REQUIRE(expected > 0.03);
            CHECK(std::fabs(Decibels(level / expected)) < 0.5);
          }
        }
      }
    }
  }

  TEST_CASE("modal: random settings in each block and noise do not make it run away (#1595)") {
    std::mt19937 random(1595); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed): repeatable
    std::uniform_real_distribution<float> unit(0.f, 1.f);
    for (const UInt sampleRate : RATES) {
      ScopedSampleRate rate(sampleRate);
      for (const bool longest : {false, true}) {
        CAPTURE(sampleRate);
        CAPTURE(longest);
        modalResonator resonator;
        for (UInt i = 0; i < 64; ++i)
          resonator.mode(i, {20.f * unit(random), 2.f * unit(random) - 1.f, 2.f * unit(random)});
        const auto change = [&] {
          resonator.table(static_cast<MODAL_TABLE>(static_cast<int>(8.999f * unit(random))));
          resonator.frequency(20.f * std::pow(1000.f, unit(random))).structure(unit(random));
          resonator.decay(longest ? 60.f : 0.02f * std::pow(3000.f, unit(random)));
          resonator.brightness(unit(random)).position(unit(random)).hardness(unit(random));
          resonator.modes(1 + static_cast<UInt>(63.f * unit(random))).spread(unit(random));
          resonator.damping(longest ? 0.f : unit(random));
        };
        buffer in(N);
        float peak = 0.f;
        bool finite = true;
        const auto second = static_cast<int>(sampleRate / N);
        for (int block = 0; block < 10 * second; ++block) {
          change();
          for (unsigned int i = 0; i < N; ++i)
            in.getPtr()[i] = 2.f * unit(random) - 1.f;
          resonator(in);
          for (buffer* out : {&resonator.left(), &resonator.right()}) {
            finite = finite && Finite(*out);
            peak = std::max(peak, Peak(*out));
          }
        }
        CHECK(finite);
        CHECK(peak <= modalResonator::LOUDEST);
        CHECK(peak > 0.01f);
        // The settings go on, the noise does not.
        int blocks = 0;
        for (; blocks < 100 * second && !resonator.quiet(); ++blocks) {
          change();
          resonator();
        }
        CHECK(blocks > 0);
        CHECK(blocks < 100 * second);
        CHECK(Peak(resonator()) == 0.f);
      }
    }
  }

  TEST_CASE("modal: samples that are no numbers, or huge, do no harm (#1595)") {
    ScopedSampleRate rate(48000);
    modalResonator resonator;
    buffer in(N);
    in = 0.f;
    CHECK(Peak(resonator(in)) == 0.f);
    CHECK(resonator.quiet());
    in.getPtr()[3] = std::numeric_limits<float>::infinity();
    in.getPtr()[4] = std::numeric_limits<float>::quiet_NaN();
    CHECK(Peak(resonator(in)) == 0.f);
    resonator.strike();
    CHECK(Finite(resonator(in)));
    in = std::numeric_limits<float>::max();
    for (int i = 0; i < 20; ++i) {
      in *= -1.f;
      buffer& out = resonator(in);
      REQUIRE(Finite(out));
      REQUIRE(Peak(out) <= modalResonator::LOUDEST);
    }
  }

  TEST_CASE("modal: the two outputs are the same until they are spread (#1595)") {
    ScopedSampleRate rate(48000);
    modalResonator resonator;
    resonator.table(MODAL_STRING).frequency(200.f).decay(5.f).modes(5).hardness(1.f).strike();
    for (int i = 0; i < 10; ++i) {
      buffer& out = resonator();
      CHECK(&out == &resonator.left());
      CHECK(TestHelpers::buffersNearlyEqual(resonator.left(), resonator.right(), 0.f));
    }
    CHECK(Peak(resonator.right()) > 0.05f);
    resonator.spread(1.f);
    Ring(resonator, 0.1);
    std::vector<float> left;
    std::vector<float> right;
    while (left.size() < 0.3 * 48000) {
      Append(left, resonator());
      Append(right, resonator.right());
    }
    const auto sides = [&](int n) {
      return Level(left, 0.0, 0.2, 200.0 * n) / Level(right, 0.0, 0.2, 200.0 * n);
    };
    CHECK(sides(1) == doctest::Approx(1.0).epsilon(0.001)); // the lowest one in the middle
    CHECK(sides(2) > 1.5);
    CHECK(sides(3) < 1.0 / 1.5);
    CHECK(sides(4) > sides(2));
  }

  TEST_CASE("modal: the structure goes to the next table, and the box to the string (#1595)") {
    ScopedSampleRate rate(48000);
    const auto first = [](MODAL_TABLE table, float structure, double hz) {
      modalResonator resonator;
      resonator.table(table).structure(structure).frequency(300.f).decay(10.f).brightness(1.f);
      resonator.hardness(1.f).modes(4).strike();
      return Level(Ring(resonator, 0.4), 0.05, 0.3, hz);
    };
    // The second mode: 2.7565 in a bar and 4 in a marimba, and halfway in between, counted
    // in octaves.
    CHECK(first(MODAL_BAR, 1.f, 1200.0) > 0.01);
    CHECK(first(MODAL_BAR, 1.f, 300.0 * 2.7565) < 0.001);
    CHECK(first(MODAL_BAR, 0.5f, 300.0 * std::sqrt(4.0 * 2.7565)) > 0.01);
    CHECK(first(MODAL_BOX, 1.f, 900.0) == doctest::Approx(first(MODAL_STRING, 0.f, 900.0)));
  }

  TEST_CASE("modal: it is quiet when nothing is left, and rests (#1595)") {
    ScopedSampleRate rate(48000);
    modalResonator resonator;
    CHECK(resonator.quiet());
    resonator.frequency(100.f).decay(0.3f).strike();
    CHECK_FALSE(resonator.quiet());
    float last = 0.f;
    int blocks = 0;
    for (; blocks < 1000 && !resonator.quiet(); ++blocks)
      last = Peak(resonator());
    CHECK(last < 1e-4f);
    CHECK(blocks * N > 0.3 * YSE::SAMPLERATE);
    CHECK(blocks * N < 0.6 * YSE::SAMPLERATE);
    CHECK(Peak(resonator()) == 0.f);

    // At rest a new pitch is there at once: no slide into the next strike.
    modalResonator other;
    other.frequency(330.f).decay(0.3f).strike();
    resonator.frequency(330.f).strike();
    CHECK(TestHelpers::buffersNearlyEqual(resonator(), other(), 0.f));

    resonator.clear();
    CHECK(resonator.quiet());
    CHECK(Peak(resonator()) == 0.f);

    // A hand on it stops it.
    resonator.damping(0.f).decay(20.f).strike();
    Ring(resonator, 0.1);
    resonator.damping(1.f);
    Ring(resonator, 0.2);
    CHECK(resonator.quiet());
  }

  TEST_CASE("modal: the frequency and the position follow signals (#1595)") {
    ScopedSampleRate rate(48000);
    modalResonator resonator;
    resonator.table(MODAL_STRING).decay(10.f).strike();
    buffer in(N);
    buffer hz(N);
    buffer where(N);
    in = 0.f;
    hz = 300.f;
    where = 0.5f;
    std::vector<float> out;
    for (int block = 0; block < 200; ++block)
      Append(out, resonator(in, hz, where));
    CHECK(std::fabs(CentsOff(out, 0.1, 0.1, 300.0)) < 0.5);
    CHECK(Level(out, 0.1, 0.2, 600.0) < 0.001);
    CHECK(resonator.frequency() == 300.f);
    CHECK(resonator.position() == 0.5f);
    // Also at rest.
    resonator.clear();
    hz = 500.f;
    where = 0.1f;
    resonator(in, hz, where);
    CHECK(resonator.frequency() == 500.f);
    CHECK(resonator.position() == 0.1f);
  }

  TEST_CASE("modal: settings are held to their range (#1595)") {
    modalResonator resonator;
    resonator.decay(1e9f).brightness(2.f).structure(-1.f).position(3.f).hardness(7.f);
    resonator.damping(-3.f).spread(9.f).modes(0).frequency(1.f);
    CHECK(resonator.decay() == modalResonator::LONGEST_DECAY);
    CHECK(resonator.brightness() == 1.f);
    CHECK(resonator.structure() == 0.f);
    CHECK(resonator.position() == 1.f);
    CHECK(resonator.hardness() == 1.f);
    CHECK(resonator.damping() == 0.f);
    CHECK(resonator.spread() == 1.f);
    CHECK(resonator.modes() == 1);
    CHECK(resonator.frequency() == modalResonator::LOWEST_FREQUENCY);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    resonator.decay(nan).brightness(nan).structure(nan).position(nan).hardness(nan);
    resonator.damping(nan).spread(nan).frequency(nan).modes(1000);
    resonator.table(static_cast<MODAL_TABLE>(-1)).table(MODAL_TABLE_COUNT_);
    CHECK(resonator.decay() == modalResonator::LONGEST_DECAY);
    CHECK(resonator.position() == 1.f);
    CHECK(resonator.frequency() == modalResonator::LOWEST_FREQUENCY);
    CHECK(resonator.modes() == modalResonator::MAX_MODES);
    CHECK(resonator.table() == MODAL_BAR);
    resonator.decay(0.f).table(MODAL_OWN).mode(64, {1.f, 1.f, 1.f}).mode(0, {nan, 1.f, 1.f});
    CHECK(resonator.decay() == modalResonator::SHORTEST_DECAY);
    resonator.strike();
    CHECK(Peak(resonator()) == 0.f); // no mode is set
  }

  TEST_CASE("modal: the size of the blocks does not matter, and a new rate starts over "
            "(#1595)") {
    ScopedSampleRate rate(48000);
    modalResonator whole;
    modalResonator pieces;
    for (modalResonator* resonator : {&whole, &pieces})
      resonator->table(MODAL_PLATE).frequency(97.f).strike();
    std::vector<float> a = Ring(whole, 0.07);
    std::vector<float> b;
    for (unsigned int size = 1; b.size() < 3000; size = size % N + 7) {
      buffer in(std::min(size, N));
      in = 0.f;
      buffer& out = pieces(in);
      REQUIRE(out.getLength() == in.getLength());
      REQUIRE(pieces.right().getLength() == in.getLength());
      Append(b, out);
    }
    float most = 0.f;
    for (std::size_t i = 0; i < 3000; ++i)
      most = std::max(most, std::fabs(a[i] - b[i]));
    CHECK(most < 1e-5f);

    YSE::SAMPLERATE = 44100;
    CHECK(Peak(whole()) == 0.f);
    whole.strike();
    CHECK(std::fabs(CentsOff(Ring(whole, 0.7), 0.1, 0.3, 97.0)) < 0.5);
  }

  TEST_CASE("modal: processing allocates nothing (#1595)") {
    ScopedSampleRate rate(48000);
    modalResonator resonator;
    buffer in(N);
    buffer hz(N);
    buffer where(N);
    in = 0.1f;
    hz = 80.f;
    where = 0.2f;
    TestHelpers::ProbeScope probe;
    for (int block = 0; block < 20; ++block) {
      resonator.table(static_cast<MODAL_TABLE>(block % MODAL_TABLE_COUNT_)).structure(0.3f);
      resonator.mode(3, {2.f, 0.5f, 1.f}).frequency(60.f).decay(1.f).brightness(0.8f);
      resonator.position(0.2f).hardness(0.9f).damping(0.1f).modes(20).spread(0.5f);
      resonator.strike().strike(0.4f);
      resonator();
      resonator(in);
      resonator(in, hz, where);
    }
    resonator.clear();
    resonator();
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

} // TEST_SUITE("dsp")
