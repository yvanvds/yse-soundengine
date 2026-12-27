// C-API instrument surface tests (issue #178) — exercises the sampler / VA / FM
// instrument voices and their loadable assets (YseEngine/c_api/yse_instrument.*
// and the #178 growth of yse_synth.*) entirely through the flat C ABI, with no
// engine C++ headers. Mirrors the DSP-level coverage in test_sampler_voice.cpp
// / test_va_voice.cpp / test_dx7_sysex.cpp at the C surface.
//
// The engine is driven offline (yse_system_init_offline + render_offline), so no
// audio hardware is needed and the suite runs in CI. Because it calls
// yse_system_close() it lives in its own TEST_SUITE("instrumentcapi") and its
// own ctest process (see Tests/CMakeLists.txt) — the same isolation the
// synthcapi / midisynth / playersynth suites use, keeping System::close()'s
// process-global teardown out of the crowded combined suite (#298/#304).
//
// Coverage against the #178 acceptance:
//   - an SFZ file loads and is heard through the sampler voice group,
//   - a VA patch is dialled in via the per-parameter setters and rendered,
//   - a DX7 bank fixture is imported, enumerated, a patch selected, and rendered,
//   - handle lifetime is enforced: double free and use-after-destroy are logged
//     no-ops, not crashes,
//   - PARITY: every VA vaParams field and every FM headline param has a C setter
//     (exercised here; the full FM voice is reached via DX7 patch import).

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "support/timer_pacing.hpp"
#include "support/wav_loop.hpp"
#include "yse_c/yse_channel.h"
#include "yse_c/yse_instrument.h"
#include "yse_c/yse_synth.h"
#include "yse_c/yse_sound.h"
#include "yse_c/yse_system.h"

#ifndef YSE_TEST_FIXTURES_DIR
#define YSE_TEST_FIXTURES_DIR "../../Tests/support/fixtures"
#endif

namespace {

  std::string fixturesDir() {
    return std::string(YSE_TEST_FIXTURES_DIR);
  }

  // Pump the engine offline until the synth has cloned `expected` voices, or the
  // budget expires. Same drain helper the synthcapi suite uses: `ticks` is a
  // budget in deliveries of the suite's reference timer rather than in
  // milliseconds (issue #753), so it stretches with machine load.
  bool drainUntilVoices(YseSystem* sys, YseSynth* syn, int expected, int ticks = 3000) {
    return TestHelpers::pacedPump(
        ticks, [syn, expected] { return yse_synth_get_num_voices(syn) >= expected; },
        [sys] {
          yse_system_update(sys);
          yse_system_render_offline(sys, 1);
        },
        2);
  }

  void render(YseSystem* sys, int blocks) {
    for (int i = 0; i < blocks; ++i) {
      yse_system_update(sys);
      yse_system_render_offline(sys, 1);
    }
  }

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

  // ─── DX7 SysEx fixture generation (raw bytes, no engine headers) ────────────
  // Deterministically build a valid 32-voice packed bulk dump whose slot 0 is an
  // audible single-carrier voice named "YSE Capi". The packed byte layout is the
  // documented DX7 format (see test_dx7_sysex.cpp::packVoice, the importer's
  // inverse); we hand-roll it here so the TU stays pure-C-ABI. No copyrighted
  // factory bank is committed.

  void packCarrierVoice(uint8_t out[128]) {
    for (int i = 0; i < 128; ++i)
      out[i] = 0;
    // OP1 (index 0) is the carrier: instant envelope holding at full level.
    uint8_t* d = out; // op 0 base = 0
    d[0] = d[1] = d[2] = d[3] = 99; // egRate R1..R4
    d[4] = d[5] = d[6] = 99; // egLevel L1..L3 (sustain high)
    d[7] = 0; // L4 (post-release)
    d[12] = static_cast<uint8_t>((0 & 0x07) | ((7 & 0x0f) << 3)); // rateScaling|detune(centre)
    d[14] = 99; // outputLevel
    d[15] = static_cast<uint8_t>((0 & 0x01) | ((1 & 0x1f) << 1)); // oscMode ratio, coarse 1
    // OP2..OP6 stay silent (outputLevel 0), so only OP1 sounds — a clean sine.

    uint8_t* g = out + 102; // global block
    g[0] = g[1] = g[2] = g[3] = 99; // pitch EG rates (instant)
    g[4] = g[5] = g[6] = g[7] = 50; // pitch EG levels (50 = centre, no bend)
    g[8] = 0; // algorithm 0 (DX7 algo 1 — OP1 carrier)
    g[15] = 24; // transpose 24 = no transpose
    const char name[10] = {'Y', 'S', 'E', ' ', 'C', 'a', 'p', 'i', ' ', ' '};
    for (int i = 0; i < 10; ++i)
      g[16 + i] = static_cast<uint8_t>(name[i]);
  }

  uint8_t sysexChecksum(const uint8_t* p, size_t n) {
    unsigned sum = 0;
    for (size_t i = 0; i < n; ++i)
      sum += p[i];
    return static_cast<uint8_t>((0x80u - (sum & 0x7fu)) & 0x7fu);
  }

  // A framed 32-voice packed bulk dump: slot 0 = carrier, slots 1..31 = zeroed
  // (silent) voices.
  std::vector<uint8_t> buildDx7Bank() {
    std::vector<uint8_t> payload(4096, 0);
    packCarrierVoice(payload.data()); // slot 0
    std::vector<uint8_t> msg;
    msg.push_back(0xF0);
    msg.push_back(0x43);
    msg.push_back(0x00); // sub-status / channel
    msg.push_back(0x09); // format: 32-voice packed
    msg.push_back(static_cast<uint8_t>((4096 >> 7) & 0x7f)); // byte-count MS
    msg.push_back(static_cast<uint8_t>(4096 & 0x7f)); // byte-count LS
    msg.insert(msg.end(), payload.begin(), payload.end());
    msg.push_back(sysexChecksum(payload.data(), payload.size()));
    msg.push_back(0xF7);
    return msg;
  }

  // Write buildDx7Bank() to `path`. Returns false on I/O failure.
  bool writeDx7Fixture(const std::string& path) {
    const std::vector<uint8_t> msg = buildDx7Bank();
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(msg.data()), static_cast<std::streamsize>(msg.size()));
    return static_cast<bool>(f);
  }

  // Write a 16-bit WAV of `frames` samples: a 1 kHz sine at half scale times the
  // level of each channel, one level per channel.
  bool writeTone(const std::string& path, uint32_t frames,
                 const std::vector<double>& levels = {1.0}) {
    const uint32_t channels = static_cast<uint32_t>(levels.size());
    std::vector<uint8_t> b;
    auto put = [&b](uint32_t value, int bytes) {
      for (int i = 0; i < bytes; ++i)
        b.push_back(static_cast<uint8_t>(value >> (8 * i)));
    };
    auto tag = [&b](const char* text) { b.insert(b.end(), text, text + 4); };
    const uint32_t rate = 48000;
    tag("RIFF");
    put(36 + frames * channels * 2, 4);
    tag("WAVE");
    tag("fmt ");
    put(16, 4);
    put(1, 2); // PCM
    put(channels, 2);
    put(rate, 4);
    put(rate * channels * 2, 4);
    put(channels * 2, 2);
    put(16, 2);
    tag("data");
    put(frames * channels * 2, 4);
    for (uint32_t i = 0; i < frames; ++i) {
      const double phase = 6.283185307179586 * (i % 48) / 48.0;
      for (double level : levels)
        put(static_cast<uint32_t>(static_cast<int32_t>(16384.0 * level * std::sin(phase))), 2);
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    return static_cast<bool>(f);
  }

} // namespace

