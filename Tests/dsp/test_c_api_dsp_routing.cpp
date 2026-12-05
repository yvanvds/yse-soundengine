// C-API tests for the signal routing classes of the MSP port (issue #1305):
// yse_c/yse_dsp_routing.h (signalSelector, mixMatrix, voiceAllocator), on the
// shared YseDspProcessor handle of #1173.
//
// The DSP itself is covered by each class's own suite (test_signal_selector,
// test_mix_matrix, test_voice_allocator). What these cases pin is the bridge:
//
//   * Ownership — every constructor pairs with yse_dsp_processor_destroy, and
//     destroy frees the size that was allocated (the planar classes build
//     their staging after the object, inside the same barrier).
//   * The class check — a handle of another class is treated like NULL.
//   * NULL handles and NULL arrays — 0 / no-op, and nothing is written.
//   * Round-trips — every setter / getter pair, the enum setter given a value
//     out of range, and the allocator's flag arrays.
//   * Parity — every process entry point produces exactly what the engine
//     class produces when driven directly in 128-sample blocks, for a length
//     that is not a multiple of 128: planar inputs with NULL entries and a
//     count below the class's channels, planar outputs past them, and the
//     no-input-at-all case that the bridge stages as one silent input.
//   * Mutation — a ramp, a gain or a flag that changes the result changes it.
//   * Real-time safety — every call but a constructor allocates nothing.
//
// No engine session is needed: the classes are plain objects that read the
// global SAMPLERATE, which the C and C++ sides here share. Every case pins it
// to 48 kHz: the ramp times assume it.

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
#include "yse_c/yse_dsp_filters.h"
#include "yse_c/yse_dsp_processor.h"
#include "yse_c/yse_dsp_routing.h"

#include "dsp/buffer.hpp"
#include "dsp/routing/mixMatrix.hpp"
#include "dsp/routing/signalSelector.hpp"
#include "dsp/routing/voiceAllocator.hpp"
#include "headers/constants.hpp"

namespace {
  namespace DSP = YSE::DSP;
  constexpr unsigned BLOCK = YSE::STANDARD_BUFFERSIZE;
  // Not a multiple of the block size: the last block is short.
  constexpr unsigned LENGTH = 3 * BLOCK + 37;
  const float NaN = std::numeric_limits<float>::quiet_NaN();

  // A deterministic, broadband test signal.
  std::vector<float> Signal(unsigned length, unsigned seed = 12345u) {
    std::vector<float> v(length);
    unsigned state = seed;
    for (unsigned i = 0; i < length; ++i) {
      state = state * 1103515245u + 12345u;
      const float noise = static_cast<float>((state >> 9) & 0xFFFF) / 32768.f - 1.f;
      v[i] = 0.5f * std::sin(0.05f * static_cast<float>(i)) + 0.5f * noise;
    }
    return v;
  }

