// C-API tests for the dynamics processors of the MSP port (issue #1302):
// yse_c/yse_dsp_dynamics.h (lookaheadLimiter, multibandCompressor, gainFader,
// normalize), on the shared YseDspProcessor handle of #1173.
//
// The DSP itself is covered by each class's own suite (test_lookahead_limiter
// .cpp, ...). What these cases pin is the bridge:
//
//   * Ownership — every constructor pairs with yse_dsp_processor_destroy, and
//     destroy frees the size that was allocated.
//   * The class check — a handle of another class (another dynamics class,
//     or a filter) is treated like NULL, and the real class is untouched.
//   * NULL handles and NULL arrays — 0 / no-op, and nothing is written;
//     planar channels with a NULL entry or past the count read as silence
//     and are not written.
//   * Round-trips — every setter / getter pair, the handle-free statics, and
//     enum setters given a value out of range.
//   * Parity — every process entry point produces exactly what the engine
//     class produces when driven directly in 128-sample blocks, for a length
//     that is not a multiple of 128, every channel included.
//   * Gain reduction over a whole call — the deepest of every block, also
//     when it was not in the last one.
//   * Real-time safety — every call but a constructor allocates nothing.
//
// No engine session is needed: the classes are plain objects that read the
// global SAMPLERATE, which the C and C++ sides here share. Every case pins it
// to 48 kHz: the release and ramp times assume it.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"

#include "yse_c/yse_dsp_dynamics.h"
#include "yse_c/yse_dsp_filters.h"
#include "yse_c/yse_dsp_processor.h"

#include "dsp/buffer.hpp"
#include "dsp/dynamics/gainFader.hpp"
#include "dsp/dynamics/lookaheadLimiter.hpp"
#include "dsp/dynamics/multibandCompressor.hpp"
#include "dsp/modules/normalize.hpp"
#include "headers/constants.hpp"

namespace {
  namespace DSP = YSE::DSP;
  constexpr unsigned BLOCK = YSE::STANDARD_BUFFERSIZE;
  // Not a multiple of the block size: the last block is short.
  constexpr unsigned LENGTH = 6 * BLOCK + 37;
  const float NaN = std::numeric_limits<float>::quiet_NaN();

  std::vector<float> Signal(unsigned length, float scale = 1.f, float offset = 0.f,
                            unsigned seed = 12345u) {
    std::vector<float> v(length);
    unsigned state = seed;
    for (unsigned i = 0; i < length; ++i) {
      state = state * 1103515245u + 12345u;
      const float noise = static_cast<float>((state >> 9) & 0xFFFF) / 32768.f - 1.f;
      v[i] = offset + scale * (0.5f * std::sin(0.05f * static_cast<float>(i)) + 0.5f * noise);
    }
    return v;
  }

  // Loud in the second block, quiet everywhere else: the deepest gain
  // reduction of the call is not in its last block.
  std::vector<float> Burst(unsigned length, unsigned seed = 999u) {
    std::vector<float> v = Signal(length, 0.05f, 0.f, seed);
    for (unsigned i = BLOCK; i < 2 * BLOCK; ++i)
      v[i] *= 60.f;
    return v;
  }

  std::vector<float> Ramp(unsigned length, float from, float to) {
    std::vector<float> v(length);
    for (unsigned i = 0; i < length; ++i)
      v[i] = from + (to - from) * static_cast<float>(i) / static_cast<float>(length);
    return v;
  }

  template <typename F> void Blocks(unsigned length, F&& body) {
    for (unsigned offset = 0; offset < length; offset += BLOCK)
      body(offset, std::min(BLOCK, length - offset));
  }

  DSP::buffer& Stage(DSP::buffer& b, const std::vector<float>& src, unsigned offset, unsigned n) {
    b.resize(n);
    std::memcpy(b.getPtr(), src.data() + offset, sizeof(float) * n);
    return b;
  }

  DSP::buffer& Silence(DSP::buffer& b, unsigned n) {
    b.resize(n);
    std::memset(b.getPtr(), 0, sizeof(float) * n);
    return b;
  }

  void Put(DSP::buffer& b, std::vector<float>& dst, unsigned offset, unsigned n) {
    REQUIRE(b.getLength() == n);
    std::memcpy(dst.data() + offset, b.getPtr(), sizeof(float) * n);
  }

  bool Same(float a, float b) {
    std::uint32_t x = 0, y = 0;
    std::memcpy(&x, &a, sizeof x);
    std::memcpy(&y, &b, sizeof y);
    return x == y;
  }

  void CheckSame(const std::vector<float>& a, const std::vector<float>& b) {
    REQUIRE(a.size() == b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
      if (!Same(a[i], b[i])) {
        INFO("sample " << i << ": " << a[i] << " vs " << b[i]);
        CHECK(Same(a[i], b[i]));
        return;
      }
    }
  }

  bool Moves(const std::vector<float>& v) {
    return std::any_of(v.begin(), v.end(), [&](float x) { return !Same(x, v[0]); });
  }

  bool AllEqual(const std::vector<float>& v, float value) {
    return std::all_of(v.begin(), v.end(), [&](float x) { return Same(x, value); });
  }

  using Ctor = std::function<YseDspProcessor*()>;
  struct Named {
    const char* name;
    Ctor make;
  };

