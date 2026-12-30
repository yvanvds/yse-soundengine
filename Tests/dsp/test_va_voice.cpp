// Tests for YSE::SYNTH::vaVoice (issue #175) — the virtual-analog + wavetable
// synth voice, and its shared vaParams patch.
//
// Coverage:
//   - intent-driven lifecycle (WANTSTOPLAY -> PLAYING -> release -> STOPPED),
//   - rendered pitch matches the requested note (sine osc, FFT peak-bin),
//   - a detuned dual-saw "Minimoog-ish" patch renders with harmonics,
//   - wavetable morph is click-free (bounded first-difference across a sweep),
//   - an AKWF-length (600-sample) single-cycle table loads and plays,
//   - a short table loaded over a longer bank slot takes the short length (#814),
//   - velocity routes to amplitude,
//   - clone() shares the patch but keeps independent per-voice state,
//   - every voice has its own noise, repeatable with RandomSeed() (#1515),
//   - the saw, the pulse and the triangle: their partials, what aliases and their
//     level; the rest of the voice as it was, bit for bit (#1593),
//   - the filter models, and changing them while a note sounds (#1593),
//   - drift (#1593),
//   - no heap allocation in process() after warm-up.
//
// No audio device required; SAMPLERATE is initialised to 48000 by the
// portaudioDeviceManager translation unit at static-initialisation time.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "synth/vaVoice.hpp"
#include "dsp/filters/analogFilter.hpp"
#include "dsp/fourier/fft.hpp"
#include "dsp/generators/whiteSource.hpp"
#include "dsp/ladderFilter.hpp"
#include "dsp/lfo.hpp"
#include "dsp/math.hpp"
#include "dsp/wavetable.hpp"
#include "utils/misc.hpp"
#include "support/audio_helpers.hpp"
#include "support/spectrum.hpp"
#include "support/alloc_probe.hpp"

