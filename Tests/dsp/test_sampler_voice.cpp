// Tests for YSE::SYNTH::samplerVoice (issue #174) — the SFZ sampler voice that
// renders the #173 region table.
//
// Coverage (acceptance + amended fixtures):
//   - pitch accuracy across the key range (±1 cent on the interpolated FFT peak),
//   - seamless looping (no click at the loop point),
//   - loops marked in the sample files, against the loop opcodes, frame by frame
//     for one and two channels and outputs and other file rates (#1522),
//   - velocity-layer switching,
//   - ampeg envelope shape (attack rise / sustain / release decay),
//   - layered-region sum (all matching regions sound),
//   - crossfade gain law (power vs gain curve),
//   - round-robin 3-sample cycle order,
//   - random layers: exactly one of a split, repeatable per engine seed (#1470),
//   - release triggers: at the release / the key-up, rt_decay, own lifetime (#1469),
//   - key switches: the default without a player, the note keeps its own (#1471),
//   - controllers: crossfades, level, pan, gates, regions they start (#1472),
//   - slurs: where a slurred note starts, its glide, no release sample (#1474),
//   - filters, filter / pitch envelopes, LFOs, ampeg_vel2*: the values of
//     sfz_filter.sfz measured on the sound (#1473),
//   - stereo samples: a channel per output, each as a mono sample would play,
//     through pan, filters, envelopes, controllers and fades (#1521),
//   - hi-hat choke pair (fast + normal off_mode),
//   - multi-layer end-of-life (longest layer governs SS_STOPPED),
//   - clone() shares the immutable instrument (no PCM duplication),
//   - 16-voice polyphony renders with no audio-thread allocation,
//   - real file load through DSP::fileBuffer (resident preload).
//
// Most fixtures are built programmatically with synthetic in-memory samples, so
// the pitch/loop/envelope maths is exercised without any audio device or wav
// asset. Others write a sample file and load it through an .sfz.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <sndfile.hh>

#include "synth/samplerVoice.hpp"
#include "dsp/fourier/fft.hpp"
#include "dsp/math.hpp"
#include "headers/constants.hpp"
#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/temp_root.hpp"
#include "support/wav_loop.hpp"
#include "utils/misc.hpp"

#ifndef YSE_TEST_FIXTURES_DIR
#define YSE_TEST_FIXTURES_DIR "../../Tests/support/fixtures"
#endif

using YSE::SOUND_STATUS;
using YSE::SYNTH::dspVoice;
using YSE::SYNTH::residentSample;
using YSE::SYNTH::samplerConfig;
using YSE::SYNTH::samplerInstrument;
using YSE::SYNTH::samplerVoice;
namespace DSP = YSE::DSP;

namespace {

  std::string fixturesDir() {
    return std::string(YSE_TEST_FIXTURES_DIR);
  }

  // Append a synthetic single-channel sample to an instrument and return its
  // index. `gen(frame)` produces the sample value at each frame.
  template <typename Fn>
  int addSample(samplerInstrument& inst, long frames, Fn gen, float srAdjust = 1.0f) {
    residentSample rs;
    DSP::fileBuffer buf;
    buf.resize(static_cast<UInt>(frames));
    float* p = buf.getPtr();
    for (long i = 0; i < frames; ++i)
      p[i] = gen(i);
    rs.frames = frames;
    rs.sampleRateAdjustment = srAdjust;
    rs.loaded = true;
    rs.channels.push_back(buf);
    inst.samples.push_back(std::move(rs));
    return static_cast<int>(inst.samples.size()) - 1;
  }

  int addSine(samplerInstrument& inst, float hz, long frames) {
    const float sr = static_cast<float>(YSE::SAMPLERATE);
    return addSample(inst, frames, [=](long i) {
      return std::sin(2.0f * 3.14159265358979f * hz * static_cast<float>(i) / sr);
    });
  }

  int addConst(samplerInstrument& inst, float value, long frames) {
    return addSample(inst, frames, [=](long) { return value; });
  }

  // The same with two channels.
  template <typename Left, typename Right>
  int addStereo(samplerInstrument& inst, long frames, Left left, Right right) {
    const int index = addSample(inst, frames, left);
    addSample(inst, frames, right);
    const DSP::fileBuffer second = inst.samples.back().channels[0];
    inst.samples.pop_back();
    inst.samples.back().channels.push_back(second);
    return index;
  }

  // A one-region instrument playing sample `sampleIdx`.
  DSP::sfzRegion baseRegion(int sampleIdx, int keycenter = 60) {
    DSP::sfzRegion r;
    r.sampleIndex = sampleIdx;
    r.pitchKeycenter = keycenter;
    r.lokey = 0;
    r.hikey = 127;
    r.egAttack = 0.0f;
    r.egRelease = 0.005f;
    r.egSustain = 1.0f;
    r.ampVeltrack = 0.0f; // velocity does not attenuate unless a test asks for it
    return r;
  }

  // Render one WANTSTOPLAY note into `out` (N samples), warming `warm` blocks.
  unsigned captureNote(samplerVoice& v, DSP::buffer& out, unsigned N, int warm = 2) {
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < warm; ++i)
      v.process(intent);
    const unsigned block = YSE::STANDARD_BUFFERSIZE;
    unsigned filled = 0;
    while (filled + block <= N) {
      v.process(intent);
      out.copyFrom(v.samples[0], 0, filled, block);
      filled += block;
    }
    return filled;
  }

  // Interpolated fundamental frequency of a captured tone: Hann-window, FFT,
  // parabolic peak interpolation. Well under a cent for a clean tone.
  float estimateHz(DSP::buffer& sig, unsigned N) {
    DSP::buffer re(N), im(N);
    re = 0.f;
    im = 0.f;
    float* s = sig.getPtr();
    float* r = re.getPtr();
    for (unsigned i = 0; i < N; ++i) {
      float w = 0.5f * (1.0f - std::cos(2.0f * 3.14159265358979f * i / (N - 1)));
      r[i] = s[i] * w;
    }
    DSP::fft f;
    f(re, im);
    float* fr = f.getReal().getPtr();
    float* fi = f.getImaginary().getPtr();
    unsigned peak = TestHelpers::peakBinIndex(fr, fi, N);
    auto mag = [&](unsigned k) { return std::sqrt(fr[k] * fr[k] + fi[k] * fi[k]); };
    float m0 = mag(peak - 1), m1 = mag(peak), m2 = mag(peak + 1);
    float denom = (m0 - 2.0f * m1 + m2);
    float delta = denom != 0.0f ? 0.5f * (m0 - m2) / denom : 0.0f;
    float binHz = static_cast<float>(YSE::SAMPLERATE) / static_cast<float>(N);
    return (static_cast<float>(peak) + delta) * binHz;
  }

  float cents(float a, float b) {
    return 1200.0f * std::log2(a / b);
  }

  void releaseToStop(samplerVoice& v, int maxBlocks = 4000) {
    SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
    int b = 0;
    while (intent != YSE::SS_STOPPED && b < maxBlocks) {
      v.process(intent);
      ++b;
    }
  }

  // A note of one constant sample (0.5, `attackFrames` long) with one release
  // region (0.25, 1000 frames) started by `trigger`.
  std::shared_ptr<samplerInstrument> withRelease(int trigger, long attackFrames = 200000) {
    auto inst = std::make_shared<samplerInstrument>();
    inst->model.regions.push_back(baseRegion(addConst(*inst, 0.5f, attackFrames)));
    DSP::sfzRegion rel = baseRegion(addConst(*inst, 0.25f, 1000));
    rel.trigger = trigger;
    inst->model.regions.push_back(rel);
    inst->model.valid = true;
    return inst;
  }

  // The regions of `sfz` (all sample=*silence), region i on a long constant
  // sample of values[i], velocity ignored.
  std::shared_ptr<samplerInstrument>
  fromText(const std::string& sfz, const std::vector<float>& values, long frames = 200000) {
    auto inst = std::make_shared<samplerInstrument>();
    inst->model = DSP::parseSFZ("<global> amp_veltrack=0 sample=*silence\n" + sfz, "");
    REQUIRE(inst->model.regions.size() == values.size());
    for (size_t i = 0; i < values.size(); ++i)
      inst->model.regions[i].sampleIndex = addConst(*inst, values[i], frames);
    return inst;
  }

  // Start a note and render `blocks` more blocks of it.
  SOUND_STATUS startHeld(samplerVoice& v, int blocks, float velocity = 1.0f) {
    v.frequency(60.0f);
    v.velocity(velocity);
    v.keyDown(true);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < blocks; ++i)
      v.process(intent);
    return intent;
  }

  float lastSample(samplerVoice& v) {
    return v.samples[0].getPtr()[v.samples[0].getLength() - 1];
  }

  // Blocks until the voice is free, itself included (at most 1000).
  int blocksToStop(samplerVoice& v, SOUND_STATUS& intent) {
    int blocks = 0;
    while (intent != YSE::SS_STOPPED && blocks < 1000) {
      v.process(intent);
      ++blocks;
    }
    return blocks;
  }

  // ─── for sfz_filter.sfz (issue #1473) ────────────────────────────────────

  float seconds(int blocks) {
    return static_cast<float>(blocks) * static_cast<float>(YSE::STANDARD_BUFFERSIZE) /
           static_cast<float>(YSE::SAMPLERATE);
  }

  float decibels(float gain) {
    return 20.0f * std::log10(std::max(gain, 1e-9f));
  }

  std::function<float(long)> sine(float hz) {
    const double step =
        2.0 * 3.14159265358979 * static_cast<double>(hz) / static_cast<double>(YSE::SAMPLERATE);
    return [step](long i) { return static_cast<float>(std::sin(step * static_cast<double>(i))); };
  }

  // The regions of sfz_filter.sfz, all on one sample, a stereo one with `right`;
  // its keys do not transpose.
  std::shared_ptr<samplerInstrument> filterFixture(const std::function<float(long)>& gen,
                                                   const std::function<float(long)>& right = {}) {
    auto inst = std::make_shared<samplerInstrument>();
    inst->model = DSP::loadSFZ(fixturesDir() + "/sfz_filter.sfz");
    REQUIRE(inst->model.regions.size() == 25);
    const int sample = right ? addStereo(*inst, 200000, gen, right) : addSample(*inst, 200000, gen);
    for (DSP::sfzRegion& r : inst->model.regions)
      r.sampleIndex = sample;
    return inst;
  }

  SOUND_STATUS startKey(samplerVoice& v, int key, int blocks, float velocity = 1.0f) {
    v.frequency(static_cast<float>(key));
    v.velocity(velocity);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    REQUIRE(v.activeLayers() == 1);
    for (int i = 0; i < blocks; ++i)
      v.process(intent);
    return intent;
  }

  // A note slurred to one at `from`: 10 blocks of it, past its crossfade. The
  // voice counts in `keyboard` from now on, so it has to outlive its notes.
  SOUND_STATUS startSlurred(samplerVoice& v, YSE::SYNTH::keyboardState& keyboard, int from = 60,
                            float glide = 0.0f) {
    const DSP::sfzControllerValues none{};
    YSE::SYNTH::noteLink link;
    link.legato = link.slurred = true;
    link.from = from;
    link.crossfade = 0.005f;
    link.glide = glide;
    REQUIRE(keyboard.noteOn(60, 1.0f, none.data(), link));
    v.noteStarting(keyboard);
    const SOUND_STATUS intent = startHeld(v, 9);
    keyboard.noteOn(60, 1.0f, none.data(), {}); // the next one is not
    v.noteStarting(keyboard);
    return intent;
  }

  // The amplitude of a tone of `hz` in the next `blocks` blocks (Hann window).
  float amplitudeOf(samplerVoice& v, SOUND_STATUS& intent, float hz, int blocks) {
    const int block = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    const double length = blocks * block;
    const double step =
        2.0 * 3.14159265358979 * static_cast<double>(hz) / static_cast<double>(YSE::SAMPLERATE);
    double re = 0.0, im = 0.0, total = 0.0;
    for (int b = 0; b < blocks; ++b) {
      v.process(intent);
      for (int i = 0; i < block; ++i) {
        const double n = b * block + i;
        const double w = 0.5 - 0.5 * std::cos(2.0 * 3.14159265358979 * n / length);
        const double x = w * static_cast<double>(v.samples[0].getPtr()[i]);
        re += x * std::cos(step * n);
        im += x * std::sin(step * n);
        total += w;
      }
    }
    return static_cast<float>(2.0 * std::sqrt(re * re + im * im) / total);
  }

  // What a two-pole lowpass without resonance opcode (a gain of 1 at its cutoff)
  // passes of `hz`.
  float lowpassGain(float hz, float cutoff) {
    auto warped = [](float f) {
      return std::tan(3.14159265f * f / static_cast<float>(YSE::SAMPLERATE));
    };
    const float x = warped(hz) / warped(cutoff);
    return 1.0f / std::sqrt((1.0f - x * x) * (1.0f - x * x) + x * x);
  }

  // The envelope of the fixture: 0.1 s of delay, 0.2 of attack, 0.1 of hold, 0.2
  // of decay to a half; and the fall of its release, 0.2 s from any level.
  float stages(float t) {
    if (t < 0.1f) return 0.0f;
    if (t < 0.3f) return (t - 0.1f) / 0.2f;
    if (t < 0.4f) return 1.0f;
    if (t < 0.6f) return 1.0f - 0.5f * (t - 0.4f) / 0.2f;
    return 0.5f;
  }
  float fall(float t) {
    return std::max(0.0f, 1.0f - t / 0.2f);
  }

  // Voices that play the same notes: one a stereo sample, two its channels as
  // mono samples, and a fourth the stereo sample through one output.
  struct StereoVoices {
    samplerVoice stereo{2}, left{2}, right{2}, summed{1};

    // `make(left, right)` builds an instrument; without `right` it is mono.
    template <typename Make>
    StereoVoices(const Make& make, const std::function<float(long)>& l,
                 const std::function<float(long)>& r) {
      stereo.setInstrument(make(l, r));
      left.setInstrument(make(l, nullptr));
      right.setInstrument(make(r, nullptr));
      summed.setInstrument(make(l, r));
    }

    template <typename Fn> void each(Fn fn) {
      for (samplerVoice* v : {&stereo, &left, &right, &summed})
        fn(*v);
    }

    // The largest difference in the last block between the stereo voice and the
    // mono ones, and between the sum and theirs.
    float difference() {
      const float* s0 = stereo.samples[0].getPtr();
      const float* s1 = stereo.samples[1].getPtr();
      const float* l = left.samples[0].getPtr();
      const float* r = right.samples[1].getPtr();
      const float* m = summed.samples[0].getPtr();
      float most = 0.0f;
      for (unsigned i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
        most = std::max({most, std::fabs(s0[i] - l[i]), std::fabs(s1[i] - r[i]),
                         std::fabs(m[i] - 0.5f * (l[i] + r[i]))});
      }
      return most;
    }
  };

  // A file of 1000 frames that plays its own frame number, in thousandths; the
  // second channel the same, halved and negative.
  void writeFrameNumbers(const std::string& path, int channels, int rate) {
    SndfileHandle h(path.c_str(), SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, channels, rate);
    REQUIRE(h);
    std::vector<float> samples;
    for (int i = 0; i < 1000; ++i) {
      samples.push_back(static_cast<float>(i) * 0.001f);
      if (channels > 1) samples.push_back(static_cast<float>(i) * -0.0005f);
    }
    REQUIRE(h.writef(samples.data(), 1000) == 1000);
  }

  // Which frame a note has at `pos` when it loops start..end, or, without a loop
  // (start < 0), plays up to end; -1 for silence.
  int frameAt(int pos, int start, int end) {
    if (pos <= end) return pos;
    return start < 0 ? -1 : start + (pos - start) % (end - start + 1);
  }

  // The playback speed at the end of a block of a sample that plays its own
  // frame number.
  float slope(samplerVoice& v) {
    const float* o = v.samples[0].getPtr();
    const unsigned n = v.samples[0].getLength();
    return (o[n - 1] - o[n - 9]) / 8.0f;
  }

  // A note of sfz_filter.sfz with an LFO of 100 cents, 6 dB or an octave, by
  // `what` it moves, held against where the LFO should be.
  struct LfoNote {
    enum target { PITCH, LEVEL, FILTER };
    target what;
    samplerVoice v;
    DSP::sfzControllerValues cc{};
    SOUND_STATUS intent = YSE::SS_STOPPED;
    int block = 0; // blocks played

    explicit LfoNote(target t) : what(t) {
      if (what == PITCH)
        v.setInstrument(filterFixture([](long i) { return static_cast<float>(i); }));
      else if (what == LEVEL)
        v.setInstrument(filterFixture([](long) { return 0.5f; }));
      else
        v.setInstrument(filterFixture(sine(2000.0f)));
      v.controllers(cc.data());
    }

    void start(int key) {
      block = what == FILTER ? 8 : 1; // past the start of the tone
      intent = startKey(v, key, block - 1);
    }

    // Play on and compare; `swing` gives the LFO, -1..1, after so many blocks.
    template <typename Fn> void check(Fn swing) {
      CAPTURE(block);
      if (what == FILTER) {
        const float cutoff = 1000.0f * std::pow(2.0f, swing(block + 2));
        const float gain = decibels(amplitudeOf(v, intent, 2000.0f, 4));
        CHECK(std::fabs(gain - decibels(lowpassGain(2000.0f, cutoff))) < 0.8f);
        block += 4;
        return;
      }
      v.process(intent);
      ++block;
      if (what == PITCH)
        CHECK(std::fabs(slope(v) - std::pow(2.0f, swing(block) / 12.0f)) < 0.003f);
      else
        CHECK(lastSample(v) ==
              doctest::Approx(0.5f * std::pow(10.0f, 6.0f * swing(block) / 20.0f)).epsilon(0.005));
    }
  };

} // namespace