  std::vector<Named> AllCtors() {
    return {
        {"limiter", [] { return yse_dsp_limiter_create(2, 256); }},
        {"multiband_compressor", [] { return yse_dsp_multiband_compressor_create(3, 2); }},
        {"gain_fader", [] { return yse_dsp_gain_fader_create(); }},
        {"normalize", [] { return yse_dsp_normalize_create(); }},
    };
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("c api dynamics: every constructor pairs with destroy and frees what it "
            "allocated") {
    TestHelpers::ScopedSampleRate rate(48000);
    for (const Named& c : AllCtors()) {
      INFO("constructor: " << std::string(c.name));
      TestHelpers::AllocWatch watch;
      YseDspProcessor* p = c.make();
      REQUIRE(p != nullptr);
      const std::size_t allocated = watch.newSize();
      yse_dsp_processor_destroy(p);
      if (allocated == 0) {
        MESSAGE("alloc probe watch inactive (sanitizer owns new/delete): size check skipped");
        continue;
      }
      if (watch.sawSizedDelete()) CHECK(watch.deleteSize() == allocated);
    }
  }

  TEST_CASE("c api dynamics: a handle of another class is refused like NULL") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspProcessor* lim = yse_dsp_limiter_create(2, 256);
    yse_dsp_limiter_set_threshold(lim, -6.f);
    YseDspProcessor* mb = yse_dsp_multiband_compressor_create(3, 2);
    yse_dsp_multiband_compressor_set_output(mb, -3.f);
    YseDspProcessor* gf = yse_dsp_gain_fader_create();
    yse_dsp_gain_fader_set_position(gf, 100.f);
    YseDspProcessor* nm = yse_dsp_normalize_create();
    yse_dsp_normalize_set_amplitude(nm, 0.5f);
    YseDspProcessor* lp = yse_dsp_lores_create();
    REQUIRE(lim != nullptr);
    REQUIRE(mb != nullptr);
    REQUIRE(gf != nullptr);
    REQUIRE(nm != nullptr);
    REQUIRE(lp != nullptr);

    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f), out2(LENGTH, 7.f);
    const float* ins[2] = {in.data(), in.data()};
    float* outs[2] = {out.data(), out2.data()};
    float frameIn[2] = {0.5f, 0.5f};
    float frameOut[2] = {7.f, 7.f};

    for (YseDspProcessor* wrong : {mb, lp}) {
      yse_dsp_limiter_set_threshold(wrong, -1.f);
      yse_dsp_limiter_set_lookahead(wrong, 10);
      yse_dsp_limiter_set_mode(wrong, YSE_DSP_LIMITER_LINEAR);
      yse_dsp_limiter_clear(wrong);
      CHECK(yse_dsp_limiter_get_channels(wrong) == 0);
      CHECK(yse_dsp_limiter_get_threshold(wrong) == 0.f);
      CHECK(yse_dsp_limiter_get_gain_reduction(wrong) == 0.f);
      CHECK(yse_dsp_limiter_get_mode(wrong) == YSE_DSP_LIMITER_LINEAR);
      CHECK(yse_dsp_limiter_process_sample(wrong, 1.f) == 0.f);
      CHECK(yse_dsp_limiter_process_frame(wrong, frameIn, frameOut) == 0);
      CHECK(yse_dsp_limiter_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_limiter_process_channels(wrong, ins, outs, 2, LENGTH) == 0);
    }
    for (YseDspProcessor* wrong : {lim, lp}) {
      yse_dsp_multiband_compressor_set_output(wrong, 6.f);
      yse_dsp_multiband_compressor_set_threshold(wrong, 0, -40.f);
      yse_dsp_multiband_compressor_set_detector(wrong, YSE_COMPRESSOR_DETECT_RMS);
      CHECK(yse_dsp_multiband_compressor_get_bands(wrong) == 0);
      CHECK(yse_dsp_multiband_compressor_get_output(wrong) == 0.f);
      CHECK(yse_dsp_multiband_compressor_get_ratio(wrong, 0) == 0.f);
      CHECK(yse_dsp_multiband_compressor_get_gain_reduction(wrong, 0) == 0.f);
      CHECK(yse_dsp_multiband_compressor_get_detector(wrong) == YSE_COMPRESSOR_DETECT_PEAK);
      CHECK(yse_dsp_multiband_compressor_get_band(wrong, 0, 0, out.data(), LENGTH) == 0);
      CHECK(yse_dsp_multiband_compressor_process(wrong, ins, outs, 2, LENGTH) == 0);
    }
    for (YseDspProcessor* wrong : {nm, lp}) {
      yse_dsp_gain_fader_set_position(wrong, 5.f);
      yse_dsp_gain_fader_set_time(wrong, 1.f);
      CHECK(yse_dsp_gain_fader_get_position(wrong) == 0);
      CHECK(yse_dsp_gain_fader_get_gain(wrong) == 0.f);
      CHECK(yse_dsp_gain_fader_process(wrong, in.data(), out.data(), LENGTH) == 0);
    }
    for (YseDspProcessor* wrong : {gf, lp}) {
      yse_dsp_normalize_set_amplitude(wrong, 2.f);
      yse_dsp_normalize_reset(wrong);
      CHECK(yse_dsp_normalize_get_amplitude(wrong) == 0.f);
      CHECK(yse_dsp_normalize_process_sample(wrong, 1.f) == 0.f);
      CHECK(yse_dsp_normalize_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_normalize_process_signal(wrong, in.data(), in.data(), out.data(), LENGTH) == 0);
    }
    CHECK(AllEqual(out, 7.f));
    CHECK(AllEqual(out2, 7.f));
    CHECK(frameOut[0] == 7.f);

