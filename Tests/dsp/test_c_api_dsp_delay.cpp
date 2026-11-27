// C-API tests for the delay lines and shifters of the MSP port (issue
// #1302): yse_c/yse_dsp_delay.h (comb, delayLine, delayTap, sampleDelay,
// pitchShifter, tuning, retune, frequencyShifter), on the shared
// YseDspProcessor handle of #1173.
//
// The DSP itself is covered by each class's own suite (test_comb.cpp, ...).
// What these cases pin is the bridge:
//
//   * Ownership — every constructor pairs with yse_dsp_processor_destroy, and
//     destroy frees the size that was allocated; the delay line refuses a
//     length it cannot address.
//   * The class check — a handle of another class (another delay class, or a
//     filter) is treated like NULL, on either side of a two-handle call (a
//     tap and its line, a retune and its tuning).
//   * NULL handles and NULL arrays — 0 / no-op, and nothing is written.
//   * Round-trips — every setter / getter pair, the tuning's list setter, and
//     enum setters and constructors given a value out of range.
//   * Parity — every process entry point produces exactly what the engine
//     class produces when driven directly in 128-sample blocks, for a length
//     that is not a multiple of 128, every output included; the line and its
//     taps block by block, with the taps before and after the write.
//   * Real-time safety — every call but a constructor allocates nothing.
//
// No engine session is needed: the classes are plain objects that read the
// global SAMPLERATE, which the C and C++ sides here share. Every case pins it
// to 48 kHz: the delays in ms and the test tones assume it.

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

#include "yse_c/yse_common.h"
#include "yse_c/yse_dsp_delay.h"
#include "yse_c/yse_dsp_filters.h"
#include "yse_c/yse_dsp_processor.h"
#include "yse_c/yse_music.h"

#include "dsp/buffer.hpp"
#include "dsp/delay/comb.hpp"
#include "dsp/delay/delayLine.hpp"
#include "dsp/delay/delayTap.hpp"
#include "dsp/delay/pitchShifter.hpp"
#include "dsp/delay/retune.hpp"
#include "dsp/delay/sampleDelay.hpp"
#include "dsp/modules/frequencyShifter.hpp"
#include "headers/constants.hpp"
#include "music/scale/scaleInterface.hpp"

namespace {
  namespace DSP = YSE::DSP;
  constexpr unsigned BLOCK = YSE::STANDARD_BUFFERSIZE;
  // Not a multiple of the block size: the last block is short.
  constexpr unsigned LENGTH = 3 * BLOCK + 37;
  // Long enough for the pitch tracker and the shifters' grains and frames.
  constexpr unsigned LONG = 120 * BLOCK + 37;
  const float NaN = std::numeric_limits<float>::quiet_NaN();

  // A deterministic, broadband test signal around `offset`.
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

  // A sine of `hz` at 48 kHz.
  std::vector<float> Sine(unsigned length, float hz, float amplitude = 0.5f) {
    std::vector<float> v(length);
    for (unsigned i = 0; i < length; ++i)
      v[i] = amplitude * std::sin(2.f * 3.14159265f * hz * static_cast<float>(i) / 48000.f);
    return v;
  }

