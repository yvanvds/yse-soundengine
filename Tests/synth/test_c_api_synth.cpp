// C-API synth surface tests (issue #157) — exercises YseEngine/c_api/yse_synth.*
// entirely through the flat C ABI (no engine C++ headers), mirroring the C++
// synth coverage in test_synth.cpp / test_synth_keyboard.cpp at the C surface.
//
// The engine is driven offline (yse_system_init_offline + render_offline), so
// no audio hardware is needed and the suite runs in CI. Because it calls
// yse_system_close() it lives in its own TEST_SUITE("synthcapi") and its own
// ctest process (see Tests/CMakeLists.txt) — the same isolation the
// synthlifecycle / midisynth / playersynth suites use, keeping System::close()'s
// process-global teardown out of the crowded combined suite (#298/#304).

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <sndfile.hh>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "support/scoped_cwd.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "yse_c/yse_channel.h"
#include "yse_c/yse_clip.h"
#include "yse_c/yse_dsp.h"
#include "yse_c/yse_music.h"
#include "yse_c/yse_patcher.h"
#include "yse_c/yse_synth.h"
#include "yse_c/yse_sound.h"
#include "yse_c/yse_system.h"

namespace {

  // Pump the engine offline until the synth has cloned `expected` voices (i.e.
  // reached OBJECT_READY on the setup pool) or the budget expires. Mirrors the
  // drain() helper the C++ playersynth/midisynth suites use, but through the C
  // surface: update() flags the managers, render_offline() runs the audio
  // callback that promotes setup and renders a block. `ticks` is a budget in
  // deliveries of the suite's reference timer rather than in milliseconds
  // (issue #753), so it stretches with machine load while a wedged setup pool
  // still fails.
  bool drainUntilVoices(YseSystem* sys, YseSynth* syn, int expected, int ticks = 2000) {
    return TestHelpers::pacedPump(
        ticks, [syn, expected] { return yse_synth_get_num_voices(syn) >= expected; },
        [sys] {
          yse_system_update(sys);
          yse_system_render_offline(sys, 1);
        },
        2);
  }

  // Render `blocks` offline blocks so queued note/control events are drained on
  // the audio thread and any release tails advance.
  void render(YseSystem* sys, int blocks) {
    for (int i = 0; i < blocks; ++i) {
      yse_system_update(sys);
      yse_system_render_offline(sys, 1);
    }
  }

  // Pump the engine for `budget` so the manager delete jobs run on the setup
  // pool and released sound/synth impls are fully freed BEFORE yse_system_close()
  // tears down the thread pools. Skipping this races teardown against the
  // pending deletes (the #298/#304 lineage) and can segfault at close. Mirrors
  // the drain() the C++ playersynth/midisynth suites run before System::close().
  // The window is counted in reference-timer ticks rather than milliseconds
  // (issue #753).
  void drainFor(YseSystem* sys, int ticks) {
    TestHelpers::pacedPump(
        ticks, [] { return false; },
        [sys] {
          yse_system_update(sys);
          yse_system_render_offline(sys, 1);
        },
        2);
  }

  // ---- note-callback probe (issue #157 §7 hook) ------------------------------
  // Captureless C function pointer, per the onNoteEvent contract. Counts the
  // events it sees and transposes every note up an octave in place — the
  // transpose proves the hook can rewrite the note before allocation, and doing
  // it on note-off as well as note-on keeps a released note matching its
  // note-on's rewritten identity (docs/design/synth_core.md §7).
  std::atomic<int> g_noteOnCalls{0};
  std::atomic<int> g_noteOffCalls{0};