    CHECK(yse_dsp_limiter_get_threshold(lim) == -6.f);
    CHECK(yse_dsp_multiband_compressor_get_output(mb) == -3.f);
    CHECK(yse_dsp_gain_fader_get_position(gf) == 100);
    CHECK(yse_dsp_normalize_get_amplitude(nm) == 0.5f);
    for (YseDspProcessor* p : {lim, mb, gf, nm, lp})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api dynamics: NULL handles and NULL arrays are no-ops that write nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f);
    const float* x = in.data();
    float* y = out.data();
    const float* ins[2] = {x, x};
    float* outs[2] = {y, y};
    float frame[2] = {0.f, 0.f};

    CHECK(yse_dsp_limiter_process(nullptr, x, y, LENGTH) == 0);
    CHECK(yse_dsp_limiter_process_channels(nullptr, ins, outs, 2, LENGTH) == 0);
    CHECK(yse_dsp_limiter_get_gain(nullptr) == 0.f);
    CHECK(yse_dsp_multiband_compressor_process(nullptr, ins, outs, 2, LENGTH) == 0);
    CHECK(yse_dsp_multiband_compressor_get_band(nullptr, 0, 0, nullptr, 0) == 0);
    CHECK(yse_dsp_gain_fader_process(nullptr, x, y, LENGTH) == 0);
    CHECK(yse_dsp_gain_fader_get_value(nullptr) == 0.f);
    CHECK(yse_dsp_normalize_process(nullptr, x, y, LENGTH) == 0);
    CHECK(yse_dsp_normalize_get_peak(nullptr) == 0.f);
    CHECK(AllEqual(out, 7.f));

    YseDspProcessor* lim = yse_dsp_limiter_create(2, 256);
    YseDspProcessor* mb = yse_dsp_multiband_compressor_create(3, 2);
    YseDspProcessor* gf = yse_dsp_gain_fader_create();
    YseDspProcessor* nm = yse_dsp_normalize_create();

    CHECK(yse_dsp_limiter_process(lim, nullptr, y, LENGTH) == 0);
    CHECK(yse_dsp_limiter_process(lim, x, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_limiter_process_channels(lim, nullptr, outs, 2, LENGTH) == 0);
    CHECK(yse_dsp_limiter_process_channels(lim, ins, nullptr, 2, LENGTH) == 0);
    CHECK(yse_dsp_limiter_process_frame(lim, nullptr, frame) == 0);
    CHECK(yse_dsp_limiter_process_frame(lim, frame, nullptr) == 0);
    CHECK(yse_dsp_multiband_compressor_process(mb, nullptr, outs, 2, LENGTH) == 0);
    CHECK(yse_dsp_multiband_compressor_process(mb, ins, nullptr, 2, LENGTH) == 0);
    CHECK(yse_dsp_gain_fader_process(gf, nullptr, y, LENGTH) == 0);
    CHECK(yse_dsp_gain_fader_process(gf, x, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_normalize_process_signal(nm, x, nullptr, y, LENGTH) == 0);
    CHECK(yse_dsp_normalize_process_signal(nm, nullptr, x, y, LENGTH) == 0);
    CHECK(AllEqual(out, 7.f));

    // A band or channel out of range has no samples; NULL and 0 return the
    // size.
    CHECK(yse_dsp_multiband_compressor_process(mb, ins, outs, 2, 50) == 50);
    CHECK(yse_dsp_multiband_compressor_get_band(mb, 0, 0, nullptr, 0) == 50);
    CHECK(yse_dsp_multiband_compressor_get_band(mb, 3, 0, nullptr, 0) == 0);
    CHECK(yse_dsp_multiband_compressor_get_band(mb, 0, 2, nullptr, 0) == 0);
    CHECK(yse_dsp_multiband_compressor_get_gain_reduction(mb, 3) == 0.f);

    for (YseDspProcessor* p : {lim, mb, gf, nm})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api dynamics: setters and getters round-trip") {
    TestHelpers::ScopedSampleRate rate(48000);

    SUBCASE("limiter") {
      YseDspProcessor* p = yse_dsp_limiter_create(3, 300);
      CHECK(yse_dsp_limiter_get_channels(p) == 3);
      CHECK(yse_dsp_limiter_get_max_lookahead(p) == 300);
      CHECK(yse_dsp_limiter_get_lookahead(p) == YSE_DSP_LIMITER_DEFAULT_LOOKAHEAD);
      yse_dsp_limiter_set_lookahead(p, 64);
      CHECK(yse_dsp_limiter_get_lookahead(p) == 64);
      CHECK(yse_dsp_limiter_get_latency(p) == 64);
      yse_dsp_limiter_set_lookahead(p, 1000);
      CHECK(yse_dsp_limiter_get_lookahead(p) == 300);
      CHECK(yse_dsp_limiter_get_threshold(p) == 0.f);
      yse_dsp_limiter_set_threshold(p, -3.f);
      CHECK(yse_dsp_limiter_get_threshold(p) == -3.f);
      yse_dsp_limiter_set_threshold(p, NaN);
      CHECK(yse_dsp_limiter_get_threshold(p) == -3.f);
      CHECK(yse_dsp_limiter_get_release(p) == 100.f);
      yse_dsp_limiter_set_release(p, 1e9f);
      CHECK(yse_dsp_limiter_get_release(p) == YSE_DSP_LIMITER_MAX_RELEASE);
      yse_dsp_limiter_set_preamp(p, 4.f);
      yse_dsp_limiter_set_postamp(p, -2.f);
      CHECK(yse_dsp_limiter_get_preamp(p) == 4.f);
      CHECK(yse_dsp_limiter_get_postamp(p) == -2.f);
      CHECK(yse_dsp_limiter_get_mode(p) == YSE_DSP_LIMITER_EXPONENTIAL);
      yse_dsp_limiter_set_mode(p, YSE_DSP_LIMITER_LINEAR);
      CHECK(yse_dsp_limiter_get_mode(p) == YSE_DSP_LIMITER_LINEAR);
      yse_dsp_limiter_set_mode(p, static_cast<YseDspLimiterMode>(2)); // ignored
      CHECK(yse_dsp_limiter_get_mode(p) == YSE_DSP_LIMITER_LINEAR);
      yse_dsp_limiter_set_mode(p, static_cast<YseDspLimiterMode>(-1)); // ignored
      CHECK(yse_dsp_limiter_get_mode(p) == YSE_DSP_LIMITER_LINEAR);
      yse_dsp_limiter_set_dc_block(p, 1);
      CHECK(yse_dsp_limiter_get_dc_block(p) == 1);
      yse_dsp_limiter_set_bypass(p, 1);
      CHECK(yse_dsp_limiter_get_bypass(p) == 1);
      CHECK(yse_dsp_limiter_get_gain(p) == 1.f);
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == 0.f);
      yse_dsp_processor_destroy(p);
      // The constructor's clamps.
      p = yse_dsp_limiter_create(0, 1u << 30);
      CHECK(yse_dsp_limiter_get_channels(p) == 1);
      CHECK(yse_dsp_limiter_get_max_lookahead(p) == YSE_DSP_LIMITER_MAX_LOOKAHEAD);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("multiband compressor") {
      for (unsigned bands = 2; bands <= 5; ++bands)
        for (unsigned i = 0; i < 5; ++i)
          CHECK(yse_dsp_multiband_compressor_default_crossover(bands, i) ==
                DSP::multibandCompressor::DefaultCrossover(bands, i));
      YseDspProcessor* p = yse_dsp_multiband_compressor_create(9, 20);
      CHECK(yse_dsp_multiband_compressor_get_bands(p) == YSE_DSP_MULTIBAND_MAX_BANDS);
      CHECK(yse_dsp_multiband_compressor_get_channels(p) == YSE_DSP_MULTIBAND_MAX_CHANNELS);
      yse_dsp_processor_destroy(p);
      p = yse_dsp_multiband_compressor_create(3, 2);
      CHECK(yse_dsp_multiband_compressor_get_crossover(p, 0) == 300.f);
      yse_dsp_multiband_compressor_set_crossover(p, 1, 4000.f);
      CHECK(yse_dsp_multiband_compressor_get_crossover(p, 1) == 4000.f);
      yse_dsp_multiband_compressor_set_crossover(p, 2, 9000.f); // no crossover 2
      CHECK(yse_dsp_multiband_compressor_get_crossover(p, 2) == 0.f);
      yse_dsp_multiband_compressor_set_drive(p, 1, 6.f);
      CHECK(yse_dsp_multiband_compressor_get_drive(p, 1) == 6.f);
      yse_dsp_multiband_compressor_set_drive(p, 1, 99.f);
      CHECK(yse_dsp_multiband_compressor_get_drive(p, 1) == YSE_DSP_MULTIBAND_MAX_GAIN_DB);
      yse_dsp_multiband_compressor_set_level(p, 2, -200.f);
      CHECK(yse_dsp_multiband_compressor_get_level(p, 2) == YSE_DSP_MULTIBAND_MIN_GAIN_DB);
      yse_dsp_multiband_compressor_set_output(p, 2.f);
      CHECK(yse_dsp_multiband_compressor_get_output(p) == 2.f);
      yse_dsp_multiband_compressor_set_threshold(p, 0, -30.f);
      CHECK(yse_dsp_multiband_compressor_get_threshold(p, 0) == -30.f);
      yse_dsp_multiband_compressor_set_ratio(p, 0, 8.f);
      CHECK(yse_dsp_multiband_compressor_get_ratio(p, 0) == 8.f);
      CHECK(yse_dsp_multiband_compressor_get_ratio(p, 4) == 1.f); // out of range
      yse_dsp_multiband_compressor_set_attack(p, 2, 3.f);
      CHECK(yse_dsp_multiband_compressor_get_attack(p, 2) == 3.f);
      yse_dsp_multiband_compressor_set_release(p, 2, 50.f);
      CHECK(yse_dsp_multiband_compressor_get_release(p, 2) == 50.f);
      yse_dsp_multiband_compressor_set_makeup(p, 1, 4.f);
      CHECK(yse_dsp_multiband_compressor_get_makeup(p, 1) == 4.f);
      CHECK(yse_dsp_multiband_compressor_get_detector(p) == YSE_COMPRESSOR_DETECT_PEAK);
      yse_dsp_multiband_compressor_set_detector(p, YSE_COMPRESSOR_DETECT_RMS);
      CHECK(yse_dsp_multiband_compressor_get_detector(p) == YSE_COMPRESSOR_DETECT_RMS);
      yse_dsp_multiband_compressor_set_detector(p, static_cast<YseCompressorDetector>(2));
      CHECK(yse_dsp_multiband_compressor_get_detector(p) == YSE_COMPRESSOR_DETECT_RMS);
      yse_dsp_multiband_compressor_set_bypass(p, 1);
      CHECK(yse_dsp_multiband_compressor_get_bypass(p) == 1);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("gain fader") {
      CHECK(yse_dsp_gain_fader_gain(128, 158, 7.94321f, 1.071519f) ==
            DSP::gainFader::Gain(128, 158, 7.94321f, 1.071519f));
      CHECK(yse_dsp_gain_fader_gain(0, 158, 7.94321f, 1.071519f) == 0.f);
      CHECK(yse_dsp_gain_fader_position(12.7f, 10) == 9);
      CHECK(yse_dsp_gain_fader_position(NaN, 10) == 0);
      CHECK(yse_dsp_gain_fader_size(1.f) == 2);
      CHECK(yse_dsp_gain_fader_size(NaN) == YSE_DSP_GAIN_FADER_DEFAULT_SIZE);
      YseDspProcessor* p = yse_dsp_gain_fader_create();
      CHECK(yse_dsp_gain_fader_get_position(p) == 0);
      CHECK(yse_dsp_gain_fader_get_size(p) == YSE_DSP_GAIN_FADER_DEFAULT_SIZE);
      CHECK(yse_dsp_gain_fader_get_scale(p) == YSE_DSP_GAIN_FADER_DEFAULT_SCALE);
      CHECK(yse_dsp_gain_fader_get_increment(p) == YSE_DSP_GAIN_FADER_DEFAULT_INCREMENT);
      CHECK(yse_dsp_gain_fader_get_time(p) == YSE_DSP_GAIN_FADER_DEFAULT_TIME);
      yse_dsp_gain_fader_set_position(p, 128.4f);
      CHECK(yse_dsp_gain_fader_get_position(p) == 128);
      CHECK(yse_dsp_gain_fader_get_gain(p) == doctest::Approx(1.f).epsilon(1e-4));
      yse_dsp_gain_fader_set_size(p, 100.f); // the position follows
      CHECK(yse_dsp_gain_fader_get_size(p) == 100);
      CHECK(yse_dsp_gain_fader_get_position(p) == 99);
      yse_dsp_gain_fader_set_scale(p, 2.f);
      CHECK(yse_dsp_gain_fader_get_scale(p) == 2.f);
      yse_dsp_gain_fader_set_increment(p, -1.f); // ignored
      CHECK(yse_dsp_gain_fader_get_increment(p) == YSE_DSP_GAIN_FADER_DEFAULT_INCREMENT);
      yse_dsp_gain_fader_set_time(p, -5.f);
      CHECK(yse_dsp_gain_fader_get_time(p) == 0.f);
      CHECK(yse_dsp_gain_fader_get_value(p) == 0.f);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("normalize") {
      YseDspProcessor* p = yse_dsp_normalize_create();
      CHECK(yse_dsp_normalize_get_amplitude(p) == YSE_DSP_NORMALIZE_DEFAULT_AMPLITUDE);
      CHECK(yse_dsp_normalize_get_peak(p) == YSE_DSP_NORMALIZE_MIN_PEAK);
      yse_dsp_normalize_set_amplitude(p, -0.5f);
      CHECK(yse_dsp_normalize_get_amplitude(p) == -0.5f);
      yse_dsp_normalize_set_amplitude(p, NaN);
      CHECK(yse_dsp_normalize_get_amplitude(p) == -0.5f);
      yse_dsp_normalize_set_peak(p, -0.25f);
      CHECK(yse_dsp_normalize_get_peak(p) == 0.25f);
      yse_dsp_normalize_reset(p);
      CHECK(yse_dsp_normalize_get_peak(p) == YSE_DSP_NORMALIZE_MIN_PEAK);
      CHECK(yse_dsp_normalize_get_amplitude(p) == -0.5f);
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api dynamics: every process entry point matches the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);

    SUBCASE("limiter, one channel, planar channels, frames and samples") {
      const std::vector<float> left = Burst(LENGTH, 1u);
      const std::vector<float> right = Burst(LENGTH, 2u);
      std::vector<float> outL(LENGTH), outR(LENGTH), eL(LENGTH), eR(LENGTH);

      YseDspProcessor* p = yse_dsp_limiter_create(2, 256);
      DSP::lookaheadLimiter e(2, 256);
      yse_dsp_limiter_set_threshold(p, -6.f);
      yse_dsp_limiter_set_release(p, 1.f);
      yse_dsp_limiter_set_lookahead(p, 40);
      e.threshold(-6.f).release(1.f).lookahead(40);
      DSP::buffer a(BLOCK), b(BLOCK);

      // Channel 0 alone; channel 1 reads silence.
      REQUIRE(yse_dsp_limiter_process(p, left.data(), outL.data(), LENGTH) == LENGTH);
      float deepest = 0.f, last = 0.f;
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Put(e(Stage(a, left, o, n)), eL, o, n);
        last = e.gainReduction();
        deepest = std::min(deepest, last);
      });
      CheckSame(outL, eL);
      CHECK(yse_dsp_limiter_get_gain(p) == e.gain());
      // The deepest of every block, which was not the last one.
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == deepest);
      CHECK(deepest < last);

      // Both channels, planar.
      const float* ins[2] = {left.data(), right.data()};
      float* outs[2] = {outL.data(), outR.data()};
      REQUIRE(yse_dsp_limiter_process_channels(p, ins, outs, 2, LENGTH) == LENGTH);
      deepest = 0.f;
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::buffer* list[2] = {&Stage(a, left, o, n), &Stage(b, right, o, n)};
        e(list, 2);
        Put(e.output(0), eL, o, n);
        Put(e.output(1), eR, o, n);
        deepest = std::min(deepest, e.gainReduction());
      });
      CheckSame(outL, eL);
      CheckSame(outR, eR);
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == deepest);

      // A NULL input entry reads as silence, a NULL output entry is not
      // written, and so are the channels past the count.
      std::vector<float> first(LENGTH, 7.f);
      const float* oneIn[2] = {nullptr, right.data()};
      float* oneOut[2] = {nullptr, outR.data()};
      REQUIRE(yse_dsp_limiter_process_channels(p, oneIn, oneOut, 2, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::buffer* list[2] = {&Silence(a, n), &Stage(b, right, o, n)};
        e(list, 2);
        Put(e.output(1), eR, o, n);
      });
      CheckSame(outR, eR);
      float* firstOnly[1] = {first.data()};
      const float* firstIn[1] = {left.data()};
      REQUIRE(yse_dsp_limiter_process_channels(p, firstIn, firstOnly, 1, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::buffer* list[2] = {&Stage(a, left, o, n), &Silence(b, n)};
        e(list, 2);
        Put(e.output(0), eL, o, n);
      });
      CheckSame(first, eL);

      // In place.
      std::vector<float> io = left;
      REQUIRE(yse_dsp_limiter_process(p, io.data(), io.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, left, o, n)), eL, o, n); });
      CheckSame(io, eL);

      // A frame and a sample report themselves, as the engine's do.
      float frameIn[2] = {3.f, -2.f};
      float frameOut[2] = {0.f, 0.f}, eFrame[2] = {0.f, 0.f};
      REQUIRE(yse_dsp_limiter_process_frame(p, frameIn, frameOut) == 2);
      e.process(frameIn, eFrame);
      CHECK(Same(frameOut[0], eFrame[0]));
      CHECK(Same(frameOut[1], eFrame[1]));
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == e.gainReduction());
      for (float x : {0.1f, 4.f, -0.3f})
        CHECK(Same(yse_dsp_limiter_process_sample(p, x), e.process(x)));
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == e.gainReduction());

      // A refused call leaves the report; clear and a new lookahead reset it.
      REQUIRE(yse_dsp_limiter_process(p, left.data(), outL.data(), LENGTH) == LENGTH);
      const float kept = yse_dsp_limiter_get_gain_reduction(p);
      REQUIRE(kept < 0.f);
      CHECK(yse_dsp_limiter_process(p, nullptr, outL.data(), LENGTH) == 0);
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == kept);
      yse_dsp_limiter_set_lookahead(p, 20);
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == 0.f);
      REQUIRE(yse_dsp_limiter_process(p, left.data(), outL.data(), LENGTH) == LENGTH);
      yse_dsp_limiter_clear(p);
      CHECK(yse_dsp_limiter_get_gain_reduction(p) == 0.f);
      CHECK(yse_dsp_limiter_get_gain(p) == 1.f);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("multiband compressor, planar channels and the bands") {
      const std::vector<float> left = Burst(LENGTH, 3u);
      const std::vector<float> right = Burst(LENGTH, 4u);
      std::vector<float> outL(LENGTH), outR(LENGTH), eL(LENGTH), eR(LENGTH);

      YseDspProcessor* p = yse_dsp_multiband_compressor_create(3, 2);
      DSP::multibandCompressor e(3, 2);
      for (unsigned b = 0; b < 3; ++b) {
        yse_dsp_multiband_compressor_set_threshold(p, b, -40.f);
        yse_dsp_multiband_compressor_set_ratio(p, b, 10.f);
        yse_dsp_multiband_compressor_set_attack(p, b, 0.5f);
        yse_dsp_multiband_compressor_set_release(p, b, 2.f);
        e.threshold(b, -40.f).ratio(b, 10.f).attack(b, 0.5f).release(b, 2.f);
      }
      yse_dsp_multiband_compressor_set_level(p, 2, -3.f);
      e.level(2, -3.f);
      MULTICHANNELBUFFER io(2, DSP::buffer(BLOCK));

      const float* ins[2] = {left.data(), right.data()};
      float* outs[2] = {outL.data(), outR.data()};
      REQUIRE(yse_dsp_multiband_compressor_process(p, ins, outs, 2, LENGTH) == LENGTH);
      float deepest[3] = {0.f, 0.f, 0.f}, last[3] = {0.f, 0.f, 0.f};
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Stage(io[0], left, o, n);
        Stage(io[1], right, o, n);
        e.process(io);
        Put(io[0], eL, o, n);
        Put(io[1], eR, o, n);
        for (unsigned b = 0; b < 3; ++b) {
          last[b] = e.gainReduction(b);
          deepest[b] = std::min(deepest[b], last[b]);
        }
      });
      CheckSame(outL, eL);
      CheckSame(outR, eR);
      CHECK(Moves(outL));
      bool deeperThanLast = false;
      for (unsigned b = 0; b < 3; ++b) {
        CHECK(yse_dsp_multiband_compressor_get_gain_reduction(p, b) == deepest[b]);
        deeperThanLast = deeperThanLast || deepest[b] < last[b];
      }
      CHECK(deeperThanLast);

      // The band signals of the last block, every band and channel.
      std::vector<float> band(BLOCK, 7.f);
      for (unsigned b = 0; b < 3; ++b)
        for (unsigned c = 0; c < 2; ++c) {
          REQUIRE(yse_dsp_multiband_compressor_get_band(p, b, c, band.data(), BLOCK) == 37);
          DSP::buffer& eb = e.band(b, c);
          REQUIRE(eb.getLength() == 37);
          for (unsigned i = 0; i < 37; ++i)
            CHECK(Same(band[i], eb.getPtr()[i]));
        }
      // A capacity smaller than the block writes that much.
      std::fill(band.begin(), band.end(), 7.f);
      CHECK(yse_dsp_multiband_compressor_get_band(p, 1, 1, band.data(), 10) == 37);
      CHECK(Same(band[9], e.band(1, 1).getPtr()[9]));
      CHECK(band[10] == 7.f);

      // A NULL input entry reads silence; a NULL output entry is skipped.
      const float* oneIn[2] = {left.data(), nullptr};
      float* oneOut[2] = {outL.data(), nullptr};
      REQUIRE(yse_dsp_multiband_compressor_process(p, oneIn, oneOut, 2, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Stage(io[0], left, o, n);
        Silence(io[1], n);
        e.process(io);
        Put(io[0], eL, o, n);
      });
      CheckSame(outL, eL);

      // A channel past the count reads silence too. The RMS detector averages
      // the channels of a band, so a channel read from anywhere else would
      // move the gain of channel 0.
      yse_dsp_multiband_compressor_set_detector(p, YSE_COMPRESSOR_DETECT_RMS);
      e.detector(DSP::MODULES::DETECT_RMS);
      const float* leftOnly[1] = {left.data()};
      float* leftOut[1] = {outL.data()};
      REQUIRE(yse_dsp_multiband_compressor_process(p, leftOnly, leftOut, 1, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Stage(io[0], left, o, n);
        Silence(io[1], n);
        e.process(io);
        Put(io[0], eL, o, n);
      });
      CheckSame(outL, eL);

      // Bypassed: the input comes through unchanged, in place.
      yse_dsp_multiband_compressor_set_bypass(p, 1);
      std::vector<float> inPlaceL = left, inPlaceR = right;
      float* both[2] = {inPlaceL.data(), inPlaceR.data()};
      REQUIRE(yse_dsp_multiband_compressor_process(p, both, both, 2, LENGTH) == LENGTH);
      CheckSame(inPlaceL, left);
      CheckSame(inPlaceR, right);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("gain fader, a move during the run") {
      const std::vector<float> in = Signal(LENGTH);
      std::vector<float> out(LENGTH), expect(LENGTH);
      YseDspProcessor* p = yse_dsp_gain_fader_create();
      DSP::gainFader e;
      yse_dsp_gain_fader_set_position(p, 128.f);
      yse_dsp_gain_fader_set_time(p, 4.f);
      e.position(128.f).time(4.f);
      DSP::buffer a(BLOCK);
      REQUIRE(yse_dsp_gain_fader_process(p, in.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, in, o, n)), expect, o, n); });
      CheckSame(out, expect);
      CHECK(yse_dsp_gain_fader_get_value(p) == e.value());
      yse_dsp_gain_fader_set_position(p, 90.f);
      e.position(90.f);
      REQUIRE(yse_dsp_gain_fader_process(p, in.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, in, o, n)), expect, o, n); });
      CheckSame(out, expect);
      CHECK(yse_dsp_gain_fader_get_value(p) == e.value());
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("normalize, at the amplitude and with an amplitude signal") {
      const std::vector<float> in = Burst(LENGTH);
      const std::vector<float> amplitude = Ramp(LENGTH, 0.2f, 0.9f);
      std::vector<float> out(LENGTH), expect(LENGTH);
      YseDspProcessor* p = yse_dsp_normalize_create();
      DSP::normalize e;
      yse_dsp_normalize_set_amplitude(p, 0.8f);
      e.amplitude(0.8f);
      DSP::buffer a(BLOCK), b(BLOCK);
      REQUIRE(yse_dsp_normalize_process(p, in.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, in, o, n)), expect, o, n); });
      CheckSame(out, expect);
      CHECK(yse_dsp_normalize_get_peak(p) == e.peak());
      yse_dsp_normalize_reset(p);
      e.reset();
      REQUIRE(yse_dsp_normalize_process_signal(p, in.data(), amplitude.data(), out.data(),
                                               LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Put(e(Stage(a, in, o, n), Stage(b, amplitude, o, n)), expect, o, n);
      });
      CheckSame(out, expect);
      CHECK(yse_dsp_normalize_get_amplitude(p) == e.amplitude());
      for (float x : {0.1f, -3.f, 0.5f})
        CHECK(Same(yse_dsp_normalize_process_sample(p, x), e.process(x)));
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api dynamics: every call but a constructor allocates nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    constexpr unsigned N = 40 * BLOCK + 37;
    const std::vector<float> in = Burst(N);
    const std::vector<float> two = Ramp(N, 0.2f, 1.f);
    std::vector<float> o1(N), o2(N), band(BLOCK);
    const float* ins[2] = {in.data(), nullptr};
    float* outs[2] = {o1.data(), o2.data()};
    float frameIn[2] = {0.5f, -1.5f};
    float frameOut[2] = {0.f, 0.f};

    std::vector<YseDspProcessor*> all;
    for (const Named& c : AllCtors())
      all.push_back(c.make());
    YseDspProcessor* lim = all[0];
    YseDspProcessor* mb = all[1];
    YseDspProcessor* gf = all[2];
    YseDspProcessor* nm = all[3];

    {
      TestHelpers::ProbeScope probe;
      yse_dsp_limiter_set_lookahead(lim, 50);
      yse_dsp_limiter_set_threshold(lim, -3.f);
      yse_dsp_limiter_set_release(lim, 20.f);
      yse_dsp_limiter_set_preamp(lim, 2.f);
      yse_dsp_limiter_set_postamp(lim, -1.f);
      yse_dsp_limiter_set_mode(lim, YSE_DSP_LIMITER_LINEAR);
      yse_dsp_limiter_set_dc_block(lim, 1);
      yse_dsp_limiter_process(lim, in.data(), o1.data(), N);
      yse_dsp_limiter_process_channels(lim, ins, outs, 2, N);
      yse_dsp_limiter_process_frame(lim, frameIn, frameOut);
      (void)yse_dsp_limiter_process_sample(lim, 0.3f);
      (void)yse_dsp_limiter_get_gain_reduction(lim);
      yse_dsp_limiter_set_bypass(lim, 1);
      yse_dsp_limiter_process(lim, in.data(), o1.data(), N);
      yse_dsp_limiter_clear(lim);

      (void)yse_dsp_multiband_compressor_default_crossover(4, 1);
      yse_dsp_multiband_compressor_set_crossover(mb, 0, 400.f);
      yse_dsp_multiband_compressor_set_drive(mb, 0, 3.f);
      yse_dsp_multiband_compressor_set_level(mb, 1, -2.f);
      yse_dsp_multiband_compressor_set_output(mb, 1.f);
      yse_dsp_multiband_compressor_set_threshold(mb, 2, -30.f);
      yse_dsp_multiband_compressor_set_ratio(mb, 2, 6.f);
      yse_dsp_multiband_compressor_set_attack(mb, 2, 1.f);
      yse_dsp_multiband_compressor_set_release(mb, 2, 30.f);
      yse_dsp_multiband_compressor_set_makeup(mb, 2, 2.f);
      yse_dsp_multiband_compressor_set_detector(mb, YSE_COMPRESSOR_DETECT_RMS);
      yse_dsp_multiband_compressor_process(mb, ins, outs, 2, N);
      (void)yse_dsp_multiband_compressor_get_gain_reduction(mb, 1);
      (void)yse_dsp_multiband_compressor_get_band(mb, 1, 1, band.data(), BLOCK);
      (void)yse_dsp_multiband_compressor_get_threshold(mb, 2);
      (void)yse_dsp_multiband_compressor_get_detector(mb);
      yse_dsp_multiband_compressor_set_bypass(mb, 1);
      yse_dsp_multiband_compressor_process(mb, ins, outs, 2, N);

      (void)yse_dsp_gain_fader_gain(100, 158, 7.f, 1.07f);
      (void)yse_dsp_gain_fader_position(10.f, 100);
      (void)yse_dsp_gain_fader_size(30.f);
      yse_dsp_gain_fader_set_position(gf, 120.f);
      yse_dsp_gain_fader_set_size(gf, 140.f);
      yse_dsp_gain_fader_set_scale(gf, 6.f);
      yse_dsp_gain_fader_set_increment(gf, 1.05f);
      yse_dsp_gain_fader_set_time(gf, 3.f);
      yse_dsp_gain_fader_process(gf, in.data(), o1.data(), N);
      (void)yse_dsp_gain_fader_get_value(gf);

      yse_dsp_normalize_set_amplitude(nm, 0.7f);
      yse_dsp_normalize_set_peak(nm, 0.2f);
      yse_dsp_normalize_process(nm, in.data(), o1.data(), N);
      yse_dsp_normalize_process_signal(nm, in.data(), two.data(), o1.data(), N);
      (void)yse_dsp_normalize_process_sample(nm, 0.3f);
      yse_dsp_normalize_reset(nm);

      // A refused call (wrong class) is allocation-free too.
      yse_dsp_limiter_process(nm, in.data(), o1.data(), N);
      yse_dsp_multiband_compressor_process(lim, ins, outs, 2, N);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }

    for (YseDspProcessor* p : all)
      yse_dsp_processor_destroy(p);
  }

} // TEST_SUITE("dsp")