TEST_SUITE("dsp") {

  using YSE::SOUND_STATUS;
  using YSE::SYNTH::dspVoice;
  using YSE::SYNTH::vaParams;
  using YSE::SYNTH::vaVoice;

  // Render `blocks` blocks of a sustaining voice into a freshly captured
  // N-sample buffer, starting after `warm` settle blocks. Returns the number
  // of samples captured.
  static unsigned captureSustain(vaVoice & v, YSE::DSP::buffer & out, unsigned N, int warm = 8) {
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < warm; ++i)
      v.process(intent);
    const unsigned block = YSE::STANDARD_BUFFERSIZE;
    unsigned filled = 0;
    while (filled + block <= N) {
      v.process(intent); // stays PLAYING
      out.copyFrom(v.samples[0], 0, filled, block);
      filled += block;
    }
    return filled;
  }

  // ─── lifecycle ──────────────────────────────────────────────────────────────

  TEST_CASE("vaVoice: WANTSTOPLAY settles the intent to PLAYING and sounds") {
    vaVoice v;
    v.frequency(69.f);
    v.velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    CHECK(intent == YSE::SS_PLAYING);
    for (int i = 0; i < 20; ++i)
      v.process(intent);
    CHECK(TestHelpers::measureRms(v.samples[0]) > 0.02f);
  }

  TEST_CASE("vaVoice: WANTSTOSTOP releases and settles to STOPPED") {
    vaVoice v;
    v.frequency(69.f);
    v.velocity(1.f);
    v.parameters().ampAttack.store(0.005f);
    v.parameters().ampRelease.store(0.03f);

    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 20; ++i)
      v.process(intent);

    intent = YSE::SS_WANTSTOSTOP;
    int blocks = 0;
    const int kMax = 1000;
    while (intent != YSE::SS_STOPPED && blocks < kMax) {
      v.process(intent);
      ++blocks;
    }
    CHECK(intent == YSE::SS_STOPPED);
    CHECK(blocks < kMax);
    v.process(intent);
    CHECK(TestHelpers::decaysToSilence(v.samples[0], 1e-4f));
  }

  TEST_CASE("vaVoice: note-off before attack settles immediately") {
    vaVoice v;
    v.frequency(69.f);
    v.velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOSTOP; // released before any play
    v.process(intent);
    CHECK(intent == YSE::SS_STOPPED);
    CHECK(v.samples[0].isSilent());
  }

  // ─── rendered pitch ─────────────────────────────────────────────────────────

  TEST_CASE("vaVoice: rendered pitch matches the requested note (sine osc)") {
    vaVoice v;
    vaParams& p = v.parameters();
    p.oscWave[0].store(YSE::SYNTH::VA_SINE);
    p.oscLevel[0].store(1.f);
    p.cutoff.store(16000.f); // filter wide open
    p.resonance.store(0.f);
    p.filterEnvAmount.store(0.f);
    p.keyTracking.store(0.f);
    p.ampAttack.store(0.001f);
    p.ampDecay.store(0.001f);
    p.ampSustain.store(1.f);

    const float note = 69.f; // A4
    v.frequency(note);
    v.velocity(1.f);
    const float noteHz = YSE::DSP::MidiToFreq(note);

    const unsigned N = 2048;
    YSE::DSP::buffer re(N), im(N);
    re = 0.f;
    im = 0.f;
    unsigned filled = captureSustain(v, re, N);
    REQUIRE(filled == N);

    YSE::DSP::fft f;
    f(re, im);
    unsigned peak = TestHelpers::peakBinIndex(f.getReal().getPtr(), f.getImaginary().getPtr(), N);
    const float binHz = static_cast<float>(YSE::SAMPLERATE) / static_cast<float>(N);
    const float peakHz = static_cast<float>(peak) * binHz;
    CHECK(std::abs(peakHz - noteHz) < 2.f * binHz);
  }

  // ─── Minimoog-ish dual-saw patch ────────────────────────────────────────────

  TEST_CASE("vaVoice: detuned dual-saw patch renders with harmonics") {
    vaVoice v;
    vaParams& p = v.parameters();
    p.oscWave[0].store(YSE::SYNTH::VA_SAW);
    p.oscWave[1].store(YSE::SYNTH::VA_SAW);
    p.oscLevel[0].store(0.6f);
    p.oscLevel[1].store(0.6f);
    p.oscDetune[1].store(0.12f); // slight detune → fat unison
    p.cutoff.store(8000.f);
    p.resonance.store(0.2f);
    p.filterEnvAmount.store(0.f);
    p.keyTracking.store(0.f);
    p.ampAttack.store(0.001f);
    p.ampDecay.store(0.001f);
    p.ampSustain.store(1.f);

    const float note = 45.f; // A2, ~110 Hz — fundamental + harmonics resolvable
    v.frequency(note);
    v.velocity(1.f);
    const float noteHz = YSE::DSP::MidiToFreq(note);

    const unsigned N = 4096;
    YSE::DSP::buffer re(N), im(N);
    re = 0.f;
    im = 0.f;
    unsigned filled = captureSustain(v, re, N);
    REQUIRE(filled == N);
    CHECK(TestHelpers::measureRms(re) > 0.02f);

    YSE::DSP::fft f;
    f(re, im);
    float* fr = f.getReal().getPtr();
    float* fi = f.getImaginary().getPtr();
    const float binHz = static_cast<float>(YSE::SAMPLERATE) / static_cast<float>(N);

    auto binEnergy = [&](float hz) {
      int bin = static_cast<int>(hz / binHz + 0.5f);
      float e = 0.f;
      for (int k = bin - 1; k <= bin + 1; ++k) { // small window: leakage + detune
        if (k < 1 || k > static_cast<int>(N / 2)) continue;
        e += fr[k] * fr[k] + fi[k] * fi[k];
      }
      return e;
    };

    float fund = binEnergy(noteHz);
    float h2 = binEnergy(noteHz * 2.f);
    float h3 = binEnergy(noteHz * 3.f);
    CHECK(fund > 0.f);
    // A saw is harmonically rich — clear energy above the fundamental.
    CHECK(h2 > fund * 0.02f);
    CHECK(h3 > 0.f);
  }

  // ─── wavetable morph ────────────────────────────────────────────────────────

  TEST_CASE("vaVoice: wavetable morph is click-free across a sweep") {
    vaVoice v;
    vaParams& p = v.parameters();
    p.oscWave[0].store(YSE::SYNTH::VA_WAVETABLE);
    p.oscLevel[0].store(1.f);
    p.cutoff.store(16000.f);
    p.resonance.store(0.f);
    p.filterEnvAmount.store(0.f);
    p.keyTracking.store(0.f);
    p.ampAttack.store(0.002f);
    p.ampSustain.store(1.f);
    p.wavetablePosition.store(0.f); // start at bank[0] (sine)

    v.frequency(45.f); // low note → small per-sample steps
    v.velocity(1.f);

    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 8; ++i)
      v.process(intent); // settle amp env

    // Sweep the morph position over the smooth sine→triangle region while
    // rendering, and track the largest sample-to-sample jump (including across
    // block boundaries). A morph click would show up as a large discontinuity.
    const int blocks = 120;
    float prev = 0.f;
    bool havePrev = false;
    float maxStep = 0.f;
    for (int b = 0; b < blocks; ++b) {
      float pos = 0.5f * (static_cast<float>(b) / static_cast<float>(blocks - 1));
      p.wavetablePosition.store(pos); // sine (0) → triangle (~0.5)
      v.process(intent);
      float* out = v.samples[0].getPtr();
      for (unsigned i = 0; i < v.samples[0].getLength(); ++i) {
        if (havePrev) {
          float step = std::abs(out[i] - prev);
          if (step > maxStep) maxStep = step;
        }
        prev = out[i];
        havePrev = true;
      }
    }
    // Sine and triangle are continuous; a crossfade between them at a low note
    // keeps successive samples close. A click would be near full-scale.
    CHECK(maxStep < 0.2f);
  }

  TEST_CASE("vaVoice: morph position changes the timbre") {
    auto rmsAt = [](float pos) {
      vaVoice v;
      vaParams& p = v.parameters();
      p.oscWave[0].store(YSE::SYNTH::VA_WAVETABLE);
      p.oscLevel[0].store(1.f);
      p.cutoff.store(16000.f);
      p.resonance.store(0.f);
      p.filterEnvAmount.store(0.f);
      p.keyTracking.store(0.f);
      p.ampSustain.store(1.f);
      p.wavetablePosition.store(pos);
      v.frequency(57.f);
      v.velocity(1.f);
      YSE::DSP::buffer buf(2048);
      buf = 0.f;
      captureSustain(v, buf, 2048);
      return TestHelpers::measureRms(buf);
    };
    // bank[0] = sine, bank[3] = square — very different RMS/harmonic content.
    float sineRms = rmsAt(0.f);
    float squareRms = rmsAt(1.f);
    CHECK(sineRms > 0.f);
    CHECK(squareRms > 0.f);
    CHECK(std::abs(squareRms - sineRms) > 0.02f);
  }

  // ─── AKWF-style single-cycle load ───────────────────────────────────────────

  TEST_CASE("vaVoice: a 600-sample AKWF-length table loads and plays") {
    vaVoice v;
    vaParams& p = v.parameters();

    // One period of a sine at AKWF's 600-sample resolution.
    std::vector<float> cycle(600);
    for (int i = 0; i < 600; ++i)
      cycle[i] = std::sin(2.f * 3.14159265f * static_cast<float>(i) / 600.f);
    int slot = p.wavetableCount();
    p.loadWavetable(slot, cycle);
    CHECK(p.wavetableCount() == slot + 1);

    p.oscWave[0].store(YSE::SYNTH::VA_WAVETABLE);
    p.oscLevel[0].store(1.f);
    p.cutoff.store(16000.f);
    p.resonance.store(0.f);
    p.filterEnvAmount.store(0.f);
    p.keyTracking.store(0.f);
    p.ampSustain.store(1.f);
    p.wavetablePosition.store(1.f); // fully onto the newly loaded last slot

    v.frequency(69.f);
    v.velocity(1.f);
    YSE::DSP::buffer buf(2048);
    buf = 0.f;
    captureSustain(v, buf, 2048);
    CHECK(TestHelpers::measureRms(buf) > 0.02f);
  }

  // Issue #814: loading a cycle into a slot that already exists (the default
  // bank slots are 2048 samples) copy-assigns a shorter wavetable over a longer
  // one. buffer::operator= counted the wrap-around tail twice, so the slot kept
  // one sample too many and the copy read past the end of the freshly built
  // table (ASan: heap-buffer-overflow) -- leaving the table one sample long with
  // uninitialised heap data as its wrap sample, i.e. a glitch every period.
  TEST_CASE("vaVoice: a short table replacing a longer bank slot takes the short length") {
    vaVoice v;
    vaParams& p = v.parameters();
    REQUIRE(p.wavetableCount() > 0); // default bank: 2048-sample slots

    const int len = 64;
    std::vector<float> cycle(len);
    for (int i = 0; i < len; ++i)
      cycle[i] = std::sin(2.f * 3.14159265f * static_cast<float>(i) / static_cast<float>(len));
    p.loadWavetable(0, cycle); // over the 2048-sample default slot

    CHECK(p.wtBank[0].getLength() == static_cast<UInt>(len));
    for (int i = 0; i < len; ++i)
      CHECK(p.wtBank[0].getPtr()[i] == doctest::Approx(cycle[i]));
    // The wrap-around sample past the end must mirror sample 0 (readTable
    // interpolates into it on the last fraction of every period).
    CHECK(p.wtBank[0].getPtr()[len] == doctest::Approx(cycle[0]));

    // And it plays through the real voice: position 0 reads slot 0 only.
    p.oscWave[0].store(YSE::SYNTH::VA_WAVETABLE);
    p.oscLevel[0].store(1.f);
    p.cutoff.store(16000.f);
    p.resonance.store(0.f);
    p.filterEnvAmount.store(0.f);
    p.keyTracking.store(0.f);
    p.ampSustain.store(1.f);
    p.wavetablePosition.store(0.f);

    v.frequency(69.f);
    v.velocity(1.f);
    YSE::DSP::buffer buf(2048);
    buf = 0.f;
    REQUIRE(captureSustain(v, buf, 2048) == 2048u);
    CHECK(TestHelpers::measureRms(buf) > 0.02f);
    // A clean single-cycle sine table stays inside the nominal range; the stale
    // wrap sample of #814 was whatever the allocator left there.
    const float* out = buf.getPtr();
    float peak = 0.f;
    bool allFinite = true;
    for (unsigned i = 0; i < 2048; ++i) {
      if (!std::isfinite(out[i])) allFinite = false;
      if (std::abs(out[i]) > peak) peak = std::abs(out[i]);
    }
    CHECK(allFinite);
    CHECK(peak <= 1.5f);
  }

  // ─── velocity routing ───────────────────────────────────────────────────────

  TEST_CASE("vaVoice: velocity scales amplitude") {
    auto rmsForVel = [](float vel) {
      vaVoice v;
      vaParams& p = v.parameters();
      p.ampVelAmount.store(1.f);
      p.ampSustain.store(1.f);
      p.cutoff.store(16000.f);
      p.filterEnvAmount.store(0.f);
      v.frequency(60.f);
      v.velocity(vel);
      YSE::DSP::buffer buf(2048);
      buf = 0.f;
      captureSustain(v, buf, 2048);
      return TestHelpers::measureRms(buf);
    };
    float loud = rmsForVel(1.f);
    float soft = rmsForVel(0.3f);
    CHECK(loud > soft);
    CHECK(soft > 0.f);
  }

  // ─── clone() and shared patch ───────────────────────────────────────────────

  TEST_CASE("vaVoice: clone shares the patch but keeps independent state") {
    vaVoice proto;
    proto.parameters().cutoff.store(1234.f);

    std::unique_ptr<dspVoice> a(proto.clone());
    std::unique_ptr<dspVoice> b(proto.clone());
    auto* av = dynamic_cast<vaVoice*>(a.get());
    auto* bv = dynamic_cast<vaVoice*>(b.get());
    REQUIRE(av != nullptr);
    REQUIRE(bv != nullptr);

    // Same shared patch across the prototype and all clones.
    CHECK(av->patch().get() == proto.patch().get());
    CHECK(bv->patch().get() == proto.patch().get());
    CHECK(av->patch()->cutoff.load() == doctest::Approx(1234.f));

    // Independent note/render state: driving one leaves the other silent.
    av->frequency(60.f);
    av->velocity(1.f);
    SOUND_STATUS ia = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 5; ++i)
      av->process(ia);
    CHECK(bv->samples[0].isSilent());
  }

  TEST_CASE("vaVoice: editing the shared patch reaches every clone") {
    vaVoice proto;
    std::unique_ptr<dspVoice> a(proto.clone());
    auto* av = dynamic_cast<vaVoice*>(a.get());
    REQUIRE(av != nullptr);
    // A control-thread edit via the retained patch pointer is visible to the clone.
    proto.patch()->resonance.store(0.42f);
    CHECK(av->patch()->resonance.load() == doctest::Approx(0.42f));
  }

  // ─── noise ──────────────────────────────────────────────────────────────────

  // A patch of noise alone, at a constant level after a very short attack.
  static void noisePatch(vaParams & p) {
    p.oscWave[0].store(YSE::SYNTH::VA_NOISE);
    p.oscLevel[0].store(1.f);
    p.cutoff.store(16000.f);
    p.resonance.store(0.f);
    p.filterEnvAmount.store(0.f);
    p.ampAttack.store(0.f);
    p.ampSustain.store(1.f);
  }

  // The first block of a new note.
  static std::vector<float> firstBlock(dspVoice & v) {
    v.frequency(60.f);
    v.velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    const float* p = v.samples[0].getPtr();
    return std::vector<float>(p, p + v.samples[0].getLength());
  }

  TEST_CASE("vaVoice: every voice plays its own noise (#1515)") {
    vaVoice proto;
    noisePatch(proto.parameters());
    std::unique_ptr<dspVoice> a(proto.clone());
    std::unique_ptr<dspVoice> b(proto.clone());
    std::unique_ptr<dspVoice> nested(a->clone());
    vaVoice other; // the prototype of a second synth
    noisePatch(other.parameters());
    std::unique_ptr<dspVoice> c(other.clone());

    const std::vector<std::vector<float>> noise = {firstBlock(proto), firstBlock(*a),
                                                   firstBlock(*b),    firstBlock(*nested),
                                                   firstBlock(other), firstBlock(*c)};
    for (std::size_t i = 0; i < noise.size(); ++i) {
      for (std::size_t j = i + 1; j < noise.size(); ++j) {
        CAPTURE(i);
        CAPTURE(j);
        CHECK(noise[i] != noise[j]);
      }
    }
  }

  TEST_CASE("vaVoice: a new note does not repeat the noise of the last one (#1515)") {
    vaVoice v;
    noisePatch(v.parameters());
    const std::vector<float> first = firstBlock(v);
    CHECK(firstBlock(v) != first);
  }

  TEST_CASE("vaVoice: RandomSeed() repeats the noise of clones made on another thread (#1515)") {
    // The setup thread makes the clones. Whether another thread draws a random
    // number before it must not matter.
    const auto render = [](unsigned int seed, bool otherThreadDrawsFirst) {
      YSE::RandomSeed(seed);
      vaVoice proto;
      noisePatch(proto.parameters());
      if (otherThreadDrawsFirst) std::thread([] { (void)YSE::RandomF(); }).join();
      std::unique_ptr<dspVoice> a;
      std::unique_ptr<dspVoice> b;
      std::thread([&] {
        a.reset(proto.clone());
        b.reset(proto.clone());
      }).join();
      std::vector<float> out = firstBlock(*a);
      const std::vector<float> second = firstBlock(*b);
      out.insert(out.end(), second.begin(), second.end());
      return out;
    };
    const std::vector<float> first = render(1515, false);
    CHECK(render(1515, false) == first);
    CHECK(render(1515, true) == first);
    CHECK(render(1516, false) != first);
  }

  // ─── the oscillators (#1593) ────────────────────────────────────────────────

  struct ScopedRate {
    UInt saved = YSE::SAMPLERATE;
    explicit ScopedRate(UInt rate) {
      YSE::SAMPLERATE = rate;
    }
    ~ScopedRate() {
      YSE::SAMPLERATE = saved;
    }
    ScopedRate(const ScopedRate&) = delete;
    ScopedRate& operator=(const ScopedRate&) = delete;
  };

  // One oscillator at full level, a constant envelope and a filter that does as little
  // as it can.
  static void plainPatch(vaParams & p, YSE::SYNTH::VA_WAVEFORM wave) {
    p.oscWave[0].store(wave);
    p.oscLevel[0].store(1.f);
    p.cutoff.store(20000.f);
    p.resonance.store(0.f);
    p.filterEnvAmount.store(0.f);
    p.keyTracking.store(0.f);
    p.ampAttack.store(0.f);
    p.ampSustain.store(1.f);
    p.gain.store(1.f);
  }

  // `length` samples of a note that sounds.
  static std::vector<float> steady(dspVoice & v, float note, std::size_t length, int warm = 100) {
    v.frequency(note);
    v.velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < warm; ++i)
      v.process(intent);
    std::vector<float> out;
    while (out.size() < length) {
      v.process(intent);
      const float* p = v.samples[0].getPtr();
      out.insert(out.end(), p, p + v.samples[0].getLength());
    }
    out.resize(length);
    return out;
  }

  constexpr std::size_t kSpectrum = 32768;
  constexpr double kTwoPi = 6.283185307179586;

  // The amplitude of a tone of `hz`. The window is 92 dB down from 4 bins away on.
  static double toneAt(const std::vector<float>& x, double hz) {
    return TestHelpers::toneAmplitude(x.data(), x.size(), hz / YSE::SAMPLERATE,
                                      TestHelpers::Window::BLACKMAN_HARRIS);
  }

  static double decibels(double ratio) {
    return 20.0 * std::log10(std::max(ratio, 1e-12));
  }

  // At this level the ladder saturates nothing, so it is linear and can be divided out.
  constexpr float kQuiet = 0.01f;

  static std::vector<float> plainTone(YSE::SYNTH::VA_WAVEFORM wave, float note,
                                      float width = 0.5f) {
    vaVoice v;
    plainPatch(v.parameters(), wave);
    v.parameters().oscLevel[0].store(kQuiet);
    v.parameters().oscPulseWidth[0].store(width);
    return steady(v, note, kSpectrum);
  }

  // What the open filter of plainPatch() does to a tone of `hz`.
  static double throughFilter(double hz) {
    YSE::DSP::ladderFilter f;
    f.setCutoff(20000.f);
    f.reset();
    std::complex<double> sum = 0.0;
    for (int i = 0; i < 400; ++i)
      sum += static_cast<double>(f.process(i == 0 ? kQuiet : 0.f)) *
             std::polar(1.0, -kTwoPi * hz * i / YSE::SAMPLERATE);
    return std::abs(sum) / static_cast<double>(kQuiet);
  }

  // One cycle of the saw or the triangle as they were before issue #1593. A copy of how
  // DSP::wavetable made them then: `phase` is in cycles, and it scales the sum to 1 after
  // each partial that it adds.
  static std::vector<float> formerTable(double phase, double (*amplitude)(int partial)) {
    constexpr std::size_t length = 2048;
    std::vector<float> table(length + 1, 0.f);
    for (int n = 1; n <= 64; ++n) {
      float most = 0.f;
      for (std::size_t i = 0; i < length; ++i) {
        const double at = n * static_cast<double>(i) / length + phase;
        table[i] += static_cast<float>(amplitude(n) * std::cos(kTwoPi * at));
        most = std::max(most, std::fabs(table[i]));
      }
      for (std::size_t i = 0; i < length && most > 0.f; ++i)
        table[i] /= most;
    }
    table[length] = table[0];
    return table;
  }

  static std::vector<float> formerSawTable() {
    return formerTable(-0.25, [](int n) { return 1.0 / n; });
  }

  // The saw as it was before issue #1593: 64 partials at every pitch, from a table.
  static std::vector<float> formerSaw(double hz, bool filtered) {
    const std::vector<float> t = formerSawTable();
    YSE::DSP::ladderFilter f;
    f.setCutoff(20000.f);
    f.reset();
    std::vector<float> out;
    double phase = 0.0;
    const std::size_t warm = 12800;
    for (std::size_t i = 0; i < kSpectrum + warm; ++i) {
      phase += hz / YSE::SAMPLERATE;
      phase -= std::floor(phase);
      const double at = phase * 2048.0;
      const auto index = static_cast<std::size_t>(at);
      const auto rest = static_cast<float>(at - static_cast<double>(index));
      const float value = kQuiet * (t[index] + rest * (t[index + 1] - t[index]));
      const float played = filtered ? f.process(value) : value;
      if (i >= warm) out.push_back(played);
    }
    return out;
  }

  // The RMS level of the oscillator, before the filter.
  static double oscillatorLevel(const std::vector<float>& x, double hz) {
    double power = 0.0;
    for (int n = 1; n * hz < 0.42 * YSE::SAMPLERATE; ++n)
      power += 0.5 * std::pow(toneAt(x, n * hz) / throughFilter(n * hz), 2.0);
    return std::sqrt(power);
  }

  static double rmsOf(const std::vector<float>& x) {
    double power = 0.0;
    for (const float sample : x)
      power += static_cast<double>(sample) * sample;
    return std::sqrt(power / static_cast<double>(x.size()));
  }

  TEST_CASE("vaVoice: a low saw has all its partials, as 1/n (#1593)") {
    for (const UInt rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const ScopedRate scoped(rate);
      const std::vector<float> x = plainTone(YSE::SYNTH::VA_SAW, 33.f); // A1
      const double first = toneAt(x, 55.0) / throughFilter(55.0);
      double worst = 0.0;
      for (int n = 2; n * 55 <= 15000; ++n)
        worst = std::max(
            worst, std::fabs(decibels(n * toneAt(x, 55.0 * n) / throughFilter(55.0 * n) / first)));
      MESSAGE("the partial furthest from 1/n at ", rate, " Hz, in dB: ", worst);
      CHECK(worst < 1.0);
    }
  }

  TEST_CASE("vaVoice: a high saw is 20 dB cleaner than before (#1593)") {
    for (const UInt rate : {44100u, 48000u}) {
      for (const float note : {84.f, 96.f}) { // C6 and C7
        CAPTURE(rate);
        CAPTURE(note);
        const ScopedRate scoped(rate);
        const double hz = static_cast<double>(YSE::DSP::MidiToFreq(note));
        const std::vector<float> now = plainTone(YSE::SYNTH::VA_SAW, note);
        const std::vector<float> before = formerSaw(hz, true);
        const double nyquist = 0.5 * rate;
        const auto folded = [&](int n) {
          const double at = std::fmod(n * hz, static_cast<double>(rate));
          return at > nyquist ? rate - at : at;
        };
        const auto isPartial = [&](double at) {
          const double n = std::round(at / hz);
          return n * hz < nyquist && std::fabs(at - n * hz) < 6.0 * rate / kSpectrum;
        };
        double least = 1000.0;
        int compared = 0;
        for (int n = static_cast<int>(nyquist / hz) + 1; n <= 64; ++n) {
          const double at = folded(n);
          if (isPartial(at)) continue;
          // The filter takes away what is next to half the sample rate: that was below
          // what this can measure already.
          if (decibels(toneAt(before, at) / toneAt(before, hz)) < -90.0) continue;
          ++compared;
          least = std::min(least, decibels(toneAt(before, at) / toneAt(now, at)));
        }
        MESSAGE("a saw of ", hz, " Hz at ", rate, " Hz is cleaner by at least, in dB: ", least);
        CHECK(compared > 35);
        CHECK(least >= 20.0);
        // The partials above the 64th fold back as well now, but no one hears those.
        const double fundamental = toneAt(now, hz);
        double loudest = -200.0;
        for (int n = 65; n < 400; ++n)
          if (!isPartial(folded(n)))
            loudest = std::max(loudest, decibels(toneAt(now, folded(n)) / fundamental));
        CHECK(loudest < -85.0);
      }
    }
  }

  TEST_CASE("vaVoice: saw, pulse and triangle keep their level at 440 Hz (#1593)") {
    for (const UInt rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const ScopedRate scoped(rate);
      const std::vector<float> saw = formerSaw(440.0, false);
      const auto differs = [&](YSE::SYNTH::VA_WAVEFORM wave, float width, double before) {
        return decibels(oscillatorLevel(plainTone(wave, 69.f, width), 440.0) / before);
      };
      CHECK(std::fabs(differs(YSE::SYNTH::VA_SAW, 0.5f, rmsOf(saw))) < 0.5);

      const std::vector<float> table = formerSawTable();
      // A narrower one is louder than before, by 2.3 dB at 0.1: its high partials count
      // for more, and those were not those of a pulse.
      for (const float width : {0.5f, 0.25f}) {
        CAPTURE(width);
        std::vector<float> pulse;
        pulse.reserve(2048);
        for (std::size_t i = 0; i < 2048; ++i) {
          const auto other = (i + static_cast<std::size_t>(width * 2048.f)) % 2048;
          pulse.push_back(0.5f * kQuiet * (table[i] - table[other]));
        }
        CHECK(std::fabs(differs(YSE::SYNTH::VA_PULSE, width, rmsOf(pulse))) < 0.5);
      }

      // It had the even partials, so it was an octave too high.
      std::vector<float> triangle =
          formerTable(0.0, [](int n) { return n % 2 == 0 ? 1.0 / (n * n) : 0.0; });
      triangle.pop_back();
      for (float& sample : triangle)
        sample *= kQuiet;
      CHECK(std::fabs(differs(YSE::SYNTH::VA_TRIANGLE, 0.5f, rmsOf(triangle))) < 0.5);
    }
  }

  TEST_CASE("vaVoice: the partials of a pulse and a triangle (#1593)") {
    for (const UInt rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const ScopedRate scoped(rate);
      const std::vector<float> triangle = plainTone(YSE::SYNTH::VA_TRIANGLE, 45.f); // A2
      const std::vector<float> pulse = plainTone(YSE::SYNTH::VA_PULSE, 45.f, 0.25f);
      const double first = toneAt(triangle, 110.0) / throughFilter(110.0);
      const double second = toneAt(pulse, 220.0) / throughFilter(220.0);
      for (int n = 1; n * 110 <= 15000; ++n) {
        CAPTURE(n);
        // On the note itself, not an octave above it as before.
        const double level = toneAt(triangle, 110.0 * n) / throughFilter(110.0 * n);
        if (n % 2 == 0)
          CHECK(level < 1e-4 * first);
        else if (n < 40) // the others are too soft to measure
          CHECK(std::fabs(decibels(n * n * level / first)) < 1.0);
        // sin(pi n / 4) / n, relative to that at 2.
        const double wave = std::fabs(std::sin(0.125 * kTwoPi * n)) * 2.0 / n;
        const double played = toneAt(pulse, 110.0 * n) / throughFilter(110.0 * n) / second;
        if (n % 4 == 0)
          CHECK(played < 1e-3);
        else
          CHECK(std::fabs(decibels(played / wave)) < 1.0);
      }
    }
  }

  TEST_CASE("vaVoice: any pitch gives a finite signal, and nothing above half the rate (#1593)") {
    for (const YSE::SYNTH::VA_WAVEFORM wave :
         {YSE::SYNTH::VA_SAW, YSE::SYNTH::VA_PULSE, YSE::SYNTH::VA_TRIANGLE}) {
      CAPTURE(wave);
      for (const float note : {-60.f, 0.f, 120.f, 132.f, 136.5f, 200.f}) {
        CAPTURE(note);
        vaVoice v;
        plainPatch(v.parameters(), wave);
        v.parameters().oscPulseWidth[0].store(0.01f);
        float peak = 0.f;
        bool finite = true;
        for (const float sample : steady(v, note, 4096)) {
          finite = finite && std::isfinite(sample);
          peak = std::max(peak, std::fabs(sample));
        }
        CHECK(finite);
        CHECK(peak < 1.2f);
        if (note > 137.f) CHECK(peak < 1e-6f);
      }
    }
  }

  // The voice as it was before issue #1593, for a patch without saw, pulse or triangle:
  // the block of one note, `blocks` long, with the key up after `held` of them.
  static std::vector<float> formerVoice(vaParams & p, UInt noiseSeed, float hz, float velocity,
                                        int blocks, int held) {
    const auto read = [](YSE::DSP::wavetable& t, double phase) {
      const double at = (phase - std::floor(phase)) * t.getLength();
      auto i = static_cast<UInt>(at);
      if (i >= t.getLength()) i = t.getLength() - 1;
      const auto rest = static_cast<float>(at - i);
      return t.getPtr()[i] + rest * (t.getPtr()[i + 1] - t.getPtr()[i]);
    };
    const auto rate = static_cast<float>(YSE::SAMPLERATE);
    const UInt n = YSE::STANDARD_BUFFERSIZE;
    UInt noise = noiseSeed;
    double phase[3] = {0.0, 0.0, 0.0};
    YSE::DSP::lfo lfo;
    YSE::DSP::ladderFilter filter;
    YSE::SYNTH::vaADSR amp;
    YSE::SYNTH::vaADSR contour;
    amp.gateOn();
    contour.gateOn();
    std::vector<float> out;
    for (int b = 0; b < blocks; ++b) {
      if (b == held) {
        amp.gateOff();
        contour.gateOff();
      }
      amp.configure(p.ampAttack, p.ampDecay, p.ampSustain, p.ampRelease, rate);
      contour.configure(p.filterAttack, p.filterDecay, p.filterSustain, p.filterRelease, rate);
      const float swing =
          lfo(static_cast<YSE::DSP::LFO_TYPE>(p.lfoType.load()), p.lfoRate, n).getPtr()[n - 1] *
              2.f -
          1.f;
      const float semitones = swing * p.lfoToPitch.load();
      double step[3];
      for (int o = 0; o < 3; ++o)
        step[o] =
            static_cast<double>(hz * std::exp2((p.oscDetune[o].load() + semitones + 0.f) / 12.f)) /
            static_cast<double>(rate);
      const float key = p.keyTracking.load() * (YSE::DSP::FreqToMidi(hz) - 60.f) / 12.f;
      const float envelope = p.filterEnvAmount.load() * contour.level();
      const float wobble = swing * p.lfoToCutoff.load();
      const float touch = velocity * p.filterVelAmount.load();
      filter.setResonance(p.resonance);
      filter.setCutoff(p.cutoff.load() * std::exp2(key + envelope + wobble + touch));
      if (b == 0) filter.reset();
      contour.advance(static_cast<int>(n));
      const float follows = p.ampVelAmount.load();
      const float gain = p.gain.load() * ((1.f - follows) + follows * velocity);
      for (UInt i = 0; i < n; ++i) {
        float sum = 0.f;
        for (int o = 0; o < 3; ++o) {
          phase[o] += step[o];
          if (phase[o] >= 1.0) phase[o] -= std::floor(phase[o]);
          if (p.oscLevel[o].load() <= 0.f) continue;
          float value = 0.f;
          if (p.oscWave[o].load() == YSE::SYNTH::VA_SINE) {
            value = read(p.sineTable, phase[o]);
          } else {
            noise = noise * 1664525u + 1013904223u;
            value = (static_cast<float>(noise >> 8) / 8388608.f) - 1.f;
          }
          sum += value * p.oscLevel[o].load();
        }
        const float filtered = filter.process(sum);
        const float level = amp.tick();
        out.push_back(filtered * level * gain);
      }
    }
    return out;
  }

  TEST_CASE("vaVoice: sine and noise with the first filter sound as before, bit for bit (#1593)") {
    using wave = YSE::SYNTH::VA_WAVEFORM;
    struct patch {
      wave one, two, three;
    };
    for (const UInt rate : {44100u, 48000u}) {
      const ScopedRate scoped(rate);
      for (const patch& waves : {patch{wave::VA_SINE, wave::VA_SINE, wave::VA_SINE},
                                 patch{wave::VA_NOISE, wave::VA_SINE, wave::VA_NOISE}}) {
        for (const float note : {31.f, 60.f, 91.f}) {
          CAPTURE(rate);
          CAPTURE(note);
          YSE::RandomSeed(1593);
          const UInt seed = YSE::DSP::detail::NewWhiteSeed();
          YSE::RandomSeed(1593);
          vaVoice v;
          vaParams& p = v.parameters();
          p.oscWave[0].store(waves.one);
          p.oscWave[1].store(waves.two);
          p.oscWave[2].store(waves.three);
          p.oscLevel[1].store(0.5f);
          p.oscLevel[2].store(0.3f);
          p.oscDetune[1].store(7.02f);
          p.resonance.store(0.85f);
          p.filterVelAmount.store(0.5f);
          p.lfoToPitch.store(0.4f);
          p.lfoToCutoff.store(1.5f);
          // Without an effect on this filter.
          p.filterDrive.store(24.f);
          p.filterMode.store(YSE::DSP::analogFilter::HIGHPASS);

          v.frequency(note);
          v.velocity(0.7f);
          SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
          std::vector<float> now;
          for (int b = 0; b < 200; ++b) {
            if (b == 120) intent = YSE::SS_WANTSTOSTOP;
            v.process(intent);
            const float* x = v.samples[0].getPtr();
            now.insert(now.end(), x, x + v.samples[0].getLength());
          }
          const bool same = now == formerVoice(p, seed, YSE::DSP::MidiToFreq(note), 0.7f, 200, 120);
          CHECK(same);
          CHECK(rmsOf(now) > 0.005);
        }
      }
    }
  }

  // ─── the LFO (#1637) ────────────────────────────────────────────────────────

  TEST_CASE("vaVoice: an LFO that is off, or at 0 Hz, moves nothing (#1637)") {
    struct route {
      std::string name;
      aFlt vaParams::* depth;
      float amount;
    };
    const auto render = [](const route& to, float amount, YSE::DSP::LFO_TYPE shape, float rate) {
      vaVoice v;
      vaParams& p = v.parameters();
      plainPatch(p, YSE::SYNTH::VA_WAVETABLE);
      p.cutoff.store(1000.f);
      p.lfoType.store(shape);
      p.lfoRate.store(rate);
      (p.*to.depth).store(amount);
      return steady(v, 57.f, 4096);
    };
    for (const route& to :
         {route{"pitch", &vaParams::lfoToPitch, 12.f}, route{"cutoff", &vaParams::lfoToCutoff, 2.f},
          route{"wavetable", &vaParams::lfoToWavetable, 0.5f}}) {
      CAPTURE(to.name);
      const std::vector<float> still = render(to, 0.f, YSE::DSP::LFO_SINE, 5.f);
      REQUIRE(rmsOf(still) > 0.01);
      const bool none = render(to, to.amount, YSE::DSP::LFO_NONE, 5.f) == still;
      CHECK(none);
      for (int shape = YSE::DSP::LFO_SAW; shape < YSE::DSP::LFO_COUNT_; ++shape) {
        CAPTURE(shape);
        const auto type = static_cast<YSE::DSP::LFO_TYPE>(shape);
        const bool zero = render(to, to.amount, type, 0.f) == still;
        CHECK(zero);
        const bool runs = render(to, to.amount, type, 5.f) != still;
        CHECK(runs);
      }
    }
  }

  // ─── the filter models (#1593) ──────────────────────────────────────────────

  using filterModel = YSE::DSP::analogFilter;

  TEST_CASE("vaVoice: a filter model sounds as DSP::analogFilter does (#1593)") {
    for (const UInt rate : {44100u, 48000u}) {
      const ScopedRate scoped(rate);
      for (int model = YSE::SYNTH::VA_TRANSISTOR_LADDER; model < YSE::SYNTH::VA_FILTER_COUNT_;
           ++model) {
        for (int mode = filterModel::LOWPASS_24; mode <= filterModel::NOTCH; ++mode) {
          CAPTURE(rate);
          CAPTURE(model);
          CAPTURE(mode);
          vaVoice v;
          vaParams& p = v.parameters();
          plainPatch(p, YSE::SYNTH::VA_SINE);
          p.oscLevel[0].store(0.5f);
          p.filterModel.store(model);
          p.filterMode.store(mode);
          p.filterDrive.store(20.f);
          p.cutoff.store(700.f);
          p.resonance.store(0.6f);

          // The same sine, through a filter of our own.
          const auto which = static_cast<filterModel::MODEL>(model - 1);
          filterModel f(which);
          const bool has = filterModel::Has(which, static_cast<filterModel::MODE>(mode));
          f.mode(static_cast<filterModel::MODE>(mode)); // ignored when it does not have it
          CHECK((f.mode() == mode) == has);
          f.cutoff(700.f).resonance(0.6f).drive(20.f);

          v.frequency(57.f);
          v.velocity(1.f);
          const double hz = static_cast<double>(YSE::DSP::MidiToFreq(57.f));
          const double step = hz / rate;
          double phase = 0.0;
          SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
          YSE::DSP::buffer in(YSE::STANDARD_BUFFERSIZE);
          float furthest = 0.f;
          float loudest = 0.f;
          for (int b = 0; b < 60; ++b) {
            v.process(intent);
            for (UInt i = 0; i < in.getLength(); ++i) {
              phase += step;
              phase -= std::floor(phase);
              in.getPtr()[i] = 0.5f * static_cast<float>(std::cos(kTwoPi * phase));
            }
            YSE::DSP::buffer& out = f(in);
            for (UInt i = 0; b > 0 && i < in.getLength(); ++i) { // after the attack
              furthest = std::max(furthest, std::fabs(out.getPtr()[i] - v.samples[0].getPtr()[i]));
              loudest = std::max(loudest, std::fabs(out.getPtr()[i]));
            }
          }
          CHECK(loudest > 0.05f);
          CHECK(furthest < 1e-3f);
        }
      }
    }
  }

  // The largest step from one sample to the next.
  static float largestStep(const std::vector<float>& x) {
    float most = 0.f;
    for (std::size_t i = 1; i < x.size(); ++i)
      most = std::max(most, std::fabs(x[i] - x[i - 1]));
    return most;
  }

  TEST_CASE("vaVoice: another filter model during a note does not click or allocate (#1593)") {
    for (const UInt rate : {44100u, 48000u}) {
      const ScopedRate scoped(rate);
      // The cutoff is where every model lets the note through.
      const auto patched = [](vaParams& p, int model) {
        plainPatch(p, YSE::SYNTH::VA_SINE);
        p.oscLevel[0].store(0.5f);
        p.cutoff.store(1500.f);
        p.resonance.store(0.5f);
        p.filterModel.store(model);
      };
      float steepest = 0.f;
      float peak = 0.f;
      for (int model = 0; model < YSE::SYNTH::VA_FILTER_COUNT_; ++model) {
        vaVoice v;
        patched(v.parameters(), model);
        const std::vector<float> x = steady(v, 57.f, 8192);
        steepest = std::max(steepest, largestStep(x));
        peak = std::max(peak, *std::max_element(x.begin(), x.end()));
      }

      vaVoice v;
      patched(v.parameters(), 0);
      std::vector<float> x = steady(v, 57.f, 1024);
      x.reserve(400000);
      SOUND_STATUS intent = YSE::SS_PLAYING;
      const auto play = [&](int blocks) {
        for (int i = 0; i < blocks; ++i) {
          v.process(intent);
          const float* p = v.samples[0].getPtr();
          x.insert(x.end(), p, p + v.samples[0].getLength());
        }
      };
      int allocated = 0;
      {
        const TestHelpers::ProbeScope probe;
        for (int from = 0; from < YSE::SYNTH::VA_FILTER_COUNT_; ++from) {
          for (int to = 0; to < YSE::SYNTH::VA_FILTER_COUNT_; ++to) {
            v.parameters().filterModel.store(from);
            play(11);
            v.parameters().filterModel.store(to);
            play(9);
          }
        }
        // Modes that all let the note through, and changes that come while one fades.
        v.parameters().filterModel.store(YSE::SYNTH::VA_TRANSISTOR_LADDER);
        play(10);
        for (int i = 0; i < 40; ++i) {
          v.parameters().filterMode.store(i % 2 == 0 ? filterModel::LOWPASS_12
                                                     : filterModel::LOWPASS_24);
          play(1 + i % 7);
          v.parameters().filterModel.store(i % YSE::SYNTH::VA_FILTER_COUNT_);
          play(1 + i % 3);
        }
        allocated = TestHelpers::g_alloc_count.load();
      }
      CHECK(allocated == 0);
      // A fade of 384 samples adds at most this to a step.
      const float fades = 2.f * peak / 384.f;
      CAPTURE(peak);
      CAPTURE(steepest);
      CHECK(largestStep(x) < 1.02f * steepest + fades);
      CHECK(1.02f * steepest + fades < 0.05f * peak); // so a real click would be seen
    }
  }

  TEST_CASE("vaVoice: after a fade, or at a new note, only the chosen filter is left (#1593)") {
    const auto patched = [](vaParams& p, int model) {
      plainPatch(p, YSE::SYNTH::VA_SAW);
      p.cutoff.store(900.f);
      p.resonance.store(0.4f);
      p.filterDrive.store(24.f); // without it, the two at 12 dB are alike
      p.filterModel.store(model);
    };
    const auto furthest = [](YSE::DSP::buffer& x, YSE::DSP::buffer& y) {
      float most = 0.f;
      for (UInt i = 0; i < x.getLength(); ++i)
        most = std::max(most, std::fabs(x.getPtr()[i] - y.getPtr()[i]));
      return most;
    };
    for (int from = 0; from < YSE::SYNTH::VA_FILTER_COUNT_; ++from) {
      for (int to = 0; to < YSE::SYNTH::VA_FILTER_COUNT_; ++to) {
        if (from == to) continue;
        CAPTURE(from);
        CAPTURE(to);
        vaVoice v;
        vaVoice always;
        patched(v.parameters(), from);
        patched(always.parameters(), to);
        SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
        SOUND_STATUS other = YSE::SS_WANTSTOPLAY;
        const auto play = [&](int blocks) {
          for (int i = 0; i < blocks; ++i) {
            v.process(intent);
            always.process(other);
          }
        };
        for (vaVoice* voice : {&v, &always}) {
          voice->frequency(45.f);
          voice->velocity(1.f);
        }
        play(20);
        CHECK(furthest(v.samples[0], always.samples[0]) > 0.003f);
        v.parameters().filterModel.store(to);
        play(60);
        CHECK(furthest(v.samples[0], always.samples[0]) < 1e-4f);

        // A new note in the middle of a fade back begins with its own filter at once.
        v.parameters().filterModel.store(from);
        play(2);
        v.parameters().filterModel.store(to);
        intent = YSE::SS_WANTSTOPLAY;
        other = YSE::SS_WANTSTOPLAY;
        play(1);
        CHECK(furthest(v.samples[0], always.samples[0]) == 0.f);
        play(20);
        CHECK(furthest(v.samples[0], always.samples[0]) == 0.f);
      }
    }
  }

  // ─── drift (#1593) ──────────────────────────────────────────────────────────

  // The pitch of a sine in Hz, from the first to the last time that it crosses 0 upwards.
  static double pitchOf(const std::vector<float>& x) {
    double first = -1.0;
    double last = -1.0;
    int cycles = -1;
    for (std::size_t i = 1; i < x.size(); ++i) {
      if (!(x[i - 1] < 0.f && x[i] >= 0.f)) continue;
      last = static_cast<double>(i) - static_cast<double>(x[i] / (x[i] - x[i - 1]));
      if (first < 0.0) first = last;
      ++cycles;
    }
    return cycles > 0 ? cycles * static_cast<double>(YSE::SAMPLERATE) / (last - first) : 0.0;
  }

  TEST_CASE("vaVoice: with drift, voices on one key differ, and a seed repeats them (#1593)") {
    const auto cents = [](double hz) { return 1200.0 * std::log2(hz / 440.0); };
    for (const UInt rate : {44100u, 48000u}) {
      CAPTURE(rate);
      const ScopedRate scoped(rate);
      const auto render = [](UInt seed, float drift) {
        YSE::RandomSeed(seed);
        vaVoice proto;
        plainPatch(proto.parameters(), YSE::SYNTH::VA_SINE);
        proto.parameters().drift.store(drift);
        std::vector<std::vector<float>> voices;
        for (int i = 0; i < 8; ++i) {
          const std::unique_ptr<dspVoice> voice(proto.clone());
          voices.push_back(steady(*voice, 69.f, 24000));
        }
        return voices;
      };
      const auto voices = render(1, 1.f);
      double low = 1000.0;
      double high = -1000.0;
      for (const std::vector<float>& x : voices) {
        const double off = cents(pitchOf(x));
        CHECK(std::fabs(off) < 100.0 * YSE::SYNTH::componentDrift::PITCH + 0.05);
        low = std::min(low, off);
        high = std::max(high, off);
      }
      CHECK(high - low > 3.0);
      for (std::size_t i = 1; i < voices.size(); ++i)
        CHECK(std::fabs(cents(pitchOf(voices[i])) - cents(pitchOf(voices[0]))) > 0.01);
      const bool repeats = render(1, 1.f) == voices;
      CHECK(repeats);
      const bool another = render(2, 1.f) != voices;
      CHECK(another);

      // Without drift they are all the same.
      const auto still = render(1, 0.f);
      const bool alike = std::all_of(still.begin(), still.end(),
                                     [&](const std::vector<float>& x) { return x == still[0]; });
      CHECK(alike);
      CHECK(std::fabs(cents(pitchOf(still[0]))) < 0.05);
    }
  }

  TEST_CASE("vaVoice: drift reaches the oscillators, filter, envelopes and level (#1593)") {
    // Each patch hears one part of the drift. Two voices then differ.
    const auto differs = [](void (*change)(vaParams&)) {
      YSE::RandomSeed(5);
      vaVoice proto;
      vaParams& p = proto.parameters();
      plainPatch(p, YSE::SYNTH::VA_NOISE);
      p.drift.store(1.f);
      change(p);
      std::vector<float> levels;
      for (int i = 0; i < 2; ++i) {
        const std::unique_ptr<dspVoice> voice(proto.clone());
        levels.push_back(static_cast<float>(rmsOf(steady(*voice, 60.f, 48000, 1))));
      }
      return std::fabs(decibels(levels[0] / levels[1]));
    };
    const double level = differs([](vaParams&) {});
    CHECK(level > 0.03);
    CHECK(level < 1.5);
    CHECK(differs([](vaParams& p) { p.cutoff.store(300.f); }) != doctest::Approx(level));
    CHECK(differs([](vaParams& p) {
            p.cutoff.store(300.f);
            p.resonance.store(0.9f);
          }) != doctest::Approx(level));
    CHECK(differs([](vaParams& p) {
            p.ampDecay.store(0.4f);
            p.ampSustain.store(0.f);
          }) != doctest::Approx(level));
  }

  // ─── real-time discipline ───────────────────────────────────────────────────

  TEST_CASE("vaVoice: process() does not allocate after warm-up") {
    vaVoice v;
    vaParams& p = v.parameters();
    p.oscLevel[1].store(0.5f);
    p.oscWave[1].store(YSE::SYNTH::VA_PULSE);
    p.lfoToCutoff.store(1.f);
    p.lfoToPitch.store(0.5f);
    p.filterEnvAmount.store(2.f);
    p.drift.store(1.f);
    v.frequency(64.f);
    v.velocity(0.8f);

    // Warm up every path: attack, sustain, release, retrigger.
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 30; ++i)
      v.process(intent);
    intent = YSE::SS_WANTSTOSTOP;
    for (int i = 0; i < 1000 && intent != YSE::SS_STOPPED; ++i)
      v.process(intent);
    intent = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 5; ++i)
      v.process(intent);

    {
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 40; ++i)
        v.process(intent);
      intent = YSE::SS_WANTSTOSTOP;
      for (int i = 0; i < 1000 && intent != YSE::SS_STOPPED; ++i)
        v.process(intent);
      v.process(intent);
      intent = YSE::SS_WANTSTOPLAY;
      for (int i = 0; i < 10; ++i)
        v.process(intent);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

} // TEST_SUITE("dsp")