  void YSE_C_CALLBACK testNoteCb(int note_on, float* note_number, float* velocity) {
    (void)velocity;
    if (note_number) *note_number += 12.0f;
    if (note_on) {
      g_noteOnCalls.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_noteOffCalls.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // ---- per-synth note-callback probes (issue #899) ---------------------------
  // Two distinct C callbacks, each recording the raw `int note_on` it receives.
  // The C API must call them through their own int-typed signature via a
  // trampoline, so note_on is exactly 1 / 0 as a full int, and each synth's
  // events must reach only the callback installed on that synth.
  std::atomic<int> g_aOn{0}, g_aOff{0}, g_aBad{0};
  std::atomic<int> g_bOn{0}, g_bOff{0}, g_bBad{0};

  void YSE_C_CALLBACK noteCbA(int note_on, float* note_number, float* velocity) {
    (void)note_number;
    (void)velocity;
    if (note_on == 1) {
      g_aOn.fetch_add(1, std::memory_order_relaxed);
    } else if (note_on == 0) {
      g_aOff.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_aBad.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void YSE_C_CALLBACK noteCbB(int note_on, float* note_number, float* velocity) {
    (void)note_number;
    (void)velocity;
    if (note_on == 1) {
      g_bOn.fetch_add(1, std::memory_order_relaxed);
    } else if (note_on == 0) {
      g_bOff.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_bBad.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // ---- note-event recorder (issue #909) ---------------------------------------
  // Records the note number and velocity of the last note-on / note-off the
  // synth dispatched, untouched, so a note driven by a YseNote can be checked
  // for what actually reached the voice allocator.
  std::atomic<int> g_recOn{0}, g_recOff{0};
  std::atomic<float> g_recOnNote{0.f}, g_recOnVel{0.f};
  std::atomic<float> g_recOffNote{0.f}, g_recOffVel{0.f};

  void YSE_C_CALLBACK recordNoteCb(int note_on, float* note_number, float* velocity) {
    const float n = note_number ? *note_number : -1.f;
    const float v = velocity ? *velocity : -1.f;
    if (note_on) {
      g_recOnNote.store(n, std::memory_order_relaxed);
      g_recOnVel.store(v, std::memory_order_relaxed);
      g_recOn.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_recOffNote.store(n, std::memory_order_relaxed);
      g_recOffVel.store(v, std::memory_order_relaxed);
      g_recOff.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void resetAB() {
    for (auto* c : {&g_aOn, &g_aOff, &g_aBad, &g_bOn, &g_bOff, &g_bBad}) {
      c->store(0, std::memory_order_relaxed);
    }
  }

  // ---- voices that play a patch (issue #1481) ---------------------------------

  // Voices behind a sound that plays. Leave() takes the sound and the synth down
  // and closes the engine; the patcher is the test's.
  struct PatchSynth {
    YseSystem* sys = yse_system_get();
    YseSynth* syn = nullptr;
    YseSound* snd = nullptr;

    // Builds the voices of `syn` once they are added.
    void play(int voices) {
      snd = yse_sound_create();
      REQUIRE(snd != nullptr);
      REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 1.0f) == YSE_OK);
      yse_sound_play(snd);
      REQUIRE(drainUntilVoices(sys, syn, voices));
      drainFor(sys, 50);
    }
    // Blocks in this many seconds, rounded up.
    int blocks(double seconds) const {
      return static_cast<int>(std::ceil(seconds * yse_system_get_sample_rate(sys) / 128.0));
    }
    // The level of the last of `count` blocks.
    float level(int count) const {
      render(sys, count);
      return yse_channel_get_peak_linear_post(yse_channel_master());
    }
    void leave() {
      if (snd != nullptr) yse_sound_destroy(snd);
      if (syn != nullptr) yse_synth_destroy(syn);
      snd = nullptr;
      syn = nullptr;
      drainFor(sys, 300);
    }
  };

  // A voice that is a constant for as long as the gate is open: the parameter
  // `level` times what the receiver `trim` got last (1 at first).
  struct LevelPatch {
    YsePatcher* p = yse_patcher_create();
    YsePHandle* trimmed = nullptr;
    YsePHandle* dac = nullptr;

    LevelPatch() {
      REQUIRE(p != nullptr);
      REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
      YsePHandle* note = yse_patcher_create_object(p, ".voice", nullptr);
      YsePHandle* gate = yse_patcher_create_object(p, "~sig", nullptr);
      YsePHandle* param = yse_patcher_create_object(p, ".param", "level 0.05 0 0.2");
      YsePHandle* level = yse_patcher_create_object(p, "~sig", nullptr);
      YsePHandle* gated = yse_patcher_create_object(p, "~*", nullptr);
      YsePHandle* trim = yse_patcher_create_object(p, ".r", "trim");
      trimmed = yse_patcher_create_object(p, "~*", "1");
      dac = yse_patcher_create_object(p, "~dac", nullptr);
      YsePHandle* busy = yse_patcher_create_object(p, "~thispoly", nullptr);
      yse_patcher_connect(p, note, 2, gate, 0);
      yse_patcher_connect(p, param, 0, level, 0);
      yse_patcher_connect(p, gate, 0, gated, 0);
      yse_patcher_connect(p, level, 0, gated, 1);
      yse_patcher_connect(p, gated, 0, trimmed, 0);
      yse_patcher_connect(p, trim, 0, trimmed, 1);
      yse_patcher_connect(p, trimmed, 0, dac, 0);
      REQUIRE(yse_patcher_connect_ex(p, gate, 0, busy, 0) == YSE_CONNECT_OK);
    }
  };

  // Answers every file request with the name itself.
  struct NameHost {
    std::atomic<int> calls{0};
    static void YSE_C_CALLBACK answer(void* ud, YsePatcher*, unsigned int id, char* name,
                                      YsePathAccess, char*, unsigned int) {
      static_cast<NameHost*>(ud)->calls.fetch_add(1);
      yse_patcher_resolve_reply(id, name);
      yse_patcher_free_message(name);
    }
  };

} // namespace

TEST_SUITE("synthcapi") {

  // ─── null-handle safety (no engine required) ──────────────────────────────

  TEST_CASE("c-api synth: NULL handles are null-safe") {
    CHECK(yse_synth_is_valid(nullptr) == 0);
    CHECK(yse_synth_get_num_voices(nullptr) == 0);
    CHECK(yse_synth_add_voices_sine(nullptr, 4, 0, 0, 127, 0.01f, 0.1f, 0.8f, 0.2f) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_synth_attach_to_sound(nullptr, nullptr, nullptr, 1.0f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_synth_add_voices_patcher(nullptr, nullptr, 4, 0, 0, 127, 30.0f) ==
          YSE_ERR_INVALID_HANDLE);

    // Void entry points must no-op, not crash, on a NULL handle.
    yse_synth_note_on(nullptr, 1, 60, 1.0f);
    yse_synth_note_off(nullptr, 1, 60, 0.0f);
    yse_synth_all_notes_off(nullptr, 0);
    yse_synth_pitch_wheel(nullptr, 1, 0.5f);
    yse_synth_controller(nullptr, 1, 74, 0.5f);
    yse_synth_aftertouch(nullptr, 1, 60, 0.5f);
    yse_synth_sustain(nullptr, 1, 1);
    yse_synth_sostenuto(nullptr, 1, 1);
    yse_synth_soft_pedal(nullptr, 1, 1);
    yse_synth_legato(nullptr, 1, 0.1f, 0.05f, 0.0f);
    yse_synth_mono(nullptr, YSE_SYNTH_MONO_LEGATO, YSE_SYNTH_PRIORITY_LAST);
    yse_synth_glide(nullptr, 0.1f, YSE_SYNTH_GLIDE_ALWAYS);
    yse_synth_pitch_bend_range(nullptr, 1, 12.0f);
    yse_synth_mpe(nullptr, 15, 0);
    yse_synth_set_note_callback(nullptr, &testNoteCb);
    yse_synth_destroy(nullptr);
  }

  // ─── build, attach, and drive a polyphonic note sequence ──────────────────

  TEST_CASE("c-api synth: build, attach, and drive a polyphonic sequence") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    CHECK(yse_synth_is_valid(syn) == 1);

    // Invalid voice count is rejected before any group is recorded.
    yse_clear_last_error();
    CHECK(yse_synth_add_voices_sine(syn, 0, 0, 0, 127, 0.01f, 0.1f, 0.8f, 0.2f) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty()); // issue #910

    // 8-voice omni pool, snappy envelope so releases finish quickly.
    REQUIRE(yse_synth_add_voices_sine(syn, 8, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.05f) == YSE_OK);

    yse_clear_last_error();
    CHECK(yse_synth_attach_to_sound(syn, nullptr, nullptr, 0.8f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty()); // issue #910

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    CHECK(yse_sound_is_valid(snd) == 1);
    yse_sound_play(snd);

    // Setup pool clones the voices; wait until the pool is playable.
    REQUIRE(drainUntilVoices(sys, syn, 8));
    CHECK(yse_synth_get_num_voices(syn) == 8);

    // Sound a C-major triad, then exercise the full control surface.
    yse_synth_note_on(syn, 1, 60, 1.0f);
    yse_synth_note_on(syn, 1, 64, 0.8f);
    yse_synth_note_on(syn, 1, 67, 0.6f);
    render(sys, 4);

    yse_synth_pitch_wheel(syn, 1, 0.25f);
    yse_synth_controller(syn, 1, 74, 0.5f); // non-pedal CC → stored
    yse_synth_aftertouch(syn, 1, 60, 0.7f); // per-note pressure
    yse_synth_aftertouch(syn, 1, -1, 0.4f); // channel-wide pressure
    render(sys, 2);

    // Sustain pedal: note-offs defer until the pedal lifts.
    yse_synth_sustain(syn, 1, 1);
    yse_synth_note_off(syn, 1, 60, 0.0f);
    yse_synth_note_off(syn, 1, 64, 0.0f);
    render(sys, 2);
    yse_synth_sustain(syn, 1, 0); // release the sustained notes now
    render(sys, 2);

    // Sostenuto + soft pedal smoke, then a hard bulk release.
    yse_synth_sostenuto(syn, 1, 1);
    yse_synth_soft_pedal(syn, 1, 1);
    yse_synth_note_on(syn, 1, 72, 0.9f);
    render(sys, 2);
    yse_synth_soft_pedal(syn, 1, 0);
    yse_synth_sostenuto(syn, 1, 0);
    yse_synth_all_notes_off(syn, 0);
    render(sys, 8);

    // The synth and its voice pool survive the whole sequence intact.
    CHECK(yse_synth_is_valid(syn) == 1);
    CHECK(yse_synth_get_num_voices(syn) == 8);

    yse_sound_destroy(snd); // sound must go before the synth it renders
    yse_synth_destroy(syn);
    drainFor(sys, 300); // let the delete jobs free the impls before close
    yse_system_close(sys);
  }

  // ─── short notes: heard, and never stuck (#1488) ──────────────────────────

  TEST_CASE("c-api synth: a quick note-off is neither lost nor drops its note (#1488)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sine(syn, 1, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.05f) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 1));
    drainFor(sys, 50);

    // The loudest block of the next `blocks`.
    auto peak = [&](int blocks) {
      float most = 0.f;
      for (int i = 0; i < blocks; ++i) {
        render(sys, 1);
        most = std::max(most, yse_channel_get_peak_linear_post(yse_channel_master()));
      }
      return most;
    };
    REQUIRE(peak(4) == 0.f);

    // Both messages are read in one block.
    yse_synth_note_on(syn, 1, 60, 1.0f);
    yse_synth_note_off(syn, 1, 60, 0.0f);
    CHECK(peak(20) > 0.001f);
    render(sys, 200);
    CHECK(peak(4) < 1e-5f);

    // The second note steals the only voice, and ends while that fades.
    yse_synth_note_on(syn, 1, 60, 1.0f);
    render(sys, 20);
    yse_synth_note_on(syn, 1, 72, 1.0f);
    yse_synth_note_off(syn, 1, 72, 0.0f);
    yse_synth_note_off(syn, 1, 60, 0.0f);
    render(sys, 200);
    CHECK(peak(20) < 1e-5f);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── one note at a time, and glides (#1588) ───────────────────────────────

  TEST_CASE("c-api synth: a mono line plays one of the keys, and glides to it (#1588)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    // The pitch that a voice plays, as the level.
    PatchSynth in;
    YsePatcher* patch = yse_patcher_create();
    REQUIRE(yse_patcher_init(patch, 1) == YSE_OK);
    YsePHandle* note = yse_patcher_create_object(patch, ".voice", nullptr);
    YsePHandle* scaled = yse_patcher_create_object(patch, ".*", "0.005");
    YsePHandle* level = yse_patcher_create_object(patch, "~sig", nullptr);
    YsePHandle* dac = yse_patcher_create_object(patch, "~dac", nullptr);
    yse_patcher_connect(patch, note, 0, scaled, 0);
    yse_patcher_connect(patch, scaled, 0, level, 0);
    yse_patcher_connect(patch, level, 0, dac, 0);
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, patch, 4, 0, 0, 127, 30.0f) == YSE_OK);
    in.play(4);

    yse_synth_note_on(in.syn, 1, 60, 1.0f);
    const float unit = in.level(in.blocks(0.05)) / 60.f;
    REQUIRE(unit > 0.f);
    yse_synth_note_off(in.syn, 1, 60, 0.0f);
    in.level(in.blocks(0.05));

    // A mode or a priority that does not exist changes nothing.
    yse_synth_mono(in.syn, YSE_SYNTH_MONO_LEGATO, YSE_SYNTH_PRIORITY_HIGHEST);
    yse_synth_mono(in.syn, static_cast<YseSynthMonoMode>(3), YSE_SYNTH_PRIORITY_LAST);
    yse_synth_mono(in.syn, YSE_SYNTH_MONO_OFF, static_cast<YseSynthNotePriority>(-1));
    yse_synth_note_on(in.syn, 1, 64, 1.0f);
    yse_synth_note_on(in.syn, 1, 67, 1.0f);
    yse_synth_note_on(in.syn, 1, 62, 1.0f);
    CHECK(in.level(in.blocks(0.05)) / unit == doctest::Approx(67.f).epsilon(0.001));

    yse_synth_glide(in.syn, 1.0f, YSE_SYNTH_GLIDE_ALWAYS);
    yse_synth_glide(in.syn, 0.0f, static_cast<YseSynthGlideMode>(2));
    yse_synth_note_off(in.syn, 1, 67, 0.0f);
    CHECK(in.level(in.blocks(0.5)) / unit == doctest::Approx(65.5f).epsilon(0.001));
    CHECK(in.level(in.blocks(0.55)) / unit == doctest::Approx(64.f).epsilon(0.001));

    // With GLIDE_HELD the first note of a phrase is just there.
    yse_synth_glide(in.syn, 1.0f, YSE_SYNTH_GLIDE_HELD);
    yse_synth_all_notes_off(in.syn, 0);
    CHECK(in.level(in.blocks(0.05)) == 0.f);
    yse_synth_note_on(in.syn, 1, 72, 1.0f);
    CHECK(in.level(in.blocks(0.05)) / unit == doctest::Approx(72.f).epsilon(0.001));

    in.leave();
    yse_patcher_destroy(patch);
    yse_system_close(sys);
  }

  TEST_CASE("c-api synth: MPE zones and the bend range (#1591)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    // The bend that a voice gets in semitones, as the level.
    PatchSynth in;
    YsePatcher* patch = yse_patcher_create();
    REQUIRE(yse_patcher_init(patch, 1) == YSE_OK);
    YsePHandle* note = yse_patcher_create_object(patch, ".voice", nullptr);
    YsePHandle* scaled = yse_patcher_create_object(patch, ".*", "0.01");
    YsePHandle* level = yse_patcher_create_object(patch, "~sig", nullptr);
    YsePHandle* dac = yse_patcher_create_object(patch, "~dac", nullptr);
    yse_patcher_connect(patch, note, 6, scaled, 0);
    yse_patcher_connect(patch, scaled, 0, level, 0);
    yse_patcher_connect(patch, level, 0, dac, 0);
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, patch, 4, 0, 0, 127, 30.0f) == YSE_OK);
    in.play(4);

    // The ordinary two semitones give the scale.
    yse_synth_pitch_wheel(in.syn, 2, 1.0f);
    yse_synth_note_on(in.syn, 2, 60, 1.0f);
    const float unit = in.level(in.blocks(0.05)) / 2.f;
    REQUIRE(unit > 0.f);

    yse_synth_pitch_bend_range(in.syn, 2, 12.0f);
    yse_synth_pitch_bend_range(in.syn, 0, 7.0f); // no channel: ignored
    yse_synth_pitch_bend_range(in.syn, 17, 7.0f);
    CHECK(in.level(in.blocks(0.05)) / unit == doctest::Approx(12.f).epsilon(0.001));

    yse_synth_mpe(in.syn, 15, 0);
    in.level(in.blocks(0.1)); // the note is released
    yse_synth_note_on(in.syn, 2, 60, 1.0f);
    yse_synth_pitch_wheel(in.syn, 2, 0.25f);
    CHECK(in.level(in.blocks(0.05)) / unit == doctest::Approx(12.f).epsilon(0.001));
    yse_synth_pitch_wheel(in.syn, 1, 0.5f); // the master
    CHECK(in.level(in.blocks(0.05)) / unit == doctest::Approx(13.f).epsilon(0.001));

    in.leave();
    yse_patcher_destroy(patch);
    yse_system_close(sys);
  }

  // ─── notes while the sound does not render (#1502) ────────────────────────

  TEST_CASE("c-api synth: notes that come and go while the sound is silent stay silent (#1502)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.01f) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    drainFor(sys, 50);

    // The other sound is a synth that nobody plays: it takes the only place
    // when the first one moves away.
    YseSynth* nearSyn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sine(nearSyn, 1, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.01f) ==
            YSE_OK);
    YseSound* nearSnd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(nearSyn, nearSnd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(nearSnd);
    REQUIRE(drainUntilVoices(sys, nearSyn, 1));
    drainFor(sys, 50);

    auto peak = [&](int blocks) {
      float most = 0.f;
      for (int i = 0; i < blocks; ++i) {
        render(sys, 1);
        most = std::max(most, yse_channel_get_peak_linear_post(yse_channel_master()));
      }
      return most;
    };
    REQUIRE(peak(4) == 0.f);

    const int maxSounds = yse_system_get_max_sounds(sys);
    const yse_pos_t here = {0.f, 0.f, 0.f};
    const yse_pos_t away = {500.f, 0.f, 0.f};
    enum { PAUSE, STOP, STOP_PAUSED, VIRTUAL, ENGINE } how = PAUSE;
    SUBCASE("pause") {}
    SUBCASE("stop") {
      how = STOP;
    }
    SUBCASE("pause, then stop") {
      how = STOP_PAUSED;
    }
    SUBCASE("virtual") {
      how = VIRTUAL;
    }
    SUBCASE("the engine paused") {
      how = ENGINE;
    }
    CAPTURE(static_cast<int>(how));
    auto quiet = [&] {
      if (how == PAUSE || how == STOP_PAUSED) yse_sound_pause(snd);
      if (how == STOP) yse_sound_stop(snd);
      if (how == VIRTUAL) {
        yse_system_set_max_sounds(sys, 1);
        yse_sound_set_pos(snd, &away);
      }
      if (how == ENGINE) {
        yse_system_pause(sys);
        return;
      }
      render(sys, 10);
      if (how == STOP_PAUSED) yse_sound_stop(snd);
      render(sys, 10);
    };
    auto again = [&] {
      if (how == VIRTUAL) {
        yse_system_set_max_sounds(sys, maxSounds);
        yse_sound_set_pos(snd, &here);
      } else if (how == ENGINE) {
        yse_system_resume(sys);
      } else {
        yse_sound_play(snd);
      }
    };

    // Blocks that go by between the messages: none, or some.
    for (int gap : {0, 3}) {
      if (how == ENGINE && gap > 0) break; // none does
      CAPTURE(gap);
      quiet();
      for (int note = 60; note < 70; ++note) {
        yse_synth_note_on(syn, 1, note, 1.0f);
        render(sys, gap);
        yse_synth_note_off(syn, 1, note, 0.0f);
      }
      again();
      CHECK(peak(40) == 0.f);

      // Played again, a short note is heard.
      yse_synth_note_on(syn, 1, 60, 1.0f);
      yse_synth_note_off(syn, 1, 60, 0.0f);
      CHECK(peak(20) > 0.001f);
      render(sys, 100);
      REQUIRE(peak(4) < 1e-5f);

      // A held one starts, and ends, though far more was sent than the inbox takes.
      quiet();
      yse_synth_note_on(syn, 1, 60, 1.0f);
      yse_synth_note_on(syn, 1, 64, 1.0f);
      for (int i = 0; i < 3000; ++i) {
        yse_synth_controller(syn, 1, 7, 0.5f);
        if (i % 100 == 0) render(sys, gap);
      }
      yse_synth_note_off(syn, 1, 64, 0.0f);
      again();
      CHECK(peak(40) > 0.001f);
      yse_synth_note_off(syn, 1, 60, 0.0f);
      render(sys, 200);
      CHECK(peak(20) < 1e-5f);
    }

    yse_system_set_max_sounds(sys, maxSounds);
    yse_sound_destroy(snd);
    yse_sound_destroy(nearSnd);
    yse_synth_destroy(syn);
    yse_synth_destroy(nearSyn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── a stop that finds the sound silent (#1528) ───────────────────────────

  TEST_CASE("c-api synth: a stopped sound does not play on, however it stopped (#1528)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.01f) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    // Nobody plays this one: it takes the only place when the first moves away.
    YseSynth* nearSyn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sine(nearSyn, 1, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.01f) ==
            YSE_OK);
    YseSound* nearSnd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(nearSyn, nearSnd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(nearSnd);
    REQUIRE(drainUntilVoices(sys, nearSyn, 1));
    drainFor(sys, 50);

    auto peak = [&](int blocks) {
      float most = 0.f;
      for (int i = 0; i < blocks; ++i) {
        render(sys, 1);
        most = std::max(most, yse_channel_get_peak_linear_post(yse_channel_master()));
      }
      return most;
    };
    const int maxSounds = yse_system_get_max_sounds(sys);
    const yse_pos_t here = {0.f, 0.f, 0.f};
    const yse_pos_t away = {500.f, 0.f, 0.f};
    enum {
      PLAYING,
      PAUSED,
      FADED,
      VIRTUAL,
      VIRTUAL_PAUSED,
      VIRTUAL_FADED,
      NO_STOP,
      VIRTUAL_NO_STOP
    } how = PLAYING;
    SUBCASE("while it played") {}
    SUBCASE("while it was paused") {
      how = PAUSED;
    }
    SUBCASE("at the end of a fade") {
      how = FADED;
    }
    SUBCASE("while it was virtual") {
      how = VIRTUAL;
    }
    SUBCASE("while it was virtual, after a pause") {
      how = VIRTUAL_PAUSED;
    }
    SUBCASE("at the end of a fade while it was virtual (#1530)") {
      how = VIRTUAL_FADED;
    }
    SUBCASE("only paused: it does play on") {
      how = NO_STOP;
    }
    SUBCASE("only virtual: it does play on") {
      how = VIRTUAL_NO_STOP;
    }
    CAPTURE(static_cast<int>(how));
    const bool stopped = how != NO_STOP && how != VIRTUAL_NO_STOP;

    // Whether a note is struck after the stop. It starts when the sound plays.
    for (bool struck : {false, true}) {
      CAPTURE(struck);
      // Two notes: one that its key holds, and one that the pedal holds.
      yse_synth_note_on(syn, 1, 60, 1.0f);
      yse_synth_sustain(syn, 1, 1);
      yse_synth_note_on(syn, 1, 64, 1.0f);
      yse_synth_note_off(syn, 1, 64, 0.0f);
      REQUIRE(peak(20) > 0.001f);

      if (how == VIRTUAL || how == VIRTUAL_PAUSED || how == VIRTUAL_FADED ||
          how == VIRTUAL_NO_STOP) {
        yse_system_set_max_sounds(sys, 1);
        yse_sound_set_pos(snd, &away);
        render(sys, 10);
        REQUIRE(peak(4) == 0.f);
      }
      if (how == PAUSED || how == VIRTUAL_PAUSED || how == NO_STOP) {
        yse_sound_pause(snd);
        render(sys, 10);
      }
      if (how == FADED || how == VIRTUAL_FADED) {
        yse_sound_fade_and_stop(snd, 20);
        render(sys, 100);
        REQUIRE(yse_sound_is_stopped(snd) == 1);
        yse_sound_set_volume(snd, 0.8f, 0); // the fade left it at 0
      } else if (stopped) {
        yse_sound_stop(snd);
      }
      render(sys, 10);
      if (struck) yse_synth_note_on(syn, 1, 67, 1.0f);
      render(sys, 10);

      yse_sound_play(snd);
      render(sys, 10);
      yse_system_set_max_sounds(sys, maxSounds);
      yse_sound_set_pos(snd, &here);
      const float level = peak(40);
      if (stopped && !struck)
        CHECK(level == 0.f);
      else
        CHECK(level > 0.001f);

      if (stopped && struck) {
        // The pedal is still down: it holds the note after its key came up.
        yse_synth_note_off(syn, 1, 67, 0.0f);
        render(sys, 100);
        CHECK(peak(4) > 0.001f);
        yse_synth_sustain(syn, 1, 0);
        render(sys, 100);
        CHECK(peak(4) < 1e-5f);
      }
      yse_synth_all_notes_off(syn, 0);
      yse_synth_sustain(syn, 1, 0);
      render(sys, 100);
      REQUIRE(peak(4) < 1e-5f);
    }

    yse_sound_destroy(snd);
    yse_sound_destroy(nearSnd);
    yse_synth_destroy(syn);
    yse_synth_destroy(nearSyn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // A plain sound is tested here too: both kinds share the volume and fade code.
  TEST_CASE("c-api sound: a volume set after fade_and_stop takes effect (#1529)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    bool isSynth = false;
    SUBCASE("a plain sound") {}
    SUBCASE("a synth's sound") {
      isSynth = true;
    }
    CAPTURE(isSynth);

    YseSound* snd = yse_sound_create();
    YseSynth* syn = nullptr;
    YseDspBuffer* tone = nullptr;
    if (isSynth) {
      syn = yse_synth_create();
      REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.01f) == YSE_OK);
      REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
      REQUIRE(drainUntilVoices(sys, syn, 4));
    } else {
      const unsigned int len = 4096;
      tone = yse_dsp_buffer_create(len, 0);
      REQUIRE(tone != nullptr);
      std::vector<float> wave(len);
      for (unsigned int i = 0; i < len; ++i)
        wave[i] = 0.5f * std::sin(2.0f * 3.14159265f * 32.0f * static_cast<float>(i) /
                                  static_cast<float>(len));
      REQUIRE(yse_dsp_buffer_write(tone, 0, wave.data(), len) == len);
      REQUIRE(yse_sound_load_buffer(snd, tone, yse_channel_master(), 1, 0.8f) == YSE_OK);
      REQUIRE(TestHelpers::pacedPump(
          2000, [&] { return yse_sound_is_ready(snd) != 0; }, [&] { render(sys, 1); }, 2));
    }

    auto peak = [&](int blocks) {
      float most = 0.f;
      for (int i = 0; i < blocks; ++i) {
        render(sys, 1);
        most = std::max(most, yse_channel_get_peak_linear_post(yse_channel_master()));
      }
      return most;
    };
    // A stop ends the notes of a synth, so every start strikes a new one.
    auto play = [&] {
      yse_sound_play(snd);
      if (isSynth) yse_synth_note_on(syn, 1, 60, 1.0f);
      render(sys, 20);
    };

    play();
    const float full = peak(40);
    REQUIRE(full > 0.001f);

    // After the fade. 0.8 is the volume the sound had before it.
    for (const float volume : {0.8f, 0.4f, 0.8f}) {
      CAPTURE(volume);
      yse_sound_fade_and_stop(snd, 20);
      CHECK(yse_sound_get_volume(snd) == 0.f);
      render(sys, 100);
      REQUIRE(yse_sound_is_stopped(snd) == 1);
      CHECK(yse_sound_get_volume(snd) == 0.f);

      // play() alone does not bring the old volume back.
      play();
      CHECK(peak(40) == 0.f);
      yse_sound_stop(snd);
      render(sys, 10);

      yse_sound_set_volume(snd, volume, 0);
      CHECK(yse_sound_get_volume(snd) == doctest::Approx(volume));
      play();
      CHECK(peak(40) == doctest::Approx(full * volume / 0.8f).epsilon(0.02));
    }

    // Before the fade has ended: in the same update, or some blocks later.
    for (const int blocks : {0, 10}) {
      for (const float volume : {0.8f, 0.4f, 0.8f}) {
        CAPTURE(blocks);
        CAPTURE(volume);
        yse_sound_fade_and_stop(snd, 200);
        render(sys, blocks);
        yse_sound_set_volume(snd, volume, 0);
        CHECK(yse_sound_get_volume(snd) == doctest::Approx(volume));
        render(sys, 200);
        CHECK(yse_sound_is_playing(snd) == 1);
        CHECK(peak(40) == doctest::Approx(full * volume / 0.8f).epsilon(0.02));
      }
    }

    // The stop was cancelled along with the fade: silence does not bring it back.
    yse_sound_set_volume(snd, 0.f, 0);
    render(sys, 20);
    CHECK(yse_sound_is_playing(snd) == 1);
    yse_sound_set_volume(snd, 0.8f, 0);
    render(sys, 20);
    CHECK(peak(40) == doctest::Approx(full).epsilon(0.02));

    // A volume of 0 is where the fade goes already: it still ends in a stop.
    yse_sound_fade_and_stop(snd, 200);
    render(sys, 10);
    yse_sound_set_volume(snd, 0.f, 0);
    render(sys, 200);
    CHECK(yse_sound_is_stopped(snd) == 1);

    // A volume before the fade does not cancel it, also not in the same update.
    yse_sound_set_volume(snd, 0.8f, 0);
    play();
    yse_sound_set_volume(snd, 0.4f, 0);
    yse_sound_fade_and_stop(snd, 20);
    render(sys, 100);
    CHECK(yse_sound_is_stopped(snd) == 1);

    yse_sound_destroy(snd);
    if (syn != nullptr) yse_synth_destroy(syn);
    drainFor(sys, 300);
    if (tone != nullptr) yse_dsp_buffer_destroy(tone);
    yse_system_close(sys);
  }

  TEST_CASE("c-api synth: a note sent before the voices are set up is heard, ended or not (#352)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.01f) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_synth_note_on(syn, 1, 60, 1.0f);
    yse_synth_note_off(syn, 1, 60, 0.0f);
    bool playing = false;
    SUBCASE("the sound plays") {
      yse_sound_play(snd);
      playing = true;
    }
    SUBCASE("the sound plays later") {}

    float most = 0.f;
    TestHelpers::pacedPump(
        2000, [&] { return playing && most > 0.001f; },
        [&] {
          render(sys, 1);
          most = std::max(most, yse_channel_get_peak_linear_post(yse_channel_master()));
          if (!playing && yse_synth_get_num_voices(syn) == 4) {
            render(sys, 20);
            yse_sound_play(snd);
            playing = true;
          }
        },
        2);
    CHECK(most > 0.001f);
    render(sys, 200);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── onNoteEvent hook installs, fires on the audio thread, and clears ─────

  TEST_CASE("c-api synth: note callback fires and clears") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    g_noteOnCalls.store(0, std::memory_order_relaxed);
    g_noteOffCalls.store(0, std::memory_order_relaxed);

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.02f) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 1.0f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));

    // Install the hook, then drive note-ons/offs; the hook fires inside the
    // offline render (audio thread), before allocation.
    yse_synth_set_note_callback(syn, &testNoteCb);
    yse_synth_note_on(syn, 1, 60, 1.0f);
    yse_synth_note_on(syn, 1, 62, 1.0f);
    render(sys, 3);
    yse_synth_note_off(syn, 1, 60, 0.0f);
    yse_synth_note_off(syn, 1, 62, 0.0f);
    render(sys, 3);

    CHECK(g_noteOnCalls.load(std::memory_order_relaxed) == 2);
    CHECK(g_noteOffCalls.load(std::memory_order_relaxed) == 2);

    // Clear the hook: subsequent events must not reach it.
    yse_synth_set_note_callback(syn, nullptr);
    const int onsBefore = g_noteOnCalls.load(std::memory_order_relaxed);
    yse_synth_note_on(syn, 1, 64, 1.0f);
    render(sys, 3);
    CHECK(g_noteOnCalls.load(std::memory_order_relaxed) == onsBefore);

    yse_synth_all_notes_off(syn, 0);
    render(sys, 4);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300); // let the delete jobs free the impls before close
    yse_system_close(sys);
  }

  // ─── note callbacks route per synth with an exact int note_on (#899) ──────

  TEST_CASE("c-api synth: note callbacks route per synth with int note_on") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;
    resetAB();

    YseSynth* synA = yse_synth_create();
    YseSynth* synB = yse_synth_create();
    REQUIRE(synA != nullptr);
    REQUIRE(synB != nullptr);
    REQUIRE(yse_synth_add_voices_sine(synA, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.02f) == YSE_OK);
    REQUIRE(yse_synth_add_voices_sine(synB, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.02f) == YSE_OK);

    YseSound* sndA = yse_sound_create();
    YseSound* sndB = yse_sound_create();
    REQUIRE(sndA != nullptr);
    REQUIRE(sndB != nullptr);
    REQUIRE(yse_synth_attach_to_sound(synA, sndA, nullptr, 1.0f) == YSE_OK);
    REQUIRE(yse_synth_attach_to_sound(synB, sndB, nullptr, 1.0f) == YSE_OK);
    yse_sound_play(sndA);
    yse_sound_play(sndB);
    REQUIRE(drainUntilVoices(sys, synA, 4));
    REQUIRE(drainUntilVoices(sys, synB, 4));

    // Distinct callbacks on two synths: each sees only its own synth's events.
    yse_synth_set_note_callback(synA, &noteCbA);
    yse_synth_set_note_callback(synB, &noteCbB);
    yse_synth_note_on(synA, 1, 60, 1.0f);
    yse_synth_note_on(synB, 1, 62, 1.0f);
    yse_synth_note_on(synB, 1, 64, 1.0f);
    render(sys, 3);
    yse_synth_note_off(synA, 1, 60, 0.0f);
    yse_synth_note_off(synB, 1, 62, 0.0f);
    yse_synth_note_off(synB, 1, 64, 0.0f);
    render(sys, 3);

    CHECK(g_aOn.load(std::memory_order_relaxed) == 1);
    CHECK(g_aOff.load(std::memory_order_relaxed) == 1);
    CHECK(g_bOn.load(std::memory_order_relaxed) == 2);
    CHECK(g_bOff.load(std::memory_order_relaxed) == 2);
    CHECK(g_aBad.load(std::memory_order_relaxed) == 0); // note_on always exactly 0 / 1
    CHECK(g_bBad.load(std::memory_order_relaxed) == 0);

    // Share one callback across both synths, then clear it on A only: B keeps
    // dispatching through the shared trampoline, A goes silent.
    resetAB();
    yse_synth_set_note_callback(synB, &noteCbA);
    yse_synth_set_note_callback(synA, nullptr);
    yse_synth_note_on(synA, 1, 60, 1.0f);
    yse_synth_note_on(synB, 1, 62, 1.0f);
    render(sys, 3);
    CHECK(g_aOn.load(std::memory_order_relaxed) == 1); // only synB's note-on
    CHECK(g_bOn.load(std::memory_order_relaxed) == 0);
    CHECK(g_aBad.load(std::memory_order_relaxed) == 0);

    yse_synth_set_note_callback(synB, nullptr);
    yse_synth_all_notes_off(synA, 0);
    yse_synth_all_notes_off(synB, 0);
    render(sys, 4);

    yse_sound_destroy(sndA);
    yse_sound_destroy(sndB);
    yse_synth_destroy(synA);
    yse_synth_destroy(synB);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── note on / off driven by a YseNote (issue #909) ───────────────────────

  TEST_CASE("c-api synth: note_on_note / note_off_note play a YseNote") {
    // NULL synth or NULL note is a no-op, with or without an engine.
    YseNote* probe = yse_note_create(60.0f, 1.0f, 1.0f, 1);
    REQUIRE(probe != nullptr);
    yse_synth_note_on_note(nullptr, probe);
    yse_synth_note_off_note(nullptr, probe);

    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) {
      yse_note_destroy(probe);
      return;
    }
    g_recOn.store(0, std::memory_order_relaxed);
    g_recOff.store(0, std::memory_order_relaxed);

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.001f, 1.0f, 0.02f) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 1.0f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    yse_synth_set_note_callback(syn, &recordNoteCb);

    yse_synth_note_on_note(syn, nullptr); // NULL note: nothing dispatched
    render(sys, 3);
    CHECK(g_recOn.load(std::memory_order_relaxed) == 0);

    // A fractional pitch plays the nearest key; the note's volume is the
    // velocity.
    YseNote* n = yse_note_create(61.6f, 0.55f, 1.0f, 2);
    REQUIRE(n != nullptr);
    yse_synth_note_on_note(syn, n);
    render(sys, 3);
    CHECK(g_recOn.load(std::memory_order_relaxed) == 1);
    CHECK(g_recOnNote.load(std::memory_order_relaxed) == doctest::Approx(62.0f));
    CHECK(g_recOnVel.load(std::memory_order_relaxed) == doctest::Approx(0.55f));

    // The same note releases the key it started.
    yse_synth_note_off_note(syn, n);
    render(sys, 3);
    CHECK(g_recOff.load(std::memory_order_relaxed) == 1);
    CHECK(g_recOffNote.load(std::memory_order_relaxed) == doctest::Approx(62.0f));

    yse_synth_set_note_callback(syn, nullptr);
    yse_synth_all_notes_off(syn, 0);
    render(sys, 4);
    yse_note_destroy(n);
    yse_note_destroy(probe);
    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── split keyboard: several groups sum into one voice count ──────────────

  TEST_CASE("c-api synth: split keyboard builds multiple groups") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    // Bass below C3, lead C3 and up — both on channel 1.
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 1, 0, 47, 0.005f, 0.05f, 0.8f, 0.1f) == YSE_OK);
    REQUIRE(yse_synth_add_voices_sine(syn, 6, 1, 48, 127, 0.005f, 0.05f, 0.8f, 0.1f) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.7f) == YSE_OK);
    yse_sound_play(snd);

    REQUIRE(drainUntilVoices(sys, syn, 10));
    CHECK(yse_synth_get_num_voices(syn) == 10);

    // A low note lands in the bass group, a high note in the lead group.
    yse_synth_note_on(syn, 1, 36, 1.0f);
    yse_synth_note_on(syn, 1, 72, 1.0f);
    render(sys, 4);
    yse_synth_all_notes_off(syn, 1);
    render(sys, 6);

    CHECK(yse_synth_get_num_voices(syn) == 10);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300); // let the delete jobs free the impls before close
    yse_system_close(sys);
  }

  // ─── per-note positioning: NULL-handle safety (no engine required) ─────────

  TEST_CASE("c-api synth: position-handler NULL handles are null-safe") {
    YseSynthPositionParams params{};
    // Fallible entry point rejects a NULL handle explicitly.
    CHECK(yse_synth_set_position_handler(nullptr, YSE_POSITION_HANDLER_RANDOM_SPREAD, &params) ==
          YSE_ERR_INVALID_HANDLE);
    // Void entry points must no-op, not crash, on a NULL handle.
    yse_synth_handler_param(nullptr, YSE_HANDLER_PARAM_CENTER_X, 1.0f);
    yse_synth_note_position(nullptr, 1, 60, 1.0f, 2.0f, 3.0f);
    // get_voice_position writes the origin on a NULL handle and tolerates NULL outs.
    float x = 9.f, y = 9.f, z = 9.f;
    yse_synth_get_voice_position(nullptr, 1, 60, &x, &y, &z);
    CHECK(x == 0.f);
    CHECK(y == 0.f);
    CHECK(z == 0.f);
    yse_synth_get_voice_position(nullptr, 1, 60, nullptr, nullptr, nullptr);
  }

  // ─── randomSpread: distinct per-note positions + steerable centre ──────────
  //
  // The issue's acceptance case, driven entirely through the flat C ABI: create
  // a synth, select the random-spread handler, play notes, and observe distinct
  // per-note positions via engine introspection (yse_synth_get_voice_position).
  // Then steer the shared centre with yse_synth_handler_param and confirm the
  // whole scatter tracks it.

  TEST_CASE("c-api synth: randomSpread gives distinct per-note positions") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 8, 0, 0, 127, 0.005f, 0.05f, 0.8f, 0.05f) == YSE_OK);

    // Select the random-spread handler with a generous radius and a fixed seed,
    // BEFORE attach (the engine rejects a handler swap after the pool is built).
    YseSynthPositionParams params{};
    params.spread_radius = 5.0f;
    params.spread_seed = 1234u;
    REQUIRE(yse_synth_set_position_handler(syn, YSE_POSITION_HANDLER_RANDOM_SPREAD, &params) ==
            YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 8));

    // Sound six distinct notes; each lands on its own slot with its own draw.
    const int base = 60;
    const int n = 6;
    for (int i = 0; i < n; ++i)
      yse_synth_note_on(syn, 1, base + i, 0.7f);
    render(sys, 3);

    // Collect each note's position and require distinct scatter: at least one
    // pair differs (radius 5 across separate RNG streams -> effectively all do).
    float px[n], py[n], pz[n];
    for (int i = 0; i < n; ++i)
      yse_synth_get_voice_position(syn, 1, base + i, &px[i], &py[i], &pz[i]);
    int distinctPairs = 0;
    for (int i = 0; i < n; ++i) {
      // Draw sits inside the radius sphere around the origin centre.
      CHECK(std::sqrt(px[i] * px[i] + py[i] * py[i] + pz[i] * pz[i]) <= 5.0f * 1.7321f + 1e-3f);
      for (int j = i + 1; j < n; ++j) {
        if (px[i] != px[j] || py[i] != py[j] || pz[i] != pz[j]) ++distinctPairs;
      }
    }
    CHECK(distinctPairs > 0);

    // Steer the shared centre far along +X; the held scatter tracks it next block.
    float bx = px[0];
    yse_synth_handler_param(syn, YSE_HANDLER_PARAM_CENTER_X, 100.0f);
    render(sys, 3);
    float ax = 0.f, ay = 0.f, az = 0.f;
    yse_synth_get_voice_position(syn, 1, base, &ax, &ay, &az);
    CHECK(ax > bx + 90.0f); // moved by ~the centre shift, radius aside

    yse_synth_all_notes_off(syn, 0);
    render(sys, 6);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── orbit: swarm notes trace distinct, moving orbits ──────────────────────

  TEST_CASE("c-api synth: orbit handler moves voices over time") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 8, 0, 0, 127, 0.005f, 0.05f, 0.8f, 0.1f) == YSE_OK);

    // Fixed-radius orbit so phase alone separates notes; a brisk rate so a few
    // blocks visibly advance each orbit.
    YseSynthPositionParams params{};
    params.orbit_radius = 2.0f;
    params.orbit_velocity_radius = 0.0f;
    params.orbit_aftertouch_widen = 0.0f;
    params.orbit_rate = 4.0f;
    params.orbit_height = 0.0f;
    params.orbit_release_slow = 0.5f;
    REQUIRE(yse_synth_set_position_handler(syn, YSE_POSITION_HANDLER_ORBIT, &params) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 8));

    const int base = 48;
    const int n = 6;
    for (int i = 0; i < n; ++i)
      yse_synth_note_on(syn, 1, base + i, 0.8f);
    render(sys, 2);

    // Distinct per note, and each sits on the fixed-radius ring.
    float fx[n], fy[n], fz[n];
    for (int i = 0; i < n; ++i) {
      yse_synth_get_voice_position(syn, 1, base + i, &fx[i], &fy[i], &fz[i]);
      CHECK(std::sqrt(fx[i] * fx[i] + fz[i] * fz[i]) == doctest::Approx(2.0).epsilon(0.05));
    }
    int distinctPairs = 0;
    for (int i = 0; i < n; ++i)
      for (int j = i + 1; j < n; ++j)
        if (fx[i] != fx[j] || fz[i] != fz[j]) ++distinctPairs;
    CHECK(distinctPairs > 0);

    // Advance several blocks: every note's orbit has moved.
    render(sys, 30);
    int moved = 0;
    for (int i = 0; i < n; ++i) {
      float cx = 0.f, cy = 0.f, cz = 0.f;
      yse_synth_get_voice_position(syn, 1, base + i, &cx, &cy, &cz);
      if (cx != fx[i] || cz != fz[i]) ++moved;
    }
    CHECK(moved == n);

    yse_synth_all_notes_off(syn, 0);
    render(sys, 6);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── static handler holds a fixed position; unknown kind is rejected ───────

  TEST_CASE("c-api synth: static handler fixes every voice's position") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.005f, 0.05f, 0.8f, 0.05f) == YSE_OK);

    // Unknown kind is rejected before any prototype is built.
    CHECK(yse_synth_set_position_handler(syn, (YseSynthPositionHandler)999, nullptr) ==
          YSE_ERR_INVALID_ARGUMENT);

    YseSynthPositionParams params{};
    params.static_x = 7.0f;
    params.static_y = -1.0f;
    params.static_z = -3.0f;
    REQUIRE(yse_synth_set_position_handler(syn, YSE_POSITION_HANDLER_STATIC, &params) == YSE_OK);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));

    yse_synth_note_on(syn, 1, 60, 0.9f);
    render(sys, 3);
    float x = 0.f, y = 0.f, z = 0.f;
    yse_synth_get_voice_position(syn, 1, 60, &x, &y, &z);
    CHECK(x == doctest::Approx(7.0f));
    CHECK(y == doctest::Approx(-1.0f));
    CHECK(z == doctest::Approx(-3.0f));

    yse_synth_all_notes_off(syn, 0);
    render(sys, 6);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── no handler: default origin, then app-driven notePosition placement ────
  //
  // With no handler attached, notePosition is the imperative placement path (a
  // handler would re-steer the voice each block; see the header docs).

  TEST_CASE("c-api synth: notePosition places voices with no handler") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.005f, 0.05f, 0.8f, 0.05f) == YSE_OK);
    // No set_position_handler call — voices default to the aggregate origin.

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));

    yse_synth_note_on(syn, 1, 60, 0.9f);
    render(sys, 3);
    float x = 9.f, y = 9.f, z = 9.f;
    yse_synth_get_voice_position(syn, 1, 60, &x, &y, &z);
    CHECK(x == doctest::Approx(0.0f));
    CHECK(y == doctest::Approx(0.0f));
    CHECK(z == doctest::Approx(0.0f));

    // notePosition places the voice imperatively (bounded RT-safe message).
    yse_synth_note_position(syn, 1, 60, -4.0f, 0.0f, 2.0f);
    render(sys, 3);
    yse_synth_get_voice_position(syn, 1, 60, &x, &y, &z);
    CHECK(x == doctest::Approx(-4.0f));
    CHECK(z == doctest::Approx(2.0f));

    yse_synth_all_notes_off(syn, 0);
    render(sys, 6);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── destroying a never-attached synth (issue #1175) ──────────────────────
  //
  // yse_synth_destroy() used to free the handle's voice prototypes while the
  // synth's implementation still held raw pointers to them in its pending
  // voice-group requests. The setup pool then cloned freed memory on the next
  // update(): a VA / FM prototype copies a shared_ptr patch out of that memory
  // and crashes; a sine one was a silent use-after-free (ASan reports both).

  TEST_CASE("c-api synth: destroying a never-attached synth is a clean no-op (#1175)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    // The issue's matrix: VA and FM groups, destroyed before any setup ran.
    YseSynth* va = yse_synth_create();
    REQUIRE(va != nullptr);
    REQUIRE(yse_synth_add_voices_va(va, 2, 0, 0, 127) == YSE_OK);
    yse_synth_destroy(va);

    YseSynth* fm = yse_synth_create();
    REQUIRE(fm != nullptr);
    REQUIRE(yse_synth_add_voices_fm(fm, 2, 0, 0, 127) == YSE_OK);
    yse_synth_destroy(fm);

    // The follow-up comment's loop: a sine synth destroyed unattached, with an
    // update + render after each destroy.
    for (int i = 0; i < 20; ++i) {
      YseSynth* s = yse_synth_create();
      REQUIRE(s != nullptr);
      REQUIRE(yse_synth_add_voices_sine(s, 1, 0, 0, 127, 0.01f, 0.1f, 0.8f, 0.2f) == YSE_OK);
      yse_synth_destroy(s);
      render(sys, 1);
    }

    // A later synth attached to a sound still builds and plays.
    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.01f, 0.8f, 0.05f) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 1.0f) == YSE_OK);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    CHECK(yse_synth_get_num_voices(syn) == 4);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // Issue #1177, the reporter's C ABI order. Bringing synth `a` to its voice
  // count leaves a spare setup pass queued; it used to run during the gap
  // before `b`'s first add_voices, claim `b` with no voice groups and seal it
  // at 0 voices for good. A synth is now only set up once it is attached.
  TEST_CASE("c-api synth: voices added after a gap before attach are cloned (#1177)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* a = yse_synth_create();
    REQUIRE(a != nullptr);
    REQUIRE(yse_synth_add_voices_sine(a, 4, 0, 0, 127, 0.001f, 0.01f, 0.8f, 0.05f) == YSE_OK);
    YseSound* sa = yse_sound_create();
    REQUIRE(sa != nullptr);
    REQUIRE(yse_synth_attach_to_sound(a, sa, nullptr, 1.0f) == YSE_OK);
    // The reporter's pump: update + render, then an idle gap, so the slow pool
    // backs off to its sleeping poll.
    for (int i = 0; i < 300 && yse_synth_get_num_voices(a) < 4; ++i) {
      yse_system_update(sys);
      yse_system_render_offline(sys, 1);
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(yse_synth_get_num_voices(a) == 4);
    // This tick still sees `a` loading (set up, not yet promoted) and used to
    // queue the spare pass, which the backed-off pool picks up a moment later.
    yse_system_update(sys);
    yse_system_render_offline(sys, 1);

    YseSynth* b = yse_synth_create();
    REQUIRE(b != nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(30)); // the spare pass's window
    REQUIRE(yse_synth_add_voices_sine(b, 4, 0, 0, 127, 0.001f, 0.01f, 0.8f, 0.05f) == YSE_OK);
    YseSound* sb = yse_sound_create();
    REQUIRE(sb != nullptr);
    REQUIRE(yse_synth_attach_to_sound(b, sb, nullptr, 1.0f) == YSE_OK);
    CHECK(drainUntilVoices(sys, b, 4));
    CHECK(yse_synth_get_num_voices(b) == 4);

    yse_sound_destroy(sb);
    yse_sound_destroy(sa);
    drainFor(sys, 300);
    yse_synth_destroy(b);
    yse_synth_destroy(a);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // Issue #1336, the reporter's C ABI order. The attach seals the voice pool
  // and the position handler: a call made after it must fail with an error
  // status and add nothing, even though the setup pass has not run yet. It used
  // to return YSE_OK and be cloned whenever it beat the setup job (6 voices,
  // not 4), and only be dropped, still with YSE_OK, once setup had run.
  TEST_CASE("c-api synth: add-voices and handler calls after attach are rejected (#1336)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sine(syn, 4, 0, 0, 127, 0.001f, 0.01f, 0.8f, 0.05f) == YSE_OK);
    YseSynthPositionParams params{};
    params.static_x = 3.0f;
    params.static_y = 2.0f;
    params.static_z = -4.0f;
    REQUIRE(yse_synth_set_position_handler(syn, YSE_POSITION_HANDLER_STATIC, &params) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 1.0f) == YSE_OK);

    // After the attach, before any update / render: the setup pass cannot have
    // run, so only the attach can be what refuses these.
    CHECK(yse_synth_add_voices_sine(syn, 2, 0, 0, 127, 0.001f, 0.01f, 0.8f, 0.05f) ==
          YSE_ERR_GENERIC);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    CHECK(yse_synth_add_voices_va(syn, 2, 0, 0, 127) == YSE_ERR_GENERIC);
    CHECK(yse_synth_add_voices_fm(syn, 2, 0, 0, 127) == YSE_ERR_GENERIC);
    YseSynthPositionParams moved{};
    moved.static_x = -9.0f;
    CHECK(yse_synth_set_position_handler(syn, YSE_POSITION_HANDLER_STATIC, &moved) ==
          YSE_ERR_GENERIC);

    REQUIRE(drainUntilVoices(sys, syn, 4));
    render(sys, 10);
    CHECK(yse_synth_get_num_voices(syn) == 4);

    // Once the pool is built the answer is the same.
    CHECK(yse_synth_add_voices_sine(syn, 2, 0, 0, 127, 0.001f, 0.01f, 0.8f, 0.05f) ==
          YSE_ERR_GENERIC);
    render(sys, 10);
    CHECK(yse_synth_get_num_voices(syn) == 4);

    // The handler chosen before the attach is the one the voices use.
    yse_sound_play(snd);
    yse_synth_note_on(syn, 1, 60, 0.9f);
    render(sys, 3);
    float x = 0.f, y = 0.f, z = 0.f;
    yse_synth_get_voice_position(syn, 1, 60, &x, &y, &z);
    CHECK(x == doctest::Approx(3.0f));
    CHECK(y == doctest::Approx(2.0f));
    CHECK(z == doctest::Approx(-4.0f));

    yse_synth_all_notes_off(syn, 0);
    render(sys, 6);
    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── voices that play a patch (#1481) ─────────────────────────────────────

  TEST_CASE("c-api synth: add_voices_patcher refuses what it cannot play (#1481)") {
    YseSystem* sys = yse_system_get();
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;
    LevelPatch patch;
    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);

    const auto refused = [syn](YsePatcher* p, int voices, float limit) {
      yse_clear_last_error();
      const YseStatus status = yse_synth_add_voices_patcher(syn, p, voices, 0, 0, 127, limit);
      CHECK_FALSE(std::string(yse_last_error()).empty());
      return status;
    };
    CHECK(refused(nullptr, 4, 30.0f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(refused(patch.p, 0, 30.0f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(refused(patch.p, 4, -1.0f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(refused(patch.p, 4, std::numeric_limits<float>::quiet_NaN()) == YSE_ERR_INVALID_ARGUMENT);
    YsePatcher* bare = yse_patcher_create();
    CHECK(refused(bare, 4, 30.0f) == YSE_ERR_NOT_INITIALIZED);
    yse_patcher_destroy(bare);

    // Two groups on one patch, then the attach, which seals the pool.
    REQUIRE(yse_synth_add_voices_patcher(syn, patch.p, 2, 0, 0, 59, 0.0f) == YSE_OK);
    REQUIRE(yse_synth_add_voices_patcher(syn, patch.p, 1, 0, 60, 127, 30.0f) == YSE_OK);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 1.0f) == YSE_OK);
    CHECK(refused(patch.p, 4, 30.0f) == YSE_ERR_GENERIC);
    CHECK(drainUntilVoices(sys, syn, 3));
    render(sys, 10);
    CHECK(yse_synth_get_num_voices(syn) == 3);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    yse_patcher_destroy(patch.p);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api synth: what the patcher handle gets reaches every patch voice (#1481)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    LevelPatch patch;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, patch.p, 4, 0, 40, 80,
                                         YSE_SYNTH_RELEASE_LIMIT_DEFAULT) == YSE_OK);
    in.play(4);
    CHECK(in.level(4) == 0.0f);

    // Outside the note range: nothing.
    yse_synth_note_on(in.syn, 1, 30, 1.0f);
    CHECK(in.level(4) == 0.0f);

    yse_synth_note_on(in.syn, 1, 60, 1.0f);
    const float one = in.level(8);
    REQUIRE(one > 0.001f);
    yse_synth_note_on(in.syn, 1, 64, 1.0f);
    const float two = in.level(8);
    CHECK(two == doctest::Approx(2.0f * one).epsilon(0.01));

    // Every one of these would give less if one of the voices missed it.
    REQUIRE(yse_patcher_set_parameter(patch.p, "level", 0.1f) == YSE_OK);
    CHECK(in.level(4) == doctest::Approx(2.0f * two).epsilon(0.01));
    CHECK(yse_patcher_pass_float(patch.p, 0.5f, "trim") == 1);
    CHECK(in.level(4) == doctest::Approx(two).epsilon(0.01));
    yse_phandle_set_float(patch.trimmed, 1, 2.0f);
    CHECK(in.level(4) == doctest::Approx(4.0f * two).epsilon(0.01));
    yse_phandle_set_params(patch.trimmed, "1");
    CHECK(in.level(4) == doctest::Approx(2.0f * two).epsilon(0.01));
    CHECK(yse_patcher_pass_float(patch.p, 0.05f, "level") == 1);
    CHECK(in.level(4) == doctest::Approx(two).epsilon(0.01));

    // The voices that were silent have them too.
    yse_synth_note_on(in.syn, 1, 67, 1.0f);
    yse_synth_note_on(in.syn, 1, 71, 1.0f);
    CHECK(in.level(8) == doctest::Approx(2.0f * two).epsilon(0.01));
    yse_synth_all_notes_off(in.syn, 0);
    CHECK(in.level(20) == 0.0f);

    in.leave();
    yse_patcher_destroy(patch.p);
    yse_system_close(in.sys);
  }

  TEST_CASE("c-api synth: a patch voice ends at its release limit (#1481)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;

    // A patch that always sounds and always says that it is busy.
    YsePatcher* p = yse_patcher_create();
    REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
    YsePHandle* note = yse_patcher_create_object(p, ".voice", nullptr);
    YsePHandle* gate = yse_patcher_create_object(p, ".f", nullptr);
    YsePHandle* tone = yse_patcher_create_object(p, "~sig", "0.05");
    YsePHandle* dac = yse_patcher_create_object(p, "~dac", nullptr);
    YsePHandle* busy = yse_patcher_create_object(p, "~thispoly", nullptr);
    REQUIRE(yse_patcher_connect_ex(p, note, 2, gate, 0) == YSE_CONNECT_OK);
    REQUIRE(yse_patcher_connect_ex(p, tone, 0, dac, 0) == YSE_CONNECT_OK);
    REQUIRE(yse_patcher_connect_ex(p, tone, 0, busy, 0) == YSE_CONNECT_OK);

    // One voice with a limit of 0.2 s, one with the default and one without.
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, p, 1, 1, 0, 127, 0.2f) == YSE_OK);
    REQUIRE(yse_synth_add_voices_patcher(in.syn, p, 1, 2, 0, 127,
                                         YSE_SYNTH_RELEASE_LIMIT_DEFAULT) == YSE_OK);
    REQUIRE(yse_synth_add_voices_patcher(in.syn, p, 1, 3, 0, 127, 0.0f) == YSE_OK);
    in.play(3);

    yse_synth_note_on(in.syn, 1, 60, 1.0f);
    const float one = in.level(in.blocks(0.5)); // a held note has no limit
    REQUIRE(one > 0.001f);
    yse_synth_note_off(in.syn, 1, 60, 0.0f);
    CHECK(in.level(in.blocks(0.15)) == doctest::Approx(one).epsilon(0.01));
    CHECK(in.level(in.blocks(0.1)) == 0.0f);

    yse_synth_note_on(in.syn, 2, 60, 1.0f);
    yse_synth_note_on(in.syn, 3, 60, 1.0f);
    render(in.sys, 8);
    yse_synth_all_notes_off(in.syn, 0);
    CHECK(in.level(in.blocks(29.5)) == doctest::Approx(2.0f * one).epsilon(0.01));
    CHECK(in.level(in.blocks(1.0)) == doctest::Approx(one).epsilon(0.01));

    in.leave();
    yse_patcher_destroy(p);
    yse_system_close(in.sys);
  }

  TEST_CASE("c-api synth: the patcher may go before its voices are made (#1481)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    LevelPatch patch;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, patch.p, 2, 0, 0, 127,
                                         YSE_SYNTH_RELEASE_LIMIT_DEFAULT) == YSE_OK);
    // Edited after the voices were added: an object that adds 0.05.
    yse_patcher_connect(patch.p, yse_patcher_create_object(patch.p, "~sig", "0.05"), 0, patch.dac,
                        0);
    REQUIRE(yse_patcher_set_parameter(patch.p, "level", 0.15f) == YSE_OK);
    yse_patcher_destroy(patch.p);
    in.play(2);

    yse_synth_note_on(in.syn, 1, 60, 1.0f);
    const float edited = in.level(8);
    in.leave();

    // The same without the edits is a quarter of that.
    LevelPatch plain;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, plain.p, 2, 0, 0, 127,
                                         YSE_SYNTH_RELEASE_LIMIT_DEFAULT) == YSE_OK);
    in.play(2);
    yse_synth_note_on(in.syn, 1, 60, 1.0f);
    const float one = in.level(8);
    REQUIRE(one > 0.001f);
    CHECK(edited == doctest::Approx(4.0f * one).epsilon(0.01));

    // The patcher goes while the note sounds, right after an edit. The note plays
    // on, and the next one has the edit.
    yse_patcher_connect(plain.p, yse_patcher_create_object(plain.p, "~sig", "0.05"), 0, plain.dac,
                        0);
    yse_patcher_destroy(plain.p);
    CHECK(in.level(8) == doctest::Approx(one).epsilon(0.01));
    drainFor(in.sys, 100);
    CHECK(in.level(1) == doctest::Approx(one).epsilon(0.01));
    yse_synth_note_off(in.syn, 1, 60, 0.0f);
    CHECK(in.level(8) == 0.0f);
    yse_synth_note_on(in.syn, 1, 62, 1.0f);
    CHECK(in.level(8) == doctest::Approx(2.0f * one).epsilon(0.01));

    in.leave();
    yse_system_close(in.sys);
  }

  TEST_CASE("c-api synth: the synth may go before the patcher of its voices (#1481)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    LevelPatch patch;
    for (int round = 0; round < 2; ++round) {
      in.syn = yse_synth_create();
      REQUIRE(yse_synth_add_voices_patcher(in.syn, patch.p, 2, 0, 0, 127,
                                           YSE_SYNTH_RELEASE_LIMIT_DEFAULT) == YSE_OK);
      in.play(2);
      yse_synth_note_on(in.syn, 1, 60, 1.0f);
      CHECK(in.level(8) > 0.001f);
      // While the note sounds, and without an update in between.
      yse_sound_destroy(in.snd);
      yse_synth_destroy(in.syn);
      in.snd = nullptr;
      in.syn = nullptr;
      CHECK(yse_patcher_set_parameter(patch.p, "level", 0.1f) == YSE_OK);
      CHECK(yse_patcher_pass_float(patch.p, 1.0f, "trim") == 1);
      drainFor(in.sys, 100);
    }

    // One that was never attached.
    YseSynth* unused = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(unused, patch.p, 2, 0, 0, 127, 0.0f) == YSE_OK);
    yse_synth_destroy(unused);

    float level = 0.0f;
    CHECK(yse_patcher_get_parameter(patch.p, "level", &level) == YSE_OK);
    CHECK(level == doctest::Approx(0.1f));
    yse_patcher_destroy(patch.p);
    drainFor(in.sys, 300);
    yse_system_close(in.sys);
  }

  // The host decides where the files of a patch are. It must not lose that when
  // it destroys the patcher and the voices play on.
  TEST_CASE("c-api synth: patch voices get no files once a patcher with a resolver went (#1481)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    const TestHelpers::ScopedWorkingDirectory cwd("yse_capi_voice_files_1481");
    std::ofstream(cwd.path() / "notes.txt") << "1, 2;\n";

    // Each note reads the file; the voice sounds once it is in.
    const auto build = [] {
      YsePatcher* p = yse_patcher_create();
      REQUIRE(yse_patcher_init(p, 1) == YSE_OK);
      YsePHandle* note = yse_patcher_create_object(p, ".voice", nullptr);
      YsePHandle* start = yse_patcher_create_object(p, ".sel", "1");
      YsePHandle* read = yse_patcher_create_object(p, ".m", "read notes.txt");
      YsePHandle* coll = yse_patcher_create_object(p, ".coll", nullptr);
      YsePHandle* value = yse_patcher_create_object(p, ".m", "0.05");
      YsePHandle* tone = yse_patcher_create_object(p, "~sig", nullptr);
      YsePHandle* dac = yse_patcher_create_object(p, "~dac", nullptr);
      REQUIRE(yse_patcher_connect_ex(p, note, 2, start, 0) == YSE_CONNECT_OK);
      REQUIRE(yse_patcher_connect_ex(p, start, 0, read, 0) == YSE_CONNECT_OK);
      REQUIRE(yse_patcher_connect_ex(p, read, 0, coll, 0) == YSE_CONNECT_OK);
      REQUIRE(yse_patcher_connect_ex(p, coll, 3, value, 0) == YSE_CONNECT_OK);
      REQUIRE(yse_patcher_connect_ex(p, value, 0, tone, 0) == YSE_CONNECT_OK);
      REQUIRE(yse_patcher_connect_ex(p, tone, 0, dac, 0) == YSE_CONNECT_OK);
      return p;
    };
    const auto heard = [&in] {
      yse_synth_note_on(in.syn, 1, 60, 1.0f);
      return TestHelpers::pacedPump(300, [&in] { return in.level(1) > 0.001f; }, [] {}, 2);
    };

    // Without a resolver the engine's own rules hold, before and after.
    YsePatcher* open = build();
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, open, 1, 0, 0, 127, 30.0f) == YSE_OK);
    in.play(1);
    yse_patcher_destroy(open);
    CHECK(heard());
    in.leave();

    // With one, the voices ask it, and after it nobody.
    NameHost host;
    YsePatcher* placed = build();
    REQUIRE(yse_patcher_set_path_resolver(placed, &NameHost::answer, &host, 0) == YSE_OK);
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, placed, 1, 0, 0, 127, 30.0f) == YSE_OK);
    in.play(1);
    CHECK(heard());
    CHECK(host.calls.load() == 1);
    in.leave();

    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_patcher(in.syn, placed, 1, 0, 0, 127, 30.0f) == YSE_OK);
    in.play(1);
    yse_patcher_destroy(placed);
    CHECK_FALSE(heard());
    CHECK(host.calls.load() == 1);
    in.leave();
    yse_system_close(in.sys);
  }

  // ─── parameters of the voices (#1586) ─────────────────────────────────────

  TEST_CASE("c-api synth: a host lists and sets the parameters of a group (#1586)") {
    YseSystem* sys = yse_system_get();
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;
    YseSynth* syn = yse_synth_create();
    CHECK(yse_synth_get_num_groups(syn) == 0);
    REQUIRE(yse_synth_add_voices(syn, YSE_VOICE_VA, 2, 0, 0, 59) == YSE_OK);
    REQUIRE(yse_synth_add_voices(syn, YSE_VOICE_SINE, 2, 0, 0, 127) == YSE_OK);
    REQUIRE(yse_synth_add_voices(syn, YSE_VOICE_VA, 2, 0, 60, 127) == YSE_OK);
    REQUIRE(yse_synth_add_voices(syn, YSE_VOICE_FM, 2, 0, 0, 127) == YSE_OK);
    REQUIRE(yse_synth_get_num_groups(syn) == 4);
    CHECK(yse_synth_get_parameter_count(syn, 1) == 0);
    CHECK(yse_synth_get_parameter_count(syn, 3) == 0);
    CHECK(yse_synth_get_parameter_count(syn, 4) == 0);
    CHECK(yse_synth_get_parameter_count(syn, -1) == 0);

    // Everything the host is told can be set, read back and labelled.
    const auto text = [](auto&& read) {
      std::string value(read(nullptr, size_t{0}), '\0');
      std::vector<char> buffer(value.size() + 1, 'x');
      CHECK(read(buffer.data(), buffer.size()) == value.size());
      return std::string(buffer.data());
    };
    const unsigned int count = yse_synth_get_parameter_count(syn, 0);
    REQUIRE(count > 0);
    CHECK(yse_synth_get_parameter_count(syn, 2) == count);
    int cutoff = -1;
    int wave = -1;
    for (unsigned int i = 0; i < count; ++i) {
      const std::string name = text(
          [&](char* buf, size_t cap) { return yse_synth_get_parameter_name(syn, 0, i, buf, cap); });
      CAPTURE(name);
      REQUIRE_FALSE(name.empty());
      if (name == "filter_cutoff") cutoff = static_cast<int>(i);
      if (name == "osc1_wave") wave = static_cast<int>(i);
      float start = 0.f, low = 0.f, high = 0.f, value = -1.f;
      CHECK(yse_synth_get_parameter_range(syn, 0, i, &start, &low, &high) == YSE_OK);
      CHECK(low < high);
      CHECK(yse_synth_get_parameter(syn, 0, name.c_str(), &value) == YSE_OK);
      CHECK(value == start);
      CHECK(yse_synth_set_parameter(syn, 0, name.c_str(), high) == YSE_OK);
      CHECK(yse_synth_get_parameter(syn, 0, name.c_str(), &value) == YSE_OK);
      CHECK(value == high);
      CHECK(yse_synth_get_parameter(syn, 2, name.c_str(), &value) == YSE_OK);
      CHECK(value == start); // the other group keeps its own
      const unsigned int labels = yse_synth_get_parameter_label_count(syn, 0, i);
      if (labels > 0) CHECK(high == static_cast<float>(labels - 1));
      for (unsigned int l = 0; l < labels; ++l)
        CHECK_FALSE(text([&](char* buf, size_t cap) {
                      return yse_synth_get_parameter_label(syn, 0, i, l, buf, cap);
                    }).empty());
      CHECK(yse_synth_get_parameter_label(syn, 0, i, labels, nullptr, 0) == 0);
    }
    REQUIRE(cutoff >= 0);
    REQUIRE(wave >= 0);
    CHECK(text([&](char* buf, size_t cap) {
            return yse_synth_get_parameter_unit(syn, 0, static_cast<unsigned int>(cutoff), buf,
                                                cap);
          }) == "Hz");
    CHECK(text([&](char* buf, size_t cap) {
            return yse_synth_get_parameter_label(syn, 0, static_cast<unsigned int>(wave),
                                                 YSE_VA_PULSE, buf, cap);
          }) == "pulse");
    char small[4];
    CHECK(yse_synth_get_parameter_label(syn, 0, static_cast<unsigned int>(wave), YSE_VA_PULSE,
                                        small, sizeof(small)) == 5);
    CHECK(std::string(small) == "pul");

    // yse_synth_va_* works on the VA group that was added last.
    float value = 0.f;
    yse_synth_va_set_cutoff(syn, 1234.f);
    CHECK(yse_synth_get_parameter(syn, 2, "filter_cutoff", &value) == YSE_OK);
    CHECK(value == 1234.f);
    CHECK(yse_synth_set_parameter(syn, 2, "filter_cutoff", 1.e9f) == YSE_OK);
    CHECK(yse_synth_get_parameter(syn, 2, "filter_cutoff", &value) == YSE_OK);
    CHECK(value == 20000.f);

    yse_synth_destroy(syn);
    drainFor(sys, 100);
    yse_system_close(sys);
  }

  TEST_CASE("c-api synth: parameters of a wrong group, name, value or handle (#1586)") {
    YseSystem* sys = yse_system_get();
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;
    YseSynth* syn = yse_synth_create();

    const auto refused = [](YseStatus status, YseStatus expected) {
      CHECK(status == expected);
      CHECK_FALSE(std::string(yse_last_error()).empty());
      yse_clear_last_error();
    };
    yse_clear_last_error();
    CHECK(yse_synth_add_voices(nullptr, YSE_VOICE_VA, 2, 0, 0, 127) == YSE_ERR_INVALID_HANDLE);
    refused(yse_synth_add_voices(syn, YSE_VOICE_VA, 0, 0, 0, 127), YSE_ERR_INVALID_ARGUMENT);
    // No type. (A C host can pass any int.)
    refused(yse_synth_add_voices(syn, static_cast<YseVoiceType>(99), 2, 0, 0, 127),
            YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_synth_get_num_groups(syn) == 0);
    REQUIRE(yse_synth_add_voices(syn, YSE_VOICE_VA, 2, 0, 0, 127) == YSE_OK);
    REQUIRE(yse_synth_add_voices(syn, YSE_VOICE_SINE, 2, 0, 0, 127) == YSE_OK);

    const float bad[] = {std::numeric_limits<float>::quiet_NaN(),
                         std::numeric_limits<float>::infinity()};
    for (const float value : bad)
      refused(yse_synth_set_parameter(syn, 0, "gain", value), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_set_parameter(syn, 0, "volume", 0.5f), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_set_parameter(syn, 0, nullptr, 0.5f), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_set_parameter(syn, 1, "gain", 0.5f), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_set_parameter(syn, 2, "gain", 0.5f), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_set_parameter(syn, -1, "gain", 0.5f), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_set_parameter(nullptr, 0, "gain", 0.5f), YSE_ERR_INVALID_HANDLE);
    float value = 7.f;
    refused(yse_synth_get_parameter(syn, 0, "volume", &value), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_get_parameter(syn, 2, "gain", &value), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_get_parameter(syn, 0, nullptr, &value), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_get_parameter(syn, 0, "gain", nullptr), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_get_parameter(nullptr, 0, "gain", &value), YSE_ERR_INVALID_HANDLE);
    refused(yse_synth_get_parameter_range(syn, 0, 1000, &value, &value, &value),
            YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_get_parameter_range(syn, 1, 0, &value, &value, &value),
            YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_get_parameter_range(nullptr, 0, 0, &value, &value, &value),
            YSE_ERR_INVALID_HANDLE);
    CHECK(value == 7.f);
    CHECK(yse_synth_get_parameter_range(syn, 0, 0, nullptr, nullptr, nullptr) == YSE_OK);
    CHECK(yse_synth_get_parameter(syn, 0, "gain", &value) == YSE_OK);
    CHECK(value == 0.8f);

    // Text that is not there is "".
    char name[8] = "x";
    CHECK(yse_synth_get_parameter_name(syn, 0, 0xffffffffu, name, sizeof(name)) == 0);
    CHECK(std::string(name).empty());
    CHECK(yse_synth_get_parameter_name(nullptr, 0, 0, name, sizeof(name)) == 0);
    CHECK(yse_synth_get_parameter_unit(syn, 5, 0, name, sizeof(name)) == 0);
    CHECK(yse_synth_get_parameter_unit(nullptr, 0, 0, name, sizeof(name)) == 0);
    CHECK(yse_synth_get_parameter_label(syn, 0, 0, 99, name, sizeof(name)) == 0);
    CHECK(yse_synth_get_parameter_label(nullptr, 0, 0, 0, name, sizeof(name)) == 0);
    CHECK(yse_synth_get_parameter_label_count(nullptr, 0, 0) == 0);
    CHECK(yse_synth_get_parameter_count(nullptr, 0) == 0);
    CHECK(yse_synth_get_num_groups(nullptr) == 0);

    yse_synth_destroy(syn);
    drainFor(sys, 100);
    yse_system_close(sys);
  }

  TEST_CASE("c-api synth: a parameter changes a note that sounds by its next block (#1586)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_VA, 2, 0, 0, 127) == YSE_OK);
    const auto set = [&in](const char* name, float value) {
      CHECK(yse_synth_set_parameter(in.syn, 0, name, value) == YSE_OK);
    };
    // A sine far above the cutoff.
    set("osc1_wave", YSE_VA_SINE);
    set("filter_key_tracking", 0.f);
    set("filter_env_amount", 0.f);
    set("filter_cutoff", 20.f);
    set("amp_attack", 0.f);
    set("amp_sustain", 1.f);
    in.play(2);
    yse_synth_note_on(in.syn, 1, 96, 1.0f);
    CHECK(in.level(40) < 0.001f);
    set("filter_cutoff", 20000.f);
    CHECK(in.level(1) > 0.1f);

    // An attached synth takes no more groups.
    CHECK(yse_synth_add_voices(in.syn, YSE_VOICE_VA, 2, 0, 0, 127) == YSE_ERR_GENERIC);
    CHECK(yse_synth_get_num_groups(in.syn) == 1);
    in.leave();
    yse_system_close(in.sys);
  }

  TEST_CASE("c-api synth: a string voice is made, set and played (#1594)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_STRING, 2, 0, 0, 127) == YSE_OK);
    CHECK(yse_synth_get_parameter_count(in.syn, 0) == 11);
    CHECK(yse_synth_set_parameter(in.syn, 0, "decay", 8.f) == YSE_OK);
    CHECK(yse_synth_set_parameter(in.syn, 0, "release", 0.05f) == YSE_OK);
    in.play(2);
    yse_synth_note_on(in.syn, 1, 45, 1.0f);
    CHECK(in.level(in.blocks(0.5)) > 0.02f);
    yse_synth_note_off(in.syn, 1, 45, 0.f);
    CHECK(in.level(in.blocks(0.3)) == 0.f);

    // A hand on it stops it by the next blocks.
    yse_synth_note_on(in.syn, 1, 45, 1.0f);
    CHECK(in.level(in.blocks(0.5)) > 0.02f);
    CHECK(yse_synth_set_parameter(in.syn, 0, "damping", 1.f) == YSE_OK);
    CHECK(in.level(in.blocks(0.3)) == 0.f);
    in.leave();
    yse_system_close(in.sys);
  }

  TEST_CASE("c-api synth: a modal voice is made, set and played (#1595)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_MODAL, 2, 0, 0, 127) == YSE_OK);
    CHECK(yse_synth_get_parameter_count(in.syn, 0) == 12);
    CHECK(yse_synth_set_parameter(in.syn, 0, "table", 3.f) == YSE_OK); // the bell
    CHECK(yse_synth_set_parameter(in.syn, 0, "decay", 8.f) == YSE_OK);
    CHECK(yse_synth_set_parameter(in.syn, 0, "release", 0.05f) == YSE_OK);
    in.play(2);
    yse_synth_note_on(in.syn, 1, 60, 1.0f);
    CHECK(in.level(in.blocks(0.5)) > 0.01f);
    yse_synth_note_off(in.syn, 1, 60, 0.f);
    CHECK(in.level(in.blocks(0.3)) == 0.f);

    // One that rings on when the key is up.
    CHECK(yse_synth_set_parameter(in.syn, 0, "key_up", 1.f) == YSE_OK);
    yse_synth_note_on(in.syn, 1, 60, 1.0f);
    in.level(in.blocks(0.1));
    yse_synth_note_off(in.syn, 1, 60, 0.f);
    CHECK(in.level(in.blocks(0.5)) > 0.01f);
    CHECK(yse_synth_set_parameter(in.syn, 0, "damping", 1.f) == YSE_OK);
    CHECK(in.level(in.blocks(0.3)) == 0.f);
    in.leave();
    yse_system_close(in.sys);
  }

  TEST_CASE("c-api synth: a reed voice is made, set and blown (#1596)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_REED, 1, 0, 0, 127) == YSE_OK);
    CHECK(yse_synth_get_parameter_count(in.syn, 0) == 12);
    CHECK(yse_synth_set_parameter(in.syn, 0, "stiffness", 0.3f) == YSE_OK);
    in.play(1);
    yse_synth_note_on(in.syn, 1, 60, 0.8f);
    CHECK(in.level(in.blocks(0.5)) > 0.02f);
    CHECK(in.level(in.blocks(2.0)) > 0.02f); // for as long as the key is down
    yse_synth_note_off(in.syn, 1, 60, 0.f);
    CHECK(in.level(in.blocks(0.5)) == 0.f);

    // Blown by the breath controller, and slurred.
    CHECK(yse_synth_set_parameter(in.syn, 0, "breath_source", 2.f) == YSE_OK);
    yse_synth_mono(in.syn, YSE_SYNTH_MONO_LEGATO, YSE_SYNTH_PRIORITY_LAST);
    yse_synth_note_on(in.syn, 1, 60, 0.8f);
    CHECK(in.level(in.blocks(0.3)) == 0.f);
    yse_synth_controller(in.syn, 1, 2, 0.7f);
    CHECK(in.level(in.blocks(0.3)) > 0.02f);
    yse_synth_note_on(in.syn, 1, 67, 0.8f);
    CHECK(in.level(in.blocks(0.02)) > 0.02f);
    yse_synth_controller(in.syn, 1, 2, 0.f);
    CHECK(in.level(in.blocks(0.5)) == 0.f);
    in.leave();
    yse_system_close(in.sys);
  }

  TEST_CASE("c-api synth: a wavetable voice is made, set and played, and gets wavetables from a "
            "file and from memory (#1598)") {
    PatchSynth in;
    yse_system_close(in.sys);
    if (yse_system_init_offline(in.sys) != YSE_OK) return;
    in.syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_VA, 2, 2, 0, 127) == YSE_OK);
    REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_WAVETABLE, 2, 1, 0, 127) == YSE_OK);
    CHECK(yse_synth_get_parameter_count(in.syn, 1) == 54);
    const auto set = [&in](const char* name, float value) {
      CHECK(yse_synth_set_parameter(in.syn, 1, name, value) == YSE_OK);
    };
    // Little but the lowest octaves goes through the filter.
    set("filter_cutoff", 100.f);
    set("filter_key_tracking", 0.f);
    set("filter_env_amount", 0.f);
    set("amp_sustain", 1.f);
    set("amp_release", 0.05f);

    // One cycle in a file, and one of 64 times the pitch in memory.
    const auto tone = [](int number) {
      std::vector<float> cycle(2048);
      for (std::size_t i = 0; i < cycle.size(); ++i)
        cycle[i] = static_cast<float>(
            std::sin(2.0 * 3.14159265358979 * number * static_cast<double>(i) / 2048.0));
      return cycle;
    };
    const std::string path = (TestHelpers::tempRoot() / "capi_wavetable.wav").string();
    {
      SndfileHandle file(path, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1, 44100);
      REQUIRE(file.write(tone(1).data(), 2048) == 2048);
    }
    const std::vector<float> high = tone(64);
    // Before the synth is attached, and while a note sounds.
    CHECK(yse_synth_load_wavetable(in.syn, 1, 0, high.data(), high.size(), 2048) == YSE_OK);
    in.play(4);
    yse_synth_note_on(in.syn, 1, 33, 1.0f);
    CHECK(in.level(in.blocks(0.3)) < 0.01f);
    CHECK(yse_synth_load_wavetable_file(in.syn, 1, 0, path.c_str()) == YSE_OK);
    CHECK(in.level(in.blocks(0.3)) > 0.1f);

    // What is refused leaves the file's in place.
    const auto refused = [](YseStatus status, YseStatus expected) {
      CHECK(status == expected);
      CHECK(std::string(yse_last_error()).size() > 0);
      yse_clear_last_error();
    };
    const float* const samples = high.data();
    refused(yse_synth_load_wavetable_file(in.syn, 1, 0, "no_such.wav"), YSE_ERR_FILE_NOT_FOUND);
    refused(yse_synth_load_wavetable_file(in.syn, 1, 0, nullptr), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_load_wavetable_file(nullptr, 1, 0, path.c_str()), YSE_ERR_INVALID_HANDLE);
    refused(yse_synth_load_wavetable(in.syn, 1, 0, nullptr, 2048, 0), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_load_wavetable(in.syn, 1, 0, samples, 100, 200), YSE_ERR_INVALID_ARGUMENT);
    refused(yse_synth_load_wavetable(nullptr, 1, 0, samples, 2048, 0), YSE_ERR_INVALID_HANDLE);
    for (const int none : {-1, 2})
      refused(yse_synth_load_wavetable(in.syn, 1, none, samples, 2048, 0),
              YSE_ERR_INVALID_ARGUMENT);
    for (const int group : {-1, 0, 2}) // the first has VA voices
      refused(yse_synth_load_wavetable(in.syn, group, 0, samples, 2048, 0),
              YSE_ERR_INVALID_ARGUMENT);
    CHECK(in.level(in.blocks(0.1)) > 0.1f);
    yse_synth_note_off(in.syn, 1, 33, 0.f);
    CHECK(in.level(in.blocks(0.2)) == 0.f);
    in.leave();
    yse_system_close(in.sys);
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  TEST_CASE("c-api synth: a drum kit is made, set, placed and played by a clip (#1600)") {
    const unsigned int requested = yse_system_get_requested_sample_rate(yse_system_get());
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      PatchSynth in;
      yse_system_close(in.sys);
      yse_system_request_sample_rate(in.sys, rate);
      if (yse_system_init_offline(in.sys) != YSE_OK) break;
      in.syn = yse_synth_create();
      REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_DRUMS, 8, 10, 0, 127) == YSE_OK);
      CHECK(yse_synth_get_parameter_count(in.syn, 0) == 41);
      CHECK(yse_synth_set_parameter(in.syn, 0, "kick_decay", 0.2f) == YSE_OK);
      CHECK(yse_synth_set_parameter(in.syn, 0, "hat_open_decay", 0.2f) == YSE_OK);
      CHECK(yse_synth_set_parameter(in.syn, 0, "decay", 0.2f) == YSE_ERR_INVALID_ARGUMENT);
      yse_clear_last_error();
      in.play(8);

      // On its own channel, and no note but those of the kit.
      yse_synth_note_on(in.syn, 1, 36, 1.f);
      yse_synth_note_on(in.syn, 10, 60, 1.f);
      CHECK(in.level(2) == 0.f);
      yse_synth_note_on(in.syn, 10, 36, 1.f);
      CHECK(in.level(in.blocks(0.02)) > 0.1f);
      yse_synth_note_off(in.syn, 10, 36, 0.f);
      CHECK(in.level(in.blocks(0.05)) > 0.005f);
      CHECK(in.level(in.blocks(0.5)) == 0.f);

      // Each drum at a place of its own: the kick on the left and the hat on the right.
      YseChannel* const master = yse_channel_master();
      REQUIRE(yse_channel_get_num_outputs(master) >= 2);
      const auto sides = [&](double seconds) {
        std::vector<float> peak(2, 0.f);
        for (int i = in.blocks(seconds); i > 0; --i) {
          render(in.sys, 1);
          for (int side = 0; side < 2; ++side)
            peak[static_cast<std::size_t>(side)] =
                std::max(peak[static_cast<std::size_t>(side)],
                         yse_channel_get_peak_linear_post_output(master, side));
        }
        return peak;
      };
      yse_synth_note_on(in.syn, 10, 36, 1.f);
      yse_synth_note_position(in.syn, 10, 36, -5.f, 0.f, 0.f);
      const std::vector<float> kick = sides(0.5);
      CHECK(kick[0] > 4.f * kick[1]);
      yse_synth_note_on(in.syn, 10, 46, 1.f);
      yse_synth_note_position(in.syn, 10, 46, 5.f, 0.f, 0.f);
      const std::vector<float> hat = sides(0.5);
      CHECK(hat[1] > 4.f * hat[0]);
      yse_synth_note_on(in.syn, 10, 36, 1.f);
      yse_synth_note_position(in.syn, 10, 36, -5.f, 0.f, 0.f);
      yse_synth_note_on(in.syn, 10, 46, 1.f);
      yse_synth_note_position(in.syn, 10, 46, 5.f, 0.f, 0.f);
      const std::vector<float> both = sides(0.5);
      CHECK(both[0] > 0.8f * kick[0]);
      CHECK(both[1] > 0.8f * hat[1]);

      // A pattern: a hit on each beat of half a second, and it stops with the clip.
      REQUIRE(yse_system_create_clock(in.sys, "drums", 120.f) == YSE_OK);
      YseClip* const clip = yse_clip_create();
      REQUIRE(yse_clip_bind(clip, "drums") == YSE_OK);
      const YseClipEvent bar[] = {{0.0, 0.1, 10, 36, 1.f, 0.f}, {1.0, 0.1, 10, 45, 1.f, 0.f}};
      CHECK(yse_synth_set_parameter(in.syn, 0, "tom_decay", 0.2f) == YSE_OK);
      yse_clip_set_events(clip, bar, 2);
      yse_clip_set_loop_length(clip, 2.0);
      yse_clip_connect_synth(clip, in.syn);
      yse_clip_play(clip);
      int hits = 0;
      bool silent = true;
      for (int i = in.blocks(3.0); i > 0; --i) {
        const float level = in.level(1);
        if (silent && level > 0.05f) ++hits;
        if (level > 0.05f) silent = false;
        if (level < 0.001f) silent = true;
      }
      CHECK(hits >= 5); // it starts in the middle of a beat
      CHECK(hits <= 7);
      yse_clip_stop(clip);
      CHECK(in.level(in.blocks(1.0)) == 0.f);
      yse_clip_destroy(clip);
      in.leave();
      yse_system_destroy_clock(in.sys, "drums");
    }
    yse_system_close(yse_system_get());
    yse_system_request_sample_rate(yse_system_get(), requested);
  }

  TEST_CASE("c-api synth: granular voices play the sample buffer of their group (#1601)") {
    const unsigned int requested = yse_system_get_requested_sample_rate(yse_system_get());
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      PatchSynth in;
      yse_system_close(in.sys);
      yse_system_request_sample_rate(in.sys, rate);
      if (yse_system_init_offline(in.sys) != YSE_OK) break;
      in.syn = yse_synth_create();
      REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_SINE, 1, 2, 0, 127) == YSE_OK);
      REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_GRANULAR, 4, 1, 0, 127) == YSE_OK);
      CHECK(yse_synth_get_parameter_count(in.syn, 1) == 18);
      CHECK(yse_synth_set_parameter(in.syn, 1, "root_key", 48.f) == YSE_OK);
      CHECK(yse_synth_set_parameter(in.syn, 1, "amp_release", 0.05f) == YSE_OK);
      CHECK(yse_synth_set_parameter(in.syn, 1, "position", 0.5f) == YSE_OK);
      in.play(5);

      // Silent until it has a buffer, which it gets while the note sounds.
      yse_synth_note_on(in.syn, 1, 60, 1.f);
      CHECK(in.level(in.blocks(0.2)) == 0.f);
      YseDspSampleBuffer* const samples = yse_dsp_sample_buffer_create(1, 48000, 48000.f);
      REQUIRE(samples != nullptr);
      yse_dsp_sample_buffer_fill(samples, 0.5f);
      CHECK(yse_synth_set_sample_buffer(in.syn, 1, samples) == YSE_OK);
      CHECK(in.level(in.blocks(0.3)) > 0.1f);
      // The group keeps it when the handle goes.
      yse_dsp_sample_buffer_destroy(samples);
      CHECK(in.level(in.blocks(0.3)) > 0.1f);
      yse_synth_note_off(in.syn, 1, 60, 0.f);
      CHECK(in.level(in.blocks(0.3)) == 0.f);
      yse_synth_note_on(in.syn, 1, 48, 1.f);
      CHECK(in.level(in.blocks(0.3)) > 0.1f);
      CHECK(yse_synth_set_sample_buffer(in.syn, 1, nullptr) == YSE_OK);
      CHECK(in.level(in.blocks(0.3)) == 0.f);

      yse_clear_last_error();
      CHECK(yse_synth_set_sample_buffer(nullptr, 1, nullptr) == YSE_ERR_INVALID_HANDLE);
      for (const int group : {-1, 0, 2}) { // 0 has other voices
        CHECK(yse_synth_set_sample_buffer(in.syn, group, nullptr) == YSE_ERR_INVALID_ARGUMENT);
        CHECK(std::string(yse_last_error()).find("no granular voices") != std::string::npos);
      }
      yse_clear_last_error();
      in.leave();
    }
    yse_system_close(yse_system_get());
    yse_system_request_sample_rate(yse_system_get(), requested);
  }

  TEST_CASE("c-api synth: a matrix FM voice is made, set and played (#1602)") {
    const unsigned int requested = yse_system_get_requested_sample_rate(yse_system_get());
    for (const unsigned int rate : {44100u, 48000u}) {
      CAPTURE(rate);
      PatchSynth in;
      yse_system_close(in.sys);
      yse_system_request_sample_rate(in.sys, rate);
      if (yse_system_init_offline(in.sys) != YSE_OK) break;
      in.syn = yse_synth_create();
      REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_FM, 1, 2, 0, 127) == YSE_OK);
      REQUIRE(yse_synth_add_voices(in.syn, YSE_VOICE_MATRIX_FM, 4, 1, 0, 127) == YSE_OK);
      CHECK(yse_synth_get_parameter_count(in.syn, 0) == 0);
      const unsigned int count = yse_synth_get_parameter_count(in.syn, 1);
      CHECK(count == 6 * 16 + 6 * 6 + 3);
      std::set<std::string> names;
      for (unsigned int i = 0; i < count; ++i) {
        char name[64];
        CHECK(yse_synth_get_parameter_name(in.syn, 1, i, name, sizeof(name)) < sizeof(name));
        names.insert(name);
      }
      CHECK(names.size() == count);
      for (const char* const name : {"op1_ratio", "op6_level", "mod_2_to_1", "mod_6_to_6"})
        CHECK(names.count(name) == 1);
      CHECK(yse_synth_set_parameter(in.syn, 1, "op1_release", 0.05f) == YSE_OK);
      CHECK(yse_synth_set_parameter(in.syn, 1, "mod_2_to_1", 2.f) == YSE_OK);
      CHECK(yse_synth_set_parameter(in.syn, 1, "mod_7_to_1", 2.f) == YSE_ERR_INVALID_ARGUMENT);
      yse_clear_last_error();
      in.play(5);

      yse_synth_note_on(in.syn, 1, 60, 1.f);
      CHECK(in.level(in.blocks(0.3)) > 0.1f);
      // While it sounds: nothing is heard, and then another operator.
      CHECK(yse_synth_set_parameter(in.syn, 1, "op1_output", 0.f) == YSE_OK);
      CHECK(in.level(in.blocks(0.4)) < 0.001f);
      CHECK(yse_synth_set_parameter(in.syn, 1, "op2_output", 1.f) == YSE_OK);
      CHECK(yse_synth_set_parameter(in.syn, 1, "op2_release", 0.05f) == YSE_OK);
      CHECK(in.level(in.blocks(0.3)) > 0.1f);
      yse_synth_note_off(in.syn, 1, 60, 0.f);
      CHECK(in.level(in.blocks(0.3)) == 0.f);
      in.leave();
    }
    yse_system_close(yse_system_get());
    yse_system_request_sample_rate(yse_system_get(), requested);
  }

} // TEST_SUITE("synthcapi")
