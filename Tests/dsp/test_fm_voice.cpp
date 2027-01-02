// Tests for YSE::SYNTH::fmVoice (issue #176) — the DX7-class 6-operator FM
// voice ported from music-synthesizer-for-android, and its fmPatch contract.
//
// Coverage:
//   - intent-driven lifecycle (WANTSTOPLAY -> PLAYING -> release -> STOPPED),
//   - the built-in sine patch renders a clean tone at the requested pitch
//     (FFT peak-bin),
//   - the 2-operator FM patch generates sidebands the sine patch does not
//     (carrier + sideband spectrum),
//   - all 32 algorithms instantiate and render finite, non-silent audio
//     (algorithm routing + feedback stability),
//   - clone() shares the patch but keeps independent per-voice state,
//   - the first note does not depend on what the memory of the voice held, and a
//     later note not on the end of the one before (#1608),
//   - values out of range are limited on their way to the core (#1610),
//   - a pitch above the frequency table stays at the top of it (#1614),
//   - process() does not allocate after warm-up,
//   - fmPatch::toUnpacked lays fields out at the byte offsets #177 depends on.
//
// No audio device required; SAMPLERATE is initialised by the
// portaudioDeviceManager translation unit at static-initialisation time (48000
// by default; CI also forces 44100). Tones and windows are derived from the
// actual SAMPLERATE so the tests hold at any rate.

#include <doctest/doctest.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

#include "dsp/fm/fmVoice.hpp"
#include "dsp/fm/fmPatch.hpp"
#include "dsp/fm/msfa/freqlut.h"
#include "dsp/fm/msfa/sin.h"
#include "dsp/fourier/fft.hpp"
#include "dsp/math.hpp"
#include "support/audio_helpers.hpp"
#include "support/alloc_probe.hpp"

// Last, because they define N and LG_N as macros, and the tests use N as a name.
#include "dsp/fm/msfa/controllers.h"
#include "dsp/fm/msfa/dx7note.h"
#include "dsp/fm/msfa/fm_core.h"
#include "dsp/fm/msfa/pitchenv.h"
static constexpr int kCoreBlock = N;
#undef N
#undef LG_N

// Part of the core that no header declares.
namespace YSE::DSP::msfa {
  int ScaleVelocity(int velocity, int sensitivity);
}