TEST_SUITE("instrumentcapi") {

  // ─── NULL-handle safety across the whole new surface (no engine) ───────────

  TEST_CASE("c-api instrument: NULL handles are null-safe") {
    // Loaders reject NULL / missing input with a NULL return, not a crash.
    CHECK(yse_sfz_load(nullptr) == nullptr);
    CHECK(yse_sfz_load("this/does/not/exist.sfz") == nullptr);
    CHECK(yse_sfz_load_budget(nullptr, 0) == nullptr);
    CHECK(yse_sfz_load_budget("this/does/not/exist.sfz", SIZE_MAX) == nullptr);
    CHECK(yse_sfz_load_config(nullptr) == nullptr);
    CHECK(yse_dx7_import_sysex(nullptr) == nullptr);
    CHECK(yse_dx7_import_sysex("this/does/not/exist.syx") == nullptr);

    // Query / destroy of NULL asset handles are safe no-ops.
    CHECK(yse_sfz_is_valid(nullptr) == 0);
    CHECK(yse_sfz_get_memory(nullptr) == 0u);
    CHECK(yse_sfz_get_size(nullptr) == 0u);
    CHECK(yse_dx7_get_patch_count(nullptr) == 0);
    CHECK(yse_sfz_get_key_switch_count(nullptr) == 0);
    CHECK(yse_sfz_get_key_switch_key(nullptr, 0) == -1);
    CHECK(yse_sfz_get_key_switch_is_default(nullptr, 0) == 0);
    CHECK(yse_sfz_get_controller_count(nullptr) == 0);
    CHECK(yse_sfz_get_controller_number(nullptr, 0) == -1);
    CHECK(yse_sfz_get_controller_start(nullptr, 0) == 0.f);
    CHECK(yse_sfz_get_controller_label(nullptr, 0, nullptr, 0) == 0);
    char buf[32];
    CHECK(yse_sfz_get_key_switch_label(nullptr, 0, buf, sizeof(buf)) == 0);
    CHECK(yse_dx7_get_patch_name(nullptr, 0, buf, sizeof(buf)) == 0);
    yse_sfz_destroy(nullptr);
    yse_dx7_destroy(nullptr);

    // add-voices reject NULL / invalid arguments.
    CHECK(yse_synth_add_voices_sampler(nullptr, nullptr, 4, 0, 0, 127) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_synth_add_voices_sampler_ex(nullptr, nullptr, 4, 0, 0, 127, 2) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_synth_add_voices_va(nullptr, 4, 0, 0, 127) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_synth_add_voices_fm(nullptr, 4, 0, 0, 127) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_synth_fm_set_patch(nullptr, nullptr, 0) == YSE_ERR_INVALID_HANDLE);

    // Every VA + FM setter is a null-safe no-op on a NULL synth.
    yse_synth_va_set_osc_wave(nullptr, 0, YSE_VA_SAW);
    yse_synth_va_set_osc_detune(nullptr, 0, 0.1f);
    yse_synth_va_set_osc_level(nullptr, 0, 1.0f);
    yse_synth_va_set_osc_pulse_width(nullptr, 0, 0.5f);
    yse_synth_va_set_wavetable_position(nullptr, 0.5f);
    yse_synth_va_set_cutoff(nullptr, 1000.f);
    yse_synth_va_set_resonance(nullptr, 0.2f);
    yse_synth_va_set_key_tracking(nullptr, 0.5f);
    yse_synth_va_set_filter_env_amount(nullptr, 1.f);
    yse_synth_va_set_filter_vel_amount(nullptr, 1.f);
    yse_synth_va_set_amp_attack(nullptr, 0.01f);
    yse_synth_va_set_amp_decay(nullptr, 0.1f);
    yse_synth_va_set_amp_sustain(nullptr, 0.8f);
    yse_synth_va_set_amp_release(nullptr, 0.2f);
    yse_synth_va_set_amp_vel_amount(nullptr, 0.5f);
    yse_synth_va_set_filter_attack(nullptr, 0.01f);
    yse_synth_va_set_filter_decay(nullptr, 0.1f);
    yse_synth_va_set_filter_sustain(nullptr, 0.5f);
    yse_synth_va_set_filter_release(nullptr, 0.2f);
    yse_synth_va_set_lfo_type(nullptr, YSE_LFO_SINE);
    yse_synth_va_set_lfo_rate(nullptr, 5.f);
    yse_synth_va_set_lfo_to_pitch(nullptr, 0.1f);
    yse_synth_va_set_lfo_to_cutoff(nullptr, 0.5f);
    yse_synth_va_set_lfo_to_wavetable(nullptr, 0.3f);
    yse_synth_va_set_gain(nullptr, 0.8f);
    float cycle[4] = {0.f, 1.f, 0.f, -1.f};
    yse_synth_va_load_wavetable(nullptr, 0, cycle, 4);
    yse_synth_fm_set_algorithm(nullptr, 5);
    yse_synth_fm_set_feedback(nullptr, 4);
    yse_synth_fm_set_transpose(nullptr, 24);
    yse_synth_fm_set_lfo_speed(nullptr, 40);
    yse_synth_fm_set_lfo_delay(nullptr, 0);
    yse_synth_fm_set_lfo_waveform(nullptr, 4);
    yse_synth_fm_set_lfo_pitch_mod_depth(nullptr, 20);
    yse_synth_fm_set_lfo_amp_mod_depth(nullptr, 0);
    yse_synth_fm_set_pitch_mod_sens(nullptr, 3);
    yse_synth_fm_set_op_output_level(nullptr, 0, 99);
    yse_synth_fm_set_op_freq_coarse(nullptr, 0, 1);
    yse_synth_fm_set_op_freq_fine(nullptr, 0, 0);
    yse_synth_fm_set_op_detune(nullptr, 0, 7);
    yse_synth_fm_set_op_osc_mode(nullptr, 0, 0);
    yse_synth_fm_set_op_enabled(nullptr, 0, 1);
  }

  // ─── handle lifetime: double-free / use-after-destroy are logged no-ops ────
  // No engine required — the assets are independent of engine lifetime.

  TEST_CASE("c-api instrument: SFZ handle lifetime is enforced") {
    YseSfzInstrument* inst = yse_sfz_load((fixturesDir() + "/sfz_dedup.sfz").c_str());
    REQUIRE(inst != nullptr);
    CHECK(yse_sfz_is_valid(inst) == 1);

    yse_sfz_destroy(inst);
    // Use-after-destroy: a logged no-op, not a crash — the handle is retired.
    CHECK(yse_sfz_is_valid(inst) == 0);
    // Double free: a logged no-op, not a double delete.
    yse_sfz_destroy(inst);
    yse_sfz_destroy(inst);
  }

  TEST_CASE("c-api instrument: an SFZ file loads within a budget (#1477)") {
    // Two seconds in 16 bits: 192000 bytes, and half a second at a wheel's reach
    // of 2 semitones is the least that stays in memory.
    const std::string tone = "yse_capi_1477.wav";
    const std::string sfz = "yse_capi_1477.sfz";
    REQUIRE(writeTone(tone, 96000));
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<region> sample=yse_capi_1477.wav key=60\n";
      REQUIRE(static_cast<bool>(f));
    }
    for (size_t budget : {static_cast<size_t>(0), static_cast<size_t>(100000),
                          static_cast<size_t>(192000), static_cast<size_t>(SIZE_MAX)}) {
      CAPTURE(budget);
      YseSfzInstrument* inst = yse_sfz_load_budget(sfz.c_str(), budget);
      REQUIRE(inst != nullptr);
      CHECK(yse_sfz_is_valid(inst) == 1);
      CHECK(yse_sfz_get_size(inst) == 192000u);
      const size_t memory = yse_sfz_get_memory(inst);
      if (budget >= 192000)
        CHECK(memory == 192000u);
      else
        CHECK(memory < 100001u);
      CHECK(memory >= 48000u);
      yse_sfz_destroy(inst);
      // A destroyed handle is a logged no-op.
      CHECK(yse_sfz_get_memory(inst) == 0u);
      CHECK(yse_sfz_get_size(inst) == 0u);
    }
    // The plain loader has a budget of 256 MB.
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    REQUIRE(inst != nullptr);
    CHECK(yse_sfz_get_memory(inst) == 192000u);
    yse_sfz_destroy(inst);
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
  }

  TEST_CASE("c-api instrument: a streamed SFZ file is heard in the whole engine (#1477)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip
    CHECK(yse_system_sample_dropouts(sys) == 0u);

    const std::string tone = "yse_capi_1477.wav";
    const std::string sfz = "yse_capi_1477.sfz";
    REQUIRE(writeTone(tone, 480000)); // ten seconds
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<region> sample=yse_capi_1477.wav key=60\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load_budget(sfz.c_str(), 0);
    REQUIRE(inst != nullptr);
    CHECK(yse_sfz_get_memory(inst) < yse_sfz_get_size(inst));
    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sampler(syn, inst, 4, 0, 0, 127) == YSE_OK);
    yse_sfz_destroy(inst); // the voices keep the instrument, and it its file
    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    drainFor(sys, 50);

    // As loud after nine seconds as after one, and over after ten.
    yse_synth_note_on(syn, 1, 60, 1.0f);
    const int second = static_cast<int>(yse_system_get_sample_rate(sys)) / 128; // blocks
    render(sys, second);
    const float early = yse_channel_get_peak_linear_post(yse_channel_master());
    CHECK(early > 0.01f);
    for (int s = 2; s < 10; ++s) {
      CAPTURE(s);
      render(sys, second);
      CHECK(yse_channel_get_peak_linear_post(yse_channel_master()) ==
            doctest::Approx(early).epsilon(0.05));
    }
    render(sys, 2 * second);
    CHECK(yse_channel_get_peak_linear_post(yse_channel_master()) == 0.f);
    CHECK(yse_system_sample_dropouts(sys) == 0u);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
  }

  TEST_CASE("c-api instrument: a host can list the key switches (#1471)") {
    YseSfzInstrument* inst = yse_sfz_load((fixturesDir() + "/sfz_key_switch.sfz").c_str());
    REQUIRE(inst != nullptr);
    REQUIRE(yse_sfz_get_key_switch_count(inst) == 2);
    CHECK(yse_sfz_get_key_switch_key(inst, 0) == 36);
    CHECK(yse_sfz_get_key_switch_key(inst, 1) == 37);
    CHECK(yse_sfz_get_key_switch_is_default(inst, 0) == 1);
    CHECK(yse_sfz_get_key_switch_is_default(inst, 1) == 0);
    char label[32] = {0};
    CHECK(yse_sfz_get_key_switch_label(inst, 0, label, sizeof(label)) == 15);
    CHECK(std::string(label) == "C2 Sustain Long");
    CHECK(yse_sfz_get_key_switch_label(inst, 1, nullptr, 0) == 12); // query
    CHECK(yse_sfz_get_key_switch_label(inst, 1, label, 4) == 12); // truncated
    CHECK(std::string(label) == "C#2");

    for (int index : {-1, 2}) {
      CHECK(yse_sfz_get_key_switch_key(inst, index) == -1);
      CHECK(yse_sfz_get_key_switch_is_default(inst, index) == 0);
      CHECK(yse_sfz_get_key_switch_label(inst, index, label, sizeof(label)) == 0);
      CHECK(std::string(label).empty());
    }
    yse_sfz_destroy(inst);
    CHECK(yse_sfz_get_key_switch_count(inst) == 0); // retired: safe
    CHECK(yse_sfz_get_key_switch_key(inst, 0) == -1);

    YseSfzInstrument* plain = yse_sfz_load((fixturesDir() + "/sfz_dedup.sfz").c_str());
    REQUIRE(plain != nullptr);
    CHECK(yse_sfz_get_key_switch_count(plain) == 0);
    yse_sfz_destroy(plain);
  }

  TEST_CASE("c-api instrument: a host can list the controllers (#1472)") {
    YseSfzInstrument* inst = yse_sfz_load((fixturesDir() + "/sfz_controllers.sfz").c_str());
    REQUIRE(inst != nullptr);
    REQUIRE(yse_sfz_get_controller_count(inst) == 4);
    CHECK(yse_sfz_get_controller_number(inst, 0) == 1);
    CHECK(yse_sfz_get_controller_start(inst, 0) == doctest::Approx(32.f / 127.f));
    CHECK(yse_sfz_get_controller_number(inst, 3) == 64);
    char label[32] = {0};
    CHECK(yse_sfz_get_controller_label(inst, 0, label, sizeof(label)) == 9);
    CHECK(std::string(label) == "Mod Wheel");
    CHECK(yse_sfz_get_controller_label(inst, 1, label, 4) == 10); // truncated
    CHECK(std::string(label) == "Exp");
    CHECK(yse_sfz_get_controller_label(inst, 3, label, sizeof(label)) == 0); // no label
    CHECK(std::string(label).empty());
    for (int index : {-1, 4}) {
      CHECK(yse_sfz_get_controller_number(inst, index) == -1);
      CHECK(yse_sfz_get_controller_start(inst, index) == 0.f);
      CHECK(yse_sfz_get_controller_label(inst, index, label, sizeof(label)) == 0);
    }
    yse_sfz_destroy(inst);
    CHECK(yse_sfz_get_controller_count(inst) == 0); // retired: safe
  }

  TEST_CASE("c-api instrument: DX7 bank handle lifetime is enforced") {
    const std::string path = "capi_dx7_lifetime.syx";
    REQUIRE(writeDx7Fixture(path));

    YseDx7Bank* bank = yse_dx7_import_sysex(path.c_str());
    REQUIRE(bank != nullptr);
    CHECK(yse_dx7_get_patch_count(bank) == 32);
    char name[32] = {0};
    CHECK(yse_dx7_get_patch_name(bank, 0, name, sizeof(name)) > 0);
    CHECK(std::string(name) == "YSE Capi");

    yse_dx7_destroy(bank);
    // Use-after-destroy: queries fall back to safe zero/empty, no crash.
    CHECK(yse_dx7_get_patch_count(bank) == 0);
    CHECK(yse_dx7_get_patch_name(bank, 0, name, sizeof(name)) == 0);
    // Double free is a logged no-op.
    yse_dx7_destroy(bank);
    yse_dx7_destroy(bank);

    std::remove(path.c_str());
  }

  TEST_CASE("c-api instrument: DX7 bank imported from memory and patches found by name (#909)") {
    // The in-memory path: the same bytes a host would ship as a bundled asset
    // (an Android APK has no file path to hand yse_dx7_import_sysex()).
    std::vector<uint8_t> bytes = buildDx7Bank();

    YseDx7Bank* bank = yse_dx7_import_sysex_memory(bytes.data(), bytes.size());
    REQUIRE(bank != nullptr);
    CHECK(yse_dx7_get_patch_count(bank) == 32);
    char name[32] = {0};
    CHECK(yse_dx7_get_patch_name(bank, 0, name, sizeof(name)) > 0);
    CHECK(std::string(name) == "YSE Capi");

    // The bytes were read during the call, not retained: scribbling over them
    // afterwards leaves the parsed bank intact.
    std::fill(bytes.begin(), bytes.end(), uint8_t{0});
    CHECK(yse_dx7_get_patch_count(bank) == 32);

    // Lookup by the trimmed name, as yse_dx7_get_patch_name() reports it.
    CHECK(yse_dx7_find_patch(bank, "YSE Capi") == 0);
    CHECK(yse_dx7_find_patch(bank, "No Such Patch") == -1);
    CHECK(yse_dx7_find_patch(bank, nullptr) == -1);
    CHECK(yse_dx7_find_patch(nullptr, "YSE Capi") == -1);

    yse_dx7_destroy(bank);
    // A destroyed bank answers -1 like any unknown handle.
    CHECK(yse_dx7_find_patch(bank, "YSE Capi") == -1);

    // Bad input is refused with NULL and a reason.
    const std::vector<uint8_t> good = buildDx7Bank();
    yse_clear_last_error();
    CHECK(yse_dx7_import_sysex_memory(nullptr, 100) == nullptr);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_dx7_import_sysex_memory(good.data(), 0) == nullptr);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    // A corrupted checksum rejects the dump.
    std::vector<uint8_t> corrupt = good;
    corrupt[corrupt.size() - 2] ^= 0x01;
    yse_clear_last_error();
    CHECK(yse_dx7_import_sysex_memory(corrupt.data(), corrupt.size()) == nullptr);
    CHECK(std::string(yse_last_error()).find("could not parse") != std::string::npos);
    // A truncated dump is refused, not over-read.
    yse_clear_last_error();
    CHECK(yse_dx7_import_sysex_memory(good.data(), 64) == nullptr);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
  }

  TEST_CASE("c-api instrument: a destroyed instrument cannot be added to a synth") {
    // add-voices with an already-destroyed instrument handle is rejected (logged),
    // not a use-after-free. No engine needed to reach the guard.
    YseSfzInstrument* inst = yse_sfz_load((fixturesDir() + "/sfz_dedup.sfz").c_str());
    REQUIRE(inst != nullptr);
    yse_sfz_destroy(inst);

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    yse_clear_last_error();
    CHECK(yse_synth_add_voices_sampler(syn, inst, 4, 0, 0, 127) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty()); // issue #910
    yse_synth_destroy(syn);
  }

  // ─── SFZ sampler: fixture loads, attaches, and plays ───────────────────────

  TEST_CASE("c-api instrument: SFZ sampler loads a file and is heard (#1494)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    // The regions of sfz_dedup.sfz on a tone: the sample of that fixture is silent.
    const std::string tone = "yse_capi_1494.wav";
    const std::string sfz = "yse_capi_1494.sfz";
    REQUIRE(writeTone(tone, 4800)); // 100 ms, whole periods
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<group> loop_mode=loop_continuous\n"
           "<region> sample=yse_capi_1494.wav key=c4\n"
           "<region> sample=yse_capi_1494.wav lokey=c5 hikey=c6 pitch_keycenter=c5\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
    REQUIRE(inst != nullptr);
    CHECK(yse_sfz_is_valid(inst) == 1);

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_sampler(syn, inst, 4, 0, 0, 127) == YSE_OK);
    // The voice group retains its own share — safe to drop the handle now.
    yse_sfz_destroy(inst);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    CHECK(yse_synth_get_num_voices(syn) == 4);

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

    // A note in each region is heard, and ends with its release.
    for (int key : {60, 72}) {
      CAPTURE(key);
      yse_synth_note_on(syn, 1, key, 1.0f);
      render(sys, 20);
      const float level = peak(20);
      CHECK(level > 0.01f);
      yse_synth_all_notes_off(syn, 0);
      render(sys, 100);
      CHECK(peak(20) < 0.001f * level);
    }

    CHECK(yse_synth_is_valid(syn) == 1);
    CHECK(yse_synth_get_num_voices(syn) == 4);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api instrument: controllers are heard through the whole engine (#1472)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    // A held note whose level is the mod wheel, and a sound from the pedal.
    const std::string tone = "yse_capi_1472.wav";
    const std::string sfz = "yse_capi_1472.sfz";
    REQUIRE(writeTone(tone, 4800)); // 100 ms, whole periods
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<control> set_cc1=127\n"
           "<region> sample=yse_capi_1472.wav key=c4 loop_mode=loop_continuous "
           "xfin_locc1=0 xfin_hicc1=127\n"
           "<region> sample=yse_capi_1472.wav hikey=-1 on_locc64=64 on_hicc64=127\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
    REQUIRE(inst != nullptr);
    REQUIRE(yse_sfz_is_valid(inst) == 1);
    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler(syn, inst, 4, 1, 0, 127) == YSE_OK);
    yse_sfz_destroy(inst);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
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

    yse_synth_note_on(syn, 1, 60, 1.f);
    render(sys, 20);
    const float loud = peak(20); // the file starts the wheel at its top
    REQUIRE(loud > 0.001f);

    yse_synth_controller(syn, 1, 1, 0.f);
    render(sys, 100);
    CHECK(peak(20) < 0.001f * loud);
    yse_synth_controller(syn, 1, 1, 0.5f);
    render(sys, 100);
    CHECK(peak(20) == doctest::Approx(std::sqrt(0.5f) * loud).epsilon(0.02)); // power curve

    yse_synth_controller(syn, 1, 1, 0.f);
    render(sys, 100);
    yse_synth_controller(syn, 1, 64, 1.f); // no key: the pedal sounds by itself
    CHECK(peak(20) > 0.5f * loud);
    render(sys, 100);
    CHECK(peak(20) < 0.001f * loud); // and has ended

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api instrument: a file's filter is heard in the whole engine (#1473)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    // One tone on two keys: as it is, and through a highpass far above it that an
    // envelope opens after 0.2 s.
    const std::string tone = "yse_capi_1473.wav";
    const std::string sfz = "yse_capi_1473.sfz";
    REQUIRE(writeTone(tone, 4800)); // whole periods
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<global> sample=yse_capi_1473.wav loop_mode=loop_continuous pitch_keytrack=0\n"
           "<region> key=60\n"
           "<region> key=61 cutoff=15000 fil_type=hpf_2p fileg_depth=-12000 fileg_delay=0.2\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
    REQUIRE(inst != nullptr);
    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler(syn, inst, 4, 0, 0, 127) == YSE_OK);
    yse_sfz_destroy(inst);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    drainFor(sys, 50);

    auto peak = [&](int skip, int blocks) {
      render(sys, skip);
      float most = 0.f;
      for (int i = 0; i < blocks; ++i) {
        render(sys, 1);
        most = std::max(most, yse_channel_get_peak_linear_post(yse_channel_master()));
      }
      return most;
    };
    yse_synth_note_on(syn, 1, 60, 1.f);
    const float plain = peak(100, 40);
    REQUIRE(plain > 0.001f);
    yse_synth_all_notes_off(syn, 0);
    render(sys, 100);

    yse_synth_note_on(syn, 1, 61, 1.f);
    CHECK(peak(20, 20) < 0.02f * plain); // within the 0.2 s
    CHECK(peak(100, 40) == doctest::Approx(plain).epsilon(0.05)); // open
    yse_synth_all_notes_off(syn, 0);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api instrument: legato mode slurs overlapping notes in the whole engine (#1474)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    const std::string tone = "yse_capi_1474.wav";
    const std::string sfz = "yse_capi_1474.sfz";
    REQUIRE(writeTone(tone, 4800)); // 100 ms, whole periods
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<region> sample=yse_capi_1474.wav loop_mode=loop_continuous\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
    REQUIRE(inst != nullptr);
    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler(syn, inst, 4, 0, 0, 127) == YSE_OK);
    YseSynth* mono = yse_synth_create(); // one voice
    REQUIRE(yse_synth_add_voices_sampler(mono, inst, 1, 0, 0, 127) == YSE_OK);
    yse_sfz_destroy(inst);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(snd);
    YseSound* monoSnd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(mono, monoSnd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(monoSnd);
    REQUIRE(drainUntilVoices(sys, syn, 4));
    REQUIRE(drainUntilVoices(sys, mono, 1));
    drainFor(sys, 50);

    // The loudest block once a crossfade and the panner's glide are over.
    auto peak = [&] {
      render(sys, 100);
      float most = 0.f;
      for (int i = 0; i < 40; ++i) {
        render(sys, 1);
        most = std::max(most, yse_channel_get_peak_linear_post(yse_channel_master()));
      }
      return most;
    };
    auto two = [&] {
      yse_synth_note_on(syn, 1, 60, 1.f);
      render(sys, 100);
      yse_synth_note_on(syn, 1, 67, 1.f);
      const float level = peak();
      yse_synth_all_notes_off(syn, 0);
      render(sys, 100);
      return level;
    };
    yse_synth_note_on(syn, 1, 60, 1.f);
    const float one = peak();
    REQUIRE(one > 0.001f);
    yse_synth_all_notes_off(syn, 0);
    render(sys, 100);

    CHECK(two() > 1.5f * one); // off by default: both sound
    yse_synth_legato(syn, 1, 0.02f, 0.05f, 0.03f);
    CHECK(two() == doctest::Approx(one).epsilon(0.02)); // the first gave way
    yse_synth_legato(syn, 0, 0.f, 0.f, 0.f);
    CHECK(two() > 1.5f * one);

    // One voice, and two more notes before the first has faded: the last one
    // sounds (#1527).
    yse_synth_legato(mono, 1, 0.02f, 0.05f, 0.03f);
    yse_synth_note_on(mono, 1, 60, 1.f);
    render(sys, 100);
    yse_synth_note_on(mono, 1, 64, 1.f);
    yse_synth_note_on(mono, 1, 67, 1.f);
    CHECK(peak() == doctest::Approx(one).epsilon(0.02));
    yse_synth_note_off(mono, 1, 67, 0.f);
    CHECK(peak() < 0.01f * one);

    yse_sound_destroy(monoSnd);
    yse_synth_destroy(mono);
    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api instrument: a sampler voice has one output or two (#1490)") {
    YseSfzInstrument* inst = yse_sfz_load((fixturesDir() + "/sfz_dedup.sfz").c_str());
    REQUIRE(inst != nullptr);
    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    for (const int outputs : {0, 3, -1}) {
      yse_clear_last_error();
      CHECK(yse_synth_add_voices_sampler_ex(syn, inst, 4, 0, 0, 127, outputs) ==
            YSE_ERR_INVALID_ARGUMENT);
      CHECK_FALSE(std::string(yse_last_error()).empty());
    }
    CHECK(yse_synth_add_voices_sampler_ex(syn, inst, 0, 0, 0, 127, 2) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_synth_add_voices_sampler_ex(syn, nullptr, 4, 0, 0, 127, 2) ==
          YSE_ERR_INVALID_ARGUMENT);
    yse_clear_last_error();
    CHECK(yse_synth_add_voices_sampler_ex(syn, inst, 4, 0, 0, 127, 1) == YSE_OK);
    CHECK(yse_synth_add_voices_sampler_ex(syn, inst, 4, 0, 0, 127, 2) == YSE_OK);
    yse_synth_destroy(syn);
    yse_sfz_destroy(inst);
  }

  TEST_CASE("c-api instrument: two outputs play the pan of a region in the whole engine (#1490)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    const std::string tone = "yse_capi_1490.wav";
    const std::string sfz = "yse_capi_1490.sfz";
    REQUIRE(writeTone(tone, 4800)); // 100 ms, whole periods
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<global> sample=yse_capi_1490.wav loop_mode=loop_continuous pitch_keytrack=0\n"
           "<region> key=60 pan=-100\n"
           "<region> key=61 pan=100\n"
           "<region> key=62\n"
           "<region> key=63 pan=-100 pan_oncc1=200\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
    REQUIRE(inst != nullptr);
    YseSynth* one = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler(one, inst, 2, 0, 0, 127) == YSE_OK);
    YseSynth* two = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler_ex(two, inst, 2, 0, 0, 127, 2) == YSE_OK);
    yse_sfz_destroy(inst);
    YseSound* oneSnd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(one, oneSnd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(oneSnd);
    YseSound* twoSnd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(two, twoSnd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(twoSnd);
    REQUIRE(drainUntilVoices(sys, one, 2));
    REQUIRE(drainUntilVoices(sys, two, 2));
    drainFor(sys, 50);
    REQUIRE(yse_channel_get_num_outputs(yse_channel_master()) == 2);

    struct Sides {
      float left = 0.f;
      float right = 0.f;
    };
    // The loudest block of each speaker, once the controller and panner settled.
    auto listen = [&] {
      render(sys, 100);
      Sides most;
      for (int i = 0; i < 40; ++i) {
        render(sys, 1);
        YseChannel* out = yse_channel_master();
        most.left = std::max(most.left, yse_channel_get_peak_linear_post_output(out, 0));
        most.right = std::max(most.right, yse_channel_get_peak_linear_post_output(out, 1));
      }
      return most;
    };
    // Play one key alone, at x metres to the right of the listener.
    auto play = [&](YseSynth* syn, int key, float x) {
      yse_synth_note_on(syn, 1, key, 1.f);
      yse_synth_note_position(syn, 1, key, x, 0.f, 0.f);
      const Sides heard = listen();
      yse_synth_all_notes_off(syn, 0);
      render(sys, 100);
      return heard;
    };

    // One output: no pan, in the middle.
    const Sides mono = play(one, 60, 0.f);
    const float level = mono.left;
    REQUIRE(level > 0.001f);
    CHECK(mono.right == doctest::Approx(level).epsilon(0.02));

    const Sides left = play(two, 60, 0.f);
    CHECK(left.left == doctest::Approx(level).epsilon(0.02));
    CHECK(left.right < 0.001f * level);
    const Sides right = play(two, 61, 0.f);
    CHECK(right.left < 0.001f * level);
    CHECK(right.right == doctest::Approx(level).epsilon(0.02));

    // A region without a pan sounds as it does with one output, also to a side.
    const Sides middle = play(two, 62, 0.f);
    CHECK(middle.left == doctest::Approx(level).epsilon(0.02));
    CHECK(middle.right == doctest::Approx(level).epsilon(0.02));
    const Sides monoAside = play(one, 62, 1.f);
    const Sides aside = play(two, 62, 1.f);
    CHECK(monoAside.right > 1.3f * level);
    CHECK(aside.left < 0.001f * level);
    CHECK(aside.right == doctest::Approx(monoAside.right).epsilon(0.02));

    // A region panned away from the side its note is on is softer, not gone.
    const Sides away = play(two, 60, 1.f);
    CHECK(away.left < 0.001f * level);
    CHECK(away.right == doctest::Approx(0.5f * monoAside.right).epsilon(0.02));

    // The pan follows its controller while the note sounds.
    yse_synth_note_on(two, 1, 63, 1.f);
    const Sides before = listen();
    CHECK(before.left == doctest::Approx(level).epsilon(0.02));
    CHECK(before.right < 0.001f * level);
    yse_synth_controller(two, 1, 1, 1.f);
    const Sides after = listen();
    CHECK(after.left < 0.001f * level);
    CHECK(after.right == doctest::Approx(level).epsilon(0.02));
    yse_synth_all_notes_off(two, 0);

    yse_sound_destroy(twoSnd);
    yse_synth_destroy(two);
    yse_sound_destroy(oneSnd);
    yse_synth_destroy(one);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api instrument: two outputs play a stereo sample in stereo (#1521)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    const std::string mono = "yse_capi_1521_mono.wav";
    const std::string wide = "yse_capi_1521_wide.wav";
    const std::string sfz = "yse_capi_1521.sfz";
    REQUIRE(writeTone(mono, 4800)); // 100 ms, whole periods
    REQUIRE(writeTone(wide, 4800, {1.0, 0.25}));
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<global> sample=yse_capi_1521_wide.wav loop_mode=loop_continuous pitch_keytrack=0\n"
           "<region> key=60\n"
           "<region> key=61 cutoff=1000\n"
           "<region> key=62 pan=100\n"
           "<region> key=63 sample=yse_capi_1521_mono.wav\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    std::remove(sfz.c_str());
    std::remove(mono.c_str());
    std::remove(wide.c_str());
    REQUIRE(inst != nullptr);
    YseSynth* one = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler(one, inst, 2, 0, 0, 127) == YSE_OK);
    YseSynth* two = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler_ex(two, inst, 2, 0, 0, 127, 2) == YSE_OK);
    yse_sfz_destroy(inst);
    YseSound* oneSnd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(one, oneSnd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(oneSnd);
    YseSound* twoSnd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(two, twoSnd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(twoSnd);
    REQUIRE(drainUntilVoices(sys, one, 2));
    REQUIRE(drainUntilVoices(sys, two, 2));
    drainFor(sys, 50);
    REQUIRE(yse_channel_get_num_outputs(yse_channel_master()) == 2);

    struct Sides {
      float left = 0.f;
      float right = 0.f;
    };
    auto block = [&] {
      render(sys, 1);
      YseChannel* out = yse_channel_master();
      return Sides{yse_channel_get_peak_linear_post_output(out, 0),
                   yse_channel_get_peak_linear_post_output(out, 1)};
    };
    auto play = [&](YseSynth* syn, int key) {
      yse_synth_note_on(syn, 1, key, 1.f);
      render(sys, 100);
      Sides most;
      for (int i = 0; i < 40; ++i) {
        const Sides now = block();
        most.left = std::max(most.left, now.left);
        most.right = std::max(most.right, now.right);
      }
      yse_synth_all_notes_off(syn, 0);
      render(sys, 100);
      return most;
    };

    // A mono sample: the same level on both sides, with one output and with two.
    const float level = play(one, 63).left;
    REQUIRE(level > 0.001f);
    const Sides middle = play(two, 63);
    CHECK(middle.left == doctest::Approx(level).epsilon(0.02));
    CHECK(middle.right == doctest::Approx(level).epsilon(0.02));

    // One output plays the sum of the channels, in the middle.
    const Sides summed = play(one, 60);
    CHECK(summed.left == doctest::Approx(0.625f * level).epsilon(0.02));
    CHECK(summed.right == doctest::Approx(0.625f * level).epsilon(0.02));

    // Two play each on its own side, also through a filter (its cutoff is the
    // tone, where its gain is 1), and pan is their balance.
    for (int key : {60, 61}) {
      CAPTURE(key);
      const Sides wideSides = play(two, key);
      CHECK(wideSides.left == doctest::Approx(level).epsilon(0.02));
      CHECK(wideSides.right == doctest::Approx(0.25f * level).epsilon(0.02));
    }
    const Sides panned = play(two, 62);
    CHECK(panned.left < 0.001f * level);
    CHECK(panned.right == doctest::Approx(0.25f * level).epsilon(0.02));

    // While notes start, are stolen, slurred and released, the right side stays a
    // quarter of the left in every block.
    int heard = 0;
    auto follow = [&](int blocks) {
      for (int i = 0; i < blocks; ++i) {
        const Sides now = block();
        if (now.left < 0.01f * level) continue;
        ++heard;
        CHECK(now.right == doctest::Approx(0.25f * now.left).epsilon(0.02));
      }
    };
    for (int i = 0; i < 4; ++i) { // two voices: the last two steal
      yse_synth_note_on(two, 1, 60 + i % 2, 1.f);
      follow(5);
    }
    yse_synth_all_notes_off(two, 0);
    follow(60);
    yse_synth_legato(two, 1, 0.01f, 0.02f, 0.f);
    yse_synth_note_on(two, 1, 60, 1.f);
    follow(5);
    yse_synth_note_on(two, 1, 61, 1.f);
    follow(20);
    yse_synth_all_notes_off(two, 0);
    follow(60);
    CHECK(heard > 40);

    yse_sound_destroy(twoSnd);
    yse_synth_destroy(two);
    yse_sound_destroy(oneSnd);
    yse_synth_destroy(one);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api instrument: a loop marked in a sample holds its note, not a sound (#1522)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    const std::string wav = "yse_capi_1522.wav";
    const std::string plain = "yse_capi_1522_plain.wav";
    const std::string sfz = "yse_capi_1522.sfz";
    REQUIRE(writeTone(wav, 4800)); // 100 ms, whole periods
    REQUIRE(writeTone(plain, 4800));
    REQUIRE(TestHelpers::markWavLoop(wav, 0, 4799));
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<global> pitch_keytrack=0\n"
           "<region> key=60 sample=yse_capi_1522.wav\n"
           "<region> key=61 sample=yse_capi_1522_plain.wav\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    REQUIRE(inst != nullptr);
    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler(syn, inst, 2, 0, 0, 127) == YSE_OK);
    yse_sfz_destroy(inst);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 2));
    drainFor(sys, 50);

    auto peak = [&](int blocks) {
      float most = 0.f;
      for (int i = 0; i < blocks; ++i) {
        render(sys, 1);
        most = std::max(most, yse_channel_get_peak_linear_post_output(yse_channel_master(), 0));
      }
      return most;
    };
    // Held for ten times the sample: only the marked one goes on.
    yse_synth_note_on(syn, 1, 60, 1.f);
    const float level = peak(20);
    REQUIRE(level > 0.001f);
    peak(380);
    CHECK(peak(40) == doctest::Approx(level).epsilon(0.05));
    yse_synth_all_notes_off(syn, 0);
    peak(200);
    CHECK(peak(20) < 0.001f * level);
    yse_synth_note_on(syn, 1, 61, 1.f);
    CHECK(peak(20) > 0.5f * level);
    peak(380);
    CHECK(peak(40) < 0.001f * level);
    yse_synth_all_notes_off(syn, 0);
    peak(20);

    // The same marked file as a sound of its own ends, unless it is told to loop.
    YseSound* once = yse_sound_create();
    REQUIRE(yse_sound_load_file(once, wav.c_str(), nullptr, 0, 0.9f, 0) == YSE_OK);
    yse_sound_play(once);
    REQUIRE(TestHelpers::pacedPump(
        3000, [&] { return yse_sound_is_playing(once) != 0; }, [&] { render(sys, 1); }, 2));
    peak(400);
    CHECK(yse_sound_is_playing(once) == 0);
    CHECK(peak(40) < 0.001f * level);

    std::remove(sfz.c_str());
    std::remove(wav.c_str());
    std::remove(plain.c_str());
    yse_sound_destroy(once);
    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  TEST_CASE("c-api instrument: the mod wheel brings in a tremolo in the whole engine (#1518)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return; // unavailable → skip

    const std::string tone = "yse_capi_1518.wav";
    const std::string sfz = "yse_capi_1518.sfz";
    REQUIRE(writeTone(tone, 4800)); // whole periods
    {
      std::ofstream f(sfz, std::ios::trunc);
      f << "<region> sample=yse_capi_1518.wav loop_mode=loop_continuous pitch_keytrack=0\n"
           "amplfo_freq=6 amplfo_depthcc1=6\n";
      REQUIRE(static_cast<bool>(f));
    }
    YseSfzInstrument* inst = yse_sfz_load(sfz.c_str());
    std::remove(sfz.c_str());
    std::remove(tone.c_str());
    REQUIRE(inst != nullptr);
    CHECK(yse_sfz_get_controller_number(inst, 0) == 1);
    YseSynth* syn = yse_synth_create();
    REQUIRE(yse_synth_add_voices_sampler(syn, inst, 2, 0, 0, 127) == YSE_OK);
    yse_sfz_destroy(inst);
    YseSound* snd = yse_sound_create();
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.9f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 2));
    drainFor(sys, 50);

    // The loudest block over the softest one, in more than a period of the LFO.
    auto swing = [&] {
      render(sys, 100);
      float most = 0.f, least = 1e9f;
      for (int i = 0; i < 100; ++i) {
        render(sys, 1);
        const float level = yse_channel_get_peak_linear_post_output(yse_channel_master(), 0);
        most = std::max(most, level);
        least = std::min(least, level);
      }
      REQUIRE(most > 0.001f);
      return 20.f * std::log10(most / least);
    };
    yse_synth_note_on(syn, 1, 60, 1.f);
    CHECK(swing() < 0.5f);
    yse_synth_controller(syn, 1, 1, 1.f);
    CHECK(swing() == doctest::Approx(12.f).epsilon(0.05)); // 6 dB either way
    yse_synth_controller(syn, 1, 1, 0.5f);
    CHECK(swing() == doctest::Approx(6.f).epsilon(0.08));
    yse_synth_all_notes_off(syn, 0);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── VA voice: full parameter set dialled from C, then rendered ────────────

  TEST_CASE("c-api instrument: VA patch set through every setter and rendered") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) return;

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    // Channel 1 with the full key range — the notes below play on channel 1, so
    // this also exercises the #390 channel window through a real render.
    REQUIRE(yse_synth_add_voices_va(syn, 6, 1, 0, 127) == YSE_OK);

    // PARITY: exercise every vaParams field through its C setter. Setters are
    // glitch-free atomics, so this may run before or during play.
    for (int osc = 0; osc < 3; ++osc) {
      yse_synth_va_set_osc_wave(syn, osc, YSE_VA_SAW);
      yse_synth_va_set_osc_detune(syn, osc, 0.05f * osc);
      yse_synth_va_set_osc_level(syn, osc, osc == 0 ? 1.0f : 0.4f);
      yse_synth_va_set_osc_pulse_width(syn, osc, 0.5f);
    }
    yse_synth_va_set_osc_wave(syn, 2, YSE_VA_WAVETABLE);
    yse_synth_va_set_wavetable_position(syn, 0.3f);
    yse_synth_va_set_cutoff(syn, 4000.f);
    yse_synth_va_set_resonance(syn, 0.3f);
    yse_synth_va_set_key_tracking(syn, 0.5f);
    yse_synth_va_set_filter_env_amount(syn, 1.5f);
    yse_synth_va_set_filter_vel_amount(syn, 0.5f);
    yse_synth_va_set_amp_attack(syn, 0.005f);
    yse_synth_va_set_amp_decay(syn, 0.05f);
    yse_synth_va_set_amp_sustain(syn, 0.8f);
    yse_synth_va_set_amp_release(syn, 0.1f);
    yse_synth_va_set_amp_vel_amount(syn, 0.6f);
    yse_synth_va_set_filter_attack(syn, 0.01f);
    yse_synth_va_set_filter_decay(syn, 0.08f);
    yse_synth_va_set_filter_sustain(syn, 0.4f);
    yse_synth_va_set_filter_release(syn, 0.15f);
    yse_synth_va_set_lfo_type(syn, YSE_LFO_SINE);
    yse_synth_va_set_lfo_rate(syn, 4.f);
    yse_synth_va_set_lfo_to_pitch(syn, 0.1f);
    yse_synth_va_set_lfo_to_cutoff(syn, 0.5f);
    yse_synth_va_set_lfo_to_wavetable(syn, 0.2f);
    yse_synth_va_set_gain(syn, 0.8f);
    // A single-cycle table into the morph bank (setup-thread, before play).
    std::vector<float> cycle(64);
    for (int i = 0; i < 64; ++i)
      cycle[i] = (i < 32) ? 1.f : -1.f; // square-ish
    yse_synth_va_load_wavetable(syn, 0, cycle.data(), cycle.size());

    // Out-of-range osc index is ignored, not a crash.
    yse_synth_va_set_osc_level(syn, 99, 1.0f);
    yse_synth_va_set_osc_level(syn, -1, 1.0f);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 6));

    yse_synth_note_on(syn, 1, 57, 1.0f); // A3
    yse_synth_note_on(syn, 1, 60, 0.8f);
    render(sys, 6);
    // Live tweak while sounding — must stay glitch-free (no crash / no invalidation).
    yse_synth_va_set_cutoff(syn, 8000.f);
    yse_synth_va_set_resonance(syn, 0.6f);
    render(sys, 4);
    yse_synth_all_notes_off(syn, 0);
    render(sys, 8);

    CHECK(yse_synth_is_valid(syn) == 1);
    CHECK(yse_synth_get_num_voices(syn) == 6);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    drainFor(sys, 300);
    yse_system_close(sys);
  }

  // ─── FM voice: DX7 bank imported, patch selected, headline params, rendered ─

  TEST_CASE("c-api instrument: DX7 bank imported, patch selected, and rendered") {
    const std::string path = "capi_dx7_render.syx";
    REQUIRE(writeDx7Fixture(path));

    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    yse_system_close(sys);
    if (yse_system_init_offline(sys) != YSE_OK) {
      std::remove(path.c_str());
      return;
    }

    YseDx7Bank* bank = yse_dx7_import_sysex(path.c_str());
    REQUIRE(bank != nullptr);
    CHECK(yse_dx7_get_patch_count(bank) == 32);
    char name[32] = {0};
    CHECK(yse_dx7_get_patch_name(bank, 0, name, sizeof(name)) > 0);
    CHECK(std::string(name) == "YSE Capi");

    YseSynth* syn = yse_synth_create();
    REQUIRE(syn != nullptr);
    REQUIRE(yse_synth_add_voices_fm(syn, 4, 0, 0, 127) == YSE_OK);

    // Select the imported patch — the way the full 155-parameter DX7 voice is
    // reached from C. Out-of-range / destroyed-bank guards return errors.
    REQUIRE(yse_synth_fm_set_patch(syn, bank, 0) == YSE_OK);
    CHECK(yse_synth_fm_set_patch(syn, bank, 999) == YSE_ERR_INVALID_ARGUMENT);
    yse_clear_last_error();
    CHECK(yse_synth_fm_set_patch(syn, nullptr, 0) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty()); // issue #910

    // PARITY: the headline FM params, reachable directly from C.
    yse_synth_fm_set_algorithm(syn, 0);
    yse_synth_fm_set_feedback(syn, 3);
    yse_synth_fm_set_transpose(syn, 24);
    yse_synth_fm_set_lfo_speed(syn, 35);
    yse_synth_fm_set_lfo_delay(syn, 0);
    yse_synth_fm_set_lfo_waveform(syn, 4);
    yse_synth_fm_set_lfo_pitch_mod_depth(syn, 10);
    yse_synth_fm_set_lfo_amp_mod_depth(syn, 0);
    yse_synth_fm_set_pitch_mod_sens(syn, 3);
    for (int op = 0; op < 6; ++op) {
      yse_synth_fm_set_op_output_level(syn, op, op == 0 ? 99 : 0);
      yse_synth_fm_set_op_freq_coarse(syn, op, 1);
      yse_synth_fm_set_op_freq_fine(syn, op, 0);
      yse_synth_fm_set_op_detune(syn, op, 7);
      yse_synth_fm_set_op_osc_mode(syn, op, 0);
      yse_synth_fm_set_op_enabled(syn, op, 1);
    }
    // Out-of-range op index is ignored, not a crash.
    yse_synth_fm_set_op_output_level(syn, 99, 50);

    YseSound* snd = yse_sound_create();
    REQUIRE(snd != nullptr);
    REQUIRE(yse_synth_attach_to_sound(syn, snd, nullptr, 0.8f) == YSE_OK);
    yse_sound_play(snd);
    REQUIRE(drainUntilVoices(sys, syn, 4));

    yse_synth_note_on(syn, 1, 57, 1.0f);
    render(sys, 8);
    yse_synth_all_notes_off(syn, 0);
    render(sys, 8);

    CHECK(yse_synth_is_valid(syn) == 1);
    CHECK(yse_synth_get_num_voices(syn) == 4);

    yse_sound_destroy(snd);
    yse_synth_destroy(syn);
    yse_dx7_destroy(bank);
    drainFor(sys, 300);
    yse_system_close(sys);
    std::remove(path.c_str());
  }

  // ─── one-region samplerConfig convenience creator ──────────────────────────

  TEST_CASE("c-api instrument: samplerConfig creator builds a one-region instrument") {
    YseSamplerConfig cfg = {};
    cfg.name = "capi-oneshot";
    std::string wav = fixturesDir() + "/test_mono_44100.wav";
    cfg.file = wav.c_str();
    cfg.root = 60;
    cfg.low = 0;
    cfg.high = 127;
    cfg.attack = 0.0f;
    cfg.release = 0.1f;
    cfg.max_length = 5.0f;

    YseSfzInstrument* inst = yse_sfz_load_config(&cfg);
    REQUIRE(inst != nullptr);
    CHECK(yse_sfz_is_valid(inst) == 1);
    yse_sfz_destroy(inst);
  }

} // TEST_SUITE("instrumentcapi")
