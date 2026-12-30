// Tests for YSE::DSP module classes: sineWave, ringModulator, hilbert, phaser,
// granulator, and difference (FM).
// No audio device required; SAMPLERATE is initialised to 48000 by the
// portaudioDeviceManager translation unit at static-initialisation time.
//
// dspObject::calculateImpact combines dry (in) and wet (filtered) back into
// buffer[0] with default _impact=1.0 / LFO_NONE, so after process() buffer[0]
// holds 100% the processed signal.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <vector>
#include "dsp/modules/sineWave.hpp"
#include "dsp/modules/ringModulator.hpp"
#include "dsp/modules/hilbert.hpp"
#include "dsp/modules/phaser.hpp"
#include "dsp/modules/granulator.hpp"
#include "dsp/modules/fm/difference.hpp"
#include "dsp/fourier/fft.hpp"
#include "headers/constants.hpp"
#include "headers/defines.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "utils/misc.hpp"

static constexpr float kPi = 3.14159265358979323846f;

TEST_SUITE("dsp") {

  // ─── sineWave ─────────────────────────────────────────────────────────────────

  TEST_CASE("sineWave: frequency getter/setter round-trip") {
    YSE::DSP::sineWave sw;
    sw.frequency(880.0f);
    CHECK(sw.frequency() == doctest::Approx(880.0f).epsilon(1e-5f));
  }

  TEST_CASE("sineWave: process with SS_WANTSTOPLAY produces bounded samples") {
    YSE::DSP::sineWave sw;
    sw.frequency(440.0f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    Int latency = 0;
    sw.process(intent, latency);

    REQUIRE_FALSE(sw.samples.empty());
    unsigned n = sw.samples[0].getLength();
    REQUIRE(n > 0);
    float* ptr = sw.samples[0].getPtr();
    for (unsigned i = 0; i < n; ++i) {
      CHECK(ptr[i] >= -1.0f);
      CHECK(ptr[i] <= 1.0f);
    }
  }

  TEST_CASE("sineWave: process transitions intent from SS_WANTSTOPLAY to SS_PLAYING") {
    YSE::DSP::sineWave sw;
    sw.frequency(440.0f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    Int latency = 0;
    sw.process(intent, latency);
    CHECK(intent == YSE::SS_PLAYING);
  }

  TEST_CASE("sineWave: samples have non-zero energy after playing for several buffers") {
    YSE::DSP::sineWave sw;
    sw.frequency(440.0f);
    YSE::SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    Int latency = 0;
    // First call starts playback; subsequent calls produce steady-state output.
    for (int i = 0; i < 5; ++i)
      sw.process(intent, latency);
    CHECK(TestHelpers::measureRms(sw.samples[0]) > 0.0f);
  }

  // ─── ringModulator ────────────────────────────────────────────────────────────

  TEST_CASE("ringModulator: default frequency is 440 Hz") {
    YSE::DSP::ringModulator rm;
    CHECK(rm.frequency() == doctest::Approx(440.0f).epsilon(1e-5f));
  }

  TEST_CASE("ringModulator: frequency setter/getter round-trip") {
    YSE::DSP::ringModulator rm;
    rm.frequency(880.0f);
    CHECK(rm.frequency() == doctest::Approx(880.0f).epsilon(1e-5f));
  }

  TEST_CASE("ringModulator: process produces bounded output for sine input") {
    YSE::DSP::ringModulator rm;
    rm.frequency(440.0f);
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(128);
    float* ptr = buf[0].getPtr();
    for (unsigned i = 0; i < 128; ++i)
      ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
    rm.process(buf);
    float* op = buf[0].getPtr();
    for (unsigned i = 0; i < buf[0].getLength(); ++i) {
      CHECK(op[i] >= -2.0f);
      CHECK(op[i] <= 2.0f);
    }
  }

  TEST_CASE("ringModulator: ring-mod identity — 440 Hz * 440 Hz has energy at 880 Hz not 440 Hz") {
    // sin(ωt)*sin(ωt) = 0.5*(1 - cos(2ωt)), so dominant AC frequency is 2ω.
    // With N=512 and SR=44100: bin_440≈5, bin_880≈10.
    const unsigned N = 512;
    const float SR = 44100.0f;

    YSE::DSP::ringModulator rm;
    rm.frequency(440.0f);

    MULTICHANNELBUFFER buf(1);
    buf[0].resize(N);
    float* ptr = buf[0].getPtr();
    for (unsigned i = 0; i < N; ++i)
      ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / SR);
    rm.process(buf);

    // Compute FFT of the ring-mod output.
    YSE::DSP::buffer re(N), im(N);
    re = buf[0];
    im = 0.0f;
    YSE::DSP::fft f;
    f(re, im);

    const unsigned bin440 = static_cast<unsigned>(std::round(440.0f * N / SR));
    const unsigned bin880 = static_cast<unsigned>(std::round(880.0f * N / SR));
    float* fr = f.getReal().getPtr();
    float* fi = f.getImaginary().getPtr();
    float mag440 = fr[bin440] * fr[bin440] + fi[bin440] * fi[bin440];
    float mag880 = fr[bin880] * fr[bin880] + fi[bin880] * fi[bin880];

    // 880 Hz component must dominate the original 440 Hz component.
    CHECK(mag880 > mag440);
  }

  // ─── hilbert ─────────────────────────────────────────────────────────────────

  TEST_CASE("hilbert: out1 and out2 are non-identical for sine input") {
    YSE::DSP::hilbert h;
    YSE::DSP::buffer in(128), out1(128), out2(128);
    float* ptr = in.getPtr();
    for (unsigned i = 0; i < 128; ++i)
      ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
    // Warm up to steady state.
    for (int w = 0; w < 20; ++w)
      h(in, out1, out2);

    bool identical = true;
    float* p1 = out1.getPtr();
    float* p2 = out2.getPtr();
    for (unsigned i = 0; i < 128; ++i) {
      if (std::abs(p1[i] - p2[i]) > 1e-3f) {
        identical = false;
        break;
      }
    }
    CHECK(!identical);
  }

  TEST_CASE("hilbert: both outputs stay bounded for sine input") {
    YSE::DSP::hilbert h;
    YSE::DSP::buffer in(128), out1(128), out2(128);
    float* ptr = in.getPtr();
    for (unsigned i = 0; i < 128; ++i)
      ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
    for (int iter = 0; iter < 30; ++iter)
      h(in, out1, out2);
    float* p1 = out1.getPtr();
    float* p2 = out2.getPtr();
    for (unsigned i = 0; i < 128; ++i) {
      CHECK(std::abs(p1[i]) < 2.0f);
      CHECK(std::abs(p2[i]) < 2.0f);
    }
  }

  TEST_CASE("hilbert: both outputs have non-trivial RMS energy at steady state") {
    // A Hilbert pair (analytic signal) preserves amplitude: each quadrature
    // component carries approximately the same energy as the input sine.
    YSE::DSP::hilbert h;
    YSE::DSP::buffer in(128), out1(128), out2(128);
    float* ptr = in.getPtr();
    for (unsigned i = 0; i < 128; ++i)
      ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
    for (int w = 0; w < 30; ++w)
      h(in, out1, out2);
    float rmsIn = TestHelpers::measureRms(in);
    float rmsOut1 = TestHelpers::measureRms(out1);
    float rmsOut2 = TestHelpers::measureRms(out2);
    CHECK(rmsOut1 > rmsIn * 0.1f);
    CHECK(rmsOut2 > rmsIn * 0.1f);
  }

  // ─── phaser ──────────────────────────────────────────────────────────────────

  TEST_CASE("phaser: default frequency is 0.3") {
    YSE::DSP::MODULES::phaser p;
    CHECK(p.frequency() == doctest::Approx(0.3f).epsilon(1e-5f));
  }

  TEST_CASE("phaser: frequency and range setter/getter round-trips") {
    YSE::DSP::MODULES::phaser p;
    p.frequency(0.5f);
    CHECK(p.frequency() == doctest::Approx(0.5f).epsilon(1e-5f));
    p.range(0.2f);
    CHECK(p.range() == doctest::Approx(0.2f).epsilon(1e-5f));
  }

  TEST_CASE("phaser: range is clamped to [0, 0.5]") {
    YSE::DSP::MODULES::phaser p;
    p.range(2.0f);
    CHECK(p.range() <= 0.5f);
    p.range(-1.0f);
    CHECK(p.range() >= 0.0f);
  }

  TEST_CASE("phaser: process produces bounded output for sine input") {
    YSE::DSP::MODULES::phaser p;
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(128);
    float* ptr = buf[0].getPtr();
    for (int iter = 0; iter < 20; ++iter) {
      for (unsigned i = 0; i < 128; ++i)
        ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
      p.process(buf);
    }
    float* op = buf[0].getPtr();
    for (unsigned i = 0; i < 128; ++i)
      CHECK(std::abs(op[i]) < 5.0f);
  }

  TEST_CASE("phaser: output RMS is non-zero for non-silent input") {
    YSE::DSP::MODULES::phaser p;
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(128);
    float* ptr = buf[0].getPtr();
    // Warm up, then check steady-state RMS.
    for (int iter = 0; iter < 10; ++iter) {
      for (unsigned i = 0; i < 128; ++i)
        ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
      p.process(buf);
    }
    CHECK(TestHelpers::measureRms(buf[0]) > 0.0f);
  }

  // Integration-level cover for issue #651: the phaser is the shipped effect
  // built on the raw one-pole / one-zero filters, and `process()` is the
  // public entry point a host drives with whatever block length it uses.
  //
  // Before the fix this path was broken end to end for any block other than
  // STANDARD_BUFFERSIZE: the all-pass cascade's outputs stayed 128 samples long
  // (overrunning the heap on a longer block) and the LFO coefficient buffer was
  // always 128 (tripping the cascade's length precondition, which zeroes the
  // output — silence — in release and asserts in debug). Neither failure is
  // visible from a raw-filter unit test that calls the filters directly with
  // matched inputs; both are visible here.
  TEST_CASE("phaser: process handles blocks other than STANDARD_BUFFERSIZE") {
    unsigned n = 0;
    SUBCASE("shorter block") {
      n = 64;
    }
    SUBCASE("longer block") {
      n = 256;
    }
    REQUIRE(n != YSE::STANDARD_BUFFERSIZE);

    YSE::DSP::MODULES::phaser p;
    MULTICHANNELBUFFER buf(2);
    for (int ch = 0; ch < 2; ++ch)
      buf[ch].resize(n);

    for (int iter = 0; iter < 20; ++iter) {
      for (int ch = 0; ch < 2; ++ch) {
        float* ptr = buf[ch].getPtr();
        for (unsigned i = 0; i < n; ++i)
          ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
      }
      p.process(buf);
    }

    for (int ch = 0; ch < 2; ++ch) {
      // The block length survives the round trip, and the sample right at the
      // end — the one an overrun wrote out of bounds — is a real value.
      CHECK(buf[ch].getLength() == n);
      float* op = buf[ch].getPtr();
      for (unsigned i = 0; i < n; ++i)
        CHECK(std::abs(op[i]) < 5.0f);
      // Zeroed-output symptom of the tripped length precondition: a phased sine
      // is never silent.
      CHECK(TestHelpers::measureRms(buf[ch]) > 0.0f);
    }
  }

  // ─── granulator ──────────────────────────────────────────────────────────────

  TEST_CASE("granulator: process completes without crash on repeated calls") {
    YSE::DSP::MODULES::granulator g;
    g.grainFrequency(10);
    g.grainLength(2000);
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(128);
    for (int iter = 0; iter < 30; ++iter) {
      float* ptr = buf[0].getPtr();
      for (unsigned i = 0; i < 128; ++i)
        ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
      g.process(buf);
    }
    CHECK(true); // reaching here means no crash or assertion failure
  }

  TEST_CASE("granulator: output stays bounded after repeated processing") {
    YSE::DSP::MODULES::granulator g;
    g.grainFrequency(10);
    g.grainLength(2000);
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(128);
    bool bounded = true;
    for (int iter = 0; iter < 30; ++iter) {
      float* ptr = buf[0].getPtr();
      for (unsigned i = 0; i < 128; ++i)
        ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
      g.process(buf);
      float* op = buf[0].getPtr();
      for (unsigned i = 0; i < buf[0].getLength(); ++i) {
        if (std::abs(op[i]) > 10.0f) {
          bounded = false;
          break;
        }
      }
      if (!bounded) break;
    }
    CHECK(bounded);
  }

  TEST_CASE("granulator: grain start never reads one past the pool end (#640)") {
    // Issue #640. grain::start() wrapped its randomised start position with a
    // strict `>` where the three in-loop wraps in grain::process() use `>=`,
    // so poolPos could come to rest at exactly pool->getLength() and the first
    // fade-in sample read one float past the pool allocation. That read is
    // multiplied by a fade-in gain of exactly 0, so without a sanitizer the
    // defect is numerically invisible; under the tests-asan preset the
    // unpatched engine faults with heap-buffer-overflow at the read.
    //
    // Parameters are tuned to make the bad landing frequent: grain length ==
    // pool length (720) collapses the random offset range to 0, so the start
    // position is exactly writeOffset + BigRandom(720). With 240-sample blocks
    // the write offset cycles {240, 480, 0}, and BigRandom's product
    // distribution hits the complement (480 resp. 240) about once per 250
    // grain starts. 300 blocks at 50 grain starts each is ~60 expected
    // one-past-the-end landings on the unpatched code.
    YSE::DSP::MODULES::granulator g(720, 350);
    g.grainFrequency(10000);
    g.grainLength(720);
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(240);
    bool sane = true;
    for (int iter = 0; iter < 300 && sane; ++iter) {
      float* in = buf[0].getPtr();
      for (unsigned i = 0; i < 240; ++i)
        in[i] = std::sin(2.0f * kPi * 220.0f * static_cast<float>(i) / 48000.0f);
      g.process(buf);
      const float* out = buf[0].getPtr();
      for (unsigned i = 0; i < buf[0].getLength(); ++i) {
        // ~300 unity-gain grains overlap, so legitimate peaks reach the low
        // hundreds; 1e4 only rejects garbage. The sanitizer is the real gate.
        if (!std::isfinite(out[i]) || std::abs(out[i]) > 1.0e4f) {
          sane = false;
          break;
        }
      }
    }
    CHECK(sane);
  }

  TEST_CASE("granulator: grain length larger than the pool stays safe (#640)") {
    // Issue #640, second defect on the same lines: a grain length larger than
    // the pool made the random start range negative before it reached
    // BigRandom. The fix clamps the range to 0 at the call site, so oversized
    // grains start inside the pool and wrap through it while playing. This
    // configuration also lands on writeOffset + BigRandom(600) == 600 about
    // once per 580 grain starts, re-triggering the one-past-the-end read on
    // the unpatched code (~17 expected hits; heap-buffer-overflow under ASan).
    YSE::DSP::MODULES::granulator g(600, 350);
    g.grainFrequency(12000);
    g.grainLength(900);
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(200);
    bool sane = true;
    for (int iter = 0; iter < 200 && sane; ++iter) {
      float* in = buf[0].getPtr();
      for (unsigned i = 0; i < 200; ++i)
        in[i] = std::sin(2.0f * kPi * 220.0f * static_cast<float>(i) / 48000.0f);
      g.process(buf);
      const float* out = buf[0].getPtr();
      for (unsigned i = 0; i < buf[0].getLength(); ++i) {
        // Same generous bound as above: many overlapping unity-gain grains.
        if (!std::isfinite(out[i]) || std::abs(out[i]) > 1.0e4f) {
          sane = false;
          break;
        }
      }
    }
    CHECK(sane);
  }

  // A granulator that hears a constant 1 plays the sum of the gains of its grains.
  struct GrainSum {
    explicit GrainSum(YSE::DSP::MODULES::granulator& g) : g(g), buf(1) {
      g.prepare(1);
    }
    const float* next() {
      buf[0] = 1.f;
      const TestHelpers::ProbeScope probe;
      g.process(buf);
      allocations += TestHelpers::g_alloc_count.load();
      return buf[0].getPtr();
    }
    YSE::DSP::MODULES::granulator& g;
    MULTICHANNELBUFFER buf;
    int allocations = 0;
  };

  TEST_CASE("granulator: no more than maxGrains grains play, and none allocates (#1635)") {
    // A grain that found all places taken got a new one, allocated in process().
    YSE::RandomSeed(1635);
    YSE::DSP::MODULES::granulator g(48000, 16);
    g.grainFrequency(100).grainLength(24000);
    GrainSum grains(g);
    float most = 0.f;
    float largestStep = 0.f;
    float last = 0.f;
    for (int b = 0; b < 2000; ++b) {
      const float* out = grains.next();
      for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
        most = std::fmax(most, out[i]);
        // The recording is all ones from here on, so only the fades move the sum.
        if (b > 1000) largestStep = std::fmax(largestStep, std::fabs(out[i] - last));
        last = out[i];
      }
    }
    CHECK(grains.allocations == 0);
    CHECK(most < 16.2f); // the last step of a fade in can go just over 1
    CHECK(most > 12.f); // and the places are used
    // A grain that is cut off to make room steps by 1. All 16 in a fade out, 0.16.
    CHECK(largestStep < 0.2f);
  }

  TEST_CASE("granulator: a grain of any length ends and gives its place back (#1635)") {
    // One of less than 300 samples never left its fade in, or played on for ever.
    // With a limit that leaves a granulator without places.
    struct Lengths {
      UInt length;
      UInt random;
    };
    for (const Lengths& l : {Lengths{1, 0}, Lengths{50, 0}, Lengths{100, 0}, Lengths{101, 0},
                             Lengths{200, 0}, Lengths{299, 0}, Lengths{300, 0}, Lengths{301, 0},
                             Lengths{302, 0}, Lengths{1000, 0}, Lengths{100, 400}}) {
      CAPTURE(l.length);
      CAPTURE(l.random);
      YSE::RandomSeed(1635);
      YSE::DSP::MODULES::granulator g(4800, 4);
      g.grainFrequency(50).grainLength(l.length, l.random);
      GrainSum grains(g);
      // The first grains can still play the silence from before the recording.
      for (int b = 0; b < 400; ++b)
        grains.next();
      double heard = 0.;
      for (int b = 0; b < 400; ++b) {
        const float* out = grains.next();
        for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i)
          heard += out[i];
      }
      if (l.length > 1) CHECK(heard > 0.);
      // No more grains: the last ones end.
      g.grainFrequency(0);
      for (int b = 0; b < 100; ++b)
        grains.next();
      const float* out = grains.next();
      float left = 0.f;
      for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i)
        left = std::fmax(left, std::fabs(out[i]));
      CHECK(left == 0.f);
    }
  }

  TEST_CASE("granulator: the default has a place for 100 grains of a second each second (#1635)") {
    std::vector<float> heard[2];
    for (bool roomy : {false, true}) {
      YSE::RandomSeed(1635);
      auto g = roomy ? std::make_unique<YSE::DSP::MODULES::granulator>(YSE::SAMPLERATE * 5, 2000)
                     : std::make_unique<YSE::DSP::MODULES::granulator>();
      g->grainFrequency(100).grainLength(YSE::SAMPLERATE);
      GrainSum grains(*g);
      for (int b = 0; b < 4000; ++b) {
        const float* out = grains.next();
        heard[roomy].insert(heard[roomy].end(), out, out + YSE::STANDARD_BUFFERSIZE);
      }
    }
    CHECK(heard[0] == heard[1]); // so no grain was left out
  }

  TEST_CASE("granulator: a grain plays at 1 + grainTranspose, backwards below 0 (#1639)") {
    // The recording is always the same ramp, so the step of the output is the speed.
    constexpr UInt poolSize = 4096;
    struct Speeds {
      Flt transpose;
      Flt speed;
    };
    for (const Speeds& s : {Speeds{0.f, 1.f}, Speeds{1.f, 2.f}, Speeds{-0.5f, 0.5f},
                            Speeds{-1.f, 0.f}, Speeds{-2.f, -1.f}, Speeds{-3.f, -2.f}}) {
      CAPTURE(s.transpose);
      YSE::RandomSeed(1639);
      YSE::DSP::MODULES::granulator g(poolSize, 1);
      g.grainFrequency(100).grainLength(3000).grainTranspose(s.transpose);
      g.prepare(1);
      MULTICHANNELBUFFER buf(1);
      UInt pos = 0;
      int steps = 0;
      int wraps = 0;
      float last = 0.f;
      // Half speed holds every sample twice, so compare two samples apart.
      float before = 0.f;
      const float expected = 2.f * s.speed / poolSize;
      const float wrap = s.speed < 0.f ? 1.f : -1.f;
      for (int b = 0; b < 1000; ++b) {
        float* p = buf[0].getPtr();
        for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
          p[i] = static_cast<float>(pos) / poolSize;
          pos = (pos + 1) % poolSize;
        }
        g.process(buf);
        for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
          if (p[i] != 0.f && p[i] - before == expected) steps++;
          if (p[i] - before == expected + wrap) wraps++;
          before = last;
          last = p[i];
        }
      }
      CHECK(steps > 20000);
      if (s.speed != 0.f) CHECK(wraps > 0);
    }
  }

  TEST_CASE("granulator: no grainTranspose reads outside the recording (#1639)") {
    // Backwards ran off the start of the recording, and a step longer than the
    // recording off its end. The sanitizer is the full check; without one a read
    // far outside crashes, and any other is not the constant 1.
    constexpr float inf = std::numeric_limits<float>::infinity();
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float big = std::numeric_limits<float>::max();
    struct Transpose {
      Flt pitch;
      Flt random;
    };
    for (const Transpose& t :
         {Transpose{0.f, 2.f}, Transpose{-2.f, 0.f}, Transpose{-1.f, 1e-6f}, Transpose{-1.3f, 0.f},
          Transpose{5000.f, 0.f}, Transpose{-5000.f, 0.f}, Transpose{0.f, 5000.f},
          Transpose{big, 0.f}, Transpose{-big, big}, Transpose{0.f, big}, Transpose{inf, 0.f},
          Transpose{-inf, 0.f}, Transpose{0.f, inf}, Transpose{nan, 0.f}, Transpose{0.f, nan}}) {
      CAPTURE(t.pitch);
      CAPTURE(t.random);
      YSE::RandomSeed(1639);
      YSE::DSP::MODULES::granulator g(600, 1);
      g.grainFrequency(400).grainLength(4800).grainTranspose(t.pitch, t.random);
      GrainSum grains(g);
      for (int b = 0; b < 100; ++b)
        grains.next(); // the recording is all ones after this
      float most = 0.f;
      bool inside = true;
      for (int b = 0; b < 1000; ++b) {
        const float* out = grains.next();
        for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
          inside = inside && out[i] >= 0.f && out[i] < 1.01f;
          most = std::fmax(most, out[i]);
        }
      }
      CHECK(inside);
      CHECK(most >= 1.f);
    }
  }

  // What a granulator makes of tones, one in each channel.
  std::vector<std::vector<float>> granulate(const std::vector<float>& frequencies, Flt impact,
                                            bool dry = false) {
    YSE::RandomSeed(1640);
    YSE::DSP::MODULES::granulator g(4800, 32);
    g.grainFrequency(200).grainLength(1000, 500).grainTranspose(0.2f, 0.5f).gain(0.7f);
    g.impact(impact);
    const auto channels = static_cast<UInt>(frequencies.size());
    g.prepare(channels);
    MULTICHANNELBUFFER buf(channels);
    std::vector<std::vector<float>> out(channels);
    std::size_t at = 0;
    for (int b = 0; b < 400; ++b) {
      for (UInt ch = 0; ch < channels; ++ch) {
        float* p = buf[ch].getPtr();
        for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i)
          p[i] =
              0.5f * std::sin(2.0f * kPi * frequencies[ch] * static_cast<float>(at + i) / 48000.0f);
      }
      at += YSE::STANDARD_BUFFERSIZE;
      if (!dry) g.process(buf);
      for (UInt ch = 0; ch < channels; ++ch)
        out[ch].insert(out[ch].end(), buf[ch].getPtr(), buf[ch].getPtr() + buf[ch].getLength());
    }
    return out;
  }

  TEST_CASE("granulator: every channel plays its own sound, all with the same grains (#1640)") {
    // Only channel 0 was granulated, the others stayed dry. Each has to be what a
    // mono granulator with the same grains makes of it.
    const std::vector<float> frequencies = {220.f, 330.f, 220.f, 500.f};
    const auto all = granulate(frequencies, 1.f);
    for (std::size_t ch = 0; ch < frequencies.size(); ++ch) {
      CAPTURE(ch);
      const auto alone = granulate({frequencies[ch]}, 1.f);
      CHECK(all[ch] == alone[0]);
      CHECK(all[ch] != granulate({frequencies[ch]}, 1.f, true)[0]);
      CHECK(*std::max_element(all[ch].begin(), all[ch].end()) > 0.5f);
    }
    CHECK(all[0] != all[1]);
    CHECK(all[0] == all[2]);
  }

  TEST_CASE("granulator: impact mixes the grains with the input (#1640)") {
    const std::vector<float> frequencies = {220.f, 330.f};
    const auto dry = granulate(frequencies, 1.f, true);
    const auto wet = granulate(frequencies, 1.f);
    CHECK(granulate(frequencies, 0.f) == dry);
    const auto mixed = granulate(frequencies, 0.25f);
    for (std::size_t ch = 0; ch < frequencies.size(); ++ch) {
      CAPTURE(ch);
      float worst = 0.f;
      for (std::size_t i = 0; i < mixed[ch].size(); ++i)
        worst =
            std::fmax(worst, std::fabs(mixed[ch][i] - (0.75f * dry[ch][i] + 0.25f * wet[ch][i])));
      CHECK(worst < 1e-5f);
    }
  }

  TEST_CASE("granulator: setter/getter round-trips for grain parameters") {
    YSE::DSP::MODULES::granulator g;
    g.grainFrequency(5);
    CHECK(g.grainFrequency() == 5u);
    g.grainLength(1000);
    CHECK(g.grainLength() == 1000u);
    g.grainTranspose(0.5f);
    CHECK(g.grainTranspose() == doctest::Approx(0.5f).epsilon(1e-5f));
    g.gain(0.8f);
    CHECK(g.gain() == doctest::Approx(0.8f).epsilon(1e-5f));
  }

  // ─── difference (FM) ─────────────────────────────────────────────────────────

  TEST_CASE("difference: default frequency is 400 Hz") {
    YSE::DSP::MODULES::difference d;
    CHECK(d.frequency() == doctest::Approx(400.0f).epsilon(1e-5f));
  }

  TEST_CASE("difference: frequency and amplitude setter/getter round-trips") {
    YSE::DSP::MODULES::difference d;
    d.frequency(600.0f);
    CHECK(d.frequency() == doctest::Approx(600.0f).epsilon(1e-5f));
    d.amplitude(0.8f);
    CHECK(d.amplitude() == doctest::Approx(0.8f).epsilon(1e-5f));
  }

  TEST_CASE("difference: output is clipped to [-1, 1] for sine input") {
    // difference::process applies a clip(-1, 1) to the output.
    YSE::DSP::MODULES::difference d;
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(128);
    float* ptr = buf[0].getPtr();
    for (unsigned i = 0; i < 128; ++i)
      ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
    d.process(buf);
    float* op = buf[0].getPtr();
    for (unsigned i = 0; i < buf[0].getLength(); ++i) {
      CHECK(op[i] >= -1.0f);
      CHECK(op[i] <= 1.0f);
    }
  }

  TEST_CASE("difference: output energy is non-zero for sine input") {
    YSE::DSP::MODULES::difference d;
    MULTICHANNELBUFFER buf(1);
    buf[0].resize(128);
    float* ptr = buf[0].getPtr();
    // Multiple calls let createIfNeeded and the internal sine settle.
    for (int iter = 0; iter < 5; ++iter) {
      for (unsigned i = 0; i < 128; ++i)
        ptr[i] = std::sin(2.0f * kPi * 440.0f * static_cast<float>(i) / 44100.0f);
      d.process(buf);
    }
    CHECK(TestHelpers::measureRms(buf[0]) > 0.0f);
  }

} // TEST_SUITE("dsp")