TEST_SUITE("dsp") {

  using YSE::SOUND_STATUS;
  using YSE::SYNTH::fmPatch;
  using YSE::SYNTH::fmVoice;

  // Drive a voice to note-on, let it settle, then capture N samples of the
  // sustaining tone in STANDARD_BUFFERSIZE blocks.
  static unsigned captureSustain(fmVoice & v, YSE::DSP::buffer & out, unsigned N, int warm = 8) {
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

  // Summed magnitude-squared energy in a small window around `hz`.
  static float binEnergy(float* re, float* im, unsigned N, float hz) {
    const float binHz = static_cast<float>(YSE::SAMPLERATE) / static_cast<float>(N);
    int bin = static_cast<int>(std::lround(hz / binHz));
    float e = 0.f;
    for (int k = bin - 1; k <= bin + 1; ++k) {
      if (k < 1 || k > static_cast<int>(N / 2)) continue;
      e += re[k] * re[k] + im[k] * im[k];
    }
    return e;
  }

  // ─── lifecycle ──────────────────────────────────────────────────────────────

  TEST_CASE("fmVoice: WANTSTOPLAY settles the intent to PLAYING and sounds") {
    fmVoice v;
    v.frequency(69.f);
    v.velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    CHECK(intent == YSE::SS_PLAYING);
    for (int i = 0; i < 20; ++i)
      v.process(intent);
    CHECK(TestHelpers::measureRms(v.samples[0]) > 0.005f);
  }

  TEST_CASE("fmVoice: WANTSTOSTOP releases and settles to STOPPED") {
    fmVoice v;
    v.frequency(69.f);
    v.velocity(1.f);

    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 20; ++i)
      v.process(intent);

    intent = YSE::SS_WANTSTOSTOP;
    int blocks = 0;
    const int kMax = 2000;
    while (intent != YSE::SS_STOPPED && blocks < kMax) {
      v.process(intent);
      ++blocks;
    }
    CHECK(intent == YSE::SS_STOPPED);
    CHECK(blocks < kMax);
  }

  TEST_CASE("fmVoice: released before it ever attacked settles immediately") {
    fmVoice v;
    v.frequency(60.f);
    v.velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOSTOP; // note-off with no prior note-on
    v.process(intent);
    CHECK(intent == YSE::SS_STOPPED);
  }

  // ─── pitch (sine patch) ───────────────────────────────────────────────────

  TEST_CASE("fmVoice: sine patch renders a tone at the requested pitch") {
    fmVoice v; // constructs with the sine patch by default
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
    CHECK(TestHelpers::measureRms(re) > 0.005f);

    YSE::DSP::fft f;
    f(re, im);
    unsigned peak = TestHelpers::peakBinIndex(f.getReal().getPtr(), f.getImaginary().getPtr(), N);
    const float binHz = static_cast<float>(YSE::SAMPLERATE) / static_cast<float>(N);
    const float peakHz = static_cast<float>(peak) * binHz;
    CHECK(std::abs(peakHz - noteHz) < 3.f * binHz);
  }

  // ─── FM sidebands (carrier + sideband structure) ─────────────────────────

  TEST_CASE("fmVoice: 2-operator FM patch generates sidebands the sine patch lacks") {
    const float note = 57.f; // A3, ~220 Hz — fundamental + 2nd well resolved
    const float noteHz = YSE::DSP::MidiToFreq(note);
    const unsigned N = 4096;

    // Sine reference: essentially no energy at 2f.
    fmVoice sine;
    sine.setPatch(fmPatch::sine());
    sine.frequency(note);
    sine.velocity(1.f);
    YSE::DSP::buffer sre(N), sim(N);
    sre = 0.f;
    sim = 0.f;
    REQUIRE(captureSustain(sine, sre, N) == N);
    YSE::DSP::fft sf;
    sf(sre, sim);
    float sineFund = binEnergy(sf.getReal().getPtr(), sf.getImaginary().getPtr(), N, noteHz);
    float sineHarm = binEnergy(sf.getReal().getPtr(), sf.getImaginary().getPtr(), N, 2.f * noteHz);

    // 2-op FM: carrier plus real sideband energy at 2f.
    fmVoice fm;
    fm.setPatch(fmPatch::fm2op());
    fm.frequency(note);
    fm.velocity(1.f);
    YSE::DSP::buffer fre(N), fim(N);
    fre = 0.f;
    fim = 0.f;
    REQUIRE(captureSustain(fm, fre, N) == N);
    CHECK(TestHelpers::measureRms(fre) > 0.005f);
    YSE::DSP::fft ff;
    ff(fre, fim);
    float fmFund = binEnergy(ff.getReal().getPtr(), ff.getImaginary().getPtr(), N, noteHz);
    float fmHarm = binEnergy(ff.getReal().getPtr(), ff.getImaginary().getPtr(), N, 2.f * noteHz);

    // The carrier is present in both.
    CHECK(fmFund > 0.f);
    CHECK(sineFund > 0.f);
    // The FM patch has substantial sideband energy at 2f...
    CHECK(fmHarm > 0.05f * fmFund);
    // ...far more than the near-pure sine reference.
    CHECK(fmHarm > 10.f * sineHarm);
  }

  // ─── all 32 algorithms (routing + feedback stability) ────────────────────

  TEST_CASE("fmVoice: all 32 algorithms instantiate and render finite audio") {
    for (int alg = 0; alg < 32; ++alg) {
      fmPatch p = fmPatch::brass();
      p.algorithm = static_cast<uint8_t>(alg);
      // Ensure every operator can sound so each algorithm's carriers are lit.
      for (int i = 0; i < 6; ++i)
        p.op[i].outputLevel = 99;

      fmVoice v;
      v.setPatch(p);
      v.frequency(60.f);
      v.velocity(1.f);

      const unsigned N = 512;
      YSE::DSP::buffer buf(N);
      buf = 0.f;
      unsigned filled = captureSustain(v, buf, N, /*warm*/ 4);
      REQUIRE(filled == N);

      float* d = buf.getPtr();
      bool allFinite = true;
      for (unsigned i = 0; i < N; ++i)
        if (!std::isfinite(d[i])) allFinite = false;

      INFO("algorithm index = " << alg);
      CHECK(allFinite);
      CHECK(TestHelpers::measureRms(buf) > 0.f);
    }
  }

  // ─── clone semantics ──────────────────────────────────────────────────────

  TEST_CASE("fmVoice: clone shares the patch but keeps independent state") {
    fmVoice proto;
    proto.parameters().feedback = 3;
    std::unique_ptr<YSE::SYNTH::dspVoice> a(proto.clone());
    std::unique_ptr<YSE::SYNTH::dspVoice> b(proto.clone());

    auto* fa = dynamic_cast<fmVoice*>(a.get());
    auto* fb = dynamic_cast<fmVoice*>(b.get());
    REQUIRE(fa != nullptr);
    REQUIRE(fb != nullptr);

    // Same shared patch object.
    CHECK(fa->patch().get() == proto.patch().get());
    CHECK(fb->patch().get() == proto.patch().get());

    // Independent DSP state: play A only; B stays silent.
    fa->frequency(69.f);
    fa->velocity(1.f);
    fb->frequency(69.f);
    fb->velocity(1.f);
    SOUND_STATUS ia = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 20; ++i)
      fa->process(ia);
    SOUND_STATUS ib = YSE::SS_STOPPED;
    fb->process(ib);
    CHECK(TestHelpers::measureRms(fa->samples[0]) > 0.005f);
    CHECK(TestHelpers::measureRms(fb->samples[0]) == doctest::Approx(0.f));
  }

  // ─── known start values (#1608) ───────────────────────────────────────────

  // The samples of `blocks` blocks of a new note 60 on `v`.
  static std::vector<float> renderNote(fmVoice & v, int blocks) {
    std::vector<float> out;
    v.frequency(60.f);
    v.velocity(1.f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    for (int b = 0; b < blocks; ++b) {
      v.process(intent);
      const float* d = v.samples[0].getPtr();
      out.insert(out.end(), d, d + v.samples[0].getLength());
    }
    return out;
  }

  // Full feedback, and an LFO that moves the pitch.
  static fmPatch feedbackPatch(int algorithm, int waveform, bool sync) {
    fmPatch p = fmPatch::brass();
    p.algorithm = static_cast<uint8_t>(algorithm);
    p.feedback = 7;
    p.lfoSpeed = 80;
    p.lfoPitchModDepth = 50;
    p.pitchModSens = 3;
    p.lfoWaveform = static_cast<uint8_t>(waveform);
    p.lfoSync = sync ? 1 : 0;
    return p;
  }

  TEST_CASE("fmVoice: the first note does not depend on what the memory held (#1608)") {
    const auto render = [](const fmPatch& p, unsigned char byte, bool cloned) {
      std::unique_ptr<fmVoice> v;
      std::unique_ptr<YSE::SYNTH::dspVoice> copy;
      {
        TestHelpers::AllocFillScope fill(byte);
        v = std::make_unique<fmVoice>();
        v->setPatch(p);
        if (cloned) copy.reset(v->clone());
      }
      return renderNote(cloned ? dynamic_cast<fmVoice&>(*copy) : *v, 60);
    };
    // Each algorithm has its own way through the buffers of the core.
    for (int algorithm = 0; algorithm < 32; ++algorithm) {
      const int waveform = algorithm % 6;
      for (const bool sync : {true, false}) {
        CAPTURE(algorithm);
        CAPTURE(waveform);
        CAPTURE(sync);
        const fmPatch p = feedbackPatch(algorithm, waveform, sync);
        const bool cloned = algorithm % 2 == 1;
        const std::vector<float> zeroed = render(p, 0x00, cloned);
        CHECK(render(p, 0x5A, cloned) == zeroed);
        CHECK(render(p, 0xA5, cloned) == zeroed);
      }
    }
  }

  TEST_CASE("fmVoice: a new note starts without the feedback of the note before (#1608)") {
    fmVoice v;
    // The LFO starts again with the key, so nothing else goes on between the notes.
    v.setPatch(feedbackPatch(21, 0, true));
    const std::vector<float> first = renderNote(v, 20);
    CHECK(renderNote(v, 20) == first);
  }

  // ─── values out of range (#1610) ──────────────────────────────────────────

  // One byte of the patch, and the highest value it can have.
  struct PatchField {
    const char* name;
    uint8_t& value;
    uint8_t highest;
  };

  // Every field but the name. The fields of `op` stand for those of all operators.
  static std::vector<PatchField> patchFields(fmPatch & p, int op) {
    YSE::SYNTH::fmOperator& o = p.op[op];
    std::vector<PatchField> fields = {
        {"levelScaleBreakPoint", o.levelScaleBreakPoint, 99},
        {"levelScaleLeftDepth", o.levelScaleLeftDepth, 99},
        {"levelScaleRightDepth", o.levelScaleRightDepth, 99},
        {"levelScaleLeftCurve", o.levelScaleLeftCurve, 3},
        {"levelScaleRightCurve", o.levelScaleRightCurve, 3},
        {"rateScaling", o.rateScaling, 7},
        {"ampModSens", o.ampModSens, 3},
        {"keyVelSens", o.keyVelSens, 7},
        {"outputLevel", o.outputLevel, 99},
        {"oscMode", o.oscMode, 1},
        {"freqCoarse", o.freqCoarse, 31},
        {"freqFine", o.freqFine, 99},
        {"detune", o.detune, 14},
        {"algorithm", p.algorithm, 31},
        {"feedback", p.feedback, 7},
        {"oscKeySync", p.oscKeySync, 1},
        {"lfoSpeed", p.lfoSpeed, 99},
        {"lfoDelay", p.lfoDelay, 99},
        {"lfoPitchModDepth", p.lfoPitchModDepth, 99},
        {"lfoAmpModDepth", p.lfoAmpModDepth, 99},
        {"lfoSync", p.lfoSync, 1},
        {"lfoWaveform", p.lfoWaveform, 5},
        {"pitchModSens", p.pitchModSens, 7},
        {"transpose", p.transpose, 48},
        {"opEnabled", p.opEnabled, 0x3f},
    };
    for (int i = 0; i < 4; ++i) {
      fields.push_back({"egRate", o.egRate[i], 99});
      fields.push_back({"egLevel", o.egLevel[i], 99});
      fields.push_back({"pitchEgRate", p.pitchEgRate[i], 99});
      fields.push_back({"pitchEgLevel", p.pitchEgLevel[i], 99});
    }
    return fields;
  }

  static std::vector<char> unpacked(const fmPatch& p) {
    std::vector<char> bytes(156);
    p.toUnpacked(bytes.data());
    return bytes;
  }

  TEST_CASE("fmPatch: toUnpacked limits every field to its range (#1610)") {
    const size_t count = [] {
      fmPatch p{};
      return patchFields(p, 0).size();
    }();
    for (int op = 0; op < 6; ++op) {
      for (size_t f = 0; f < count; ++f) {
        fmPatch p = feedbackPatch(4, 2, true);
        const PatchField field = patchFields(p, op)[f];
        CAPTURE(op);
        CAPTURE(field.name);
        field.value = field.highest;
        const std::vector<char> highest = unpacked(p);
        // In range: the byte goes through as it is.
        CHECK(std::count(highest.begin(), highest.end(), static_cast<char>(field.highest)) > 0);
        field.value = static_cast<uint8_t>(field.highest - 1);
        CHECK(unpacked(p) != highest);
        // 128 and up are negative where char is signed.
        for (const int value : {field.highest + 1, 127, 128, 255}) {
          CAPTURE(value);
          field.value = static_cast<uint8_t>(value);
          CHECK(unpacked(p) == highest);
        }
      }
    }
  }

  TEST_CASE("fmVoice: a value out of range plays as the highest in range (#1610)") {
    const size_t count = [] {
      fmPatch p{};
      return patchFields(p, 0).size();
    }();
    const auto render = [](const fmPatch& p) {
      fmVoice v;
      v.setPatch(p);
      return renderNote(v, 20);
    };
    for (size_t f = 0; f < count; ++f) {
      fmPatch p = feedbackPatch(4, 2, true);
      const PatchField field = patchFields(p, 1)[f];
      CAPTURE(field.name);
      field.value = field.highest;
      const std::vector<float> highest = render(p);
      for (const int value : {field.highest + 1, 127, 128, 255}) {
        CAPTURE(value);
        field.value = static_cast<uint8_t>(value);
        CHECK(render(p) == highest);
      }
    }
  }

  TEST_CASE("fmVoice: a note takes over the voice with an algorithm out of range too (#1610)") {
    fmVoice v;
    v.parameters().algorithm = 200;
    renderNote(v, 1);
    CHECK(v.restarts());
  }

  // ─── a pitch above the frequency table (#1614) ────────────────────────────

  TEST_CASE("fmVoice: the frequency table goes up to 2^21 Hz and stays there (#1614)") {
    using YSE::DSP::msfa::Freqlut;
    fmVoice v; // fills the table
    // Q24 octaves: 21.0 is 2^21 Hz.
    const int32_t end = 21 << 24;
    const int32_t top = Freqlut::lookup(end - 1);
    CHECK(top == doctest::Approx(std::pow(2.0, 45) / YSE::SAMPLERATE).epsilon(1e-6));
    // An octave lower is half of it, so the top of the table is not cut off.
    CHECK(std::abs(Freqlut::lookup(end - 1 - (1 << 24)) - top / 2) <= 1);

    int32_t last = 0;
    for (int32_t pitch = 0; pitch < end; pitch += 99991) {
      const int32_t step = Freqlut::lookup(pitch);
      if (step < last) FAIL_CHECK("the pitch falls at " << pitch);
      last = step;
    }
    CHECK(last <= top);
    // No patch goes above 25 octaves.
    for (int32_t pitch = end; pitch < 25 << 24; pitch += 99991) {
      if (Freqlut::lookup(pitch) != top) FAIL_CHECK("not the highest pitch at " << pitch);
    }
  }

  TEST_CASE("fmVoice: the frequency table falls to zero for a bend far down (#1591)") {
    using YSE::DSP::msfa::Freqlut;
    fmVoice v; // fills the table
    int32_t last = Freqlut::lookup(0);
    for (int32_t pitch = 0; pitch > -(24 << 24); pitch -= 99991) {
      const int32_t step = Freqlut::lookup(pitch);
      if (step > last || step < 0) FAIL_CHECK("the pitch rises at " << pitch);
      last = step;
    }
    CHECK(last == 0);
  }

  TEST_CASE("fmVoice: an operator above the frequency table keeps running (#1614)") {
    const auto render = [](int pitchLevel) {
      fmPatch p = fmPatch::sine();
      for (auto& o : p.op) {
        o.freqCoarse = 31;
        o.freqFine = 99;
      }
      for (int i = 0; i < 4; ++i) {
        p.pitchEgRate[i] = 99;
        p.pitchEgLevel[i] = static_cast<uint8_t>(pitchLevel);
      }
      fmVoice v;
      v.setPatch(p);
      v.frequency(127.f);
      v.velocity(1.f);
      YSE::DSP::buffer out(2048);
      out = 0.f;
      REQUIRE(captureSustain(v, out, 2048) == 2048);
      const float* d = out.getPtr();
      return std::vector<float>(d, d + 2048);
    };
    // Key 127 with this ratio is at 19.6 octaves, and level 99 adds almost 4.
    const std::vector<float> highest = render(99);
    const auto range = std::minmax_element(highest.begin(), highest.end());
    CHECK(*range.first < -0.005f);
    CHECK(*range.second > 0.005f);
    // 1.8 octaves more is above the table too: the same pitch.
    CHECK(render(92) == highest);
  }

  // ─── the phase wraps around (#1615) ───────────────────────────────────────

  TEST_CASE("fmVoice: the phase of an operator wraps around as unsigned (#1615)") {
    using namespace YSE::DSP::msfa;
    // A wrap in a signed type is undefined, also where the samples come out right.
    static_assert(std::is_same_v<decltype(FmOpParams::phase), uint32_t>);
    static_assert(std::is_same_v<decltype(FmOpParams::freq), uint32_t>);
    static_assert(std::is_same_v<decltype(&Sin::lookup), int32_t (*)(uint32_t)>);

    fmVoice v; // fills the tables
    const int32_t gain = 1 << 24;
    const uint32_t freq = 0x1234567;
    // The phase passes the end of int32 in the first block, that of uint32 in the second.
    for (const uint32_t start : {0x7ff00000u, 0xfff00000u}) {
      CAPTURE(start);
      int32_t input[kCoreBlock];
      for (int i = 0; i < kCoreBlock; ++i)
        input[i] = (i - kCoreBlock / 2) * 0x3ffffff;

      int32_t pure[kCoreBlock];
      int32_t modulated[kCoreBlock];
      int32_t feedback[kCoreBlock];
      int32_t fb[2] = {gain, gain};
      FmOpKernel::compute_pure(pure, start, freq, gain, gain, false);
      FmOpKernel::compute(modulated, input, start, freq, gain, gain, false);
      FmOpKernel::compute_fb(feedback, start, freq, gain, gain, fb, 1, false);

      // A cycle is 2^24, so the sine needs only the low bits of a 64-bit phase.
      const auto sine = [](int64_t phase) {
        return Sin::lookup(static_cast<uint32_t>(phase & 0xffffff));
      };
      int64_t before = gain;
      int64_t last = gain;
      for (int i = 0; i < kCoreBlock; ++i) {
        const int64_t phase = int64_t{start} + int64_t{i} * freq;
        CHECK(pure[i] == sine(phase));
        CHECK(modulated[i] == sine(phase + input[i]));
        const int64_t y = sine(phase + ((before + last) >> 2));
        CHECK(feedback[i] == y);
        before = last;
        last = y;
      }
    }

    // The core moves the phase a block further, for a silent operator too. At the highest
    // pitch that is more than an int32.
    FmCore core{};
    FmOpParams ops[6] = {};
    for (auto& op : ops) {
      op.freq = 0x7fffffffu;
      op.phase = 0x7fffffffu;
    }
    int32_t out[kCoreBlock] = {};
    int32_t fb[2] = {};
    core.compute(out, ops, 0, fb, 16);
    for (const auto& op : ops)
      CHECK(op.phase == 0x7fffffffu - static_cast<uint32_t>(kCoreBlock));
  }

  // ─── negative values are scaled up (#1743) ────────────────────────────────

  // These were left shifts, which are undefined for a negative value before C++20.
  // -fsanitize=shift reports them when these cases run.
  TEST_CASE("fmVoice: a velocity, pitch envelope or level below zero scales exactly (#1743)") {
    using namespace YSE::DSP::msfa;
    fmVoice v; // fills the tables
    CHECK(ScaleVelocity(0, 7) == -3344);
    CHECK(ScaleVelocity(127, 7) == 224);

    // Level 0 of the pitch envelope is -128 steps of 2^19.
    const int rates[4] = {99, 99, 99, 99};
    const int levels[4] = {0, 0, 0, 0};
    PitchEnv env;
    env.set(rates, levels);
    CHECK(env.getsample() == -128 * (1 << 19));

    // Level scaling takes a silent operator below zero, where it stays silent.
    fmPatch p = fmPatch::sine();
    for (auto& o : p.op) {
      o.outputLevel = 0;
      o.levelScaleLeftDepth = 99;
      o.levelScaleRightDepth = 99;
      o.levelScaleLeftCurve = 0;
      o.levelScaleRightCurve = 0;
    }
    char unpacked[156];
    p.toUnpacked(unpacked);
    Controllers ctrls{};
    ctrls.values_[kControllerPitch] = 0x2000;
    Dx7Note note{};
    note.init(unpacked, 100, 1);
    int32_t out[kCoreBlock] = {};
    note.compute(out, 0, 0, &ctrls);
    CHECK(std::all_of(out, out + kCoreBlock, [](int32_t s) { return s == 0; }));
  }

  TEST_CASE("fmVoice: the pitch wheel all the way down bends three semitones (#1743)") {
    using namespace YSE::DSP::msfa;
    fmVoice v; // fills the tables
    char unpacked[156];
    fmPatch::sine().toUnpacked(unpacked);

    const auto render = [&unpacked](int wheel, int32_t transpose) {
      Controllers ctrls{};
      ctrls.values_[kControllerPitch] = wheel;
      Dx7Note note{};
      note.init(unpacked, 69, 64);
      note.transpose(transpose);
      std::vector<int32_t> out(16 * kCoreBlock, 0);
      for (int i = 0; i < 16; ++i)
        note.compute(out.data() + i * kCoreBlock, 0, 0, &ctrls);
      return out;
    };
    // Three semitones are a quarter of an octave, in Q24.
    const std::vector<int32_t> bent = render(0, 0);
    CHECK(std::any_of(bent.begin(), bent.end(), [](int32_t s) { return s != 0; }));
    CHECK(bent == render(0x2000, -(1 << 22)));
    CHECK(bent != render(0x2000, 0));
  }

  // ─── real-time discipline ─────────────────────────────────────────────────

  TEST_CASE("fmVoice: process() does not allocate after warm-up") {
    fmVoice v;
    v.setPatch(fmPatch::fm2op());
    v.frequency(64.f);
    v.velocity(0.9f);

    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 8; ++i)
      v.process(intent);

    {
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 64; ++i)
        v.process(intent);
      // Drive a note-off/settle cycle too — no allocation on any control edge.
      SOUND_STATUS off = YSE::SS_WANTSTOSTOP;
      for (int i = 0; i < 8; ++i)
        v.process(off);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── fmPatch contract (#177 byte-layout) ─────────────────────────────────

  TEST_CASE("fmPatch: toUnpacked lays fields at the DX7 156-byte offsets") {
    fmPatch p = fmPatch::sine();
    // Distinct, checkable values across an operator and the global block.
    p.op[0].egRate[0] = 11;
    p.op[0].egLevel[3] = 22;
    p.op[0].detune = 14;
    p.op[2].outputLevel = 77;
    p.op[5].freqCoarse = 5;
    p.pitchEgRate[1] = 33;
    p.pitchEgLevel[3] = 44;
    p.algorithm = 17;
    p.feedback = 5;
    p.lfoWaveform = 4;
    p.pitchModSens = 6;
    p.transpose = 30;
    p.name[0] = 'F';
    p.name[9] = 'M';
    p.opEnabled = 0x3f;

    char u[156];
    p.toUnpacked(u);

    CHECK(u[0 * 21 + 0] == 11); // op0 EG rate 1
    CHECK(u[0 * 21 + 7] == 22); // op0 EG level 4
    CHECK(u[0 * 21 + 20] == 14); // op0 detune
    CHECK(u[2 * 21 + 16] == 77); // op2 output level
    CHECK(u[5 * 21 + 18] == 5); // op5 coarse freq
    CHECK(u[127] == 33); // pitch EG rate 2
    CHECK(u[133] == 44); // pitch EG level 4
    CHECK(u[134] == 17); // algorithm
    CHECK(u[135] == 5); // feedback
    CHECK(u[142] == 4); // LFO waveform
    CHECK(u[143] == 6); // pitch mod sensitivity
    CHECK(u[144] == 30); // transpose
    CHECK(u[145] == 'F'); // name[0]
    CHECK(u[154] == 'M'); // name[9]
    CHECK(static_cast<unsigned char>(u[155]) == 0x3f); // operator on/off
  }

} // TEST_SUITE("dsp")