  // A control signal that steps through `values`, one step per `hold` samples.
  std::vector<float> Steps(unsigned length, const std::vector<float>& values, unsigned hold) {
    std::vector<float> v(length);
    for (unsigned i = 0; i < length; ++i)
      v[i] = values[(i / hold) % values.size()];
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

  DSP::buffer& Zero(DSP::buffer& b, unsigned n) {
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

  bool AllEqual(const std::vector<float>& v, float value) {
    return std::all_of(v.begin(), v.end(), [&](float x) { return Same(x, value); });
  }

  bool Differ(const std::vector<float>& a, const std::vector<float>& b) {
    for (std::size_t i = 0; i < a.size(); ++i)
      if (!Same(a[i], b[i])) return true;
    return false;
  }

  using Ctor = std::function<YseDspProcessor*()>;
  struct Named {
    const char* name;
    Ctor make;
  };

  std::vector<Named> AllCtors() {
    return {
        {"signal_selector", [] { return yse_dsp_signal_selector_create(4, 1); }},
        {"mix_matrix", [] { return yse_dsp_mix_matrix_create(3, 2, 1.f); }},
        {"voice_allocator", [] { return yse_dsp_voice_allocator_create(8); }},
    };
  }

  // The engine's input pointers for a planar host call, as the bridge builds
  // them: a present channel staged, an absent one NULL, and input 0 a silent
  // block when nothing is present.
  DSP::buffer* const* Point(std::vector<DSP::buffer>& staged, std::vector<DSP::buffer*>& ptrs,
                            const std::vector<const float*>& in, unsigned o, unsigned n) {
    bool any = false;
    for (std::size_t c = 0; c < ptrs.size(); ++c) {
      const float* src = c < in.size() ? in[c] : nullptr;
      if (src == nullptr) {
        ptrs[c] = nullptr;
        continue;
      }
      staged[c].resize(n);
      std::memcpy(staged[c].getPtr(), src + o, sizeof(float) * n);
      ptrs[c] = &staged[c];
      any = true;
    }
    if (!any) ptrs[0] = &Zero(staged[0], n);
    return ptrs.data();
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("c api routing: every constructor pairs with destroy and frees what it allocated") {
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
    // The constructors' clamps.
    YseDspProcessor* s = yse_dsp_signal_selector_create(0, 0);
    YseDspProcessor* m = yse_dsp_mix_matrix_create(1000, 0, 1.f);
    YseDspProcessor* v = yse_dsp_voice_allocator_create(-3);
    CHECK(yse_dsp_signal_selector_get_channels(s) == 1);
    CHECK(yse_dsp_mix_matrix_get_inputs(m) == YSE_DSP_MIX_MATRIX_MAX_CHANNELS);
    CHECK(yse_dsp_mix_matrix_get_outputs(m) == 1);
    CHECK(yse_dsp_voice_allocator_get_capacity(v) == 1);
    for (YseDspProcessor* p : {s, m, v})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api routing: a handle of another class is refused like NULL") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspProcessor* sel = yse_dsp_signal_selector_create(3, 2);
    YseDspProcessor* mat = yse_dsp_mix_matrix_create(2, 2, 1.f);
    yse_dsp_mix_matrix_set(mat, 0, 1, 0.5f);
    YseDspProcessor* va = yse_dsp_voice_allocator_create(4);
    yse_dsp_voice_allocator_set_voices(va, 3);
    YseDspProcessor* lp = yse_dsp_lores_create();
    REQUIRE(sel != nullptr);
    REQUIRE(mat != nullptr);
    REQUIRE(va != nullptr);
    REQUIRE(lp != nullptr);

    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f), extra(LENGTH, 7.f);
    const float* ins[2] = {in.data(), in.data()};
    float* outs[2] = {out.data(), extra.data()};
    int voices[4] = {7, 7, 7, 7};
    YseDspVoiceAllocation a{7, 7, 7};

    for (YseDspProcessor* wrong : {mat, va, lp}) {
      yse_dsp_signal_selector_set_open(wrong, 1);
      yse_dsp_signal_selector_next(wrong);
      yse_dsp_signal_selector_set_ramp_time(wrong, 5.f);
      yse_dsp_signal_selector_set_step_mode(wrong, 1);
      CHECK(yse_dsp_signal_selector_get_channels(wrong) == 0);
      CHECK(yse_dsp_signal_selector_get_open(wrong) == 0);
      CHECK(yse_dsp_signal_selector_get_gain(wrong, 1) == 0.f);
      CHECK(yse_dsp_signal_selector_select(wrong, ins, 2, out.data(), LENGTH) == 0);
      CHECK(yse_dsp_signal_selector_select_signal(wrong, ins, 2, in.data(), out.data(), LENGTH) ==
            0);
      CHECK(yse_dsp_signal_selector_route(wrong, in.data(), outs, 2, LENGTH) == 0);
      CHECK(yse_dsp_signal_selector_route_signal(wrong, in.data(), in.data(), outs, 2, LENGTH) ==
            0);
    }
    for (YseDspProcessor* wrong : {sel, va, lp}) {
      yse_dsp_mix_matrix_set(wrong, 0, 0, 1.f);
      yse_dsp_mix_matrix_connect(wrong, 1, 1);
      yse_dsp_mix_matrix_clear(wrong);
      yse_dsp_mix_matrix_set_exclusive(wrong, YSE_DSP_MIX_EXCLUSIVE_BOTH);
      CHECK(yse_dsp_mix_matrix_get_inputs(wrong) == 0);
      CHECK(yse_dsp_mix_matrix_get_target(wrong, 0, 1) == 0.f);
      CHECK(yse_dsp_mix_matrix_get_exclusive(wrong) == YSE_DSP_MIX_EXCLUSIVE_OFF);
      CHECK(yse_dsp_mix_matrix_is_ramping(wrong) == 0);
      CHECK(yse_dsp_mix_matrix_process(wrong, ins, 2, outs, 2, LENGTH) == 0);
    }
    for (YseDspProcessor* wrong : {sel, mat, lp}) {
      yse_dsp_voice_allocator_set_voices(wrong, 1);
      yse_dsp_voice_allocator_set_steal(wrong, 1);
      yse_dsp_voice_allocator_touch(wrong, 0);
      yse_dsp_voice_allocator_release(wrong, 0);
      yse_dsp_voice_allocator_reset(wrong);
      CHECK(yse_dsp_voice_allocator_get_capacity(wrong) == 0);
      CHECK(yse_dsp_voice_allocator_choose(wrong, nullptr, nullptr, 0) == YSE_DSP_VOICE_NONE);
      CHECK(yse_dsp_voice_allocator_note_on(wrong, 60, nullptr, nullptr, 0, &a) ==
            YSE_DSP_VOICE_NONE);
      CHECK(a.voice == YSE_DSP_VOICE_NONE);
      CHECK(a.stolen == 0);
      CHECK(yse_dsp_voice_allocator_note_off(wrong, 60) == YSE_DSP_VOICE_NONE);
      CHECK(yse_dsp_voice_allocator_release_all(wrong, voices, nullptr, 4) == 0);
      CHECK(yse_dsp_voice_allocator_get_pitch(wrong, 0) == -1);
      CHECK(yse_dsp_voice_allocator_holds(wrong, 0) == 0);
    }
    CHECK(AllEqual(out, 7.f));
    CHECK(AllEqual(extra, 7.f));
    CHECK(voices[0] == 7);

    // The real classes kept their state.
    CHECK(yse_dsp_signal_selector_get_open(sel) == 2);
    CHECK(yse_dsp_signal_selector_get_ramp_time(sel) == 0.f);
    CHECK(yse_dsp_mix_matrix_get_target(mat, 0, 1) == 0.5f);
    CHECK(yse_dsp_voice_allocator_get_voices(va) == 3);
    CHECK(yse_dsp_voice_allocator_get_steal(va) == 0);

    for (YseDspProcessor* p : {sel, mat, va, lp})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api routing: NULL handles and NULL arrays are no-ops that write nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH, 7.f);
    const float* ins[1] = {in.data()};
    float* outs[1] = {out.data()};

    yse_dsp_processor_destroy(nullptr);
    CHECK(yse_dsp_signal_selector_select(nullptr, ins, 1, out.data(), LENGTH) == 0);
    CHECK(yse_dsp_signal_selector_get_channels(nullptr) == 0);
    CHECK(yse_dsp_mix_matrix_process(nullptr, ins, 1, outs, 1, LENGTH) == 0);
    CHECK(yse_dsp_mix_matrix_get_gain(nullptr, 0, 0) == 0.f);
    CHECK(yse_dsp_voice_allocator_note_on(nullptr, 60, nullptr, nullptr, 0, nullptr) ==
          YSE_DSP_VOICE_NONE);
    CHECK(yse_dsp_voice_allocator_get_held(nullptr) == 0);
    yse_dsp_signal_selector_set_open(nullptr, 1);
    yse_dsp_mix_matrix_set(nullptr, 0, 0, 1.f);
    yse_dsp_voice_allocator_reset(nullptr);

    YseDspProcessor* sel = yse_dsp_signal_selector_create(2, 1);
    YseDspProcessor* mat = yse_dsp_mix_matrix_create(1, 1, 1.f);
    CHECK(yse_dsp_signal_selector_select(sel, nullptr, 1, out.data(), LENGTH) == 0);
    CHECK(yse_dsp_signal_selector_select(sel, ins, 1, nullptr, LENGTH) == 0);
    CHECK(yse_dsp_signal_selector_select_signal(sel, ins, 1, nullptr, out.data(), LENGTH) == 0);
    CHECK(yse_dsp_signal_selector_route(sel, nullptr, outs, 1, LENGTH) == 0);
    CHECK(yse_dsp_signal_selector_route(sel, in.data(), nullptr, 1, LENGTH) == 0);
    CHECK(yse_dsp_signal_selector_route_signal(sel, in.data(), nullptr, outs, 1, LENGTH) == 0);
    CHECK(yse_dsp_mix_matrix_process(mat, nullptr, 1, outs, 1, LENGTH) == 0);
    CHECK(yse_dsp_mix_matrix_process(mat, ins, 1, nullptr, 1, LENGTH) == 0);
    CHECK(AllEqual(out, 7.f));
    // A length of 0 is a call that does nothing.
    CHECK(yse_dsp_mix_matrix_process(mat, ins, 1, outs, 1, 0) == 0);
    CHECK(AllEqual(out, 7.f));
    // NULL output entries are skipped.
    float* none[1] = {nullptr};
    CHECK(yse_dsp_mix_matrix_process(mat, ins, 1, none, 1, LENGTH) == LENGTH);
    CHECK(yse_dsp_signal_selector_route(sel, in.data(), none, 1, LENGTH) == LENGTH);
    yse_dsp_processor_destroy(sel);
    yse_dsp_processor_destroy(mat);
  }

  TEST_CASE("c api routing: setters and getters round-trip") {
    TestHelpers::ScopedSampleRate rate(48000);

    SUBCASE("signalSelector") {
      YseDspProcessor* p = yse_dsp_signal_selector_create(4, 9);
      CHECK(yse_dsp_signal_selector_get_channels(p) == 4);
      CHECK(yse_dsp_signal_selector_get_open(p) == 4); // above the count: the last
      CHECK(yse_dsp_signal_selector_get_gain(p, 4) == 1.f);
      CHECK(yse_dsp_signal_selector_get_gain(p, 1) == 0.f);
      CHECK(yse_dsp_signal_selector_get_gain(p, 9) == 0.f);
      yse_dsp_signal_selector_set_open(p, -2);
      CHECK(yse_dsp_signal_selector_get_open(p) == 0);
      yse_dsp_signal_selector_next(p);
      CHECK(yse_dsp_signal_selector_get_open(p) == 1);
      yse_dsp_signal_selector_set_open(p, 4);
      yse_dsp_signal_selector_next(p);
      CHECK(yse_dsp_signal_selector_get_open(p) == 1);
      yse_dsp_signal_selector_set_ramp_time(p, 12.5f);
      CHECK(yse_dsp_signal_selector_get_ramp_time(p) == 12.5f);
      yse_dsp_signal_selector_set_ramp_time(p, -3.f);
      CHECK(yse_dsp_signal_selector_get_ramp_time(p) == 0.f);
      yse_dsp_signal_selector_set_ramp_time(p, 4.f);
      yse_dsp_signal_selector_set_ramp_time(p, NaN); // ignored
      CHECK(yse_dsp_signal_selector_get_ramp_time(p) == 4.f);
      yse_dsp_signal_selector_set_step_mode(p, 7);
      CHECK(yse_dsp_signal_selector_get_step_mode(p) == 1);
      yse_dsp_signal_selector_set_step_mode(p, 0);
      CHECK(yse_dsp_signal_selector_get_step_mode(p) == 0);
      yse_dsp_processor_destroy(p);

      // The handle-free helpers are the engine's.
      for (float v : {-1.f, 0.f, 0.99f, 1.f, 2.7f, 99.f, NaN})
        CHECK(yse_dsp_signal_selector_channel(v, 5) == DSP::signalSelector::Channel(v, 5));
      for (int open : {-1, 0, 1, 4, 5, 9})
        CHECK(yse_dsp_signal_selector_next_channel(open, 5) == DSP::signalSelector::Next(open, 5));
    }

    SUBCASE("mixMatrix") {
      YseDspProcessor* p = yse_dsp_mix_matrix_create(3, 2, 0.8f);
      CHECK(yse_dsp_mix_matrix_get_inputs(p) == 3);
      CHECK(yse_dsp_mix_matrix_get_outputs(p) == 2);
      CHECK(yse_dsp_mix_matrix_get_default_gain(p) == 0.8f);
      CHECK(yse_dsp_mix_matrix_get_ramp_time(p) == YSE_DSP_MIX_MATRIX_DEFAULT_RAMP);
      CHECK(yse_dsp_mix_matrix_get_exclusive(p) == YSE_DSP_MIX_EXCLUSIVE_OFF);
      yse_dsp_mix_matrix_connect(p, 2, 1);
      CHECK(yse_dsp_mix_matrix_get_target(p, 2, 1) == 0.8f);
      CHECK(yse_dsp_mix_matrix_get_gain(p, 2, 1) == 0.f); // the ramp has not run
      CHECK(yse_dsp_mix_matrix_is_ramping(p) == 1);
      yse_dsp_mix_matrix_set(p, 0, 0, -0.5f);
      CHECK(yse_dsp_mix_matrix_get_target(p, 0, 0) == -0.5f);
      yse_dsp_mix_matrix_set(p, 5, 0, 1.f); // a port it lacks
      CHECK(yse_dsp_mix_matrix_get_target(p, 5, 0) == 0.f);
      yse_dsp_mix_matrix_set(p, 0, 0, NaN); // ignored
      CHECK(yse_dsp_mix_matrix_get_target(p, 0, 0) == -0.5f);
      yse_dsp_mix_matrix_set_ramped(p, 1, 1, 0.25f, 0.f);
      CHECK(yse_dsp_mix_matrix_get_target(p, 1, 1) == 0.25f);
      yse_dsp_mix_matrix_disconnect(p, 2, 1);
      CHECK(yse_dsp_mix_matrix_get_target(p, 2, 1) == 0.f);
      yse_dsp_mix_matrix_set_ramp_time(p, 3.f);
      CHECK(yse_dsp_mix_matrix_get_ramp_time(p) == 3.f);
      yse_dsp_mix_matrix_set_default_gain(p, 0.3f);
      CHECK(yse_dsp_mix_matrix_get_default_gain(p) == 0.3f);
      yse_dsp_mix_matrix_set_default_gain(p, NaN);
      CHECK(yse_dsp_mix_matrix_get_default_gain(p) == 0.3f);
      yse_dsp_mix_matrix_set_exclusive(p, YSE_DSP_MIX_EXCLUSIVE_OUTPUTS);
      CHECK(yse_dsp_mix_matrix_get_exclusive(p) == YSE_DSP_MIX_EXCLUSIVE_OUTPUTS);
      yse_dsp_mix_matrix_set_exclusive(p, static_cast<YseDspMixExclusive>(9)); // ignored
      CHECK(yse_dsp_mix_matrix_get_exclusive(p) == YSE_DSP_MIX_EXCLUSIVE_OUTPUTS);
      yse_dsp_mix_matrix_set_exclusive(p, static_cast<YseDspMixExclusive>(-1)); // ignored
      CHECK(yse_dsp_mix_matrix_get_exclusive(p) == YSE_DSP_MIX_EXCLUSIVE_OUTPUTS);
      // Exclusive outputs: connecting input 2 to output 0 disconnects input 0.
      yse_dsp_mix_matrix_connect(p, 2, 0);
      CHECK(yse_dsp_mix_matrix_get_target(p, 2, 0) == 0.3f);
      CHECK(yse_dsp_mix_matrix_get_target(p, 0, 0) == 0.f);
      yse_dsp_mix_matrix_clear(p);
      for (unsigned i = 0; i < 3; ++i)
        for (unsigned o = 0; o < 2; ++o)
          CHECK(yse_dsp_mix_matrix_get_target(p, i, o) == 0.f);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("voiceAllocator") {
      YseDspProcessor* p = yse_dsp_voice_allocator_create(4);
      CHECK(yse_dsp_voice_allocator_get_capacity(p) == 4);
      CHECK(yse_dsp_voice_allocator_get_voices(p) == 4);
      CHECK(yse_dsp_voice_allocator_get_steal(p) == 0);
      yse_dsp_voice_allocator_set_voices(p, 9);
      CHECK(yse_dsp_voice_allocator_get_voices(p) == 4);
      yse_dsp_voice_allocator_set_voices(p, 0);
      CHECK(yse_dsp_voice_allocator_get_voices(p) == 1);
      yse_dsp_voice_allocator_set_voices(p, 3);
      CHECK(yse_dsp_voice_allocator_get_voices(p) == 3);
      yse_dsp_voice_allocator_set_steal(p, 5);
      CHECK(yse_dsp_voice_allocator_get_steal(p) == 1);

      // Busy and skip flags: voice 0 busy, voice 1 skipped, so 2 is chosen.
      const int busy[2] = {1, 0};
      const int skip[2] = {0, 1};
      CHECK(yse_dsp_voice_allocator_choose(p, busy, skip, 2) == 2);
      CHECK(yse_dsp_voice_allocator_choose(p, busy, nullptr, 2) == 1);
      CHECK(yse_dsp_voice_allocator_choose(p, nullptr, nullptr, 0) == 0);
      // A flag array of 0 entries names no voice.
      CHECK(yse_dsp_voice_allocator_choose(p, busy, skip, 0) == 0);

      YseDspVoiceAllocation a{};
      CHECK(yse_dsp_voice_allocator_note_on(p, 60, busy, skip, 2, &a) == 2);
      CHECK(a.voice == 2);
      CHECK(a.stolen == 0);
      CHECK(yse_dsp_voice_allocator_holds(p, 2) == 1);
      CHECK(yse_dsp_voice_allocator_get_pitch(p, 2) == 60);
      CHECK(yse_dsp_voice_allocator_get_pitch(p, 0) == -1);
      CHECK(yse_dsp_voice_allocator_get_held(p) == 1);
      CHECK(yse_dsp_voice_allocator_note_on(p, 62, nullptr, nullptr, 0, nullptr) == 0);
      CHECK(yse_dsp_voice_allocator_note_on(p, 64, nullptr, nullptr, 0, nullptr) == 1);
      // Full and stealing: the oldest, voice 2 with 60, takes the note.
      CHECK(yse_dsp_voice_allocator_note_on(p, 67, nullptr, nullptr, 0, &a) == 2);
      CHECK(a.stolen == 1);
      CHECK(a.stolen_pitch == 60);
      CHECK(yse_dsp_voice_allocator_note_off(p, 62) == 0);
      CHECK(yse_dsp_voice_allocator_note_off(p, 62) == YSE_DSP_VOICE_NONE);
      yse_dsp_voice_allocator_release(p, 1);
      CHECK(yse_dsp_voice_allocator_holds(p, 1) == 0);
      yse_dsp_voice_allocator_touch(p, 0);

      // release_all writes the first `capacity` and returns them all.
      CHECK(yse_dsp_voice_allocator_note_on(p, 70, nullptr, nullptr, 0, nullptr) == 0);
      int voices[1] = {-7};
      int pitches[1] = {-7};
      CHECK(yse_dsp_voice_allocator_release_all(p, voices, pitches, 1) == 2);
      CHECK(voices[0] == 0);
      CHECK(pitches[0] == 70);
      CHECK(yse_dsp_voice_allocator_get_held(p) == 0);
      CHECK(yse_dsp_voice_allocator_note_on(p, 50, nullptr, nullptr, 0, nullptr) == 0);
      CHECK(yse_dsp_voice_allocator_release_all(p, nullptr, nullptr, 0) == 1);

      yse_dsp_voice_allocator_reset(p);
      CHECK(yse_dsp_voice_allocator_get_voices(p) == 3); // kept
      CHECK(yse_dsp_voice_allocator_get_steal(p) == 1);
      // Stealing off and everything held: no voice.
      yse_dsp_voice_allocator_set_steal(p, 0);
      for (int k = 0; k < 3; ++k)
        CHECK(yse_dsp_voice_allocator_note_on(p, 40 + k, nullptr, nullptr, 0, nullptr) == k);
      CHECK(yse_dsp_voice_allocator_note_on(p, 50, nullptr, nullptr, 0, &a) == YSE_DSP_VOICE_NONE);
      CHECK(a.voice == YSE_DSP_VOICE_NONE);
      CHECK(a.stolen == 0);
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api routing: the selector matches the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> a = Signal(LENGTH, 1u);
    const std::vector<float> b = Signal(LENGTH, 2u);
    const std::vector<float> c = Signal(LENGTH, 3u);
    // Channel 3 of 4 is NULL, channel 4 past the count: both silent.
    const std::vector<const float*> host = {a.data(), b.data(), nullptr};
    const std::vector<float> control = Steps(LENGTH, {1.f, 3.f, 0.f, 2.5f, 9.f}, 70);
    std::vector<float> out(LENGTH), expect(LENGTH);

    auto both = [](float ramp, bool steps) {
      YseDspProcessor* p = yse_dsp_signal_selector_create(4, 1);
      yse_dsp_signal_selector_set_ramp_time(p, ramp);
      yse_dsp_signal_selector_set_step_mode(p, steps ? 1 : 0);
      DSP::signalSelector e(4, 1);
      e.rampTime(ramp).stepMode(steps);
      return std::make_pair(p, std::move(e));
    };
    std::vector<DSP::buffer> staged(4, DSP::buffer(BLOCK));
    std::vector<DSP::buffer*> ptrs(4, nullptr);
    DSP::buffer k(BLOCK), x(BLOCK);

    for (float ramp : {0.f, 1.5f}) {
      INFO("ramp " << ramp);
      SUBCASE("select, switched by hand between calls") {
        auto pair_p = both(ramp, false);
        YseDspProcessor* p = pair_p.first;
        DSP::signalSelector& e = pair_p.second;
        for (int open : {1, 2, 3, 0}) {
          yse_dsp_signal_selector_set_open(p, open);
          e.open(open);
          REQUIRE(yse_dsp_signal_selector_select(p, host.data(), 3, out.data(), LENGTH) == LENGTH);
          Blocks(LENGTH, [&](unsigned o, unsigned n) {
            Put(e.select(Point(staged, ptrs, host, o, n)), expect, o, n);
          });
          CheckSame(out, expect);
          CHECK(yse_dsp_signal_selector_get_gain(p, 2) == e.gain(2));
        }
        yse_dsp_processor_destroy(p);
      }
      for (bool steps : {false, true}) {
        INFO("step mode " << steps);
        SUBCASE("select with a control signal") {
          auto pair_p = both(ramp, steps);
          YseDspProcessor* p = pair_p.first;
          DSP::signalSelector& e = pair_p.second;
          REQUIRE(yse_dsp_signal_selector_select_signal(p, host.data(), 3, control.data(),
                                                        out.data(), LENGTH) == LENGTH);
          Blocks(LENGTH, [&](unsigned o, unsigned n) {
            DSP::buffer* const* in = Point(staged, ptrs, host, o, n);
            Put(e.select(in, Stage(k, control, o, n)), expect, o, n);
          });
          CheckSame(out, expect);
          CHECK(yse_dsp_signal_selector_get_open(p) == e.open());
          yse_dsp_processor_destroy(p);
        }
        SUBCASE("route with a control signal, outputs past the channels silent") {
          auto pair_p = both(ramp, steps);
          YseDspProcessor* p = pair_p.first;
          DSP::signalSelector& e = pair_p.second;
          std::vector<std::vector<float>> got(6, std::vector<float>(LENGTH, 7.f));
          std::vector<std::vector<float>> want(4, std::vector<float>(LENGTH));
          float* outs[6] = {got[0].data(), got[1].data(), nullptr,
                            got[3].data(), got[4].data(), got[5].data()};
          REQUIRE(yse_dsp_signal_selector_route_signal(p, c.data(), control.data(), outs, 6,
                                                       LENGTH) == LENGTH);
          Blocks(LENGTH, [&](unsigned o, unsigned n) {
            e.route(Stage(x, c, o, n), Stage(k, control, o, n));
            for (unsigned ch = 0; ch < 4; ++ch)
              Put(e.output(ch), want[ch], o, n);
          });
          CheckSame(got[0], want[0]);
          CheckSame(got[1], want[1]);
          CHECK(AllEqual(got[2], 7.f)); // a NULL entry is not written
          CheckSame(got[3], want[3]);
          CHECK(AllEqual(got[4], 0.f));
          CHECK(AllEqual(got[5], 0.f));
          yse_dsp_processor_destroy(p);
        }
      }
      SUBCASE("route, switched by hand") {
        auto pair_p = both(ramp, false);
        YseDspProcessor* p = pair_p.first;
        DSP::signalSelector& e = pair_p.second;
        std::vector<float> o1(LENGTH), o2(LENGTH), w1(LENGTH), w2(LENGTH);
        float* outs[2] = {o1.data(), o2.data()};
        for (int open : {2, 1, 0}) {
          yse_dsp_signal_selector_set_open(p, open);
          e.open(open);
          REQUIRE(yse_dsp_signal_selector_route(p, c.data(), outs, 2, LENGTH) == LENGTH);
          Blocks(LENGTH, [&](unsigned o, unsigned n) {
            e.route(Stage(x, c, o, n));
            Put(e.output(0), w1, o, n);
            Put(e.output(1), w2, o, n);
          });
          CheckSame(o1, w1);
          CheckSame(o2, w2);
        }
        yse_dsp_processor_destroy(p);
      }
    }

    SUBCASE("no input at all still runs the call's length") {
      // Every input absent: the bridge stages input 0 as a silent block, so
      // a fade advances `length` samples, not a full block per call.
      auto pair_p = both(5.f, false);
      YseDspProcessor* p = pair_p.first;
      DSP::signalSelector& e = pair_p.second;
      yse_dsp_signal_selector_set_open(p, 2);
      e.open(2);
      const std::vector<const float*> nothing = {nullptr, nullptr};
      REQUIRE(yse_dsp_signal_selector_select(p, nothing.data(), 2, out.data(), 37) == 37);
      DSP::buffer z(BLOCK);
      std::vector<DSP::buffer*> zp(4, nullptr);
      zp[0] = &Zero(z, 37);
      e.select(zp.data());
      CHECK(AllEqual(std::vector<float>(out.begin(), out.begin() + 37), 0.f));
      CHECK(yse_dsp_signal_selector_get_gain(p, 2) == e.gain(2));
      CHECK(yse_dsp_signal_selector_get_gain(p, 2) > 0.f);
      CHECK(yse_dsp_signal_selector_get_gain(p, 2) < 1.f);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("a ramp changes the output") {
      YseDspProcessor* hard = both(0.f, false).first;
      YseDspProcessor* soft = both(2.f, false).first;
      std::vector<float> o2(LENGTH);
      REQUIRE(yse_dsp_signal_selector_select_signal(hard, host.data(), 3, control.data(),
                                                    out.data(), LENGTH) == LENGTH);
      REQUIRE(yse_dsp_signal_selector_select_signal(soft, host.data(), 3, control.data(), o2.data(),
                                                    LENGTH) == LENGTH);
      CHECK(Differ(out, o2));
      yse_dsp_processor_destroy(hard);
      yse_dsp_processor_destroy(soft);
    }
  }

  TEST_CASE("c api routing: the matrix matches the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> a = Signal(LENGTH, 4u);
    const std::vector<float> b = Signal(LENGTH, 5u);
    // Three inputs: 0 and 1 present, 2 NULL.
    const std::vector<const float*> host = {a.data(), b.data(), nullptr};
    std::vector<DSP::buffer> staged(3, DSP::buffer(BLOCK));
    std::vector<DSP::buffer*> ptrs(3, nullptr);

    YseDspProcessor* p = yse_dsp_mix_matrix_create(3, 2, 1.f);
    DSP::mixMatrix e(3, 2, 1.f);
    yse_dsp_mix_matrix_set_ramp_time(p, 2.f);
    e.rampTime(2.f);

    std::vector<std::vector<float>> got(3, std::vector<float>(LENGTH, 7.f));
    std::vector<std::vector<float>> want(2, std::vector<float>(LENGTH));
    float* outs[3] = {got[0].data(), got[1].data(), got[2].data()};

    auto run = [&](const char* what) {
      INFO(what);
      REQUIRE(yse_dsp_mix_matrix_process(p, host.data(), 3, outs, 3, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        e(Point(staged, ptrs, host, o, n));
        Put(e.output(0), want[0], o, n);
        Put(e.output(1), want[1], o, n);
      });
      CheckSame(got[0], want[0]);
      CheckSame(got[1], want[1]);
      CHECK(AllEqual(got[2], 0.f)); // past the outputs: silence
      CHECK(yse_dsp_mix_matrix_is_ramping(p) == (e.ramping() ? 1 : 0));
      for (unsigned i = 0; i < 3; ++i)
        for (unsigned o = 0; o < 2; ++o)
          CHECK(Same(yse_dsp_mix_matrix_get_gain(p, i, o), e.gain(i, o)));
    };

    run("nothing connected");
    CHECK(AllEqual(got[0], 0.f));
    yse_dsp_mix_matrix_connect(p, 0, 0);
    e.connect(0, 0);
    yse_dsp_mix_matrix_set(p, 1, 0, 0.5f);
    e.set(1, 0, 0.5f);
    yse_dsp_mix_matrix_set_ramped(p, 1, 1, -0.7f, 20.f);
    e.set(1, 1, -0.7f, 20.f);
    yse_dsp_mix_matrix_set(p, 2, 1, 1.f); // a NULL input: its ramp still runs
    e.set(2, 1, 1.f);
    run("ramps under way");
    yse_dsp_mix_matrix_set_exclusive(p, YSE_DSP_MIX_EXCLUSIVE_INPUTS);
    e.exclusive(DSP::mixMatrix::EXCLUSIVE_INPUTS);
    yse_dsp_mix_matrix_connect(p, 0, 1);
    e.connect(0, 1);
    run("exclusive inputs");
    yse_dsp_mix_matrix_clear(p);
    e.clear();
    run("cleared");

    // A gain change changes the output.
    YseDspProcessor* q = yse_dsp_mix_matrix_create(3, 2, 1.f);
    yse_dsp_mix_matrix_set_ramped(q, 0, 0, 1.f, 0.f);
    std::vector<float> one(LENGTH), two(LENGTH);
    float* o1[1] = {one.data()};
    float* o2[1] = {two.data()};
    REQUIRE(yse_dsp_mix_matrix_process(q, host.data(), 3, o1, 1, LENGTH) == LENGTH);
    yse_dsp_mix_matrix_set_ramped(q, 0, 0, 0.5f, 0.f);
    REQUIRE(yse_dsp_mix_matrix_process(q, host.data(), 3, o2, 1, LENGTH) == LENGTH);
    CHECK(Differ(one, two));
    CHECK(Same(two[LENGTH - 1], 0.5f * a[LENGTH - 1]));

    // No input at all: the ramps advance the call's length.
    YseDspProcessor* r = yse_dsp_mix_matrix_create(2, 1, 1.f);
    DSP::mixMatrix er(2, 1, 1.f);
    yse_dsp_mix_matrix_connect(r, 1, 0);
    er.connect(1, 0);
    const std::vector<const float*> nothing = {nullptr};
    REQUIRE(yse_dsp_mix_matrix_process(r, nothing.data(), 1, o1, 1, 37) == 37);
    DSP::buffer z(BLOCK);
    DSP::buffer* zp[2] = {&Zero(z, 37), nullptr};
    er(zp);
    CHECK(Same(yse_dsp_mix_matrix_get_gain(r, 1, 0), er.gain(1, 0)));
    CHECK(yse_dsp_mix_matrix_get_gain(r, 1, 0) > 0.f);
    CHECK(yse_dsp_mix_matrix_get_gain(r, 1, 0) < 1.f);

    for (YseDspProcessor* h : {p, q, r})
      yse_dsp_processor_destroy(h);
  }

  TEST_CASE("c api routing: the voice allocator matches the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspProcessor* p = yse_dsp_voice_allocator_create(6);
    DSP::voiceAllocator e(6);
    yse_dsp_voice_allocator_set_steal(p, 1);
    e.steal(true);
    yse_dsp_voice_allocator_set_voices(p, 5);
    e.voices(5);
    int busy[6] = {0, 0, 0, 0, 0, 0};
    int skip[6] = {0, 0, 0, 0, 0, 0};
    auto isBusy = [&](int v) { return v >= 0 && v < 4 && busy[v] != 0; };
    auto isSkip = [&](int v) { return v >= 0 && v < 4 && skip[v] != 0; };

    unsigned state = 99u;
    for (int step = 0; step < 400; ++step) {
      state = state * 1103515245u + 12345u;
      const unsigned r = (state >> 8) & 0xFF;
      const int pitch = 40 + static_cast<int>(r % 12);
      busy[r % 4] = (r & 0x10) != 0 ? 1 : 0;
      skip[(r / 4) % 4] = (r & 0x20) != 0 ? 1 : 0;
      INFO("step " << step);
      if (r % 3 == 0) {
        CHECK(yse_dsp_voice_allocator_note_off(p, pitch) == e.noteOff(pitch));
      } else if (r % 17 == 1) {
        int voices[6] = {}, pitches[6] = {}, want[6] = {}, wantPitch[6] = {};
        int k = 0;
        const int n = e.releaseAll([&](int v, int ptc) {
          want[k] = v;
          wantPitch[k++] = ptc;
        });
        REQUIRE(yse_dsp_voice_allocator_release_all(p, voices, pitches, 6) == n);
        for (int i = 0; i < n; ++i) {
          CHECK(voices[i] == want[i]);
          CHECK(pitches[i] == wantPitch[i]);
        }
      } else {
        CHECK(yse_dsp_voice_allocator_choose(p, busy, skip, 4) == e.choose(isBusy, isSkip));
        YseDspVoiceAllocation a{};
        const DSP::voiceAllocator::allocation w = e.noteOn(pitch, isBusy, isSkip);
        CHECK(yse_dsp_voice_allocator_note_on(p, pitch, busy, skip, 4, &a) == w.voice);
        CHECK(a.voice == w.voice);
        CHECK(a.stolen == (w.stolen ? 1 : 0));
        if (w.stolen) CHECK(a.stolen_pitch == w.stolenPitch);
      }
      CHECK(yse_dsp_voice_allocator_get_held(p) == e.heldCount());
    }
    for (int v = -1; v <= 6; ++v) {
      CHECK(yse_dsp_voice_allocator_holds(p, v) == (e.holds(v) ? 1 : 0));
      CHECK(yse_dsp_voice_allocator_get_pitch(p, v) == e.pitch(v));
    }
    // A busy flag changes the choice.
    yse_dsp_voice_allocator_reset(p);
    const int first[1] = {1};
    CHECK(yse_dsp_voice_allocator_choose(p, nullptr, nullptr, 0) == 0);
    CHECK(yse_dsp_voice_allocator_choose(p, first, nullptr, 1) == 1);
    CHECK(yse_dsp_voice_allocator_choose(p, nullptr, first, 1) == 1);
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api routing: every call but a constructor allocates nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    const std::vector<float> control = Steps(LENGTH, {1.f, 2.f, 0.f}, 50);
    std::vector<float> o1(LENGTH), o2(LENGTH);
    const float* ins[3] = {in.data(), nullptr, in.data()};
    float* outs[3] = {o1.data(), o2.data(), nullptr};
    const int busy[2] = {1, 0};
    int voices[8] = {}, pitches[8] = {};
    YseDspVoiceAllocation a{};

    YseDspProcessor* sel = yse_dsp_signal_selector_create(3, 1);
    YseDspProcessor* mat = yse_dsp_mix_matrix_create(3, 2, 1.f);
    YseDspProcessor* va = yse_dsp_voice_allocator_create(8);

    {
      TestHelpers::ProbeScope probe;
      yse_dsp_signal_selector_set_ramp_time(sel, 2.f);
      yse_dsp_signal_selector_set_open(sel, 2);
      yse_dsp_signal_selector_next(sel);
      yse_dsp_signal_selector_set_step_mode(sel, 1);
      yse_dsp_signal_selector_set_step_mode(sel, 0);
      (void)yse_dsp_signal_selector_get_gain(sel, 1);
      (void)yse_dsp_signal_selector_channel(2.5f, 3);
      (void)yse_dsp_signal_selector_next_channel(3, 3);
      yse_dsp_signal_selector_select(sel, ins, 3, o1.data(), LENGTH);
      yse_dsp_signal_selector_select_signal(sel, ins, 3, control.data(), o1.data(), LENGTH);
      yse_dsp_signal_selector_route(sel, in.data(), outs, 3, LENGTH);
      yse_dsp_signal_selector_route_signal(sel, in.data(), control.data(), outs, 3, LENGTH);

      yse_dsp_mix_matrix_connect(mat, 0, 0);
      yse_dsp_mix_matrix_set(mat, 2, 1, 0.5f);
      yse_dsp_mix_matrix_set_ramped(mat, 1, 1, 0.5f, 3.f);
      yse_dsp_mix_matrix_set_exclusive(mat, YSE_DSP_MIX_EXCLUSIVE_BOTH);
      yse_dsp_mix_matrix_connect(mat, 2, 0);
      yse_dsp_mix_matrix_set_ramp_time(mat, 1.f);
      yse_dsp_mix_matrix_set_default_gain(mat, 0.9f);
      yse_dsp_mix_matrix_process(mat, ins, 3, outs, 3, LENGTH);
      yse_dsp_mix_matrix_disconnect(mat, 2, 0);
      yse_dsp_mix_matrix_clear(mat);
      (void)yse_dsp_mix_matrix_get_gain(mat, 0, 0);
      (void)yse_dsp_mix_matrix_is_ramping(mat);

      yse_dsp_voice_allocator_set_steal(va, 1);
      yse_dsp_voice_allocator_set_voices(va, 6);
      for (int k = 0; k < 20; ++k)
        yse_dsp_voice_allocator_note_on(va, 40 + k, busy, nullptr, 2, &a);
      (void)yse_dsp_voice_allocator_choose(va, busy, busy, 2);
      yse_dsp_voice_allocator_note_off(va, 55);
      yse_dsp_voice_allocator_touch(va, 3);
      yse_dsp_voice_allocator_release(va, 4);
      yse_dsp_voice_allocator_release_all(va, voices, pitches, 8);
      yse_dsp_voice_allocator_reset(va);

      // A refused call (wrong class) is allocation-free too.
      yse_dsp_mix_matrix_process(sel, ins, 3, outs, 3, LENGTH);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }

    for (YseDspProcessor* p : {sel, mat, va})
      yse_dsp_processor_destroy(p);
  }

} // TEST_SUITE("dsp")