TEST_SUITE("dsp") {

  // ─── pitch accuracy across the key range ─────────────────────────────────

  TEST_CASE("samplerVoice: rendered pitch tracks the note within 1 cent") {
    const int kc = 60;
    const float f0 = DSP::MidiToFreq(static_cast<float>(kc));
    auto inst = std::make_shared<samplerInstrument>();
    int idx = addSine(*inst, f0, 4 * static_cast<long>(YSE::SAMPLERATE)); // 4 s
    DSP::sfzRegion r = baseRegion(idx, kc);
    r.loopMode = DSP::SFZ_NO_LOOP;
    inst->model.regions.push_back(r);
    inst->model.valid = true;

    for (int note : {40, 48, 60, 67, 72}) {
      samplerVoice v;
      v.setInstrument(inst);
      v.frequency(static_cast<float>(note));
      v.velocity(1.0f);
      // A long FFT + Hann-windowed parabolic peak resolves the tone to well
      // under a cent (bin width ~0.67 Hz at 44.1 kHz).
      const unsigned N = 65536;
      DSP::buffer cap(N);
      cap = 0.f;
      REQUIRE(captureNote(v, cap, N) == N);
      float hz = estimateHz(cap, N);
      float want = DSP::MidiToFreq(static_cast<float>(note));
      CHECK(std::abs(cents(hz, want)) < 1.0f);
    }
  }

  // ─── seamless looping ────────────────────────────────────────────────────

  TEST_CASE("samplerVoice: loop_continuous sustains without a click at the seam") {
    // One exact period of a sine — the whole sample is the loop region, so a
    // seamless wrap reproduces a continuous sine.
    const long period = 100; // 441 Hz at 44100
    auto inst = std::make_shared<samplerInstrument>();
    int idx = addSample(*inst, period, [=](long i) {
      return std::sin(2.0f * 3.14159265358979f * static_cast<float>(i) /
                      static_cast<float>(period));
    });
    DSP::sfzRegion r = baseRegion(idx, 60);
    r.loopMode = DSP::SFZ_LOOP_CONTINUOUS;
    r.loopStart = 0;
    r.loopEnd = period - 1;
    inst->model.regions.push_back(r);
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    v.frequency(60.0f); // speed 1 → reads the sample verbatim, wrapping the loop
    v.velocity(1.0f);

    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 4; ++i)
      v.process(intent); // settle the (instant) attack

    float prev = 0.f;
    bool havePrev = false;
    float maxStep = 0.f;
    float peak = 0.f;
    for (int b = 0; b < 200; ++b) { // ~580 loop wraps
      v.process(intent);
      float* out = v.samples[0].getPtr();
      for (unsigned i = 0; i < v.samples[0].getLength(); ++i) {
        if (havePrev) maxStep = std::max(maxStep, std::abs(out[i] - prev));
        peak = std::max(peak, std::abs(out[i]));
        prev = out[i];
        havePrev = true;
      }
    }
    CHECK(peak > 0.5f); // actually sounding
    // A continuous 441 Hz sine steps by at most ~2π·441/44100 ≈ 0.063 per sample.
    // A discontinuity at the loop seam would be a near-full-scale jump.
    CHECK(maxStep < 0.15f);
  }

  // ─── amplitude envelope shape ────────────────────────────────────────────

  TEST_CASE("samplerVoice: ampeg envelope shapes attack / sustain / release") {
    auto inst = std::make_shared<samplerInstrument>();
    int idx = addConst(*inst, 1.0f, static_cast<long>(YSE::SAMPLERATE)); // 1 s of DC
    DSP::sfzRegion r = baseRegion(idx, 60);
    r.egAttack = 0.05f;
    r.egDecay = 0.0f;
    r.egSustain = 0.5f;
    r.egRelease = 0.05f;
    inst->model.regions.push_back(r);
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    v.frequency(60.0f);
    v.velocity(1.0f);

    // With a DC=1 sample and no velocity tracking, output == the envelope.
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    float firstBlock = TestHelpers::measureRms(v.samples[0]); // mid-attack, small
    for (int i = 0; i < 60; ++i)
      v.process(intent); // reach sustain
    float sustainLvl = TestHelpers::measureRms(v.samples[0]);

    CHECK(firstBlock < sustainLvl); // attack ramps up
    CHECK(sustainLvl == doctest::Approx(0.5f).epsilon(0.05)); // holds sustain

    releaseToStop(v);
    v.process(intent = YSE::SS_STOPPED);
    CHECK(TestHelpers::decaysToSilence(v.samples[0], 1e-4f)); // release reached 0
  }

  // ─── velocity-layer switching ────────────────────────────────────────────

  TEST_CASE("samplerVoice: velocity selects the matching layer") {
    auto inst = std::make_shared<samplerInstrument>();
    int soft = addConst(*inst, 0.3f, 2000);
    int hard = addConst(*inst, 0.9f, 2000);
    DSP::sfzRegion rs = baseRegion(soft, 60);
    rs.lovel = 1;
    rs.hivel = 63;
    DSP::sfzRegion rh = baseRegion(hard, 60);
    rh.lovel = 64;
    rh.hivel = 127;
    inst->model.regions.push_back(rs); // index 0 = soft
    inst->model.regions.push_back(rh); // index 1 = hard
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);

    v.frequency(60.0f);
    v.velocity(30.0f / 127.0f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    CHECK(v.activeLayers() == 1);
    CHECK(v.layerRegion(0) == 0); // soft
    releaseToStop(v);

    v.frequency(60.0f);
    v.velocity(100.0f / 127.0f);
    intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    CHECK(v.activeLayers() == 1);
    CHECK(v.layerRegion(0) == 1); // hard
  }

  // ─── layered-region sum ──────────────────────────────────────────────────

  TEST_CASE("samplerVoice: overlapping regions all sound and sum") {
    auto inst = std::make_shared<samplerInstrument>();
    int a = addConst(*inst, 0.5f, 4000);
    int b = addConst(*inst, 0.5f, 4000);
    inst->model.regions.push_back(baseRegion(a, 60)); // both full-range
    inst->model.regions.push_back(baseRegion(b, 60));
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    v.frequency(60.0f);
    v.velocity(1.0f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 4; ++i)
      v.process(intent);
    CHECK(v.activeLayers() == 2);
    // 0.5 + 0.5 = 1.0 at full envelope.
    CHECK(TestHelpers::measureRms(v.samples[0]) == doctest::Approx(1.0f).epsilon(0.02));
  }

  // ─── crossfade gain law ──────────────────────────────────────────────────

  TEST_CASE("samplerVoice: velocity crossfade follows the power / gain curve") {
    auto build = [](int curve) {
      auto inst = std::make_shared<samplerInstrument>();
      int a = addConst(*inst, 1.0f, 2000);
      int b = addConst(*inst, 1.0f, 2000);
      DSP::sfzRegion r0 = baseRegion(a, 60); // fades OUT over vel 60..80
      r0.lovel = 1;
      r0.hivel = 127;
      r0.xfoutLovel = 60;
      r0.xfoutHivel = 80;
      r0.xfVelcurve = curve;
      DSP::sfzRegion r1 = baseRegion(b, 60); // fades IN over vel 60..80
      r1.lovel = 1;
      r1.hivel = 127;
      r1.xfinLovel = 60;
      r1.xfinHivel = 80;
      r1.xfVelcurve = curve;
      inst->model.regions.push_back(r0);
      inst->model.regions.push_back(r1);
      inst->model.valid = true;
      return inst;
    };

    // At velocity 70 the fade fraction is 0.5 on both layers.
    {
      samplerVoice v;
      v.setInstrument(build(DSP::SFZ_CURVE_POWER));
      v.frequency(60.0f);
      v.velocity(70.0f / 127.0f);
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      v.process(intent);
      REQUIRE(v.activeLayers() == 2);
      const float eq = std::sqrt(0.5f); // equal power
      CHECK(v.layerGain(0) == doctest::Approx(eq).epsilon(0.001));
      CHECK(v.layerGain(1) == doctest::Approx(eq).epsilon(0.001));
    }
    {
      samplerVoice v;
      v.setInstrument(build(DSP::SFZ_CURVE_GAIN));
      v.frequency(60.0f);
      v.velocity(70.0f / 127.0f);
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      v.process(intent);
      REQUIRE(v.activeLayers() == 2);
      CHECK(v.layerGain(0) == doctest::Approx(0.5f).epsilon(0.001)); // linear
      CHECK(v.layerGain(1) == doctest::Approx(0.5f).epsilon(0.001));
    }
  }

  // ─── round-robin cycle order ─────────────────────────────────────────────

  TEST_CASE("samplerVoice: round-robin cycles 3 samples in seq order") {
    auto inst = std::make_shared<samplerInstrument>();
    for (int k = 0; k < 3; ++k) {
      int s = addConst(*inst, 0.5f, 1000);
      DSP::sfzRegion r = baseRegion(s, 42);
      r.lokey = r.hikey = 42;
      r.seqLength = 3;
      r.seqPosition = k + 1;
      inst->model.regions.push_back(r);
    }
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);

    // Successive hits of key 42 must select regions 0,1,2,0,1,2 in order.
    for (int hit = 0; hit < 6; ++hit) {
      v.frequency(42.0f);
      v.velocity(1.0f);
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      v.process(intent);
      CHECK(v.activeLayers() == 1);
      CHECK(v.layerRegion(0) == hit % 3);
      releaseToStop(v);
    }
  }

  // ─── random layers (issue #1470) ─────────────────────────────────────────

  TEST_CASE("samplerVoice: a loaded lorand/hirand split plays exactly one region per note") {
    samplerVoice proto;
    REQUIRE(proto.loadSFZ(fixturesDir() + "/sfz_random.sfz"));
    REQUIRE(proto.instrument()->model.regions.size() == 2);

    // Play `notes` notes in turn on two clones and return the regions chosen.
    auto play = [&](int notes) {
      std::unique_ptr<dspVoice> a(proto.clone());
      std::unique_ptr<dspVoice> b(proto.clone());
      std::vector<int> chosen;
      for (int i = 0; i < notes; ++i) {
        auto& v = static_cast<samplerVoice&>(i % 2 == 0 ? *a : *b);
        v.frequency(60.0f);
        v.velocity(1.0f);
        SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
        v.process(intent);
        REQUIRE(v.activeLayers() == 1); // never both, never none
        chosen.push_back(v.layerRegion(0));
        releaseToStop(v);
      }
      return chosen;
    };

    YSE::RandomSeed(1470);
    const std::vector<int> first = play(200);
    const auto low = std::count(first.begin(), first.end(), 0);
    CHECK(low > 60); // both come up, about evenly
    CHECK(low < 140);

    // The two voices draw different sequences.
    std::vector<int> onA, onB;
    for (size_t i = 0; i < first.size(); ++i)
      (i % 2 == 0 ? onA : onB).push_back(first[i]);
    CHECK(onA != onB);

    // The same engine seed repeats the run, another one does not.
    YSE::RandomSeed(1470);
    CHECK(play(200) == first);
    YSE::RandomSeed(1471);
    CHECK(play(200) != first);
  }

  TEST_CASE("samplerVoice: a new engine seed restarts a voice that already played") {
    samplerVoice v;
    REQUIRE(v.loadSFZ(fixturesDir() + "/sfz_random.sfz"));
    auto play = [&] {
      YSE::RandomSeed(7);
      std::vector<int> chosen;
      for (int i = 0; i < 64; ++i) {
        v.frequency(60.0f);
        v.velocity(1.0f);
        SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
        v.process(intent);
        chosen.push_back(v.layerRegion(0));
        releaseToStop(v);
      }
      return chosen;
    };
    const std::vector<int> first = play();
    CHECK(play() == first);
  }

  // ─── release triggers (issue #1469) ──────────────────────────────────────

  TEST_CASE("samplerVoice: a release region sounds at the release, not at note-on, and rings to "
            "its end") {
    for (int trigger : {DSP::SFZ_TRIGGER_RELEASE, DSP::SFZ_TRIGGER_RELEASE_KEY}) {
      CAPTURE(trigger);
      samplerVoice v;
      v.setInstrument(withRelease(trigger));
      startHeld(v, 20);
      CHECK(v.activeLayers() == 1);
      CHECK(lastSample(v) == doctest::Approx(0.5f)); // the note alone

      // The release edge starts it on its first sample; keyDown was never
      // cleared, which a host that drives voices itself may leave out.
      SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
      v.process(intent);
      CHECK(v.samples[0].getPtr()[0] == doctest::Approx(0.75f).epsilon(0.02));
      // The note's own 5 ms release is over well before the 1000 frames are:
      // the release sample alone, at full level, then the voice is free.
      for (int i = 0; i < 4; ++i)
        v.process(intent);
      CHECK(v.activeLayers() == 1);
      CHECK(v.layerRegion(0) == 1);
      CHECK(lastSample(v) == doctest::Approx(0.25f));
      const int block = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
      CHECK(5 + blocksToStop(v, intent) == (1000 + block - 1) / block);
      CHECK(v.activeLayers() == 0);

      // The next note starts clean, and gets its release sample again.
      startHeld(v, 2);
      CHECK(lastSample(v) == doctest::Approx(0.5f));
      intent = YSE::SS_WANTSTOSTOP;
      v.process(intent);
      CHECK(v.activeLayers() == 2);
    }
  }

  TEST_CASE("samplerVoice: under the pedal release_key sounds at key-up, release at pedal-up") {
    auto inst = withRelease(DSP::SFZ_TRIGGER_RELEASE);
    DSP::sfzRegion key = baseRegion(addConst(*inst, 0.125f, 1000));
    key.trigger = DSP::SFZ_TRIGGER_RELEASE_KEY;
    inst->model.regions.push_back(key);
    samplerVoice v;
    v.setInstrument(inst);
    SOUND_STATUS intent = startHeld(v, 4);
    REQUIRE(v.activeLayers() == 1);

    v.keyDown(false); // the pedal keeps the intent at PLAYING
    v.process(intent);
    CHECK(intent == YSE::SS_PLAYING);
    CHECK(v.samples[0].getPtr()[0] == doctest::Approx(0.625f));
    for (int i = 0; i < 20; ++i)
      v.process(intent);
    CHECK(lastSample(v) == doctest::Approx(0.5f)); // it played once; the note goes on

    intent = YSE::SS_WANTSTOSTOP; // the pedal comes up
    v.process(intent);
    CHECK(v.activeLayers() == 2);
    CHECK(v.layerRegion(1) == 1);
    CHECK(v.samples[0].getPtr()[0] == doctest::Approx(0.75f).epsilon(0.02));
  }

  TEST_CASE("samplerVoice: rt_decay lowers a release sample by dB per second of the note") {
    for (int trigger : {DSP::SFZ_TRIGGER_RELEASE, DSP::SFZ_TRIGGER_RELEASE_KEY}) {
      for (UInt r : {44100u, 48000u}) {
        CAPTURE(trigger);
        CAPTURE(r);
        TestHelpers::ScopedSampleRate rate(r);
        auto inst = withRelease(trigger);
        inst->model.regions[0].rtDecay = 60.0f; // means nothing on an attack region
        inst->model.regions[1].rtDecay = 6.0f;
        inst->model.regions[1].volumeDb = -2.0f;
        samplerVoice v;
        v.setInstrument(inst);
        const int blocks = static_cast<int>(r * 2 / YSE::STANDARD_BUFFERSIZE); // about 2 s
        startHeld(v, blocks - 1);
        CHECK(v.layerGain(0) == doctest::Approx(1.0f));
        SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
        v.process(intent);
        REQUIRE(v.activeLayers() == 2);
        const double seconds = static_cast<double>(blocks) * YSE::STANDARD_BUFFERSIZE / r;
        CHECK(v.layerGain(1) ==
              doctest::Approx(std::pow(10.0, (-2.0 - 6.0 * seconds) / 20.0)).epsilon(1e-4));
      }
    }
  }

  TEST_CASE("samplerVoice: a release sample takes the note-on's velocity, round robin and "
            "random number") {
    auto inst = std::make_shared<samplerInstrument>();
    const int attack = addConst(*inst, 0.5f, 200000);
    const int rel = addConst(*inst, 0.25f, 1000);
    // Two attack / release pairs per filter: 0-3 alternate, 4-7 are random,
    // each release on the same condition as its attack.
    for (int k = 0; k < 4; ++k) {
      DSP::sfzRegion r = baseRegion(k % 2 == 0 ? attack : rel);
      r.trigger = k % 2 == 0 ? DSP::SFZ_TRIGGER_ATTACK : DSP::SFZ_TRIGGER_RELEASE;
      r.ampVeltrack = 100.0f;
      r.hikey = 60;
      r.seqLength = 2;
      r.seqPosition = k / 2 + 1;
      inst->model.regions.push_back(r);
    }
    for (int k = 0; k < 4; ++k) {
      DSP::sfzRegion r = baseRegion(k % 2 == 0 ? attack : rel);
      r.trigger = k % 2 == 0 ? DSP::SFZ_TRIGGER_ATTACK : DSP::SFZ_TRIGGER_RELEASE;
      r.lokey = 61;
      (k / 2 == 0 ? r.hirand : r.lorand) = 0.5f;
      inst->model.regions.push_back(r);
    }
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    for (int note : {60, 61}) {
      for (int hit = 0; hit < 16; ++hit) {
        CAPTURE(note);
        CAPTURE(hit);
        v.frequency(static_cast<float>(note));
        v.velocity(64.0f / 127.0f);
        SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
        v.process(intent);
        REQUIRE(v.activeLayers() == 1);
        const int started = v.layerRegion(0);
        const float gain = v.layerGain(0);
        if (note == 60) {
          CHECK(started == 2 * (hit % 2));
          CHECK(gain == doctest::Approx(std::pow(64.0f / 127.0f, 2.0f)));
        }
        intent = YSE::SS_WANTSTOSTOP;
        v.process(intent);
        REQUIRE(v.activeLayers() == 2);
        CHECK(v.layerRegion(1) == started + 1);
        CHECK(v.layerGain(1) == doctest::Approx(gain));
        CHECK(blocksToStop(v, intent) < 1000);
      }
    }
  }

  TEST_CASE("samplerVoice: trigger=release needs a sounding note, release_key does not") {
    SUBCASE("the note's sample has run out") {
      for (int loop : {DSP::SFZ_NO_LOOP, DSP::SFZ_ONE_SHOT}) {
        CAPTURE(loop);
        samplerVoice v;
        auto inst = withRelease(DSP::SFZ_TRIGGER_RELEASE, 300);
        inst->model.regions[0].loopMode = loop;
        v.setInstrument(inst);
        SOUND_STATUS intent = startHeld(v, 10);
        CHECK((intent == YSE::SS_STOPPED) == (loop == DSP::SFZ_ONE_SHOT));
        intent = YSE::SS_WANTSTOSTOP;
        v.process(intent);
        CHECK(v.samples[0].isSilent());

        inst->model.regions[1].trigger = DSP::SFZ_TRIGGER_RELEASE_KEY;
        intent = startHeld(v, 10);
        CHECK(intent == YSE::SS_PLAYING); // waits for the key, silent
        CHECK(v.samples[0].isSilent());
        v.keyDown(false);
        v.process(intent);
        CHECK(lastSample(v) == doctest::Approx(0.25f));
        intent = YSE::SS_WANTSTOSTOP;
        CHECK(blocksToStop(v, intent) < 20);
      }
    }
    SUBCASE("no attack region at all") {
      samplerVoice v;
      auto inst = withRelease(DSP::SFZ_TRIGGER_RELEASE);
      inst->model.regions.erase(inst->model.regions.begin());
      v.setInstrument(inst);
      CHECK(startHeld(v, 0) == YSE::SS_STOPPED);

      inst->model.regions[0].trigger = DSP::SFZ_TRIGGER_RELEASE_KEY;
      SOUND_STATUS intent = startHeld(v, 3);
      CHECK(intent == YSE::SS_PLAYING);
      CHECK(v.samples[0].isSilent());
      intent = YSE::SS_WANTSTOSTOP;
      v.process(intent);
      CHECK(lastSample(v) == doctest::Approx(0.25f));
      CHECK(blocksToStop(v, intent) < 20);
    }
  }

  TEST_CASE("samplerVoice: a looped or silent release region ends, so the voice comes free") {
    auto inst = withRelease(DSP::SFZ_TRIGGER_RELEASE);
    inst->model.regions[1].loopMode = DSP::SFZ_LOOP_CONTINUOUS;
    samplerVoice v;
    v.setInstrument(inst);
    startHeld(v, 2);
    SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
    CHECK(blocksToStop(v, intent) <= 1000 / static_cast<int>(YSE::STANDARD_BUFFERSIZE) + 1);

    residentSample silence;
    silence.silence = silence.loaded = true;
    inst->samples[1] = silence;
    startHeld(v, 2);
    intent = YSE::SS_WANTSTOSTOP;
    CHECK(blocksToStop(v, intent) < 5);
  }

  TEST_CASE("samplerVoice: a one-shot region without PCM is finished at once (#1487)") {
    auto inst = std::make_shared<samplerInstrument>();
    residentSample none; // as left by a decode that failed
    SUBCASE("sample=*silence") {
      none.silence = none.loaded = true;
    }
    SUBCASE("the sample failed to decode") {}
    inst->samples.push_back(none);
    inst->model.regions.push_back(baseRegion(0));
    inst->model.regions[0].loopMode = DSP::SFZ_ONE_SHOT;
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);

    // Alone: the voice is free, though the key is held.
    CHECK(startHeld(v, 0) == YSE::SS_STOPPED);
    CHECK(v.samples[0].isSilent());
    CHECK(v.activeLayers() == 0);

    // Next to a layer that sounds: that one still plays to its end.
    inst->model.regions.push_back(baseRegion(addConst(*inst, 0.5f, 1000)));
    inst->model.regions[1].loopMode = DSP::SFZ_ONE_SHOT;
    SOUND_STATUS intent = startHeld(v, 0);
    CHECK(intent == YSE::SS_PLAYING);
    CHECK(v.activeLayers() == 1);
    CHECK(v.layerRegion(0) == 1);
    CHECK(lastSample(v) == doctest::Approx(0.5f));
    CHECK(blocksToStop(v, intent) <= 1000 / static_cast<int>(YSE::STANDARD_BUFFERSIZE) + 1);
  }

  TEST_CASE("samplerVoice: a choke stops the note but not a release sample; a release region "
            "can choke its own note") {
    auto inst = withRelease(DSP::SFZ_TRIGGER_RELEASE);
    for (auto& r : inst->model.regions)
      r.offBy = 1;
    inst->model.regions[0].egRelease = 10.0f; // would ring on
    samplerVoice v;
    v.setInstrument(inst);
    startHeld(v, 4);
    SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
    v.process(intent);
    REQUIRE(v.activeLayers() == 2);
    SUBCASE("another note fires the group") {
      DSP::sfzRegion other = baseRegion(0);
      other.lokey = other.hikey = 100;
      other.chokeGroup = 1;
      inst->model.regions.push_back(other);
      std::unique_ptr<dspVoice> another(v.clone());
      another->frequency(100.0f);
      another->velocity(1.0f);
      SOUND_STATUS start = YSE::SS_WANTSTOPLAY;
      another->process(start);
      for (int i = 0; i < 4; ++i)
        v.process(intent);
      CHECK(v.activeLayers() == 1);
      CHECK(v.layerRegion(0) == 1);
      CHECK(lastSample(v) == doctest::Approx(0.25f));
    }
    SUBCASE("the release region is in the group") {
      inst->model.regions[1].chokeGroup = 1;
      startHeld(v, 4);
      intent = YSE::SS_WANTSTOSTOP;
      for (int i = 0; i < 4; ++i)
        v.process(intent);
      CHECK(v.activeLayers() == 1);
      CHECK(lastSample(v) == doctest::Approx(0.25f));
    }
  }

  TEST_CASE("samplerVoice: release samples start without audio-thread alloc") {
    auto inst = withRelease(DSP::SFZ_TRIGGER_RELEASE);
    DSP::sfzRegion key = baseRegion(1);
    key.trigger = DSP::SFZ_TRIGGER_RELEASE_KEY;
    key.rtDecay = 3.0f;
    inst->model.regions.push_back(key);
    samplerVoice v;
    v.setInstrument(inst);
    SOUND_STATUS intent = YSE::SS_STOPPED;
    {
      TestHelpers::ProbeScope probe;
      intent = startHeld(v, 2);
      v.keyDown(false);
      v.process(intent);
      intent = YSE::SS_WANTSTOSTOP;
      blocksToStop(v, intent);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    CHECK(intent == YSE::SS_STOPPED);
  }

  // ─── slurs (issue #1474) ─────────────────────────────────────────────────

  TEST_CASE("samplerVoice: a slurred note skips the attack of its sample and its envelope") {
    // A sample that plays its own frame number, so a level is a position.
    auto inst = std::make_shared<samplerInstrument>();
    const int ramp = addSample(*inst, 200000, [](long i) { return static_cast<float>(i); });
    DSP::sfzRegion r = baseRegion(ramp);
    r.offset = 100;
    r.egDelay = 0.5f;
    r.egAttack = 1.0f;
    long start = 100 + std::lround(0.1f * static_cast<float>(YSE::SAMPLERATE));
    float level = 1.0f;

    SUBCASE("the offset counts from the region's own") {}
    SUBCASE("a loop is entered at its start at the latest") {
      r.loopMode = DSP::SFZ_LOOP_CONTINUOUS;
      r.loopStart = 1000;
      r.loopEnd = 150000;
      start = 1000;
    }
    SUBCASE("a sample shorter than the offset keeps its attack") {
      r.endFrame = 3000;
      start = 100;
    }
    SUBCASE("the envelope goes to its sustain level") {
      r.egSustain = level = 0.5f;
      r.egDecay = 1.0f;
    }
    SUBCASE("a recorded transition plays from its start, envelope and all") {
      r.heldNotes = DSP::SFZ_HELD_SOME;
      r.egDelay = r.egAttack = 0.0f;
      start = 100;
    }
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);
    auto keyboard = v.createKeyboardState();
    const DSP::sfzControllerValues none{};
    YSE::SYNTH::noteLink link;
    link.legato = link.slurred = true;
    link.from = 72;
    link.offset = 0.1f;
    link.crossfade = 0.005f;
    REQUIRE(keyboard->noteOn(60, 1.0f, none.data(), link));
    v.noteStarting(*keyboard);
    startHeld(v, 9); // past the crossfade
    const long played = 10L * YSE::STANDARD_BUFFERSIZE - 1;
    CHECK(lastSample(v) == doctest::Approx(level * static_cast<float>(start + played)));

    // The next note has none of it.
    keyboard->noteOn(60, 1.0f, none.data(), {});
    v.noteStarting(*keyboard);
    startHeld(v, 9);
    CHECK(lastSample(v) < 0.9f * level * static_cast<float>(start + played));
  }

  TEST_CASE("samplerVoice: a slurred note can glide from the pitch of the one before") {
    auto inst = std::make_shared<samplerInstrument>();
    const int ramp = addSample(*inst, 200000, [](long i) { return static_cast<float>(i); });
    DSP::sfzRegion r = baseRegion(ramp);
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);
    auto keyboard = v.createKeyboardState();
    const DSP::sfzControllerValues none{};
    YSE::SYNTH::noteLink link;
    link.legato = link.slurred = true;
    link.from = 72;
    link.crossfade = 0.005f;
    const int blocks = 40;
    link.glide = static_cast<float>(blocks * static_cast<int>(YSE::STANDARD_BUFFERSIZE)) /
                 static_cast<float>(YSE::SAMPLERATE);
    REQUIRE(keyboard->noteOn(60, 1.0f, none.data(), link));
    v.noteStarting(*keyboard);
    // The playback speed at the end of a block, and the largest step in it.
    auto speed = [&] {
      const float* o = v.samples[0].getPtr();
      const unsigned n = v.samples[0].getLength();
      return (o[n - 1] - o[n - 33]) / 32.0f;
    };
    startHeld(v, blocks / 2 - 1);
    CHECK(speed() == doctest::Approx(std::sqrt(2.0f)).epsilon(0.01)); // 6 of 12 semitones
    SOUND_STATUS intent = YSE::SS_PLAYING;
    float previous = speed();
    for (int i = 0; i < blocks / 2; ++i) {
      v.process(intent);
      CHECK(speed() < previous + 0.001f);
      previous = speed();
    }
    v.process(intent);
    CHECK(speed() == doctest::Approx(1.0f).epsilon(0.002));
  }

  TEST_CASE("samplerVoice: a note that is slurred away fades out without release samples") {
    for (int trigger : {DSP::SFZ_TRIGGER_RELEASE, DSP::SFZ_TRIGGER_RELEASE_KEY}) {
      CAPTURE(trigger);
      const auto inst = withRelease(trigger);
      samplerVoice v;
      v.setInstrument(inst);
      const float fade = 20.0f * static_cast<float>(YSE::STANDARD_BUFFERSIZE) /
                         static_cast<float>(YSE::SAMPLERATE);
      startHeld(v, 3);
      v.slurAway(fade);
      SOUND_STATUS intent = YSE::SS_WANTSTOSTOP; // as the synth does
      for (int i = 0; i < 10; ++i) {
        v.process(intent);
        CHECK(v.activeLayers() == 1); // the note, not its release sample
      }
      // Halfway: equal power, whatever the 5 ms release of the region.
      CHECK(lastSample(v) == doctest::Approx(0.5f * std::sqrt(0.5f)).epsilon(0.01));
      CHECK(blocksToStop(v, intent) <= 11);
      CHECK(std::fabs(lastSample(v)) < 0.01f);

      // Not for the next note on the voice.
      startHeld(v, 1);
      CHECK(lastSample(v) == doctest::Approx(0.5f));
    }
  }

  // ─── filter, envelopes, LFOs (issue #1473) ───────────────────────────────

  TEST_CASE("samplerVoice: the filter types have their response at the cutoff and beyond") {
    // Of sfz_filter.sfz, at 1000 Hz: the gain in dB at 250, 1000 and 4000 Hz.
    struct expected {
      int key;
      float below, at, above;
    };
    const float off = -40.0f; // or less
    const std::vector<expected> table{
        {36, -0.26f, -3.01f, -12.3f}, // lpf_1p, whatever its resonance
        {37, 0.26f, 0.0f, -24.0f}, // lpf_2p
        {38, -12.3f, -3.01f, -0.26f}, // hpf_1p
        {39, -23.8f, 0.0f, 0.26f}, // hpf_2p
        {40, -12.6f, -6.02f, -12.6f}, // bpf_1p
        {41, -11.8f, 0.0f, -11.9f}, // bpf_2p
        {42, -0.3f, off, -0.3f}, // brf_1p, the same as
        {43, -0.3f, off, -0.3f}, // brf_2p
        {44, 0.54f, 12.0f, -23.7f}, // no fil_type: lpf_2p, 12 dB of resonance
        {45, 0.0f, 0.0f, 0.0f}, // an unknown type does not filter
    };
    for (const expected& e : table) {
      CAPTURE(e.key);
      const std::vector<std::pair<float, float>> points{
          {250.0f, e.below}, {1000.0f, e.at}, {4000.0f, e.above}};
      for (const auto& point : points) {
        CAPTURE(point.first);
        samplerVoice v;
        v.setInstrument(filterFixture(sine(point.first)));
        SOUND_STATUS intent = startKey(v, e.key, 20);
        const float gain = decibels(amplitudeOf(v, intent, point.first, 32));
        if (point.second <= off)
          CHECK(gain < off);
        else
          CHECK(std::fabs(gain - point.second) < 0.4f);
      }
    }
  }

  TEST_CASE("samplerVoice: key, velocity and controller move the cutoff") {
    // Each reaches 1000 Hz from 500, where the lowpass passes 1000 Hz at 0 dB.
    const float hz = 1000.0f;
    const float closed = decibels(lowpassGain(hz, 500.0f));
    DSP::sfzControllerValues cc{};
    samplerVoice v;
    v.setInstrument(filterFixture(sine(hz)));
    v.controllers(cc.data());
    auto gain = [&](int key, float velocity) {
      SOUND_STATUS intent = startKey(v, key, 20, velocity);
      return decibels(amplitudeOf(v, intent, hz, 16));
    };
    CHECK(gain(50, 1.0f) == doctest::Approx(0.0f).scale(1.0).epsilon(0.1));
    CHECK(gain(51, 1.0f) == doctest::Approx(0.0f).scale(1.0).epsilon(0.1));
    CHECK(gain(51, 1.0f / 127.0f) == doctest::Approx(closed).epsilon(0.03));
    CHECK(gain(52, 1.0f) == doctest::Approx(closed).epsilon(0.02));

    // The controller is live, and there from the first sample of the next note.
    SOUND_STATUS intent = startKey(v, 52, 20);
    cc[1] = 1.0f;
    for (int i = 0; i < 60; ++i)
      v.process(intent);
    CHECK(decibels(amplitudeOf(v, intent, hz, 16)) ==
          doctest::Approx(0.0f).scale(1.0).epsilon(0.1));
    CHECK(gain(52, 1.0f) == doctest::Approx(0.0f).scale(1.0).epsilon(0.1));
  }

  TEST_CASE("samplerVoice: fileg moves the cutoff through its stages") {
    const float hz = 2000.0f;
    samplerVoice v;
    v.setInstrument(filterFixture(sine(hz)));
    SOUND_STATUS intent = startKey(v, 60, 7);
    int block = 8;
    auto follow = [&](float held) {
      const float middle = seconds(block + 2);
      const float level = middle < held ? stages(middle) : stages(held) * fall(middle - held);
      const float cutoff = 500.0f * std::pow(2.0f, 2.0f * level);
      CAPTURE(middle);
      CAPTURE(cutoff);
      const float gain = decibels(amplitudeOf(v, intent, hz, 4));
      CHECK(std::fabs(gain - decibels(lowpassGain(hz, cutoff))) < 0.6f);
      block += 4;
    };
    while (seconds(block) < 0.9f)
      follow(10.0f);
    // At the release it goes back to the cutoff itself.
    const float held = seconds(block);
    intent = YSE::SS_WANTSTOSTOP;
    // The amplitude falls too, in 2 s: undo that.
    for (int i = 0; i < 30; ++i) {
      const float middle = seconds(block + 2) - held;
      const float amp = 1.0f - middle / 2.0f;
      const float cutoff = 500.0f * std::pow(2.0f, 2.0f * 0.5f * fall(middle));
      CAPTURE(middle);
      const float gain = decibels(amplitudeOf(v, intent, hz, 4) / amp);
      CHECK(std::fabs(gain - decibels(lowpassGain(hz, cutoff))) < 0.6f);
      block += 4;
    }
  }

  TEST_CASE("samplerVoice: pitcheg moves the pitch through its stages") {
    samplerVoice v;
    v.setInstrument(filterFixture([](long i) { return static_cast<float>(i); }));
    SOUND_STATUS intent = startKey(v, 61, 0);
    int block = 1;
    while (seconds(block) < 0.9f) {
      v.process(intent);
      ++block;
      CAPTURE(seconds(block));
      CHECK(slope(v) == doctest::Approx(std::pow(2.0f, stages(seconds(block)))).epsilon(0.004));
    }
    // Released: read after 0.1 s, halfway, and after 0.3 s. The level falls in 2 s.
    const float held = seconds(block);
    intent = YSE::SS_WANTSTOSTOP;
    double from = lastSample(v);
    for (float at : {0.1f, 0.3f}) {
      float before = 0.0f;
      while (seconds(block) - held < at) {
        before = static_cast<float>(from);
        v.process(intent);
        ++block;
        from = lastSample(v) / (1.0 - (seconds(block) - held) / 2.0);
      }
      const float speed =
          (static_cast<float>(from) - before) / static_cast<float>(YSE::STANDARD_BUFFERSIZE);
      CHECK(speed == doctest::Approx(std::pow(2.0f, 0.5f * fall(at))).epsilon(0.02));
    }
  }

  TEST_CASE("samplerVoice: the velocity moves the stages of ampeg") {
    samplerVoice v;
    v.setInstrument(filterFixture([](long) { return 1.0f; }));
    SOUND_STATUS intent = startKey(v, 62, 0);
    int block = 1;
    while (seconds(block) < 0.9f) {
      v.process(intent);
      ++block;
      CAPTURE(seconds(block));
      CHECK(std::fabs(lastSample(v) - stages(seconds(block))) < 0.01f);
    }
    intent = YSE::SS_WANTSTOSTOP;
    CHECK(seconds(blocksToStop(v, intent)) == doctest::Approx(0.2f).epsilon(0.03));

    // Softly, what the file gives without velocity: 0.3 s of attack at once, no
    // decay, 2 s of release.
    intent = startKey(v, 62, 0, 1.0f / 127.0f);
    block = 1;
    while (seconds(block) < 0.15f) {
      v.process(intent);
      ++block;
    }
    CHECK(lastSample(v) == doctest::Approx(0.5f).epsilon(0.03));
  }

  TEST_CASE("samplerVoice: the LFOs wait, fade in and swing by their depth") {
    // 5 Hz, after 0.1 s, over 0.2 s.
    auto swing = [](float t) {
      const float on = std::max(0.0f, t - 0.1f);
      return std::min(1.0f, on / 0.2f) * std::sin(2.0f * 3.14159265f * 5.0f * on);
    };
    samplerVoice v;
    int block = 1;

    SUBCASE("pitchlfo, 100 cents") {
      v.setInstrument(filterFixture([](long i) { return static_cast<float>(i); }));
      SOUND_STATUS intent = startKey(v, 70, 0);
      while (seconds(block) < 0.8f) {
        v.process(intent);
        ++block;
        const float expected = std::pow(2.0f, 100.0f * swing(seconds(block)) / 1200.0f);
        CAPTURE(seconds(block));
        CHECK(std::fabs(slope(v) - expected) < 0.003f);
      }
    }
    SUBCASE("amplfo, 6 dB") {
      v.setInstrument(filterFixture([](long) { return 0.5f; }));
      SOUND_STATUS intent = startKey(v, 71, 0);
      while (seconds(block) < 0.8f) {
        v.process(intent);
        ++block;
        const float expected = 0.5f * std::pow(10.0f, 6.0f * swing(seconds(block)) / 20.0f);
        CAPTURE(seconds(block));
        CHECK(lastSample(v) == doctest::Approx(expected).epsilon(0.005));
      }
    }
    SUBCASE("fillfo, an octave") {
      const float hz = 2000.0f;
      v.setInstrument(filterFixture(sine(hz)));
      SOUND_STATUS intent = startKey(v, 72, 7);
      block = 8;
      while (seconds(block) < 0.8f) {
        const float cutoff = 1000.0f * std::pow(2.0f, swing(seconds(block + 2)));
        const float gain = decibels(amplitudeOf(v, intent, hz, 4));
        CAPTURE(seconds(block));
        CHECK(std::fabs(gain - decibels(lowpassGain(hz, cutoff))) < 0.8f);
        block += 4;
      }
    }
  }

  TEST_CASE("samplerVoice: a controller moves the depth of a running LFO (#1518)") {
    for (const auto what : {LfoNote::PITCH, LfoNote::LEVEL, LfoNote::FILTER}) {
      CAPTURE(what);
      LfoNote note(what);
      float depth = 0.0f;
      auto swing = [&](int blocks) {
        return depth * std::sin(2.0f * 3.14159265f * 5.0f * seconds(blocks));
      };
      note.start(73 + what);
      while (seconds(note.block) < 0.33f)
        note.check(swing);

      // It comes in where it would be had it been heard from the start.
      for (float value : {0.5f, 1.0f, 0.0f}) {
        note.cc[1] = depth = value;
        for (int i = 0; i < 60; ++i, ++note.block)
          note.v.process(note.intent);
        const float from = seconds(note.block);
        while (seconds(note.block) < from + 0.25f)
          note.check(swing);
      }

      // The next note has the depth of the controller at once.
      note.cc[1] = depth = 1.0f;
      note.start(73 + what);
      while (seconds(note.block) < 0.25f)
        note.check(swing);
    }
  }

  TEST_CASE("samplerVoice: a controller moves the frequency of an LFO, not its phase (#1518)") {
    // From 2 to 8 Hz and back, through the 10 ms of the controllers.
    const float tau = 0.01f;
    const float ease = 1.0f - std::exp(-seconds(1) / tau);
    for (const auto what : {LfoNote::PITCH, LfoNote::LEVEL, LfoNote::FILTER}) {
      CAPTURE(what);
      // Whole measurements of the filter, which take four blocks.
      const int up = 4 * static_cast<int>(0.3f / seconds(4));
      const int down = 4 * static_cast<int>(0.7f / seconds(4));
      const int length = static_cast<int>(1.0f / seconds(1));
      std::vector<float> phase{0.0f}; // after so many blocks
      float smooth = 0.0f;
      for (int b = 0; b < length + 8; ++b) {
        smooth += ((b >= up && b < down ? 1.0f : 0.0f) - smooth) * ease;
        phase.push_back(phase.back() + (2.0f + 6.0f * smooth) * seconds(1));
      }
      LfoNote note(what);
      note.start(76 + what);
      while (note.block < length) {
        note.cc[1] = note.block >= up && note.block < down ? 1.0f : 0.0f;
        note.check([&](int blocks) {
          return std::sin(2.0f * 3.14159265f * phase[static_cast<size_t>(blocks)]);
        });
      }
    }
  }

  TEST_CASE("samplerVoice: an LFO that a controller brings in does not jump (#1518)") {
    // At its peak, where a jump would be largest: 24 dB up, and back.
    auto inst = fromText("<region> amplfo_freq=1 amplfo_depthcc1=24", {0.5f});
    DSP::sfzControllerValues cc{};
    samplerVoice v;
    v.setInstrument(inst);
    v.controllers(cc.data());
    SOUND_STATUS intent = startHeld(v, static_cast<int>(0.25f / seconds(1)));
    float last = lastSample(v);
    CHECK(last == doctest::Approx(0.5f));
    float step = 0.0f, top = 0.0f;
    for (float value : {1.0f, 0.0f}) {
      cc[1] = value;
      for (int b = 0; b < 10; ++b) {
        v.process(intent);
        for (unsigned i = 0; i < v.samples[0].getLength(); ++i) {
          const float now = v.samples[0].getPtr()[i];
          step = std::max(step, std::fabs(decibels(now / last)));
          top = std::max(top, now);
          last = now;
        }
      }
    }
    CHECK(top > 0.5f * std::pow(10.0f, 20.0f / 20.0f));
    // The first block takes a quarter of the way, in a line over its length.
    CHECK(step < 1.2f * 0.26f * 24.0f / static_cast<float>(YSE::STANDARD_BUFFERSIZE));
  }

  TEST_CASE("samplerVoice: controllers keep an LFO in its range (#1518)") {
    DSP::sfzControllerValues cc{};
    samplerVoice v;
    auto settle = [&](const char* sfz) {
      v.setInstrument(fromText(sfz, {0.5f}));
      v.controllers(cc.data());
      cc[1] = 0.0f;
      SOUND_STATUS intent = startHeld(v, 40); // about 0.12 s
      cc[1] = 1.0f;
      for (int i = 0; i < 60; ++i)
        v.process(intent);
      return intent;
    };

    SUBCASE("at 0 Hz or below it stands still where it is") {
      SOUND_STATUS intent = settle("<region> amplfo_freq=1 amplfo_depth=6 amplfo_freqcc1=-50");
      const float held = lastSample(v);
      CHECK(held > 0.55f);
      for (int i = 0; i < 100; ++i)
        v.process(intent);
      CHECK(lastSample(v) == doctest::Approx(held));
    }
    SUBCASE("depths add up, to a limit") {
      SOUND_STATUS intent =
          settle("<region> amplfo_freq=100 amplfo_depth=144 amplfo_depthcc1=144 "
                 "amplfo_freqcc1=200 pitchlfo_freq=100 pitchlfo_depth=12000 "
                 "pitchlfo_depthcc1=12000 loop_mode=loop_continuous loop_start=0 loop_end=99");
      const float most = 0.5f * std::pow(10.0f, 144.0f / 20.0f);
      for (int b = 0; b < 100; ++b) {
        v.process(intent);
        for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i)
          REQUIRE(std::fabs(v.samples[0].getPtr()[i]) <= most * 1.001f);
      }
    }
    SUBCASE("two controllers on one depth add up") {
      cc[2] = 1.0f;
      settle("<region> amplfo_freq=1 amplfo_depth=2 amplfo_depthcc1=3 amplfo_depthcc2=-5");
      CHECK(lastSample(v) == doctest::Approx(0.5f).epsilon(0.0001)); // 2 + 3 - 5
    }
  }

  TEST_CASE("samplerVoice: a slurred note starts past the attack of all its envelopes") {
    auto inst = std::make_shared<samplerInstrument>();
    const int ramp = addSample(*inst, 200000, [](long i) { return static_cast<float>(i); });
    DSP::sfzRegion r = baseRegion(ramp);
    r.pitchEg.depth = 1200.0f;
    r.pitchEg.attack = 1.0f;
    r.pitchEg.sustain = 0.0f;
    float speed = 1.0f; // in tune: a sustain of 0 for the pitch is its own note

    SUBCASE("a scoop to the note is left out") {}
    SUBCASE("also when the amplitude envelope starts at its decay") {
      r.egSustain = 0.0f;
      r.egDecay = 1000.0f;
    }
    SUBCASE("a held offset is there at once") {
      r.pitchEg.sustain = 1.0f;
      speed = 2.0f;
    }
    SUBCASE("a recorded transition keeps its envelopes") {
      r.heldNotes = DSP::SFZ_HELD_SOME;
      r.pitchEg.attack = 0.0f;
      r.pitchEg.decay = 1000.0f;
      speed = 2.0f;
    }
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);
    auto keyboard = v.createKeyboardState();
    startSlurred(v, *keyboard);
    CHECK(slope(v) == doctest::Approx(speed).epsilon(0.002));
  }

  TEST_CASE("samplerVoice: the filter of a slurred note is where its amplitude is") {
    // 500 Hz, two octaves up at the top of the envelope, one when it sustains.
    const float hz = 2000.0f;
    DSP::sfzRegion r = baseRegion(0);
    r.cutoff = 500.0f;
    r.filterEg.depth = 2400.0f;
    r.filterEg.delay = r.filterEg.attack = 1.0f;
    r.filterEg.decay = 1000.0f;
    r.filterEg.sustain = 0.5f;
    float cutoff = 1000.0f;
    SUBCASE("at the sustain level") {}
    SUBCASE("at the top of the decay, when the sound decays to nothing") {
      r.egSustain = 0.0f;
      r.egDecay = 1000.0f;
      cutoff = 2000.0f;
    }
    auto inst = std::make_shared<samplerInstrument>();
    addSample(*inst, 200000, sine(hz));
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);
    auto keyboard = v.createKeyboardState();
    SOUND_STATUS intent = startSlurred(v, *keyboard);
    const float gain = decibels(amplitudeOf(v, intent, hz, 8));
    CHECK(std::fabs(gain - decibels(lowpassGain(hz, cutoff))) < 0.3f);

    // The next note has its attack again.
    intent = startHeld(v, 9);
    CHECK(decibels(amplitudeOf(v, intent, hz, 8)) ==
          doctest::Approx(decibels(lowpassGain(hz, 500.0f))).epsilon(0.03));
  }

  TEST_CASE("samplerVoice: an LFO starts with a slurred note, delay and all") {
    auto inst = std::make_shared<samplerInstrument>();
    DSP::sfzRegion r = baseRegion(addConst(*inst, 0.5f, 200000));
    r.ampLfo.depth = 6.0f;
    r.ampLfo.freq = 1.0f;
    r.ampLfo.delay = seconds(20);
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);
    auto keyboard = v.createKeyboardState();
    SOUND_STATUS intent = startSlurred(v, *keyboard); // 10 blocks
    CHECK(lastSample(v) == doctest::Approx(0.5f));
    for (int i = 0; i < 9; ++i)
      v.process(intent);
    CHECK(lastSample(v) == doctest::Approx(0.5f)); // still waiting
    for (int i = 0; i < 20; ++i)
      v.process(intent);
    CHECK(lastSample(v) > 0.55f);
  }

  TEST_CASE("samplerVoice: a slurred glide and a pitch LFO add up") {
    auto inst = std::make_shared<samplerInstrument>();
    const int ramp = addSample(*inst, 200000, [](long i) { return static_cast<float>(i); });
    DSP::sfzRegion r = baseRegion(ramp);
    r.pitchEg.depth = 1200.0f; // an octave up throughout
    inst->model.regions.push_back(r);
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);
    auto keyboard = v.createKeyboardState();
    startSlurred(v, *keyboard, 72, seconds(20)); // 10 of 20 blocks: 6 of 12 semitones left
    CHECK(slope(v) == doctest::Approx(2.0f * std::sqrt(2.0f)).epsilon(0.01));
  }

  TEST_CASE("samplerVoice: a region that is barely modulated sounds like one that is not") {
    // The two render paths against each other: loop, bend, pan and controllers.
    const std::string sfz = "<global> amp_veltrack=0 pan=-30 volume_oncc7=-12 tune_oncc2=300 "
                            "ampeg_attack=0.02 ampeg_decay=0.05 ampeg_sustain=60 "
                            "ampeg_release=0.05 loop_mode=loop_sustain loop_start=100 loop_end=900";
    auto make = [&](const char* more) {
      auto inst = std::make_shared<samplerInstrument>();
      inst->model = DSP::parseSFZ(sfz + "\n<region> sample=*silence " + more, "");
      REQUIRE(inst->model.regions.size() == 1);
      inst->model.regions[0].sampleIndex = addSine(*inst, 441.0f, 3000);
      residentSample& rs = inst->samples[0];
      rs.channels.push_back(rs.channels[0]);
      for (long i = 0; i < rs.frames; ++i)
        rs.channels[1].getPtr()[i] *= 0.5f;
      return inst;
    };
    DSP::sfzControllerValues cc{};
    samplerVoice plain(2), shaped(2);
    plain.setInstrument(make(""));
    shaped.setInstrument(make("amplfo_depth=0.00001 amplfo_freq=1"));
    SOUND_STATUS a = YSE::SS_WANTSTOPLAY, b = YSE::SS_WANTSTOPLAY;
    float most = 0.0f, apart = 0.0f;
    for (samplerVoice* v : {&plain, &shaped}) {
      v->controllers(cc.data());
      v->frequency(64.0f);
      v->velocity(1.0f);
      v->pitchWheel(0.5f);
    }
    int blocks = 0;
    for (; a != YSE::SS_STOPPED && blocks < 400; ++blocks) {
      if (blocks == 30) cc[7] = cc[2] = 1.0f;
      if (blocks == 60) a = b = YSE::SS_WANTSTOSTOP;
      plain.process(a);
      shaped.process(b);
      REQUIRE(a == b);
      for (int c = 0; c < 2; ++c) {
        for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
          most = std::max(most, std::fabs(plain.samples[c].getPtr()[i]));
          apart = std::max(apart,
                           std::fabs(plain.samples[c].getPtr()[i] - shaped.samples[c].getPtr()[i]));
        }
      }
    }
    CHECK(blocks < 400);
    CHECK(most > 0.1f);
    CHECK(apart < 1e-4f);
  }

  TEST_CASE("samplerVoice: a release sample has its own filter, a clone its own state") {
    // The note passes; the release region holds back 1000 Hz.
    auto inst = std::make_shared<samplerInstrument>();
    inst->model =
        DSP::parseSFZ("<global> sample=*silence amp_veltrack=0 pitch_keytrack=0\n"
                      "<region> loop_mode=one_shot end=1000 volume=-144\n"
                      "<region> trigger=release cutoff=125 fil_veltrack=1200 fileg_depth=1200\n",
                      "");
    REQUIRE(inst->model.regions.size() == 2);
    for (DSP::sfzRegion& r : inst->model.regions)
      r.sampleIndex = addSample(*inst, 200000, sine(1000.0f));
    samplerVoice proto;
    proto.setInstrument(inst);
    std::unique_ptr<dspVoice> copy(proto.clone());
    auto& v = static_cast<samplerVoice&>(*copy);
    startHeld(v, 1);
    SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
    for (int i = 0; i < 20; ++i)
      v.process(intent);
    CHECK(decibels(amplitudeOf(v, intent, 1000.0f, 16)) == // 125 Hz, up 2 octaves
          doctest::Approx(decibels(lowpassGain(1000.0f, 500.0f))).epsilon(0.02));
  }

  TEST_CASE("samplerVoice: extreme filter settings stay finite, at any rate") {
    for (UInt rate : {8000U, 44100U, 192000U}) {
      TestHelpers::ScopedSampleRate live(rate);
      for (int type = DSP::SFZ_FILTER_LPF_1P; type <= DSP::SFZ_FILTER_BRF_2P; ++type) {
        for (float cutoff : {0.0f, 20000.0f}) {
          for (float resonance : {-60.0f, 60.0f}) {
            CAPTURE(rate);
            CAPTURE(type);
            CAPTURE(cutoff);
            CAPTURE(resonance);
            auto inst = std::make_shared<samplerInstrument>();
            DSP::sfzRegion r = baseRegion(addSine(*inst, 200.0f, 100000));
            r.cutoff = cutoff;
            r.resonance = resonance;
            r.filterType = type;
            r.filterLfo.depth = 12000.0f;
            r.filterLfo.freq = 40.0f;
            inst->model.regions.push_back(r);
            inst->model.valid = true;
            samplerVoice v;
            v.setInstrument(inst);
            SOUND_STATUS intent = startHeld(v, 0);
            float most = 0.0f;
            for (int b = 0; b < 200; ++b) {
              v.process(intent);
              for (UInt i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
                const float x = std::fabs(v.samples[0].getPtr()[i]);
                most = std::isfinite(x) ? std::max(most, x) : 1e30f;
              }
            }
            CHECK(most < 1e5f); // 60 dB is a gain of 1000
          }
        }
      }
    }
  }

  TEST_CASE("samplerVoice: filters, envelopes and LFOs do not allocate on the audio thread") {
    DSP::sfzControllerValues cc{};
    samplerVoice proto(2);
    proto.setInstrument(filterFixture(sine(440.0f)));
    std::unique_ptr<dspVoice> copy(proto.clone());
    auto& v = static_cast<samplerVoice&>(*copy);
    v.controllers(cc.data());
    {
      TestHelpers::ProbeScope probe;
      for (const DSP::sfzRegion& r : v.instrument()->model.regions) {
        SOUND_STATUS intent = startKey(v, r.lokey, 2);
        cc[1] = 1.0f - cc[1];
        v.process(intent);
        v.process(intent);
        intent = YSE::SS_WANTSTOSTOP;
        v.process(intent);
        v.process(intent);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── stereo samples (issue #1521) ────────────────────────────────────────

  TEST_CASE("samplerVoice: a stereo sample plays each channel on its own side (#1521)") {
    struct {
      float pan, left, right;
    } const cases[] = {{0.0f, 0.5f, -0.25f},
                       {-100.0f, 0.5f, 0.0f},
                       {100.0f, 0.0f, -0.25f},
                       {50.0f, 0.25f, -0.25f}};
    for (const auto& c : cases) {
      CAPTURE(c.pan);
      auto inst = std::make_shared<samplerInstrument>();
      const int sample =
          addStereo(*inst, 20000, [](long) { return 0.5f; }, [](long) { return -0.25f; });
      inst->model.regions.push_back(baseRegion(sample));
      inst->model.regions[0].pan = c.pan;
      inst->model.valid = true;

      samplerVoice proto(2);
      proto.setInstrument(inst);
      const std::unique_ptr<dspVoice> copy(proto.clone());
      startHeld(static_cast<samplerVoice&>(*copy), 3);
      samplerVoice one;
      one.setInstrument(inst);
      startHeld(one, 3);
      for (unsigned i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i) {
        REQUIRE(copy->samples[0].getPtr()[i] == doctest::Approx(c.left));
        REQUIRE(copy->samples[1].getPtr()[i] == doctest::Approx(c.right));
        REQUIRE(one.samples[0].getPtr()[i] == doctest::Approx(0.125f)); // the sum, no pan
      }
    }
  }

  TEST_CASE("samplerVoice: each channel of a stereo sample sounds as a mono sample does (#1521)") {
    // Every filter, envelope and LFO of the fixture, with a moving controller.
    // The two channels differ, so a filter that mixes their states is heard.
    DSP::sfzControllerValues cc{};
    StereoVoices all([](const auto& l, const auto& r) { return filterFixture(l, r); }, sine(440.0f),
                     sine(1700.0f));
    all.each([&](samplerVoice& v) { v.controllers(cc.data()); });
    const std::vector<DSP::sfzRegion> regions = all.stereo.instrument()->model.regions;
    for (const DSP::sfzRegion& r : regions) {
      CAPTURE(r.lokey);
      float loudest = 0.0f, apart = 0.0f, most = 0.0f;
      cc[1] = 0.0f;
      SOUND_STATUS intent = YSE::SS_STOPPED;
      for (int block = 0; block < 300; ++block) {
        if (block == 100) cc[1] = 1.0f;
        all.each([&](samplerVoice& v) {
          intent = block == 0 ? YSE::SS_WANTSTOPLAY
                              : (block < 250 ? YSE::SS_PLAYING : YSE::SS_WANTSTOSTOP);
          v.frequency(static_cast<float>(r.lokey));
          v.velocity(1.0f);
          v.process(intent);
        });
        most = std::max(most, all.difference());
        loudest = std::max(loudest, TestHelpers::measureRms(all.stereo.samples[0]));
        for (unsigned i = 0; i < YSE::STANDARD_BUFFERSIZE; ++i)
          apart = std::max(apart, std::fabs(all.stereo.samples[0].getPtr()[i] -
                                            all.stereo.samples[1].getPtr()[i]));
      }
      CHECK(most < 1e-5f);
      CHECK(loudest > 0.01f);
      CHECK(apart > 0.01f);
    }
  }

  TEST_CASE("samplerVoice: loops, bends, glides and fades treat both channels alike (#1521)") {
    for (const char* opcodes : {"", "cutoff=1200 pitchlfo_freq=6 pitchlfo_depth=40"}) {
      CAPTURE(opcodes);
      auto make = [&](const std::function<float(long)>& l, const std::function<float(long)>& r) {
        auto inst = std::make_shared<samplerInstrument>();
        const std::string sfz =
            std::string("<global> sample=*silence amp_veltrack=0 ") + opcodes +
            "\n<region> key=60 pitch_keytrack=100 loop_mode=loop_continuous loop_start=500 "
            "loop_end=1500 pan_oncc1=80 off_by=1\n"
            "<region> key=61 group=1\n"
            "<region> key=60 trigger=release volume=-6\n";
        inst->model = DSP::parseSFZ(sfz, "");
        REQUIRE(inst->model.regions.size() == 3);
        const int sample = r ? addStereo(*inst, 6000, l, r) : addSample(*inst, 6000, l);
        for (DSP::sfzRegion& region : inst->model.regions)
          region.sampleIndex = sample;
        return inst;
      };
      StereoVoices all(make, sine(300.0f), sine(900.0f));
      DSP::sfzControllerValues cc{};
      std::vector<SOUND_STATUS> intents(4, YSE::SS_STOPPED);
      float most = 0.0f;
      auto run = [&](int blocks, SOUND_STATUS first) {
        for (int b = 0; b < blocks; ++b) {
          size_t i = 0;
          all.each([&](samplerVoice& v) {
            if (b == 0) intents[i] = first;
            v.process(intents[i++]);
          });
          most = std::max(most, all.difference());
        }
      };
      std::vector<std::unique_ptr<YSE::SYNTH::keyboardState>> keyboards;
      all.each([&](samplerVoice& v) {
        keyboards.push_back(v.createKeyboardState());
        v.controllers(cc.data());
        v.velocity(1.0f);
        v.keyDown(true);
        v.frequency(60.0f);
      });
      auto start = [&](int key, bool slurred) {
        YSE::SYNTH::noteLink link;
        link.legato = link.slurred = slurred;
        link.from = 55;
        link.offset = 0.01f;
        link.crossfade = 0.02f;
        link.glide = 0.03f;
        size_t i = 0;
        all.each([&](samplerVoice& v) {
          REQUIRE(keyboards[i]->noteOn(key, 1.0f, cc.data(), link));
          v.noteStarting(*keyboards[i++]);
        });
      };

      // Through the loop, bent, then released, with its release sample.
      start(60, false);
      run(30, YSE::SS_WANTSTOPLAY);
      CHECK(TestHelpers::measureRms(all.stereo.samples[0]) > 0.1f);
      all.each([](samplerVoice& v) { v.pitchWheel(0.7f); });
      run(30, YSE::SS_PLAYING);
      run(80, YSE::SS_WANTSTOSTOP);
      CHECK(intents[0] == YSE::SS_STOPPED);

      // Slurred in with a glide, and slurred away by the note after it.
      start(60, true);
      run(20, YSE::SS_WANTSTOPLAY);
      all.each([](samplerVoice& v) { v.slurAway(0.02f); });
      run(20, YSE::SS_WANTSTOSTOP);
      CHECK(intents[0] == YSE::SS_STOPPED);

      // Choked: a voice of its player starts key 61, which fades this one fast.
      start(60, false);
      run(10, YSE::SS_WANTSTOPLAY);
      size_t i = 0;
      all.each([&](samplerVoice& v) {
        const std::unique_ptr<dspVoice> other(v.clone());
        REQUIRE(keyboards[i]->noteOn(61, 1.0f, cc.data(), {}));
        other->noteStarting(*keyboards[i++]);
        other->frequency(61.0f);
        SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
        other->process(intent);
      });
      run(4, YSE::SS_PLAYING);
      CHECK(intents[0] == YSE::SS_STOPPED);
      CHECK(most < 1e-5f);
    }
  }

  TEST_CASE("samplerVoice: a mono and a stereo sample layered in one note (#1521)") {
    auto inst = std::make_shared<samplerInstrument>();
    const int stereo =
        addStereo(*inst, 20000, [](long) { return 0.25f; }, [](long) { return 0.5f; });
    inst->model.regions.push_back(baseRegion(stereo));
    inst->model.regions.push_back(baseRegion(addConst(*inst, 0.125f, 20000)));
    inst->model.valid = true;
    samplerVoice v(2);
    v.setInstrument(inst);
    startHeld(v, 1);
    REQUIRE(v.activeLayers() == 2);
    CHECK(v.samples[0].getPtr()[0] == doctest::Approx(0.375f));
    CHECK(v.samples[1].getPtr()[0] == doctest::Approx(0.625f));
  }

  TEST_CASE("samplerVoice: a stereo sample does not allocate on the audio thread (#1521)") {
    samplerVoice proto(2);
    proto.setInstrument(filterFixture(sine(440.0f), sine(880.0f)));
    std::unique_ptr<dspVoice> copy(proto.clone());
    auto& v = static_cast<samplerVoice&>(*copy);
    {
      TestHelpers::ProbeScope probe;
      for (const DSP::sfzRegion& r : v.instrument()->model.regions) {
        startKey(v, r.lokey, 2);
        SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
        v.process(intent);
        v.process(intent);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── hi-hat choke pair (fast + normal) ───────────────────────────────────

  TEST_CASE("samplerVoice: a note keeps the key switch of its note-on, its release sample too") {
    // Two articulations (0.5 and 0.25), each with a release sample (0.125, 0.0625).
    auto inst = std::make_shared<samplerInstrument>();
    for (int art = 0; art < 2; ++art) {
      const float scale = art == 0 ? 1.0f : 0.5f;
      DSP::sfzRegion note = baseRegion(addConst(*inst, 0.5f * scale, 200000));
      DSP::sfzRegion rel = baseRegion(addConst(*inst, 0.125f * scale, 4000));
      rel.trigger = DSP::SFZ_TRIGGER_RELEASE;
      note.swLast = rel.swLast = 24 + art;
      note.lokey = rel.lokey = 48; // the switches have no region
      inst->model.regions.push_back(note);
      inst->model.regions.push_back(rel);
    }
    inst->model.initialKeys.last[0] = 24;
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    startHeld(v, 1);
    CHECK(lastSample(v) == doctest::Approx(0.5f)); // no player: the default

    const DSP::sfzControllerValues none{};
    auto keyboard = v.createKeyboardState();
    REQUIRE(keyboard != nullptr);
    CHECK_FALSE(keyboard->noteOn(25, 1.0f, none.data(), {})); // a switch only
    CHECK(keyboard->noteOn(60, 1.0f, none.data(), {}));
    v.noteStarting(*keyboard);
    keyboard->noteOn(24, 1.0f, none.data(), {}); // back, before the note has rendered a block
    startHeld(v, 1);
    CHECK(lastSample(v) == doctest::Approx(0.25f));
    CHECK(v.layerRegion(0) == 2);

    keyboard->noteOn(62, 1.0f, none.data(), {});
    v.noteStarting(*keyboard); // for the next note: this one goes on unchanged
    SOUND_STATUS intent = YSE::SS_WANTSTOSTOP;
    for (int i = 0; i < 6; ++i)
      v.process(intent); // past the 5 ms release of the note
    CHECK(lastSample(v) == doctest::Approx(0.0625f));

    startHeld(v, 1);
    CHECK(lastSample(v) == doctest::Approx(0.5f));

    CHECK(samplerVoice().createKeyboardState() == nullptr); // no instrument
  }

  // ─── controllers (issue #1472) ───────────────────────────────────────────

  TEST_CASE("samplerVoice: a controller crossfades two layers of a sounding note, no jump") {
    DSP::sfzControllerValues cc{};
    const std::string fades = " xfout_locc1=0 xfout_hicc1=127\n<region> xfin_hicc1=127";

    SUBCASE("gain curve: the sum of equal layers never moves") {
      samplerVoice v;
      v.setInstrument(fromText("<group> xf_cccurve=gain\n<region>" + fades, {0.5f, 0.5f}));
      v.controllers(cc.data());
      SOUND_STATUS intent = startHeld(v, 2);
      CHECK(v.activeLayers() == 2); // the silent one runs along
      CHECK(v.layerGain(0) == 1.0f);
      CHECK(v.layerGain(1) == 0.0f);
      cc[1] = 1.0f; // the whole way at once
      float lowest = 1.0f, highest = 0.0f;
      for (int b = 0; b < 100; ++b) {
        v.process(intent);
        for (unsigned i = 0; i < v.samples[0].getLength(); ++i) {
          lowest = std::min(lowest, v.samples[0].getPtr()[i]);
          highest = std::max(highest, v.samples[0].getPtr()[i]);
        }
      }
      CHECK(lowest == doctest::Approx(0.5f).epsilon(1e-4));
      CHECK(highest == doctest::Approx(0.5f).epsilon(1e-4));
      CHECK(v.layerGain(0) == doctest::Approx(0.0f));
      CHECK(v.layerGain(1) == 1.0f);
    }
    SUBCASE("power curve, the default: equal power on the way, small steps") {
      samplerVoice v;
      v.setInstrument(fromText("<region>" + fades, {0.8f, 0.2f}));
      v.controllers(cc.data());
      SOUND_STATUS intent = startHeld(v, 2);
      float previous = lastSample(v);
      CHECK(previous == doctest::Approx(0.8f));
      float step = 0.0f;
      for (float target : {1.0f, 0.0f, 0.5f}) {
        cc[1] = target;
        for (int b = 0; b < 60; ++b) {
          v.process(intent);
          for (unsigned i = 0; i < v.samples[0].getLength(); ++i) {
            const float x = v.samples[0].getPtr()[i];
            step = std::max(step, std::fabs(x - previous));
            previous = x;
          }
          const float a = v.layerGain(0), c = v.layerGain(1);
          CHECK(a * a + c * c == doctest::Approx(1.0f).epsilon(1e-3));
        }
        CHECK(lastSample(v) ==
              doctest::Approx(0.8f * std::sqrt(1.0f - target) + 0.2f * std::sqrt(target))
                  .epsilon(1e-3));
      }
      CHECK(step > 0.0f);
      CHECK(step < 0.005f); // against a jump of 0.6
    }
  }

  TEST_CASE("samplerVoice: a controller fade is flat outside its range") {
    auto inst = fromText("<region> xf_cccurve=gain xfin_locc1=20 xfin_hicc1=40 xfout_locc1=80 "
                         "xfout_hicc1=100",
                         {1.0f});
    struct point {
      int value;
      float gain;
    };
    for (const point& p :
         {point{0, 0.f}, point{20, 0.f}, point{30, 0.5f}, point{40, 1.f}, point{60, 1.f},
          point{80, 1.f}, point{90, 0.5f}, point{100, 0.f}, point{127, 0.f}}) {
      CAPTURE(p.value);
      DSP::sfzControllerValues cc{};
      cc[1] = static_cast<float>(p.value) / 127.0f;
      samplerVoice v;
      v.setInstrument(inst);
      v.controllers(cc.data());
      startHeld(v, 0);
      CHECK(v.samples[0].getPtr()[0] == doctest::Approx(p.gain)); // from the first sample
      CHECK(lastSample(v) == doctest::Approx(p.gain));
    }
  }

  TEST_CASE("samplerVoice: volume, amplitude and pan follow controllers") {
    // 0.5, 20 dB down at the bottom of CC 7; as loud as CC 11; panned by CC 10.
    auto inst = fromText("<region> volume=-20 gain_cc7=20 amplitude_oncc11=100 pan=-100 "
                         "pan_oncc10=200",
                         {0.5f});
    DSP::sfzControllerValues cc = inst->model.startControllers;
    samplerVoice v(2);
    v.setInstrument(inst);
    auto right = [&] { return v.samples[1].getPtr()[v.samples[1].getLength() - 1]; };
    auto settle = [&](SOUND_STATUS& intent) {
      for (int i = 0; i < 60; ++i)
        v.process(intent);
    };

    // Without a player: the start values, centre and nearly full.
    const float start = 0.5f * std::pow(10.0f, -(27.0f / 127.0f));
    SOUND_STATUS intent = startHeld(v, 0);
    CHECK(v.samples[0].getPtr()[0] == doctest::Approx(start));
    CHECK(v.samples[1].getPtr()[0] == doctest::Approx(start));

    v.controllers(cc.data());
    cc[7] = 1.0f;
    settle(intent);
    CHECK(lastSample(v) == doctest::Approx(0.5f));
    cc[11] = 0.25f;
    settle(intent);
    CHECK(lastSample(v) == doctest::Approx(0.125f));
    cc[10] = 1.0f; // hard right
    settle(intent);
    CHECK(lastSample(v) == doctest::Approx(0.0f));
    CHECK(right() == doctest::Approx(0.125f));
    cc[10] = 0.25f; // -50
    settle(intent);
    CHECK(lastSample(v) == doctest::Approx(0.125f));
    CHECK(right() == doctest::Approx(0.0625f));
    cc[11] = std::nanf(""); // what a host should not send does not stick
    settle(intent);
    cc[11] = 0.0f;
    settle(intent);
    CHECK(lastSample(v) == doctest::Approx(0.0f));
    CHECK(v.activeLayers() == 1); // silent, still held
  }

  TEST_CASE("samplerVoice: locc decides at the note-on, for a release sample at the release") {
    // 0.5 with the pedal up, 0.25 with it down; dampers 0.125 only when it is up.
    auto inst = fromText("<region> hicc64=63\n<region> locc64=64\n"
                         "<region> trigger=release hicc64=63\n"
                         "<region> trigger=release_key locc64=64\n",
                         {0.5f, 0.25f, 0.125f, 0.0625f}, 20000);
    DSP::sfzControllerValues cc{};
    samplerVoice v;
    v.setInstrument(inst);
    v.controllers(cc.data());
    auto keyboard = v.createKeyboardState();
    REQUIRE(keyboard != nullptr);
    CHECK(keyboard->noteOn(60, 1.0f, cc.data(), {}));
    v.noteStarting(*keyboard);
    cc[64] = 1.0f; // after the note-on, before its first block
    SOUND_STATUS intent = startHeld(v, 2);
    CHECK(lastSample(v) == doctest::Approx(0.5f));

    // The key-up sample wants the pedal, which was up when the note began.
    v.keyDown(false);
    v.process(intent);
    CHECK(lastSample(v) == doctest::Approx(0.5625f));
    cc[64] = 0.0f;
    intent = YSE::SS_WANTSTOSTOP;
    for (int i = 0; i < 10; ++i)
      v.process(intent);
    CHECK(lastSample(v) == doctest::Approx(0.1875f));
  }

  TEST_CASE("samplerVoice: a region a controller starts plays to its end, as recorded") {
    auto inst = fromText("<region> hikey=-1 on_locc64=64 loop_mode=loop_continuous "
                         "pitch_keycenter=20 xfin_hivel=127 lovel=1 hivel=2\n"
                         "<region> trigger=release\n",
                         {0.5f, 0.25f}, 1000);
    inst->model.regions[0].ampVeltrack = 100.0f;
    DSP::sfzControllerValues cc{};
    cc[64] = 1.0f;
    samplerVoice v;
    v.setInstrument(inst);
    v.controllers(cc.data());
    v.tune(1200.0f); // retunes keys only
    auto keyboard = v.createKeyboardState();
    CHECK_FALSE(keyboard->controller(64, 1.0f, 0.9f, cc.data()));
    CHECK_FALSE(keyboard->controller(65, 1.0f, 0.0f, cc.data()));
    REQUIRE(keyboard->controller(64, 1.0f, 0.0f, cc.data()));
    v.noteStarting(*keyboard);
    v.velocity(0.1f);
    v.keyDown(false);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    CHECK(intent == YSE::SS_PLAYING);
    CHECK(v.activeLayers() == 1);
    CHECK(lastSample(v) == doctest::Approx(0.5f)); // full level
    intent = YSE::SS_WANTSTOSTOP; // all notes off: it rings on, without a damper
    v.process(intent);
    CHECK(v.activeLayers() == 1);
    CHECK(lastSample(v) == doctest::Approx(0.5f));
    const int block = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    CHECK(2 + blocksToStop(v, intent) == (1000 + block - 1) / block);

    // The next key is an ordinary note again.
    keyboard->noteOn(60, 1.0f, cc.data(), {});
    v.noteStarting(*keyboard);
    startHeld(v, 0);
    CHECK(v.activeLayers() == 0);
  }

  TEST_CASE("samplerVoice: controllers do not allocate on the audio thread") {
    auto inst = fromText("<region> xfout_locc1=0 xfout_hicc1=127 volume_oncc7=6 tune_oncc2=50\n"
                         "<region> xfin_hicc1=127 pan_oncc10=100 amplitude_oncc11=100\n"
                         "<region> hikey=-1 on_locc64=64\n<region> trigger=release locc1=10\n",
                         {0.5f, 0.5f, 0.5f, 0.5f}, 4000);
    DSP::sfzControllerValues cc{};
    samplerVoice v(2);
    v.setInstrument(inst);
    v.controllers(cc.data());
    auto keyboard = v.createKeyboardState();
    {
      TestHelpers::ProbeScope probe;
      for (int i = 0; i < 4; ++i) {
        keyboard->noteOn(60 + i, 1.0f, cc.data(), {});
        v.noteStarting(*keyboard);
        SOUND_STATUS intent = startHeld(v, 1);
        for (int n : {1, 2, 7, 10, 11, 64}) {
          cc[static_cast<size_t>(n)] = i % 2 == 0 ? 1.0f : 0.0f;
          keyboard->controller(n, cc[static_cast<size_t>(n)], 0.5f, cc.data());
          v.process(intent);
        }
        v.noteStarting(*keyboard);
        intent = YSE::SS_WANTSTOSTOP;
        v.process(intent);
        startHeld(v, 1);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  TEST_CASE("samplerVoice: choke group silences off_by voices (fast + normal)") {
    auto buildKit = [](int openOffMode) {
      auto inst = std::make_shared<samplerInstrument>();
      int closed = addConst(*inst, 0.5f, 4000);
      int open = addConst(*inst, 0.5f, static_cast<long>(YSE::SAMPLERATE)); // long one-shot
      DSP::sfzRegion rc = baseRegion(closed, 42); // closed hat, group 1
      rc.lokey = rc.hikey = 42;
      rc.chokeGroup = 1;
      rc.offBy = 2;
      DSP::sfzRegion ro = baseRegion(open, 46); // open hat, group 2, choked by 1
      ro.lokey = ro.hikey = 46;
      ro.chokeGroup = 2;
      ro.offBy = 1;
      ro.offMode = openOffMode;
      ro.loopMode = DSP::SFZ_ONE_SHOT; // rings until choked
      inst->model.regions.push_back(rc);
      inst->model.regions.push_back(ro);
      inst->model.valid = true;
      return inst;
    };

    for (int mode : {DSP::SFZ_OFF_FAST, DSP::SFZ_OFF_NORMAL}) {
      auto inst = buildKit(mode);
      samplerVoice proto;
      proto.setInstrument(inst);
      std::unique_ptr<dspVoice> openV(proto.clone());
      std::unique_ptr<dspVoice> closedV(proto.clone());
      auto* vOpen = static_cast<samplerVoice*>(openV.get());
      auto* vClosed = static_cast<samplerVoice*>(closedV.get());

      // Open hat starts and rings.
      vOpen->frequency(46.0f);
      vOpen->velocity(1.0f);
      SOUND_STATUS iOpen = YSE::SS_WANTSTOPLAY;
      vOpen->process(iOpen);
      for (int i = 0; i < 10; ++i)
        vOpen->process(iOpen);
      REQUIRE(iOpen == YSE::SS_PLAYING);
      REQUIRE(TestHelpers::measureRms(vOpen->samples[0]) > 0.1f);

      // Closed hat fires group 1 → chokes the open hat (off_by = 1).
      vClosed->frequency(42.0f);
      vClosed->velocity(1.0f);
      SOUND_STATUS iClosed = YSE::SS_WANTSTOPLAY;
      vClosed->process(iClosed);

      // The open hat must die: fast within a few blocks, normal after its release.
      int blocks = 0;
      const int kMax = 5000;
      while (iOpen != YSE::SS_STOPPED && blocks < kMax) {
        vOpen->process(iOpen);
        ++blocks;
      }
      CHECK(iOpen == YSE::SS_STOPPED);
      if (mode == DSP::SFZ_OFF_FAST) CHECK(blocks < 8); // ~5 ms declick
    }
  }

  TEST_CASE("samplerVoice: a note chokes other notes of its group, not itself (#1486)") {
    for (int mode : {DSP::SFZ_OFF_FAST, DSP::SFZ_OFF_NORMAL}) {
      CAPTURE(mode);
      auto inst = std::make_shared<samplerInstrument>();
      const int s = addConst(*inst, 0.25f, 200000);
      // Two layers that choke each other's group, and the second its own too.
      DSP::sfzRegion r = baseRegion(s);
      r.offMode = mode;
      r.chokeGroup = 1;
      r.offBy = 2;
      inst->model.regions.push_back(r);
      r.chokeGroup = r.offBy = 2;
      inst->model.regions.push_back(r);
      inst->model.valid = true;

      samplerVoice first;
      first.setInstrument(inst);
      std::unique_ptr<dspVoice> clone(first.clone()); // shares its choke groups
      auto& second = static_cast<samplerVoice&>(*clone);
      SOUND_STATUS iFirst = startHeld(first, 10);
      CHECK(iFirst == YSE::SS_PLAYING);
      CHECK(first.activeLayers() == 2);
      CHECK(lastSample(first) == doctest::Approx(0.5f));

      // The next note chokes it, and sounds on itself.
      SOUND_STATUS iSecond = startHeld(second, 10);
      for (int i = 0; i < 10; ++i)
        first.process(iFirst);
      CHECK(iFirst == YSE::SS_STOPPED);
      CHECK(iSecond == YSE::SS_PLAYING);
      CHECK(lastSample(second) == doctest::Approx(0.5f));
    }
  }

  TEST_CASE("samplerVoice: a note counts with the player that starts it (#1489)") {
    // A round-robin pair on key 60, and a pedal noise pair on controller 64.
    auto inst = std::make_shared<samplerInstrument>();
    const int s = addConst(*inst, 0.5f, 200000);
    for (int i = 0; i < 4; ++i) {
      DSP::sfzRegion r = baseRegion(s);
      r.seqLength = 2;
      r.seqPosition = i % 2 + 1;
      if (i > 1) {
        r.lokey = r.hikey = -1;
        r.ccTriggers.push_back({64, 64, 127});
      }
      inst->model.regions.push_back(r);
    }
    inst->model.valid = true;
    samplerVoice v;
    v.setInstrument(inst);
    auto one = v.createKeyboardState();
    auto two = v.createKeyboardState();
    DSP::sfzControllerValues controllers{};

    auto key = [&](YSE::SYNTH::keyboardState& player) {
      REQUIRE(player.noteOn(60, 1.0f, controllers.data(), {}));
      v.noteStarting(player);
      startHeld(v, 1);
      return v.layerRegion(0);
    };
    auto pedal = [&](YSE::SYNTH::keyboardState& player) {
      controllers[64] = 1.0f;
      REQUIRE(player.controller(64, 1.0f, 0.0f, controllers.data()));
      v.noteStarting(player);
      startHeld(v, 1);
      controllers[64] = 0.0f;
      return v.layerRegion(0);
    };
    startHeld(v, 1); // no player: counted apart from both
    CHECK(v.layerRegion(0) == 0);
    CHECK(key(*one) == 0);
    CHECK(key(*two) == 0);
    CHECK(key(*one) == 1);
    CHECK(key(*two) == 1);
    CHECK(pedal(*one) == 2);
    CHECK(pedal(*two) == 2);
    CHECK(pedal(*one) == 3);
  }

  // ─── sample-rate change survival (issue #637) ────────────────────────────

  TEST_CASE("samplerVoice: playback speed re-derives from the live rate (issue #637)") {
    // sampleRateAdjustment (fileRate / deviceRate) was baked at load time, so
    // an instrument surviving a close()/init() cycle played every sample at
    // the wrong pitch. With fileRate recorded, armLayer() now derives the
    // speed from the live SAMPLERATE at every note-on.
    const UInt buildRate = 48000;
    TestHelpers::ScopedSampleRate atBuild(buildRate);

    auto inst = std::make_shared<samplerInstrument>();
    // A linear ramp: cubic interpolation reproduces it exactly, so the output
    // step size *is* the playback speed.
    int idx = addSample(*inst, 4000, [](long i) { return static_cast<float>(i) * 0.001f; });
    inst->samples[static_cast<size_t>(idx)].fileRate = static_cast<float>(buildRate);
    inst->model.regions.push_back(baseRegion(idx, 60));
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    v.frequency(60.0f); // at the keycenter: no pitch ratio
    v.velocity(1.0f);

    // Session 1 (the rate the file was "loaded" at): speed 1.
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    float* out = v.samples[0].getPtr();
    CHECK(out[2] - out[1] == doctest::Approx(0.001f).epsilon(1e-3f));

    // "Reopen" at half the rate: the same note must read the file at speed 2
    // to keep its pitch — one output sample now covers two source samples.
    TestHelpers::ScopedSampleRate atRun(buildRate / 2);
    intent = YSE::SS_WANTSTORESTART; // re-arm the note in the new session
    v.process(intent);
    out = v.samples[0].getPtr();
    CHECK(out[2] - out[1] == doctest::Approx(0.002f).epsilon(1e-3f));
  }

  TEST_CASE("samplerVoice: fast-choke declick follows the live rate (issue #637)") {
    // chokeFadeSamps was set in the constructor (and copied by clone()), so
    // voices surviving a close()/init() cycle faded over the old session's
    // clock. startNote() now re-derives it per note.
    TestHelpers::ScopedSampleRate atBuild(44100);

    auto inst = std::make_shared<samplerInstrument>();
    int closed = addConst(*inst, 0.5f, 4000);
    int open = addConst(*inst, 0.5f, 200000); // long one-shot
    DSP::sfzRegion rc = baseRegion(closed, 42); // closed hat, group 1
    rc.lokey = rc.hikey = 42;
    rc.chokeGroup = 1;
    rc.offBy = 2;
    DSP::sfzRegion ro = baseRegion(open, 46); // open hat, choked fast by group 1
    ro.lokey = ro.hikey = 46;
    ro.chokeGroup = 2;
    ro.offBy = 1;
    ro.offMode = DSP::SFZ_OFF_FAST;
    ro.loopMode = DSP::SFZ_ONE_SHOT;
    inst->model.regions.push_back(rc);
    inst->model.regions.push_back(ro);
    inst->model.valid = true;

    samplerVoice proto; // constructed at 44100 — stale chokeFadeSamps pre-fix
    proto.setInstrument(inst);
    std::unique_ptr<dspVoice> openV(proto.clone()); // cloned at 44100 too
    std::unique_ptr<dspVoice> closedV(proto.clone());
    auto* vOpen = static_cast<samplerVoice*>(openV.get());
    auto* vClosed = static_cast<samplerVoice*>(closedV.get());

    // "Reopen" at 96 kHz and play the pair there.
    TestHelpers::ScopedSampleRate atRun(96000);
    vOpen->frequency(46.0f);
    vOpen->velocity(1.0f);
    SOUND_STATUS iOpen = YSE::SS_WANTSTOPLAY;
    vOpen->process(iOpen);
    for (int i = 0; i < 4; ++i)
      vOpen->process(iOpen);
    REQUIRE(iOpen == YSE::SS_PLAYING);

    vClosed->frequency(42.0f);
    vClosed->velocity(1.0f);
    SOUND_STATUS iClosed = YSE::SS_WANTSTOPLAY;
    vClosed->process(iClosed); // fires group 1 -> fast-chokes the open hat

    int blocks = 0;
    while (iOpen != YSE::SS_STOPPED && blocks < 100) {
      vOpen->process(iOpen);
      ++blocks;
    }
    CHECK(iOpen == YSE::SS_STOPPED);
    // 5 ms of the *new* session's clock: ceil(0.005 * 96000 / 128) = 4 blocks.
    // The stale 44100-derived window (221 samples) would finish in 2.
    CHECK(blocks == 4);
  }

  // ─── multi-layer end-of-life ─────────────────────────────────────────────

  TEST_CASE("samplerVoice: voice ends only when the longest layer release finishes") {
    auto inst = std::make_shared<samplerInstrument>();
    int a = addConst(*inst, 0.5f, 8000);
    int b = addConst(*inst, 0.5f, 8000);
    DSP::sfzRegion rShort = baseRegion(a, 60);
    rShort.egRelease = 0.005f; // very short tail
    DSP::sfzRegion rLong = baseRegion(b, 60);
    rLong.egRelease = 0.20f; // long tail
    inst->model.regions.push_back(rShort);
    inst->model.regions.push_back(rLong);
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    v.frequency(60.0f);
    v.velocity(1.0f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 4; ++i)
      v.process(intent);
    REQUIRE(v.activeLayers() == 2);

    // Release: the short layer finishes early but the voice keeps sounding until
    // the long layer's 200 ms release completes.
    intent = YSE::SS_WANTSTOSTOP;
    int shortGoneAt = -1, stoppedAt = -1;
    for (int b2 = 0; b2 < 4000 && intent != YSE::SS_STOPPED; ++b2) {
      v.process(intent);
      if (shortGoneAt < 0 && v.activeLayers() == 1) shortGoneAt = b2;
      if (intent == YSE::SS_STOPPED) stoppedAt = b2;
    }
    CHECK(intent == YSE::SS_STOPPED);
    CHECK(shortGoneAt >= 0);
    CHECK(stoppedAt > shortGoneAt); // longer layer outlived the shorter one
  }

  // ─── clone shares the immutable instrument ───────────────────────────────

  TEST_CASE("samplerVoice: clone shares the instrument and PCM, keeps own state") {
    auto inst = std::make_shared<samplerInstrument>();
    int idx = addConst(*inst, 0.5f, 2000);
    inst->model.regions.push_back(baseRegion(idx, 60));
    inst->model.valid = true;

    samplerVoice proto;
    proto.setInstrument(inst);
    std::unique_ptr<dspVoice> a(proto.clone());
    std::unique_ptr<dspVoice> b(proto.clone());
    auto* va = static_cast<samplerVoice*>(a.get());
    auto* vb = static_cast<samplerVoice*>(b.get());

    // Same shared instrument and same resident PCM pointer (no duplication).
    CHECK(va->instrument().get() == inst.get());
    CHECK(vb->instrument().get() == inst.get());
    CHECK(va->instrument()->samples[0].channels[0].getPtr() ==
          vb->instrument()->samples[0].channels[0].getPtr());

    // Independent render state: driving one leaves the other silent.
    va->frequency(60.0f);
    va->velocity(1.0f);
    SOUND_STATUS ia = YSE::SS_WANTSTOPLAY;
    for (int i = 0; i < 4; ++i)
      va->process(ia);
    CHECK(vb->samples[0].isSilent());
  }

  // ─── no region matched → clean drop ──────────────────────────────────────

  TEST_CASE("samplerVoice: a note with no matching region drops to STOPPED") {
    auto inst = std::make_shared<samplerInstrument>();
    int idx = addConst(*inst, 0.5f, 1000);
    DSP::sfzRegion r = baseRegion(idx, 60);
    r.lokey = r.hikey = 60; // only key 60
    inst->model.regions.push_back(r);
    inst->model.valid = true;

    samplerVoice v;
    v.setInstrument(inst);
    v.frequency(48.0f); // no region covers key 48
    v.velocity(1.0f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    CHECK(intent == YSE::SS_STOPPED);
    CHECK(v.samples[0].isSilent());
  }

  // ─── 16-voice polyphony: no audio-thread allocation ──────────────────────

  TEST_CASE("samplerVoice: 16-voice polyphony renders without audio-thread alloc") {
    auto inst = std::make_shared<samplerInstrument>();
    int lo = addConst(*inst, 0.5f, 8000);
    int hi = addSine(*inst, 440.0f, 8000);
    DSP::sfzRegion r0 = baseRegion(lo, 60);
    r0.lovel = 1;
    r0.hivel = 100;
    r0.loopMode = DSP::SFZ_LOOP_CONTINUOUS;
    r0.loopStart = 0;
    r0.loopEnd = 7999;
    DSP::sfzRegion r1 = baseRegion(hi, 60); // overlaps → layered voice
    r1.lovel = 1;
    r1.hivel = 127;
    inst->model.regions.push_back(r0);
    inst->model.regions.push_back(r1);
    inst->model.valid = true;

    samplerVoice proto;
    proto.setInstrument(inst);
    std::vector<std::unique_ptr<dspVoice>> voices;
    for (int i = 0; i < 16; ++i)
      voices.emplace_back(proto.clone());

    auto drive = [&](bool underProbe) {
      for (int i = 0; i < 16; ++i) {
        auto* v = static_cast<samplerVoice*>(voices[i].get());
        v->frequency(static_cast<float>(48 + i));
        v->velocity(0.8f);
        SOUND_STATUS in = YSE::SS_WANTSTOPLAY;
        v->process(in);
        for (int b = 0; b < 6; ++b)
          v->process(in);
        in = YSE::SS_WANTSTOSTOP;
        for (int b = 0; b < 200 && in != YSE::SS_STOPPED; ++b)
          v->process(in);
        (void)underProbe;
      }
    };

    drive(false); // warm every path (attack / loop / release / retrigger)

    {
      TestHelpers::ProbeScope probe;
      drive(true);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
  }

  // ─── real file load through the resident preload path ────────────────────

  TEST_CASE("samplerVoice: loads a real .sfz and renders its PCM (resident preload)") {
    // The regions of sfz_dedup.sfz, which name one file twice (de-duped by #173),
    // on frame numbers: the sample of that fixture is silent (#1494).
    const std::filesystem::path dir = TestHelpers::tempRoot() / "yse_sampler_voice_1494";
    std::filesystem::create_directories(dir);
    writeFrameNumbers((dir / "a.wav").string(), 1, static_cast<int>(YSE::SAMPLERATE));
    std::ofstream(dir / "a.sfz") << "<group> loop_mode=loop_continuous\n"
                                    "<region> sample=a.wav key=c4\n"
                                    "<region> sample=a.wav lokey=c5 hikey=c6 pitch_keycenter=c5\n";
    samplerVoice v;
    const bool ok = v.loadSFZ((dir / "a.sfz").string());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec); // best effort
    REQUIRE(ok);
    REQUIRE(v.instrument()->valid());
    // One de-duplicated, resident sample with actual PCM frames.
    REQUIRE(v.instrument()->samples.size() == 1);
    CHECK(v.instrument()->samples[0].loaded);
    CHECK(v.instrument()->samples[0].frames == 1000);

    // Each region plays the decoded frames, one per output sample.
    const int block = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    for (float key : {60.0f, 72.0f}) {
      CAPTURE(key);
      v.frequency(key);
      v.velocity(1.0f);
      SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
      float off = 0.0f;
      for (int b = 0; b < 5; ++b) {
        v.process(intent);
        CHECK(intent == YSE::SS_PLAYING);
        CHECK(v.activeLayers() == 1);
        for (int i = 0; i < block; ++i) {
          const float expected = static_cast<float>(frameAt(b * block + i, 0, 999)) * 0.001f;
          off = std::max(off, std::fabs(v.samples[0].getPtr()[i] - expected));
        }
      }
      CHECK(off < 1e-4f);
      releaseToStop(v);
    }
  }

  // ─── loops marked in the sample files (issue #1522) ──────────────────────

  TEST_CASE("samplerVoice: a region without loop opcodes takes the file's loop (#1522)") {
    const std::filesystem::path dir = TestHelpers::tempRoot() / "yse_sampler_voice_1522";
    std::filesystem::create_directories(dir);
    const std::string wav = (dir / "a.wav").string();
    const std::string sfz = (dir / "a.sfz").string();
    struct {
      const char* opcodes;
      bool marked; // frames 300..499
      int start, end;
    } const cases[] = {
        {"", true, 300, 499},
        {"loop_mode=loop_continuous", true, 300, 499},
        {"loop_mode=loop_sustain", true, 300, 499},
        {"loop_start=400", true, 400, 499},
        {"loop_end=450", true, 300, 450},
        {"loop_start=100 loop_end=199", true, 100, 199},
        {"loop_mode=no_loop", true, -1, 999},
        {"loop_mode=one_shot", true, -1, 999},
        {"loop_start=600", true, -1, 999}, // after the marked end
        {"end=449", true, 300, 449},
        {"end=200", true, -1, 200},
        {"", false, -1, 999},
        {"loop_start=100 loop_end=199", false, -1, 999}, // points, but no loop
        {"loop_mode=loop_continuous", false, 0, 999},
    };
    const int rate = static_cast<int>(YSE::SAMPLERATE);
    const int block = static_cast<int>(YSE::STANDARD_BUFFERSIZE);
    for (int channels : {1, 2}) {
      // The note moves on by up / down frames per sample.
      for (const auto& [up, down] : {std::pair(1, 1), std::pair(1, 2), std::pair(2, 1)}) {
        for (const auto& c : cases) {
          CAPTURE(channels);
          CAPTURE(up);
          CAPTURE(down);
          CAPTURE(std::string(c.opcodes));
          CAPTURE(c.marked);
          writeFrameNumbers(wav, channels, rate * up / down);
          if (c.marked) REQUIRE(TestHelpers::markWavLoop(wav, 300, 499));
          std::ofstream(sfz) << "<region> sample=a.wav amp_veltrack=0 " << c.opcodes << "\n";
          for (int outputs : {1, 2}) {
            CAPTURE(outputs);
            samplerVoice v(outputs);
            REQUIRE(v.loadSFZ(sfz));
            v.frequency(60.0f);
            v.velocity(1.0f);
            SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
            float off = 0.0f;
            for (int b = 0; b < 3000 / block; ++b) {
              v.process(intent);
              for (int i = 0; i < block; ++i) {
                const int at = (b * block + i) * up;
                if (at % down != 0) continue; // between two frames
                const int frame = frameAt(at / down, c.start, c.end);
                const float left = frame < 0 ? 0.0f : static_cast<float>(frame) * 0.001f;
                const float right = channels > 1 ? -0.5f * left : left;
                const auto s = static_cast<UInt>(i);
                if (outputs == 1) {
                  off = std::max(off, std::fabs(v.samples[0].getPtr()[s] - 0.5f * (left + right)));
                } else {
                  off = std::max({off, std::fabs(v.samples[0].getPtr()[s] - left),
                                  std::fabs(v.samples[1].getPtr()[s] - right)});
                }
              }
            }
            CHECK(off < 1e-4f);
          }
        }
      }
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec); // best effort
  }

  TEST_CASE("samplerVoice: samplerConfig plays a marked loop past its length cap (#1522)") {
    const std::string wav = (TestHelpers::tempRoot() / "yse_sampler_config_1522.wav").string();
    for (bool marked : {false, true}) {
      CAPTURE(marked);
      writeFrameNumbers(wav, 1, static_cast<int>(YSE::SAMPLERATE));
      if (marked) REQUIRE(TestHelpers::markWavLoop(wav, 300, 499));
      samplerConfig cfg;
      cfg.file(wav.c_str()).envelope(0.0f, 0.01f, 400.0f / static_cast<float>(YSE::SAMPLERATE));
      samplerVoice v;
      REQUIRE(v.configure(cfg));
      const SOUND_STATUS intent = startHeld(v, 40);
      CHECK(intent == YSE::SS_PLAYING);
      const int at = 41 * static_cast<int>(YSE::STANDARD_BUFFERSIZE) - 1;
      const float expected = marked ? static_cast<float>(frameAt(at, 300, 499)) * 0.001f : 0.0f;
      CHECK(lastSample(v) == doctest::Approx(expected).epsilon(1e-3));
      releaseToStop(v); // the release of the envelope ends the loop
      CHECK(v.activeLayers() == 0);
    }
    std::error_code ec;
    std::filesystem::remove(wav, ec); // best effort
  }

  // ─── samplerConfig facade ────────────────────────────────────────────────

  TEST_CASE("samplerVoice: samplerConfig builds a one-region instrument from a file") {
    std::string wav = fixturesDir() + "/test_mono_44100.wav";
    samplerConfig cfg;
    cfg.name("test").file(wav.c_str()).root(60).range(48, 72).envelope(0.0f, 0.1f, 5.0f);

    samplerVoice v;
    REQUIRE(v.configure(cfg));
    REQUIRE(v.instrument()->valid());
    REQUIRE(v.instrument()->model.regions.size() == 1);
    CHECK(v.instrument()->model.regions[0].pitchKeycenter == 60);
    CHECK(v.instrument()->model.regions[0].lokey == 48);
    CHECK(v.instrument()->model.regions[0].hikey == 72);

    v.frequency(60.0f);
    v.velocity(1.0f);
    SOUND_STATUS intent = YSE::SS_WANTSTOPLAY;
    v.process(intent);
    for (int i = 0; i < 4; ++i)
      v.process(intent);
    CHECK(v.activeLayers() == 1);
  }

  TEST_CASE("samplerVoice: the resident channel copy keeps the loaded file's rate") {
    // The real reachable copy site for issue #816. samplerInstrument::load()
    // decodes into a local DSP::fileBuffer and then pushes it into
    // residentSample::channels, which copy-constructs it (and copy-constructs
    // it again if a second channel makes the vector grow). Before the fix the
    // stored copy carried an indeterminate sampleRateAdjustment and cursor, so
    // the buffer the engine keeps did not describe the audio inside it.
    //
    // The fixture is 44.1 kHz against the 48 kHz default engine rate, so the
    // expected ratio is a real, non-default value rather than 1.0.
    std::string wav = fixturesDir() + "/test_mono_44100.wav";
    samplerConfig cfg;
    cfg.name("test").file(wav.c_str()).root(60).range(48, 72);

    samplerVoice v;
    REQUIRE(v.configure(cfg));
    REQUIRE(v.instrument()->samples.size() == 1);

    residentSample& rs = v.instrument()->samples[0];
    REQUIRE(rs.loaded);
    REQUIRE(rs.channels.size() >= 1u);
    REQUIRE(rs.fileRate == doctest::Approx(44100.0f));
    REQUIRE(rs.sampleRateAdjustment ==
            doctest::Approx(44100.0f / static_cast<float>(YSE::SAMPLERATE)));

    DSP::fileBuffer& stored = rs.channels[0];
    CHECK(stored.getSampleRateAdjustment() == doctest::Approx(rs.sampleRateAdjustment));
    CHECK(stored.getFileSampleRate() == doctest::Approx(rs.fileRate));
    CHECK(stored.cursor == stored.getPtr());
    CHECK(stored.getLength() == static_cast<unsigned>(rs.frames));
  }

} // TEST_SUITE("dsp")