  // A slow ramp from `from` to `to`: a per-sample setting that moves.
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
        {"comb", [] { return yse_dsp_comb_create(20.f, 48000); }},
        {"delay_line", [] { return yse_dsp_delay_line_create(50.f, 48000); }},
        {"delay_tap", [] { return yse_dsp_delay_tap_create(); }},
        {"sample_delay", [] { return yse_dsp_sample_delay_create(1000); }},
        {"pitch_shifter", [] { return yse_dsp_pitch_shifter_create(YSE_DSP_PITCH_BASIC); }},
        {"tuning", [] { return yse_dsp_tuning_create(); }},
        {"retune", [] { return yse_dsp_retune_create(YSE_DSP_PITCH_BASIC); }},
        {"frequency_shifter", [] { return yse_dsp_frequency_shifter_create(); }},
    };
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("c api delay: every constructor pairs with destroy and frees what it allocated") {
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

  TEST_CASE("c api delay: a delay line refuses a length it cannot address") {
    TestHelpers::ScopedSampleRate rate(48000);
    for (float bad : {NaN, std::numeric_limits<float>::infinity(), 1e30f}) {
      INFO("maximum delay " << bad);
      CHECK(yse_dsp_delay_line_create(bad, 48000) == nullptr);
      CHECK(std::string(yse_last_error()).find("yse_dsp_delay_line_create") != std::string::npos);
    }
    // A negative delay is the engine's 0, and a rate of 0 its default.
    YseDspProcessor* line = yse_dsp_delay_line_create(-5.f, 0);
    REQUIRE(line != nullptr);
    CHECK(yse_dsp_delay_line_get_maximum_delay(line) == 0.f);
    yse_dsp_processor_destroy(line);
    line = yse_dsp_delay_line_create(10.f, 0);
    REQUIRE(line != nullptr);
    DSP::delayLine engine(10.f, 0);
    CHECK(yse_dsp_delay_line_get_capacity(line) == engine.capacity());
    yse_dsp_processor_destroy(line);
  }

  TEST_CASE("c api delay: a handle of another class is refused like NULL") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspProcessor* cb = yse_dsp_comb_create(20.f, 48000);
    yse_dsp_comb_set_gain(cb, 0.5f);
    YseDspProcessor* line = yse_dsp_delay_line_create(50.f, 48000);
    yse_dsp_delay_line_set_maximum_delay(line, 30.f);
    YseDspProcessor* tap = yse_dsp_delay_tap_create();
    YseDspProcessor* tn = yse_dsp_tuning_create();
    yse_dsp_tuning_set_base(tn, 3);
    YseDspProcessor* rt = yse_dsp_retune_create(YSE_DSP_PITCH_BASIC);
    yse_dsp_retune_set_amount(rt, 40.f);
    YseDspProcessor* lp = yse_dsp_lores_create();
    REQUIRE(cb != nullptr);
    REQUIRE(line != nullptr);
    REQUIRE(tap != nullptr);
    REQUIRE(tn != nullptr);
    REQUIRE(rt != nullptr);
    REQUIRE(lp != nullptr);

    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f), extra(LENGTH, 7.f);
    float target = 7.f, up = 7.f, down = 7.f;
    const float cents[2] = {200.f, 700.f};

    for (YseDspProcessor* wrong : {tn, lp}) {
      yse_dsp_comb_set_delay(wrong, 1.f);
      yse_dsp_comb_set_gain(wrong, 1.f);
      yse_dsp_comb_set_feedback(wrong, 0.5f);
      yse_dsp_comb_clear(wrong);
      CHECK(yse_dsp_comb_get_gain(wrong) == 0.f);
      CHECK(yse_dsp_comb_get_maximum_delay(wrong) == 0.f);
      CHECK(yse_dsp_comb_process_sample(wrong, 1.f) == 0.f);
      CHECK(yse_dsp_comb_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_comb_process_signals(wrong, in.data(), in.data(), in.data(), in.data(),
                                         in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_comb_process_teeth(wrong, in.data(), in.data(), in.data(), in.data(), in.data(),
                                       in.data(), out.data(), LENGTH) == 0);

      yse_dsp_sample_delay_set_delay(wrong, 3.f);
      CHECK(yse_dsp_sample_delay_get_memory(wrong) == 0);
      CHECK(yse_dsp_sample_delay_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_sample_delay_process_signal(wrong, in.data(), in.data(), out.data(), LENGTH) ==
            0);
      CHECK(yse_dsp_sample_delay_process_sample(wrong, 1.f) == 0.f);

      yse_dsp_pitch_shifter_set_ratio(wrong, 2.f);
      CHECK(yse_dsp_pitch_shifter_get_ratio(wrong) == 0.f);
      CHECK(yse_dsp_pitch_shifter_get_quality(wrong) == YSE_DSP_PITCH_BASIC);
      CHECK(yse_dsp_pitch_shifter_process(wrong, in.data(), out.data(), LENGTH) == 0);
      CHECK(yse_dsp_pitch_shifter_process_shift(wrong, in.data(), in.data(), out.data(), LENGTH) ==
            0);

      yse_dsp_frequency_shifter_set_shift(wrong, 10.f);
      CHECK(yse_dsp_frequency_shifter_get_shift(wrong) == 0.f);
      yse_dsp_frequency_shifter_process_sample(wrong, 1.f, &up, &down);
      CHECK(up == 7.f);
      CHECK(down == 7.f);
      CHECK(yse_dsp_frequency_shifter_process(wrong, in.data(), out.data(), extra.data(), LENGTH) ==
            0);
      CHECK(yse_dsp_frequency_shifter_process_shift(wrong, in.data(), in.data(), out.data(),
                                                    extra.data(), LENGTH) == 0);
    }
    for (YseDspProcessor* wrong : {cb, lp}) {
      // tuning
      yse_dsp_tuning_set_base(wrong, 5);
      CHECK(yse_dsp_tuning_get_base(wrong) == 0);
      CHECK(yse_dsp_tuning_set_notes(wrong, cents, 2) == 0);
      CHECK(yse_dsp_tuning_get_size(wrong) == 0);
      CHECK(yse_dsp_tuning_nearest(wrong, 10.f, &target) == 0);
      CHECK(target == 7.f);
      // retune
      yse_dsp_retune_set_amount(wrong, 10.f);
      CHECK(yse_dsp_retune_get_amount(wrong) == 0.f);
      CHECK(yse_dsp_retune_process(wrong, in.data(), out.data(), extra.data(), LENGTH) == 0);
      CHECK(yse_dsp_retune_process_lock(wrong, in.data(), in.data(), in.data(), out.data(),
                                        extra.data(), LENGTH) == 0);
      // A retune with a tuning of the wrong class, and the other way around.
      yse_dsp_retune_set_tuning(rt, wrong);
      CHECK(yse_dsp_retune_get_tuning(rt, wrong) == 0);
      yse_dsp_retune_set_tuning(wrong, tn);
      CHECK(yse_dsp_retune_get_tuning(wrong, tn) == 0);
      // A line or a tap of the wrong class, either side.
      yse_dsp_delay_line_begin_block(wrong);
      yse_dsp_delay_line_set_maximum_delay(wrong, 1.f);
      CHECK(yse_dsp_delay_line_get_capacity(wrong) == 0.f);
      CHECK(yse_dsp_delay_line_write(wrong, in.data(), BLOCK) == 0);
      CHECK(yse_dsp_delay_tap_process(wrong, line, 5.f, out.data(), BLOCK) == 0);
      CHECK(yse_dsp_delay_tap_process(tap, wrong, 5.f, out.data(), BLOCK) == 0);
      CHECK(yse_dsp_delay_tap_process_signal(wrong, line, in.data(), out.data(), BLOCK) == 0);
      CHECK(yse_dsp_delay_tap_process_signal(tap, wrong, in.data(), out.data(), BLOCK) == 0);
    }
    // A tap is not a line, and a line is not a tap.
    CHECK(yse_dsp_delay_tap_process(tap, tap, 5.f, out.data(), BLOCK) == 0);
    CHECK(yse_dsp_delay_tap_process(line, line, 5.f, out.data(), BLOCK) == 0);
    CHECK(yse_dsp_delay_line_write(tap, in.data(), BLOCK) == 0);
    CHECK(AllEqual(out, 7.f));
    CHECK(AllEqual(extra, 7.f));

    // The real classes kept their state.
    CHECK(yse_dsp_comb_get_gain(cb) == 0.5f);
    CHECK(yse_dsp_delay_line_get_maximum_delay(line) == 30.f);
    CHECK(yse_dsp_tuning_get_base(tn) == 3);
    CHECK(yse_dsp_retune_get_amount(rt) == 40.f);
    // The retune's tuning was not replaced by a refused one.
    YseDspProcessor* copy = yse_dsp_tuning_create();
    yse_dsp_tuning_set_base(copy, 9);
    REQUIRE(yse_dsp_retune_get_tuning(rt, copy) == 1);
    CHECK(yse_dsp_tuning_get_base(copy) == 0);

    for (YseDspProcessor* p : {cb, line, tap, tn, rt, lp, copy})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api delay: NULL handles and NULL arrays are no-ops that write nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f), extra(LENGTH, 7.f);
    const float* x = in.data();
    float* y = out.data();

    // NULL handles.
    yse_dsp_processor_destroy(nullptr);
    CHECK(yse_dsp_comb_process(nullptr, x, y, LENGTH) == 0);
    CHECK(yse_dsp_comb_get_capacity(nullptr) == 0.f);
    CHECK(yse_dsp_delay_line_write(nullptr, x, BLOCK) == 0);
    CHECK(yse_dsp_delay_line_is_frozen(nullptr) == 0);
    CHECK(yse_dsp_delay_tap_process(nullptr, nullptr, 5.f, y, BLOCK) == 0);
    CHECK(yse_dsp_sample_delay_process(nullptr, x, y, LENGTH) == 0);
    CHECK(yse_dsp_pitch_shifter_process(nullptr, x, y, LENGTH) == 0);
    CHECK(yse_dsp_pitch_shifter_get_latency(nullptr) == 0);
    CHECK(yse_dsp_tuning_get_enabled(nullptr) == 0ull);
    yse_dsp_tuning_set_scale(nullptr, nullptr);
    CHECK(yse_dsp_retune_process(nullptr, x, y, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_retune_get_tuning(nullptr, nullptr) == 0);
    yse_dsp_retune_set_tuning(nullptr, nullptr);
    CHECK(yse_dsp_frequency_shifter_process(nullptr, x, y, nullptr, LENGTH) == 0);
    yse_dsp_frequency_shifter_process_sample(nullptr, 1.f, nullptr, nullptr);
    CHECK(AllEqual(out, 7.f));

    YseDspProcessor* cb = yse_dsp_comb_create(20.f, 48000);
    YseDspProcessor* line = yse_dsp_delay_line_create(50.f, 48000);
    YseDspProcessor* tap = yse_dsp_delay_tap_create();
    YseDspProcessor* sd = yse_dsp_sample_delay_create(1000);
    YseDspProcessor* ps = yse_dsp_pitch_shifter_create(YSE_DSP_PITCH_BASIC);
    YseDspProcessor* tn = yse_dsp_tuning_create();
    YseDspProcessor* rt = yse_dsp_retune_create(YSE_DSP_PITCH_BASIC);
    YseDspProcessor* fs = yse_dsp_frequency_shifter_create();

    // NULL required arrays.
    CHECK(yse_dsp_comb_process(cb, nullptr, y, LENGTH) == 0);
    CHECK(yse_dsp_comb_process(cb, x, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_comb_process_signals(cb, x, x, nullptr, x, x, y, LENGTH) == 0);
    CHECK(yse_dsp_comb_process_signals(cb, x, x, x, x, nullptr, y, LENGTH) == 0);
    CHECK(yse_dsp_comb_process_teeth(cb, x, nullptr, x, x, x, x, y, LENGTH) == 0);
    CHECK(yse_dsp_comb_process_teeth(cb, x, x, x, x, x, x, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_delay_line_write(line, nullptr, BLOCK) == 0);
    CHECK(yse_dsp_delay_tap_process(tap, nullptr, 5.f, y, BLOCK) == 0);
    CHECK(yse_dsp_delay_tap_process(tap, line, 5.f, nullptr, BLOCK) == 0);
    CHECK(yse_dsp_delay_tap_process_signal(tap, line, nullptr, y, BLOCK) == 0);
    CHECK(yse_dsp_delay_tap_process_signal(tap, line, x, nullptr, BLOCK) == 0);
    CHECK(yse_dsp_sample_delay_process_signal(sd, x, nullptr, y, LENGTH) == 0);
    CHECK(yse_dsp_pitch_shifter_process_shift(ps, x, nullptr, y, LENGTH) == 0);
    CHECK(yse_dsp_tuning_set_notes(tn, nullptr, 3) == 0);
    CHECK(yse_dsp_tuning_nearest(tn, 10.f, nullptr) == 0);
    yse_dsp_tuning_set_scale(tn, nullptr);
    CHECK(yse_dsp_tuning_get_size(tn) == 12);
    CHECK(yse_dsp_retune_process(rt, nullptr, y, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_retune_process(rt, x, nullptr, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_retune_process_lock(rt, x, nullptr, x, y, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_retune_process_lock(rt, x, x, nullptr, y, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_frequency_shifter_process(fs, nullptr, y, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_frequency_shifter_process_shift(fs, x, nullptr, y, nullptr, LENGTH) == 0);
    CHECK(AllEqual(out, 7.f));

    // The line and its taps refuse a block longer than the engine's.
    CHECK(yse_dsp_delay_line_write(line, x, BLOCK + 1) == 0);
    CHECK(yse_dsp_delay_tap_process(tap, line, 5.f, y, BLOCK + 1) == 0);
    CHECK(yse_dsp_delay_tap_process_signal(tap, line, x, y, BLOCK + 1) == 0);
    CHECK(AllEqual(out, 7.f));

    // An empty list is applied, and a NULL list of 0 too.
    CHECK(yse_dsp_tuning_set_notes(tn, nullptr, 0) == 1);
    CHECK(yse_dsp_tuning_get_size(tn) == 1);

    // Optional outputs may be NULL.
    CHECK(yse_dsp_retune_process(rt, x, y, nullptr, LENGTH) == LENGTH);
    CHECK(yse_dsp_frequency_shifter_process(fs, x, nullptr, nullptr, LENGTH) == LENGTH);
    CHECK(yse_dsp_frequency_shifter_process_shift(fs, x, x, nullptr, extra.data(), LENGTH) ==
          LENGTH);

    for (YseDspProcessor* p : {cb, line, tap, sd, ps, tn, rt, fs})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api delay: setters and getters round-trip") {
    TestHelpers::ScopedSampleRate rate(48000);

    SUBCASE("comb") {
      YseDspProcessor* p = yse_dsp_comb_create(20.f, 48000);
      DSP::comb e(20.f, 48000);
      CHECK(yse_dsp_comb_get_maximum_delay(p) == 20.f);
      CHECK(yse_dsp_comb_get_capacity(p) == e.capacity());
      yse_dsp_comb_set_delay(p, 3.f);
      CHECK(yse_dsp_comb_get_feedforward_delay(p) == 3.f);
      CHECK(yse_dsp_comb_get_feedback_delay(p) == 3.f);
      yse_dsp_comb_set_feedforward_delay(p, 2.f);
      yse_dsp_comb_set_feedback_delay(p, 4.5f);
      CHECK(yse_dsp_comb_get_feedforward_delay(p) == 2.f);
      CHECK(yse_dsp_comb_get_feedback_delay(p) == 4.5f);
      e.feedforwardDelay(2.f).feedbackDelay(4.5f);
      CHECK(yse_dsp_comb_get_feedforward_samples(p) == e.feedforwardSamples());
      CHECK(yse_dsp_comb_get_feedback_samples(p) == e.feedbackSamples());
      yse_dsp_comb_set_gain(p, 0.7f);
      yse_dsp_comb_set_feedforward(p, -0.3f);
      yse_dsp_comb_set_feedback(p, 3.f); // clamped
      CHECK(yse_dsp_comb_get_gain(p) == 0.7f);
      CHECK(yse_dsp_comb_get_feedforward(p) == -0.3f);
      CHECK(yse_dsp_comb_get_feedback(p) == 1.f);
      yse_dsp_comb_set_gain(p, NaN); // ignored
      CHECK(yse_dsp_comb_get_gain(p) == 0.7f);
      yse_dsp_processor_destroy(p);
      // The constructor's clamp and default.
      p = yse_dsp_comb_create(1e9f, 48000);
      CHECK(yse_dsp_comb_get_maximum_delay(p) == YSE_DSP_COMB_MAX_MAXIMUM_DELAY);
      yse_dsp_processor_destroy(p);
      p = yse_dsp_comb_create(NaN, 48000);
      CHECK(yse_dsp_comb_get_maximum_delay(p) == YSE_DSP_COMB_DEFAULT_MAXIMUM_DELAY);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("delay line") {
      YseDspProcessor* p = yse_dsp_delay_line_create(50.f, 48000);
      CHECK(yse_dsp_delay_line_get_maximum_delay(p) == 50.f);
      CHECK(yse_dsp_delay_line_get_capacity(p) == doctest::Approx(50.f));
      yse_dsp_delay_line_set_maximum_delay(p, 20.f);
      CHECK(yse_dsp_delay_line_get_maximum_delay(p) == 20.f);
      yse_dsp_delay_line_set_maximum_delay(p, 900.f); // clamped to the capacity
      CHECK(yse_dsp_delay_line_get_maximum_delay(p) == yse_dsp_delay_line_get_capacity(p));
      CHECK(yse_dsp_delay_line_is_frozen(p) == 0);
      yse_dsp_delay_line_set_frozen(p, 1);
      CHECK(yse_dsp_delay_line_is_frozen(p) == 1);
      yse_dsp_delay_line_set_frozen(p, 0);
      CHECK(yse_dsp_delay_line_is_frozen(p) == 0);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("sample delay") {
      YseDspProcessor* p = yse_dsp_sample_delay_create(1000);
      CHECK(yse_dsp_sample_delay_get_memory(p) == 1000);
      CHECK(yse_dsp_sample_delay_get_maximum_delay(p) == 1000);
      yse_dsp_sample_delay_set_maximum_delay(p, 400);
      CHECK(yse_dsp_sample_delay_get_maximum_delay(p) == 400);
      yse_dsp_sample_delay_set_maximum_delay(p, 5000);
      CHECK(yse_dsp_sample_delay_get_maximum_delay(p) == 1000);
      yse_dsp_sample_delay_set_delay(p, 12.9f);
      CHECK(yse_dsp_sample_delay_get_delay(p) == doctest::Approx(12.9f));
      CHECK(yse_dsp_sample_delay_is_delay_ms(p) == 0);
      CHECK(yse_dsp_sample_delay_get_delay_samples(p) == 12);
      yse_dsp_sample_delay_set_delay_ms(p, 2.f);
      CHECK(yse_dsp_sample_delay_get_delay(p) == 2.f);
      CHECK(yse_dsp_sample_delay_is_delay_ms(p) == 1);
      CHECK(yse_dsp_sample_delay_get_delay_samples(p) == 96);
      yse_dsp_sample_delay_set_ramp(p, 5.f);
      CHECK(yse_dsp_sample_delay_get_ramp(p) == 5.f);
      yse_dsp_sample_delay_set_ramp(p, -1.f); // ignored
      CHECK(yse_dsp_sample_delay_get_ramp(p) == 5.f);
      CHECK(yse_dsp_sample_delay_is_ramping(p) == 0);
      yse_dsp_processor_destroy(p);
      p = yse_dsp_sample_delay_create(0xFFFFFFFFu);
      CHECK(yse_dsp_sample_delay_get_memory(p) == YSE_DSP_SAMPLE_DELAY_MAX_MEMORY);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("pitch shifter") {
      CHECK(yse_dsp_pitch_shifter_cents_to_ratio(1200.f) ==
            DSP::pitchShifter::centsToRatio(1200.f));
      CHECK(yse_dsp_pitch_shifter_cents_to_ratio(NaN) == 1.f);
      YseDspProcessor* p = yse_dsp_pitch_shifter_create(YSE_DSP_PITCH_GOOD);
      CHECK(yse_dsp_pitch_shifter_get_quality(p) == YSE_DSP_PITCH_GOOD);
      CHECK(yse_dsp_pitch_shifter_get_ratio(p) == 1.f);
      yse_dsp_pitch_shifter_set_ratio(p, 9.f);
      CHECK(yse_dsp_pitch_shifter_get_ratio(p) == YSE_DSP_PITCH_SHIFTER_MAXIMUM_RATIO);
      yse_dsp_pitch_shifter_set_cents(p, -1200.f);
      CHECK(yse_dsp_pitch_shifter_get_ratio(p) == doctest::Approx(0.5f));
      CHECK(yse_dsp_pitch_shifter_get_cents(p) == doctest::Approx(-1200.f));
      yse_dsp_pitch_shifter_set_uses_cents(p, 1);
      CHECK(yse_dsp_pitch_shifter_get_uses_cents(p) == 1);
      yse_dsp_pitch_shifter_set_constant_latency(p, 1);
      CHECK(yse_dsp_pitch_shifter_get_constant_latency(p) == 1);
      yse_dsp_pitch_shifter_set_quality(p, YSE_DSP_PITCH_BEST);
      CHECK(yse_dsp_pitch_shifter_get_quality(p) == YSE_DSP_PITCH_BEST);
      CHECK(yse_dsp_pitch_shifter_get_latency(p) == 4096);
      yse_dsp_pitch_shifter_set_quality(p, static_cast<YseDspPitchQuality>(4)); // ignored
      CHECK(yse_dsp_pitch_shifter_get_quality(p) == YSE_DSP_PITCH_BEST);
      yse_dsp_pitch_shifter_set_quality(p, static_cast<YseDspPitchQuality>(-1)); // ignored
      CHECK(yse_dsp_pitch_shifter_get_quality(p) == YSE_DSP_PITCH_BEST);
      CHECK(yse_dsp_pitch_shifter_is_enabled(p) == 1);
      yse_dsp_pitch_shifter_set_enabled(p, 0);
      CHECK(yse_dsp_pitch_shifter_is_enabled(p) == 0);
      CHECK(yse_dsp_pitch_shifter_get_latency(p) == 0);
      yse_dsp_processor_destroy(p);
      // An out-of-range quality is BASIC for the constructor.
      p = yse_dsp_pitch_shifter_create(static_cast<YseDspPitchQuality>(17));
      CHECK(yse_dsp_pitch_shifter_get_quality(p) == YSE_DSP_PITCH_BASIC);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("tuning") {
      CHECK(yse_dsp_tuning_ratio_to_cents(2.f) == DSP::tuning::ratioToCents(2.f));
      CHECK(yse_dsp_tuning_ratio_to_cents(-1.f) == 0.f);
      YseDspProcessor* p = yse_dsp_tuning_create();
      DSP::tuning e;
      CHECK(yse_dsp_tuning_get_size(p) == 12);
      CHECK(yse_dsp_tuning_get_standard_pitch(p) == 440.f);
      yse_dsp_tuning_set_standard_pitch(p, 415.f);
      CHECK(yse_dsp_tuning_get_standard_pitch(p) == 415.f);
      yse_dsp_tuning_set_standard_pitch(p, -1.f); // ignored
      CHECK(yse_dsp_tuning_get_standard_pitch(p) == 415.f);
      const float major[7] = {200.f, 400.f, 500.f, 700.f, 900.f, 1100.f, 1200.f};
      CHECK(yse_dsp_tuning_set_notes(p, major, 7) == 1);
      e.notes(major, 7);
      CHECK(yse_dsp_tuning_get_size(p) == e.size());
      CHECK(yse_dsp_tuning_get_size(p) == 7); // the 1200 is skipped
      for (unsigned i = 0; i < 9; ++i)
        CHECK(yse_dsp_tuning_get_note(p, i) == e.note(i));
      yse_dsp_tuning_set_base(p, 14);
      CHECK(yse_dsp_tuning_get_base(p) == 2);
      yse_dsp_tuning_set_enabled(p, 0x5ull);
      CHECK(yse_dsp_tuning_get_enabled(p) == 0x5ull);
      CHECK(yse_dsp_tuning_is_enabled(p, 0) == 1);
      CHECK(yse_dsp_tuning_is_enabled(p, 1) == 0);
      yse_dsp_tuning_enable(p, 1, 1);
      CHECK(yse_dsp_tuning_is_enabled(p, 1) == 1);
      yse_dsp_tuning_enable(p, 0, 0);
      CHECK(yse_dsp_tuning_get_enabled(p) == 0x6ull);
      yse_dsp_tuning_enable_all(p);
      CHECK(yse_dsp_tuning_get_enabled(p) == ~0ull);
      yse_dsp_tuning_set_enabled(p, 0);
      e.base(14).enabled(0);
      yse_dsp_tuning_midi_note(p, 66, 100); // F#: degree (66 - 2) mod 7 = 1 on base D
      e.midiNote(66, 100);
      CHECK(yse_dsp_tuning_get_enabled(p) == e.enabled());
      CHECK(yse_dsp_tuning_get_enabled(p) == 0x2ull);
      yse_dsp_tuning_midi_note(p, 66, 0);
      CHECK(yse_dsp_tuning_get_enabled(p) == 0ull);
      float target = 7.f;
      CHECK(yse_dsp_tuning_nearest(p, 0.f, &target) == 0); // nothing enabled
      CHECK(target == 7.f);
      yse_dsp_tuning_chromatic(p);
      CHECK(yse_dsp_tuning_get_size(p) == 12);
      CHECK(yse_dsp_tuning_get_base(p) == 2);
      CHECK(yse_dsp_tuning_get_enabled(p) == ~0ull);
      DSP::tuning chrom;
      chrom.base(2).standardPitch(415.f);
      float expected = 0.f;
      REQUIRE(chrom.nearest(130.f, expected));
      CHECK(yse_dsp_tuning_nearest(p, 130.f, &target) == 1);
      CHECK(target == expected);

      // From a YSE::scale: a C major triad.
      YseScale* triad = yse_scale_create();
      yse_scale_add(triad, 60.f, 12.f);
      yse_scale_add(triad, 64.f, 12.f);
      yse_scale_add(triad, 67.f, 12.f);
      yse_dsp_tuning_set_scale(p, triad);
      YSE::scale same;
      same.add(60.f).add(64.f).add(67.f);
      DSP::tuning fromScale;
      fromScale.scale(same);
      CHECK(yse_dsp_tuning_get_size(p) == fromScale.size());
      CHECK(yse_dsp_tuning_get_base(p) == 0);
      CHECK(yse_dsp_tuning_get_enabled(p) == fromScale.enabled());
      for (unsigned i = 0; i < fromScale.size(); ++i)
        CHECK(yse_dsp_tuning_get_note(p, i) == fromScale.note(i));
      CHECK(yse_dsp_tuning_get_standard_pitch(p) == 415.f);
      yse_scale_destroy(triad);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("retune") {
      YseDspProcessor* p = yse_dsp_retune_create(YSE_DSP_PITCH_GOOD);
      DSP::retune e(DSP::pitchShifter::GOOD);
      CHECK(yse_dsp_retune_get_quality(p) == YSE_DSP_PITCH_GOOD);
      CHECK(yse_dsp_retune_get_amount(p) == 100.f);
      CHECK(yse_dsp_retune_get_ambience(p) == doctest::Approx(YSE_DSP_RETUNE_DEFAULT_AMBIENCE));
      CHECK(yse_dsp_retune_get_period(p) == YSE_DSP_RETUNE_DEFAULT_PERIOD);
      CHECK(yse_dsp_retune_get_bypass(p) == 100.f);
      CHECK(yse_dsp_retune_get_latency(p) == e.latency());
      yse_dsp_retune_set_amount(p, 150.f);
      CHECK(yse_dsp_retune_get_amount(p) == 100.f);
      yse_dsp_retune_set_amount(p, 30.f);
      CHECK(yse_dsp_retune_get_amount(p) == 30.f);
      yse_dsp_retune_set_threshold(p, -5.f);
      CHECK(yse_dsp_retune_get_threshold(p) == 0.f);
      yse_dsp_retune_set_threshold(p, 12.f);
      CHECK(yse_dsp_retune_get_threshold(p) == 12.f);
      yse_dsp_retune_set_ambience(p, 0.6f);
      CHECK(yse_dsp_retune_get_ambience(p) == 0.6f);
      yse_dsp_retune_set_slur(p, 25.f);
      CHECK(yse_dsp_retune_get_slur(p) == 25.f);
      yse_dsp_retune_set_bypass(p, 40.f);
      CHECK(yse_dsp_retune_get_bypass(p) == 40.f);
      yse_dsp_retune_set_period(p, 512);
      CHECK(yse_dsp_retune_get_period(p) == 512);
      yse_dsp_retune_set_period(p, 0);
      CHECK(yse_dsp_retune_get_period(p) == YSE_DSP_RETUNE_DEFAULT_PERIOD);
      yse_dsp_retune_set_quality(p, YSE_DSP_PITCH_BETTER);
      CHECK(yse_dsp_retune_get_quality(p) == YSE_DSP_PITCH_BETTER);
      yse_dsp_retune_set_quality(p, static_cast<YseDspPitchQuality>(9)); // ignored
      CHECK(yse_dsp_retune_get_quality(p) == YSE_DSP_PITCH_BETTER);
      yse_dsp_retune_set_enabled(p, 0);
      CHECK(yse_dsp_retune_is_enabled(p) == 0);
      CHECK(yse_dsp_retune_get_latency(p) == 0);
      yse_dsp_retune_set_pitch_detection(p, 1);
      CHECK(yse_dsp_retune_get_pitch_detection(p) == 1);
      yse_dsp_retune_set_tracker_min_frequency(p, 80.f);
      CHECK(yse_dsp_retune_get_tracker_min_frequency(p) == 80.f);
      yse_dsp_retune_set_tracker_max_frequency(p, 1500.f);
      CHECK(yse_dsp_retune_get_tracker_max_frequency(p) == 1500.f);
      yse_dsp_retune_set_tracker_size(p, 1000);
      CHECK(yse_dsp_retune_get_tracker_size(p) == 512);
      CHECK(yse_dsp_retune_get_tracker_latency(p) == 256);
      yse_dsp_retune_set_tracker_threshold(p, 0.05f);
      CHECK(yse_dsp_retune_get_tracker_threshold(p) == 0.05f);
      CHECK(yse_dsp_retune_get_frequency(p) == 0.f);
      CHECK(yse_dsp_retune_get_correction(p) == 0.f);

      // The tuning goes in and comes back as a copy.
      YseDspProcessor* t = yse_dsp_tuning_create();
      const float fifths[2] = {700.f, 0.f};
      yse_dsp_tuning_set_notes(t, fifths, 2);
      yse_dsp_tuning_set_base(t, 7);
      yse_dsp_tuning_set_standard_pitch(t, 432.f);
      yse_dsp_retune_set_tuning(p, t);
      yse_dsp_tuning_set_base(t, 1); // a later change does not reach the retune
      YseDspProcessor* back = yse_dsp_tuning_create();
      REQUIRE(yse_dsp_retune_get_tuning(p, back) == 1);
      CHECK(yse_dsp_tuning_get_base(back) == 7);
      CHECK(yse_dsp_tuning_get_size(back) == 2);
      CHECK(yse_dsp_tuning_get_note(back, 1) == 700.f);
      CHECK(yse_dsp_tuning_get_standard_pitch(back) == 432.f);
      for (YseDspProcessor* h : {p, t, back})
        yse_dsp_processor_destroy(h);
      p = yse_dsp_retune_create(static_cast<YseDspPitchQuality>(-3));
      CHECK(yse_dsp_retune_get_quality(p) == YSE_DSP_PITCH_BASIC);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("frequency shifter") {
      YseDspProcessor* p = yse_dsp_frequency_shifter_create();
      CHECK(yse_dsp_frequency_shifter_get_shift(p) == 0.f);
      yse_dsp_frequency_shifter_set_shift(p, -50.f);
      CHECK(yse_dsp_frequency_shifter_get_shift(p) == -50.f);
      yse_dsp_frequency_shifter_set_shift(p, NaN);
      CHECK(yse_dsp_frequency_shifter_get_shift(p) == -50.f);
      yse_dsp_frequency_shifter_reset_phase(p, 1.25f);
      CHECK(yse_dsp_frequency_shifter_get_phase(p) == doctest::Approx(0.25f));
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api delay: every process entry point matches the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH), expect(LENGTH);

    SUBCASE("comb, at the settings and with every signal") {
      // Distinct signals, so a swap of any two changes the output.
      const std::vector<float> delay = Ramp(LENGTH, 0.5f, 6.f);
      const std::vector<float> ffDelay = Ramp(LENGTH, 1.f, 3.f);
      const std::vector<float> fbDelay = Ramp(LENGTH, 7.f, 2.5f);
      const std::vector<float> gain = Ramp(LENGTH, 0.9f, 0.3f);
      const std::vector<float> ff = Ramp(LENGTH, -0.5f, 0.6f);
      const std::vector<float> fb = Ramp(LENGTH, 0.8f, -0.4f);

      YseDspProcessor* p = yse_dsp_comb_create(20.f, 48000);
      DSP::comb e(20.f, 48000);
      yse_dsp_comb_set_delay(p, 2.5f);
      yse_dsp_comb_set_gain(p, 0.6f);
      yse_dsp_comb_set_feedforward(p, 0.4f);
      yse_dsp_comb_set_feedback(p, 0.7f);
      e.delay(2.5f).gain(0.6f).feedforward(0.4f).feedback(0.7f);
      DSP::buffer a(BLOCK), b(BLOCK), c(BLOCK), d(BLOCK), f(BLOCK), g(BLOCK);

      REQUIRE(yse_dsp_comb_process(p, in.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, in, o, n)), expect, o, n); });
      CheckSame(out, expect);

      REQUIRE(yse_dsp_comb_process_signals(p, in.data(), delay.data(), gain.data(), ff.data(),
                                           fb.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Put(e(Stage(a, in, o, n), Stage(b, delay, o, n), Stage(c, gain, o, n), Stage(d, ff, o, n),
              Stage(f, fb, o, n)),
            expect, o, n);
      });
      CheckSame(out, expect);
      CHECK(yse_dsp_comb_get_gain(p) == e.gain());
      CHECK(yse_dsp_comb_get_feedback_delay(p) == e.feedbackDelay());

      REQUIRE(yse_dsp_comb_process_teeth(p, in.data(), ffDelay.data(), fbDelay.data(), gain.data(),
                                         ff.data(), fb.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Put(e(Stage(a, in, o, n), Stage(b, ffDelay, o, n), Stage(c, fbDelay, o, n),
              Stage(d, gain, o, n), Stage(f, ff, o, n), Stage(g, fb, o, n)),
            expect, o, n);
      });
      CheckSame(out, expect);
      CHECK(yse_dsp_comb_get_feedforward_delay(p) == e.feedforwardDelay());
      CHECK(yse_dsp_comb_get_feedback_delay(p) == e.feedbackDelay());
      CHECK(Moves(out));

      // In place.
      std::vector<float> io = in;
      REQUIRE(yse_dsp_comb_process(p, io.data(), io.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, in, o, n)), expect, o, n); });
      CheckSame(io, expect);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("delay line and taps, block by block") {
      const std::vector<float> src = Signal(40 * BLOCK + 37);
      const unsigned total = static_cast<unsigned>(src.size());
      const std::vector<float> moving = Ramp(total, 3.f, 25.f);
      YseDspProcessor* line = yse_dsp_delay_line_create(50.f, 48000);
      YseDspProcessor* before = yse_dsp_delay_tap_create();
      YseDspProcessor* after = yse_dsp_delay_tap_create();
      DSP::delayLine eLine(50.f, 48000);
      DSP::delayTap eBefore, eAfter;
      DSP::buffer staged(BLOCK), delays(BLOCK);
      std::vector<float> fixedOut(total), signalOut(total), fixedExpect(total), signalExpect(total);

      Blocks(total, [&](unsigned o, unsigned n) {
        // The fixed tap reads before the write, the moving one after.
        yse_dsp_delay_line_begin_block(line);
        REQUIRE(yse_dsp_delay_tap_process(before, line, 7.f, fixedOut.data() + o, n) == n);
        REQUIRE(yse_dsp_delay_line_write(line, src.data() + o, n) == n);
        REQUIRE(yse_dsp_delay_tap_process_signal(after, line, moving.data() + o,
                                                 signalOut.data() + o, n) == n);
        eLine.beginBlock();
        Put(eBefore(eLine, 7.f, n), fixedExpect, o, n);
        eLine.write(Stage(staged, src, o, n));
        Put(eAfter(eLine, Stage(delays, moving, o, n)), signalExpect, o, n);
      });
      CheckSame(fixedOut, fixedExpect);
      CheckSame(signalOut, signalExpect);
      CHECK(Moves(fixedOut));
      CHECK(Moves(signalOut));

      // Frozen, the line loops what it holds.
      yse_dsp_delay_line_set_frozen(line, 1);
      eLine.freeze(true);
      std::vector<float> frozen(BLOCK), frozenExpect(BLOCK);
      for (unsigned i = 0; i < 3; ++i) {
        yse_dsp_delay_line_begin_block(line);
        yse_dsp_delay_line_write(line, src.data(), BLOCK);
        REQUIRE(yse_dsp_delay_tap_process(before, line, 10.f, frozen.data(), BLOCK) == BLOCK);
        eLine.beginBlock();
        eLine.write(Stage(staged, src, 0, BLOCK));
        Put(eBefore(eLine, 10.f, BLOCK), frozenExpect, 0, BLOCK);
        CheckSame(frozen, frozenExpect);
      }
      // A tap outlives its line: destroy the line first.
      yse_dsp_processor_destroy(line);
      yse_dsp_processor_destroy(before);
      yse_dsp_processor_destroy(after);
    }

    SUBCASE("sample delay, with a ramp and with a delay signal") {
      const std::vector<float> delay = Ramp(LENGTH, 2.f, 300.f);
      YseDspProcessor* p = yse_dsp_sample_delay_create(1000);
      DSP::sampleDelay e(1000);
      yse_dsp_sample_delay_set_ramp(p, 2.f);
      yse_dsp_sample_delay_set_delay(p, 17.f);
      e.ramp(2.f).delay(17.f);
      DSP::buffer a(BLOCK), b(BLOCK);
      REQUIRE(yse_dsp_sample_delay_process(p, in.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, in, o, n)), expect, o, n); });
      CheckSame(out, expect);
      yse_dsp_sample_delay_set_delay_ms(p, 3.f);
      e.delayMs(3.f);
      REQUIRE(yse_dsp_sample_delay_process(p, in.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) { Put(e(Stage(a, in, o, n)), expect, o, n); });
      CheckSame(out, expect);
      CHECK(yse_dsp_sample_delay_is_ramping(p) == (e.ramping() ? 1 : 0));
      REQUIRE(yse_dsp_sample_delay_process_signal(p, in.data(), delay.data(), out.data(), LENGTH) ==
              LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        Put(e(Stage(a, in, o, n), Stage(b, delay, o, n)), expect, o, n);
      });
      CheckSame(out, expect);
      CHECK(Moves(out));
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("pitch shifter, granular and phase vocoder") {
      const std::vector<float> tone = Sine(LONG, 330.f);
      const std::vector<float> shift = Ramp(LONG, -300.f, 500.f);
      std::vector<float> o1(LONG), e1(LONG);
      for (YseDspPitchQuality q : {YSE_DSP_PITCH_BASIC, YSE_DSP_PITCH_BETTER}) {
        INFO("quality " << static_cast<int>(q));
        YseDspProcessor* p = yse_dsp_pitch_shifter_create(q);
        DSP::pitchShifter e(static_cast<DSP::pitchShifter::QUALITY>(q));
        yse_dsp_pitch_shifter_set_ratio(p, 1.5f);
        e.ratio(1.5f);
        DSP::buffer a(BLOCK), b(BLOCK);
        REQUIRE(yse_dsp_pitch_shifter_process(p, tone.data(), o1.data(), LONG) == LONG);
        Blocks(LONG, [&](unsigned o, unsigned n) { Put(e(Stage(a, tone, o, n)), e1, o, n); });
        CheckSame(o1, e1);
        CHECK(Moves(o1));
        CHECK(yse_dsp_pitch_shifter_get_latency(p) == e.latency());
        yse_dsp_pitch_shifter_set_uses_cents(p, 1);
        e.usesCents(true);
        REQUIRE(yse_dsp_pitch_shifter_process_shift(p, tone.data(), shift.data(), o1.data(),
                                                    LONG) == LONG);
        Blocks(LONG, [&](unsigned o, unsigned n) {
          Put(e(Stage(a, tone, o, n), Stage(b, shift, o, n)), e1, o, n);
        });
        CheckSame(o1, e1);
        yse_dsp_processor_destroy(p);
      }
    }

    SUBCASE("retune, toward the tuning and with a lock and a detune") {
      // A tone between two notes, so there is a correction to make.
      const std::vector<float> tone = Sine(LONG, 452.f, 0.4f);
      std::vector<float> lock(LONG, 0.f);
      for (unsigned i = LONG / 2; i < LONG; ++i)
        lock[i] = 500.f;
      const std::vector<float> detune = Ramp(LONG, -40.f, 60.f);
      std::vector<float> o1(LONG), p1(LONG), e1(LONG), ep(LONG);

      YseDspProcessor* tn = yse_dsp_tuning_create();
      const float whole[5] = {200.f, 400.f, 600.f, 800.f, 1000.f};
      yse_dsp_tuning_set_notes(tn, whole, 5);
      yse_dsp_tuning_set_base(tn, 1);
      YseDspProcessor* p = yse_dsp_retune_create(YSE_DSP_PITCH_BASIC);
      yse_dsp_retune_set_tuning(p, tn);
      yse_dsp_retune_set_pitch_detection(p, 1);
      yse_dsp_retune_set_slur(p, 5.f);
      DSP::retune e(DSP::pitchShifter::BASIC);
      DSP::tuning t;
      t.notes(whole, 5).base(1);
      e.notes(t).pitchDetection(true).slur(5.f);
      DSP::buffer a(BLOCK), b(BLOCK), c(BLOCK);

      REQUIRE(yse_dsp_retune_process(p, tone.data(), o1.data(), p1.data(), LONG) == LONG);
      Blocks(LONG, [&](unsigned o, unsigned n) {
        Put(e(Stage(a, tone, o, n)), e1, o, n);
        Put(e.pitch(), ep, o, n);
      });
      CheckSame(o1, e1);
      CheckSame(p1, ep);
      CHECK(Moves(p1));
      CHECK(yse_dsp_retune_get_frequency(p) == e.frequency());
      CHECK(yse_dsp_retune_get_frequency(p) > 0.f);
      CHECK(yse_dsp_retune_get_correction(p) == e.correction());
      CHECK(yse_dsp_retune_get_correction(p) != 0.f);
      CHECK(yse_dsp_retune_get_applied(p) == e.applied());
      CHECK(yse_dsp_retune_get_sibilance(p) == e.sibilance());
      CHECK(yse_dsp_retune_get_latency(p) == e.latency());

      REQUIRE(yse_dsp_retune_process_lock(p, tone.data(), lock.data(), detune.data(), o1.data(),
                                          p1.data(), LONG) == LONG);
      Blocks(LONG, [&](unsigned o, unsigned n) {
        Put(e(Stage(a, tone, o, n), Stage(b, lock, o, n), Stage(c, detune, o, n)), e1, o, n);
        Put(e.pitch(), ep, o, n);
      });
      CheckSame(o1, e1);
      CheckSame(p1, ep);
      CHECK(yse_dsp_retune_get_correction(p) == e.correction());
      CHECK(yse_dsp_retune_get_applied(p) == e.applied());

      // reset starts over.
      yse_dsp_retune_reset(p);
      e.reset();
      CHECK(yse_dsp_retune_get_frequency(p) == 0.f);
      yse_dsp_processor_destroy(p);
      yse_dsp_processor_destroy(tn);
    }

    SUBCASE("frequency shifter, both outputs") {
      const std::vector<float> shift = Ramp(LENGTH, -200.f, 300.f);
      std::vector<float> up(LENGTH), down(LENGTH), eUp(LENGTH), eDown(LENGTH);
      YseDspProcessor* p = yse_dsp_frequency_shifter_create();
      DSP::frequencyShifter e;
      yse_dsp_frequency_shifter_set_shift(p, 150.f);
      e.shift(150.f);
      DSP::buffer a(BLOCK), b(BLOCK);
      REQUIRE(yse_dsp_frequency_shifter_process(p, in.data(), up.data(), down.data(), LENGTH) ==
              LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        e(Stage(a, in, o, n));
        Put(e.up(), eUp, o, n);
        Put(e.down(), eDown, o, n);
      });
      CheckSame(up, eUp);
      CheckSame(down, eDown);
      CHECK(yse_dsp_frequency_shifter_get_phase(p) == e.phase());
      REQUIRE(yse_dsp_frequency_shifter_process_shift(p, in.data(), shift.data(), up.data(),
                                                      down.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        e(Stage(a, in, o, n), Stage(b, shift, o, n));
        Put(e.up(), eUp, o, n);
        Put(e.down(), eDown, o, n);
      });
      CheckSame(up, eUp);
      CheckSame(down, eDown);
      CHECK(yse_dsp_frequency_shifter_get_shift(p) == e.shift());
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api delay: the per-sample calls match the engine's") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(300);

    YseDspProcessor* cb = yse_dsp_comb_create(20.f, 48000);
    DSP::comb eCb(20.f, 48000);
    yse_dsp_comb_set_delay(cb, 1.3f);
    yse_dsp_comb_set_gain(cb, 0.5f);
    yse_dsp_comb_set_feedback(cb, 0.6f);
    eCb.delay(1.3f).gain(0.5f).feedback(0.6f);
    YseDspProcessor* sd = yse_dsp_sample_delay_create(100);
    DSP::sampleDelay eSd(100);
    yse_dsp_sample_delay_set_delay(sd, 9.f);
    eSd.delay(9.f);
    YseDspProcessor* fs = yse_dsp_frequency_shifter_create();
    DSP::frequencyShifter eFs;
    yse_dsp_frequency_shifter_set_shift(fs, 700.f);
    eFs.shift(700.f);

    for (float x : in) {
      CHECK(Same(yse_dsp_comb_process_sample(cb, x), eCb.process(x)));
      CHECK(Same(yse_dsp_sample_delay_process_sample(sd, x), eSd.process(x)));
      float up = 0.f, down = 0.f;
      yse_dsp_frequency_shifter_process_sample(fs, x, &up, &down);
      const DSP::frequencyShifter::outputs y = eFs.process(x);
      CHECK(Same(up, y.up));
      CHECK(Same(down, y.down));
    }
    // One output alone.
    float down = 7.f;
    yse_dsp_frequency_shifter_process_sample(fs, 0.5f, nullptr, &down);
    CHECK(Same(down, eFs.process(0.5f).down));

    // clear silences the delays on both sides.
    yse_dsp_comb_clear(cb);
    eCb.clear();
    yse_dsp_sample_delay_clear(sd);
    eSd.clear();
    yse_dsp_frequency_shifter_clear(fs);
    eFs.clear();
    for (unsigned i = 0; i < 20; ++i) {
      CHECK(Same(yse_dsp_comb_process_sample(cb, 0.f), eCb.process(0.f)));
      CHECK(Same(yse_dsp_sample_delay_process_sample(sd, 0.f), eSd.process(0.f)));
    }
    for (YseDspProcessor* p : {cb, sd, fs})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api delay: every call but a constructor allocates nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LONG);
    const std::vector<float> two = Ramp(LONG, 1.f, 5.f);
    std::vector<float> o1(LONG), o2(LONG);
    const float notes[3] = {200.f, 700.f, 900.f};
    float target = 0.f, up = 0.f, down = 0.f;

    std::vector<YseDspProcessor*> all;
    for (const Named& c : AllCtors())
      all.push_back(c.make());
    YseDspProcessor* cb = all[0];
    YseDspProcessor* line = all[1];
    YseDspProcessor* tap = all[2];
    YseDspProcessor* sd = all[3];
    YseDspProcessor* ps = all[4];
    YseDspProcessor* tn = all[5];
    YseDspProcessor* rt = all[6];
    YseDspProcessor* fs = all[7];
    YseScale* scale = yse_scale_create();
    yse_scale_add(scale, 60.f, 12.f);
    yse_scale_add(scale, 63.f, 12.f);

    {
      TestHelpers::ProbeScope probe;
      yse_dsp_comb_set_delay(cb, 2.f);
      yse_dsp_comb_set_feedforward_delay(cb, 1.f);
      yse_dsp_comb_set_feedback_delay(cb, 3.f);
      yse_dsp_comb_set_gain(cb, 0.5f);
      yse_dsp_comb_set_feedforward(cb, 0.5f);
      yse_dsp_comb_set_feedback(cb, 0.5f);
      (void)yse_dsp_comb_get_capacity(cb);
      (void)yse_dsp_comb_get_feedback_samples(cb);
      yse_dsp_comb_process(cb, in.data(), o1.data(), LONG);
      yse_dsp_comb_process_signals(cb, in.data(), two.data(), two.data(), two.data(), two.data(),
                                   o1.data(), LONG);
      yse_dsp_comb_process_teeth(cb, in.data(), two.data(), two.data(), two.data(), two.data(),
                                 two.data(), o1.data(), LONG);
      (void)yse_dsp_comb_process_sample(cb, 0.3f);
      yse_dsp_comb_clear(cb);

      yse_dsp_delay_line_set_maximum_delay(line, 30.f);
      for (unsigned i = 0; i < 10; ++i) {
        yse_dsp_delay_line_begin_block(line);
        yse_dsp_delay_tap_process(tap, line, 5.f, o1.data(), BLOCK);
        yse_dsp_delay_line_write(line, in.data() + i * BLOCK, BLOCK);
        yse_dsp_delay_tap_process_signal(tap, line, two.data(), o2.data(), BLOCK);
      }
      yse_dsp_delay_line_set_frozen(line, 1);
      yse_dsp_delay_line_begin_block(line);
      yse_dsp_delay_line_write(line, in.data(), 37);
      yse_dsp_delay_line_clear(line);
      (void)yse_dsp_delay_line_get_capacity(line);

      yse_dsp_sample_delay_set_maximum_delay(sd, 500);
      yse_dsp_sample_delay_set_ramp(sd, 3.f);
      yse_dsp_sample_delay_set_delay(sd, 40.f);
      yse_dsp_sample_delay_process(sd, in.data(), o1.data(), LONG);
      yse_dsp_sample_delay_set_delay_ms(sd, 2.f);
      yse_dsp_sample_delay_process_signal(sd, in.data(), two.data(), o1.data(), LONG);
      (void)yse_dsp_sample_delay_process_sample(sd, 0.3f);
      (void)yse_dsp_sample_delay_get_delay_samples(sd);
      yse_dsp_sample_delay_clear(sd);

      yse_dsp_pitch_shifter_set_ratio(ps, 1.2f);
      yse_dsp_pitch_shifter_set_cents(ps, 300.f);
      yse_dsp_pitch_shifter_set_uses_cents(ps, 1);
      yse_dsp_pitch_shifter_set_constant_latency(ps, 1);
      yse_dsp_pitch_shifter_process(ps, in.data(), o1.data(), LONG);
      yse_dsp_pitch_shifter_process_shift(ps, in.data(), two.data(), o1.data(), LONG);
      yse_dsp_pitch_shifter_set_quality(ps, YSE_DSP_PITCH_BEST);
      yse_dsp_pitch_shifter_process(ps, in.data(), o1.data(), LONG);
      yse_dsp_pitch_shifter_set_enabled(ps, 0);
      yse_dsp_pitch_shifter_set_enabled(ps, 1);
      (void)yse_dsp_pitch_shifter_get_latency(ps);
      (void)yse_dsp_pitch_shifter_cents_to_ratio(100.f);
      yse_dsp_pitch_shifter_reset(ps);

      (void)yse_dsp_tuning_ratio_to_cents(1.5f);
      yse_dsp_tuning_set_standard_pitch(tn, 442.f);
      yse_dsp_tuning_set_notes(tn, notes, 3);
      yse_dsp_tuning_set_base(tn, 4);
      yse_dsp_tuning_set_enabled(tn, 0x3ull);
      yse_dsp_tuning_enable(tn, 2, 1);
      yse_dsp_tuning_midi_note(tn, 70, 90);
      yse_dsp_tuning_enable_all(tn);
      yse_dsp_tuning_nearest(tn, 33.f, &target);
      yse_dsp_tuning_set_scale(tn, scale);
      yse_dsp_tuning_chromatic(tn);

      yse_dsp_retune_set_tuning(rt, tn);
      yse_dsp_retune_get_tuning(rt, tn);
      yse_dsp_retune_set_amount(rt, 80.f);
      yse_dsp_retune_set_threshold(rt, 5.f);
      yse_dsp_retune_set_ambience(rt, 0.4f);
      yse_dsp_retune_set_slur(rt, 10.f);
      yse_dsp_retune_set_bypass(rt, 50.f);
      yse_dsp_retune_set_period(rt, 128);
      yse_dsp_retune_set_pitch_detection(rt, 1);
      yse_dsp_retune_set_tracker_min_frequency(rt, 60.f);
      yse_dsp_retune_set_tracker_max_frequency(rt, 2000.f);
      yse_dsp_retune_set_tracker_size(rt, 1024);
      yse_dsp_retune_set_tracker_threshold(rt, 0.02f);
      yse_dsp_retune_process(rt, in.data(), o1.data(), o2.data(), LONG);
      yse_dsp_retune_process_lock(rt, in.data(), two.data(), two.data(), o1.data(), o2.data(),
                                  LONG);
      yse_dsp_retune_set_quality(rt, YSE_DSP_PITCH_BETTER);
      yse_dsp_retune_process(rt, in.data(), o1.data(), nullptr, LONG);
      yse_dsp_retune_set_enabled(rt, 0);
      yse_dsp_retune_set_enabled(rt, 1);
      (void)yse_dsp_retune_get_latency(rt);
      (void)yse_dsp_retune_get_applied(rt);
      yse_dsp_retune_reset(rt);

      yse_dsp_frequency_shifter_set_shift(fs, 30.f);
      yse_dsp_frequency_shifter_process(fs, in.data(), o1.data(), o2.data(), LONG);
      yse_dsp_frequency_shifter_process_shift(fs, in.data(), two.data(), o1.data(), o2.data(),
                                              LONG);
      yse_dsp_frequency_shifter_process_sample(fs, 0.2f, &up, &down);
      yse_dsp_frequency_shifter_reset_phase(fs, 0.5f);
      yse_dsp_frequency_shifter_clear(fs);

      // A refused call (wrong class) is allocation-free too.
      yse_dsp_comb_process(fs, in.data(), o1.data(), LONG);
      yse_dsp_delay_tap_process(tap, tap, 5.f, o1.data(), BLOCK);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }

    yse_scale_destroy(scale);
    for (YseDspProcessor* p : all)
      yse_dsp_processor_destroy(p);
  }

} // TEST_SUITE("dsp")
