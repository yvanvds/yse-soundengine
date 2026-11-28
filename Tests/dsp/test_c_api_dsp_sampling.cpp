// C-API tests for the sample buffer processors of the MSP port (issue #1303):
// yse_c/yse_dsp_sampling.h (sampleAccess, sampleIndexWriter,
// sampleIndexReader, tableLookup, transferLookup, waveReader, firFilter,
// stutter, bufferRecorder, bufferPlayer, groovePlayer, timeStretch,
// waveformView), on the shared YseDspProcessor handle of #1173.
//
// The DSP itself is covered by each class's own suite (test_buffer_player
// .cpp, ...). What these cases pin is the bridge:
//
//   * Ownership — every constructor pairs with yse_dsp_processor_destroy and
//     frees what it allocated; a processor holds its own share of the buffer
//     it binds, so it outlives every buffer handle.
//   * The class check — a handle of another class, as the processor or as
//     the reader / writer of a one-shot call, is refused like NULL.
//   * NULL handles and arrays — 0 / no-op, nothing written.
//   * Round-trips — every setter / getter pair, enum setters ignoring a value
//     out of range.
//   * Parity — every process entry point produces exactly what the engine
//     class produces when driven in 128-sample blocks with a view pinned per
//     block, for a length that is not a multiple of 128, every output and
//     every buffer write included.
//   * Binding across threads — set_buffer from a control thread while an
//     audio thread plays (run under TSan).
//   * Real-time safety — every call but the constructors, set_buffer,
//     set_channels, the markers and timeStretch's render / process allocates
//     nothing.
//
// Every case pins SAMPLERATE to 48 kHz: the players' speed and the default
// buffer rate assume it.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"

#include "yse_c/yse_dsp_filters.h"
#include "yse_c/yse_dsp_processor.h"
#include "yse_c/yse_dsp_sample_buffer.h"
#include "yse_c/yse_dsp_sampling.h"

#include "dsp/buffer.hpp"
#include "dsp/sampling/bufferPlayer.hpp"
#include "dsp/sampling/bufferRecorder.hpp"
#include "dsp/sampling/firFilter.hpp"
#include "dsp/sampling/groovePlayer.hpp"
#include "dsp/sampling/sampleAccess.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "dsp/sampling/stutter.hpp"
#include "dsp/sampling/tableLookup.hpp"
#include "dsp/sampling/timeStretch.hpp"
#include "dsp/sampling/transferLookup.hpp"
#include "dsp/sampling/waveReader.hpp"
#include "dsp/sampling/waveformView.hpp"
#include "headers/constants.hpp"

namespace {
  namespace DSP = YSE::DSP;
  constexpr unsigned BLOCK = YSE::STANDARD_BUFFERSIZE;
  // Not a multiple of the block size: the last block is short.
  constexpr unsigned LENGTH = 5 * BLOCK + 37;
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

  std::vector<float> Ramp(unsigned length, float from, float to) {
    std::vector<float> v(length);
    for (unsigned i = 0; i < length; ++i)
      v[i] = from + (to - from) * static_cast<float>(i) / static_cast<float>(length);
    return v;
  }

  // A 0..1 ramp with `period` samples per cycle.
  std::vector<float> Phasor(unsigned length, float period) {
    std::vector<float> v(length);
    for (unsigned i = 0; i < length; ++i)
      v[i] = std::fmod(static_cast<float>(i) / period, 1.f);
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

  // A buffer handle and the engine buffer it holds, filled with a signal per
  // channel.
  struct Buf {
    YseDspSampleBuffer* h = nullptr;
    std::shared_ptr<DSP::sampleBuffer> engine;
    Buf(unsigned channels, unsigned frames, float rate = 0.f, float scale = 1.f) {
      h = yse_dsp_sample_buffer_create(channels, frames, rate);
      REQUIRE(h != nullptr);
      std::vector<float> planar;
      for (unsigned c = 0; c < channels; ++c) {
        const std::vector<float> s = Signal(frames, scale, 0.f, 777u + c);
        planar.insert(planar.end(), s.begin(), s.end());
      }
      REQUIRE(yse_dsp_sample_buffer_set_contents(h, channels, frames, planar.data()) > 0u);
      engine = DSP::sampleBufferRegistry::findById(yse_dsp_sample_buffer_get_id(h));
      REQUIRE((engine != nullptr));
    }
    ~Buf() {
      yse_dsp_sample_buffer_destroy(h);
    }
    Buf(const Buf&) = delete;
    Buf& operator=(const Buf&) = delete;
    std::vector<float> channel(unsigned c) const {
      std::vector<float> out(engine->frames());
      out.resize(engine->getSamples(c, 0, out.data(), engine->frames()));
      return out;
    }
  };

  using Ctor = std::function<YseDspProcessor*()>;
  struct Named {
    const char* name;
    Ctor make;
  };

  std::vector<Named> AllCtors() {
    return {
        {"sample_access", [] { return yse_dsp_sample_access_create(); }},
        {"sample_index_writer", [] { return yse_dsp_sample_index_writer_create(); }},
        {"sample_index_reader", [] { return yse_dsp_sample_index_reader_create(); }},
        {"table_lookup", [] { return yse_dsp_table_lookup_create(); }},
        {"transfer_lookup", [] { return yse_dsp_transfer_lookup_create(); }},
        {"wave_reader", [] { return yse_dsp_wave_reader_create(3); }},
        {"fir_filter", [] { return yse_dsp_fir_filter_create(); }},
        {"stutter", [] { return yse_dsp_stutter_create(4096, 3); }},
        {"buffer_recorder", [] { return yse_dsp_buffer_recorder_create(); }},
        {"buffer_player", [] { return yse_dsp_buffer_player_create(2); }},
        {"groove_player", [] { return yse_dsp_groove_player_create(2); }},
        {"time_stretch", [] { return yse_dsp_time_stretch_create(); }},
        {"waveform_view", [] { return yse_dsp_waveform_view_create(); }},
    };
  }

  template <typename... Counters> void waitForProgress(const Counters&... counters) {
    while (!((counters.load(std::memory_order_relaxed) > 0) && ...))
      std::this_thread::yield();
  }

  struct Stop {
    int calls = 0;
    int stopAt = -1;
    float last = 0.f;
  };
  int YSE_C_CALLBACK Progress(float done, void* user) {
    auto* s = static_cast<Stop*>(user);
    s->last = done;
    ++s->calls;
    return s->stopAt >= 0 && s->calls >= s->stopAt ? 0 : 1;
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("c api sampling: every constructor pairs with destroy and frees what it allocated") {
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

  TEST_CASE("c api sampling: a handle of another class is refused like NULL") {
    TestHelpers::ScopedSampleRate rate(48000);
    Buf buf(2, 1000);
    std::vector<float> in = Signal(LENGTH), o1(LENGTH, 9.f), o2(LENGTH, 9.f);
    float* outs[2] = {o1.data(), o2.data()};
    const float* ins[1] = {in.data()};
    YseDspProcessor* filter = yse_dsp_one_pole_create();
    YseDspProcessor* player = yse_dsp_buffer_player_create(2);
    YseDspProcessor* reader = yse_dsp_sample_reader_create(buf.h);
    YseDspProcessor* writer = yse_dsp_sample_writer_create(buf.h);
    YseDspWaveformEvent ev{};
    float value = 5.f;
    unsigned start = 7, end = 7;

    for (YseDspProcessor* wrong : {filter, reader}) {
      CHECK(yse_dsp_sample_index_writer_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_sample_index_reader_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_table_lookup_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_transfer_lookup_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_wave_reader_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_wave_reader_set_channels(wrong, 2) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_fir_filter_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_buffer_recorder_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_buffer_player_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_buffer_player_set_channels(wrong, 2) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_groove_player_set_buffer(wrong, buf.h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_groove_player_set_channels(wrong, 2) == YSE_ERR_INVALID_HANDLE);

      yse_dsp_sample_access_set_channel(wrong, 1);
      CHECK(yse_dsp_sample_access_get_channel(wrong) == 0u);
      CHECK(yse_dsp_sample_access_read(wrong, writer, 0, &value) == 0);
      CHECK(yse_dsp_sample_access_write(wrong, writer, 0, 1.f) == 0);
      CHECK(yse_dsp_sample_index_writer_process(wrong, in.data(), in.data(), LENGTH) == 0u);
      CHECK(yse_dsp_sample_index_writer_write(wrong, 1.f, 3.f) == 0u);
      CHECK(yse_dsp_sample_index_reader_read(wrong, 3.f) == 0.f);
      CHECK(yse_dsp_sample_index_reader_process(wrong, in.data(), o1.data(), LENGTH) == 0u);
      yse_dsp_table_lookup_set_mode(wrong, YSE_DSP_TABLE_RANDOM);
      CHECK(yse_dsp_table_lookup_get_mode(wrong) == YSE_DSP_TABLE_LOOKUP);
      yse_dsp_table_lookup_next(wrong);
      CHECK(yse_dsp_table_lookup_get_position(wrong) == 0.0);
      CHECK(yse_dsp_table_lookup_process(wrong, in.data(), o1.data(), LENGTH) == 0u);
      CHECK(yse_dsp_table_lookup_process_position(wrong, o1.data(), LENGTH) == 0u);
      CHECK(yse_dsp_table_lookup_read(wrong, 1.0) == 0.f);
      CHECK(yse_dsp_transfer_lookup_process(wrong, in.data(), o1.data(), LENGTH) == 0u);
      CHECK(yse_dsp_transfer_lookup_read(wrong, 0.f) == 0.f);
      CHECK(yse_dsp_wave_reader_process(wrong, in.data(), outs, 2, LENGTH) == 0u);
      CHECK(yse_dsp_wave_reader_read(wrong, 0, 0.5f, 0.f) == 0.f);
      CHECK(yse_dsp_fir_filter_process(wrong, in.data(), o1.data(), LENGTH) == 0u);
      CHECK(yse_dsp_fir_filter_get_taps(wrong) == 0u);
      CHECK(yse_dsp_stutter_process_phase(wrong, in.data(), nullptr, nullptr, outs, 2, LENGTH) ==
            0u);
      CHECK(yse_dsp_stutter_copy_to(wrong, writer, 0, 0) == 0u);
      CHECK(yse_dsp_stutter_get_capacity(wrong) == 0u);
      yse_dsp_buffer_recorder_record(wrong, 1);
      CHECK(yse_dsp_buffer_recorder_get_recording(wrong) == 0);
      CHECK(yse_dsp_buffer_recorder_get_region(wrong, &start, &end) == 0);
      CHECK(yse_dsp_buffer_recorder_process_channels(wrong, ins, 1, nullptr, LENGTH) == 0u);
      yse_dsp_buffer_player_start(wrong, 0.f, -1.f, 0.f);
      CHECK(yse_dsp_buffer_player_get_playing(wrong) == 0);
      CHECK(yse_dsp_buffer_player_get_done(wrong) == 0);
      CHECK(yse_dsp_buffer_player_process(wrong, outs, 2, LENGTH) == 0u);
      CHECK(yse_dsp_groove_player_process_speed(wrong, 1.f, outs, 2, nullptr, LENGTH) == 0u);
      CHECK(yse_dsp_groove_player_get_position(wrong) == 0.0);
      yse_dsp_time_stretch_set_stretch(wrong, 2.f);
      CHECK(yse_dsp_time_stretch_get_stretch(wrong) == 0.f);
      CHECK(yse_dsp_time_stretch_render(wrong, in.data(), LENGTH, 48000.f, o1.data(), LENGTH,
                                        nullptr, nullptr) == 0u);
      CHECK(yse_dsp_time_stretch_process(wrong, buf.h, buf.h, nullptr, nullptr) ==
            YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_waveform_view_mouse(wrong, 0.5f, 0.f, YSE_DSP_WAVEFORM_DOWN, nullptr, &ev) ==
            0);
      CHECK(yse_dsp_waveform_view_reset(wrong, &ev) == 0);
      CHECK(yse_dsp_waveform_view_get_tempo(wrong) == 0.0);
    }
    CHECK(start == 7u);
    CHECK(value == 5.f);
    CHECK(o1[0] == 9.f); // nothing written by a refused call
    CHECK(o2[0] == 9.f);

    // A one-shot call refuses a reader where it needs a writer, and a
    // writer where it needs a reader.
    YseDspProcessor* access = yse_dsp_sample_access_create();
    YseDspProcessor* st = yse_dsp_stutter_create(1024, 1);
    YseDspProcessor* wave = yse_dsp_waveform_view_create();
    YseDspProcessor* plot = yse_dsp_buffer_player_create(1);
    CHECK(yse_dsp_sample_access_read(access, reader, 0, &value) == 0);
    CHECK(yse_dsp_sample_access_write(access, filter, 0, 1.f) == 0);
    CHECK(yse_dsp_sample_access_read(access, nullptr, 0, &value) == 0);
    CHECK(yse_dsp_stutter_copy_to(st, reader, 0, 0) == 0u);
    CHECK(yse_dsp_waveform_view_mouse(wave, 0.5f, 0.f, YSE_DSP_WAVEFORM_DOWN, reader, &ev) == 0);
    CHECK(yse_dsp_waveform_view_snapped(wave, 3.0, reader) == 0.0);
    CHECK(yse_dsp_sample_access_read(access, writer, 0, &value) == 1); // the right one works
    for (YseDspProcessor* p : {filter, player, reader, writer, access, st, wave, plot})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api sampling: NULL handles and NULL arrays are no-ops that write nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    Buf buf(1, 500);
    std::vector<float> in = Signal(LENGTH), out(LENGTH, 9.f);
    float* outs[1] = {out.data()};
    float value = 5.f;
    YseDspWaveformEvent ev{};
    CHECK(yse_dsp_sample_index_writer_set_buffer(nullptr, buf.h) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_buffer_player_set_buffer(nullptr, buf.h) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_access_read(nullptr, nullptr, 0, &value) == 0);
    CHECK(yse_dsp_table_lookup_get_range(nullptr) == 0);
    CHECK(yse_dsp_stutter_get_fragment(nullptr, out.data(), LENGTH) == 0u);
    CHECK(yse_dsp_time_stretch_get_markers(nullptr, nullptr, 0) == 0u);
    CHECK(yse_dsp_waveform_view_set_display_start(nullptr, 1.0, &ev) == 0);

    YseDspProcessor* iw = yse_dsp_sample_index_writer_create();
    YseDspProcessor* ir = yse_dsp_sample_index_reader_create();
    YseDspProcessor* tl = yse_dsp_table_lookup_create();
    YseDspProcessor* tr = yse_dsp_transfer_lookup_create();
    YseDspProcessor* wr = yse_dsp_wave_reader_create(1);
    YseDspProcessor* fir = yse_dsp_fir_filter_create();
    YseDspProcessor* st = yse_dsp_stutter_create(1024, 1);
    YseDspProcessor* rec = yse_dsp_buffer_recorder_create();
    YseDspProcessor* bp = yse_dsp_buffer_player_create(1);
    YseDspProcessor* gp = yse_dsp_groove_player_create(1);
    YseDspProcessor* ts = yse_dsp_time_stretch_create();
    CHECK(yse_dsp_sample_index_writer_process(iw, nullptr, in.data(), LENGTH) == 0u);
    CHECK(yse_dsp_sample_index_writer_process(iw, in.data(), nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_sample_index_writer_process_value(iw, 1.f, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_sample_index_writer_process_index(iw, nullptr, 1.f, LENGTH) == 0u);
    CHECK(yse_dsp_sample_index_reader_process(ir, nullptr, out.data(), LENGTH) == 0u);
    CHECK(yse_dsp_sample_index_reader_process(ir, in.data(), nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_sample_index_reader_process_index(ir, 1.f, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_table_lookup_process(tl, nullptr, out.data(), LENGTH) == 0u);
    CHECK(yse_dsp_table_lookup_process_position(tl, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_transfer_lookup_process(tr, in.data(), nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_transfer_lookup_process_value(tr, 0.f, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_wave_reader_process(wr, nullptr, outs, 1, LENGTH) == 0u);
    CHECK(yse_dsp_wave_reader_process(wr, in.data(), nullptr, 1, LENGTH) == 0u);
    CHECK(yse_dsp_wave_reader_process_rows(wr, in.data(), nullptr, outs, 1, LENGTH) == 0u);
    CHECK(yse_dsp_fir_filter_process(fir, nullptr, out.data(), LENGTH) == 0u);
    CHECK(yse_dsp_fir_filter_process_value(fir, 1.f, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_stutter_process(st, nullptr, nullptr, nullptr, 0, outs, 1, LENGTH) == 0u);
    CHECK(yse_dsp_stutter_process(st, in.data(), nullptr, nullptr, 1, outs, 1, LENGTH) == 0u);
    CHECK(yse_dsp_stutter_process_phase(st, in.data(), nullptr, nullptr, nullptr, 1, LENGTH) == 0u);
    CHECK(yse_dsp_stutter_copy_to(st, nullptr, 0, 0) == 0u);
    CHECK(yse_dsp_buffer_recorder_process(rec, nullptr, out.data(), LENGTH) == 0u);
    CHECK(yse_dsp_buffer_recorder_process_channels(rec, nullptr, 1, out.data(), LENGTH) == 0u);
    CHECK(yse_dsp_buffer_player_process(bp, nullptr, 1, LENGTH) == 0u);
    CHECK(yse_dsp_buffer_player_process_positions(bp, nullptr, outs, 1, LENGTH) == 0u);
    CHECK(yse_dsp_groove_player_process(gp, nullptr, outs, 1, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_groove_player_process_phase(gp, nullptr, outs, 1, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_groove_player_process_speed(gp, 1.f, nullptr, 1, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_time_stretch_render(ts, nullptr, LENGTH, 48000.f, out.data(), LENGTH, nullptr,
                                      nullptr) == 0u);
    CHECK(yse_dsp_time_stretch_render(ts, in.data(), 0, 48000.f, out.data(), LENGTH, nullptr,
                                      nullptr) == 0u);
    CHECK(yse_dsp_time_stretch_process(ts, nullptr, buf.h, nullptr, nullptr) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_time_stretch_set_markers(ts, nullptr, 2, nullptr, nullptr) == 0);
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 9.f; }));
    // An empty output list with a count of 0 still runs the block.
    CHECK(yse_dsp_buffer_player_process(bp, nullptr, 0, LENGTH) == LENGTH);
    for (YseDspProcessor* p : {iw, ir, tl, tr, wr, fir, st, rec, bp, gp, ts})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api sampling: setters and getters round-trip") {
    TestHelpers::ScopedSampleRate rate(48000);

    YseDspProcessor* ac = yse_dsp_sample_access_create();
    CHECK(yse_dsp_sample_access_get_clip(ac) == 1);
    yse_dsp_sample_access_set_clip(ac, 0);
    yse_dsp_sample_access_set_channel(ac, 3);
    CHECK(yse_dsp_sample_access_get_clip(ac) == 0);
    CHECK(yse_dsp_sample_access_get_channel(ac) == 3u);
    yse_dsp_processor_destroy(ac);

    YseDspProcessor* iw = yse_dsp_sample_index_writer_create();
    yse_dsp_sample_index_writer_set_channel(iw, 2);
    CHECK(yse_dsp_sample_index_writer_get_channel(iw) == 2u);
    yse_dsp_processor_destroy(iw);
    YseDspProcessor* ir = yse_dsp_sample_index_reader_create();
    yse_dsp_sample_index_reader_set_channel(ir, 4);
    CHECK(yse_dsp_sample_index_reader_get_channel(ir) == 4u);
    yse_dsp_processor_destroy(ir);

    YseDspProcessor* tl = yse_dsp_table_lookup_create();
    CHECK(yse_dsp_table_lookup_get_range(tl) == YSE_DSP_TABLE_DEFAULT_RANGE);
    CHECK(yse_dsp_table_lookup_get_interp(tl) == YSE_DSP_TABLE_INTERP_NONE);
    yse_dsp_table_lookup_set_channel(tl, 1);
    yse_dsp_table_lookup_set_interp(tl, YSE_DSP_TABLE_INTERP_ROUND);
    yse_dsp_table_lookup_set_interp(tl, static_cast<YseDspTableInterp>(3)); // ignored
    yse_dsp_table_lookup_set_extend(tl, YSE_DSP_TABLE_HOLD);
    yse_dsp_table_lookup_set_extend(tl, static_cast<YseDspTableExtend>(-1));
    yse_dsp_table_lookup_set_mode(tl, YSE_DSP_TABLE_INCREMENT);
    yse_dsp_table_lookup_set_mode(tl, static_cast<YseDspTableMode>(3));
    yse_dsp_table_lookup_set_trigger(tl, YSE_DSP_TABLE_TRIGGER_CHANGE);
    yse_dsp_table_lookup_set_trigger(tl, static_cast<YseDspTableTrigger>(2));
    yse_dsp_table_lookup_set_range(tl, -5);
    yse_dsp_table_lookup_set_signed_range(tl, 1);
    CHECK(yse_dsp_table_lookup_get_channel(tl) == 1u);
    CHECK(yse_dsp_table_lookup_get_interp(tl) == YSE_DSP_TABLE_INTERP_ROUND);
    CHECK(yse_dsp_table_lookup_get_extend(tl) == YSE_DSP_TABLE_HOLD);
    CHECK(yse_dsp_table_lookup_get_mode(tl) == YSE_DSP_TABLE_INCREMENT);
    CHECK(yse_dsp_table_lookup_get_trigger(tl) == YSE_DSP_TABLE_TRIGGER_CHANGE);
    CHECK(yse_dsp_table_lookup_get_range(tl) == 1);
    CHECK(yse_dsp_table_lookup_get_signed_range(tl) == 1);
    CHECK(yse_dsp_table_lookup_has_input_map(tl) == 0);
    yse_dsp_table_lookup_set_input_map(tl, 0.f, 1.f);
    CHECK(yse_dsp_table_lookup_has_input_map(tl) == 1);
    yse_dsp_table_lookup_set_input_map(tl, 1.f, 1.f); // equal ends clear it
    CHECK(yse_dsp_table_lookup_has_input_map(tl) == 0);
    yse_dsp_table_lookup_set_input_map(tl, 0.f, 2.f);
    yse_dsp_table_lookup_clear_input_map(tl);
    CHECK(yse_dsp_table_lookup_has_input_map(tl) == 0);
    yse_dsp_table_lookup_set_output_scale(tl, -1.f, 1.f);
    CHECK(yse_dsp_table_lookup_has_output_scale(tl) == 1);
    yse_dsp_table_lookup_clear_output_scale(tl);
    CHECK(yse_dsp_table_lookup_has_output_scale(tl) == 0);
    yse_dsp_processor_destroy(tl);

    YseDspProcessor* tr = yse_dsp_transfer_lookup_create();
    CHECK(yse_dsp_transfer_lookup_get_size(tr) == YSE_DSP_TRANSFER_DEFAULT_SIZE);
    yse_dsp_transfer_lookup_set_channel(tr, 1);
    yse_dsp_transfer_lookup_set_offset(tr, -4);
    yse_dsp_transfer_lookup_set_size(tr, 100);
    CHECK(yse_dsp_transfer_lookup_get_channel(tr) == 1u);
    CHECK(yse_dsp_transfer_lookup_get_offset(tr) == 0);
    CHECK(yse_dsp_transfer_lookup_get_size(tr) == 100);
    yse_dsp_processor_destroy(tr);

    YseDspProcessor* wr = yse_dsp_wave_reader_create(500); // held to 64
    CHECK(yse_dsp_wave_reader_get_channels(wr) == YSE_DSP_WAVE_MAX_CHANNELS);
    CHECK(yse_dsp_wave_reader_set_channels(wr, 0) == YSE_OK);
    CHECK(yse_dsp_wave_reader_get_channels(wr) == 1u);
    CHECK(yse_dsp_wave_reader_get_interp(wr) == YSE_DSP_WAVE_INTERP_LINEAR);
    CHECK(yse_dsp_wave_reader_get_rows(wr) == 1u);
    yse_dsp_wave_reader_set_start(wr, 2.f);
    yse_dsp_wave_reader_set_end(wr, 9.f);
    yse_dsp_wave_reader_set_rows(wr, 4);
    yse_dsp_wave_reader_set_interp(wr, YSE_DSP_WAVE_INTERP_HERMITE);
    yse_dsp_wave_reader_set_interp(wr, static_cast<YseDspWaveInterp>(7));
    yse_dsp_wave_reader_set_bias(wr, 0.25f);
    yse_dsp_wave_reader_set_tension(wr, -0.5f);
    CHECK(yse_dsp_wave_reader_get_start(wr) == 2.f);
    CHECK(yse_dsp_wave_reader_get_end(wr) == 9.f);
    CHECK(yse_dsp_wave_reader_get_rows(wr) == 4u);
    CHECK(yse_dsp_wave_reader_get_interp(wr) == YSE_DSP_WAVE_INTERP_HERMITE);
    CHECK(yse_dsp_wave_reader_get_bias(wr) == 0.25f);
    CHECK(yse_dsp_wave_reader_get_tension(wr) == -0.5f);
    yse_dsp_processor_destroy(wr);

    YseDspProcessor* fir = yse_dsp_fir_filter_create();
    CHECK(yse_dsp_fir_filter_get_size(fir) == 0);
    yse_dsp_fir_filter_set_channel(fir, 1);
    yse_dsp_fir_filter_set_offset(fir, 12);
    yse_dsp_fir_filter_set_size(fir, 99999);
    CHECK(yse_dsp_fir_filter_get_channel(fir) == 1u);
    CHECK(yse_dsp_fir_filter_get_offset(fir) == 12);
    CHECK(yse_dsp_fir_filter_get_size(fir) == YSE_DSP_FIR_MAX_TAPS);
    yse_dsp_processor_destroy(fir);

    YseDspProcessor* st = yse_dsp_stutter_create(0, 99); // held to 1 and 30
    CHECK(yse_dsp_stutter_get_capacity(st) == 1u);
    CHECK(yse_dsp_stutter_get_outputs(st) == YSE_DSP_STUTTER_MAX_OUTPUTS);
    yse_dsp_processor_destroy(st);
    st = yse_dsp_stutter_create(YSE_DSP_STUTTER_DEFAULT_CAPACITY, 1);
    CHECK(yse_dsp_stutter_get_size(st) == YSE_DSP_STUTTER_DEFAULT_SIZE);
    CHECK(yse_dsp_stutter_get_max_size(st) == YSE_DSP_STUTTER_DEFAULT_CAPACITY);
    yse_dsp_stutter_set_max_size(st, 1000);
    yse_dsp_stutter_set_size(st, 2000); // held to the max size
    yse_dsp_stutter_set_polarity(st, 0);
    yse_dsp_stutter_set_copy_rate(st, 64);
    yse_dsp_stutter_set_amp_variation(st, 3.f);
    yse_dsp_stutter_set_dropout_chance(st, 150.f);
    yse_dsp_stutter_set_repeat_chance(st, -5.f);
    CHECK(yse_dsp_stutter_get_max_size(st) == 1000u);
    CHECK(yse_dsp_stutter_get_size(st) == 1000u);
    CHECK(yse_dsp_stutter_get_polarity(st) == 0);
    CHECK(yse_dsp_stutter_get_copy_rate(st) == 64u);
    CHECK(yse_dsp_stutter_get_amp_variation(st) == 1.f);
    CHECK(yse_dsp_stutter_get_dropout_chance(st) == 100.f);
    CHECK(yse_dsp_stutter_get_repeat_chance(st) == 0.f);
    CHECK(yse_dsp_stutter_get_length(st) == 0u);
    CHECK(yse_dsp_stutter_get_gain(st) == 1.f);
    yse_dsp_processor_destroy(st);

    YseDspProcessor* rec = yse_dsp_buffer_recorder_create();
    yse_dsp_buffer_recorder_set_append(rec, 1);
    yse_dsp_buffer_recorder_set_loop(rec, 1);
    yse_dsp_buffer_recorder_set_loop_points(rec, 10.f, 20.f);
    CHECK(yse_dsp_buffer_recorder_get_append(rec) == 1);
    CHECK(yse_dsp_buffer_recorder_get_loop(rec) == 1);
    CHECK(yse_dsp_buffer_recorder_get_loop_start(rec) == 10.f);
    CHECK(yse_dsp_buffer_recorder_get_loop_end(rec) == 20.f);
    yse_dsp_buffer_recorder_set_loop_start(rec, 3.f);
    yse_dsp_buffer_recorder_set_loop_end(rec, 4.f);
    CHECK(yse_dsp_buffer_recorder_get_loop_start(rec) == 3.f);
    CHECK(yse_dsp_buffer_recorder_get_loop_end(rec) == 4.f);
    yse_dsp_buffer_recorder_reset(rec);
    CHECK(yse_dsp_buffer_recorder_get_loop_end(rec) == 0.f);
    yse_dsp_buffer_recorder_record(rec, 1);
    CHECK(yse_dsp_buffer_recorder_get_recording(rec) == 1);
    unsigned start = 9, end = 9;
    CHECK(yse_dsp_buffer_recorder_get_region(rec, &start, &end) == 1); // unbound: empty
    CHECK(start == 0u);
    CHECK(end == 0u);
    yse_dsp_processor_destroy(rec);

    YseDspProcessor* bp = yse_dsp_buffer_player_create(0);
    CHECK(yse_dsp_buffer_player_get_channels(bp) == 1u);
    CHECK(yse_dsp_buffer_player_set_channels(bp, 99) == YSE_OK);
    CHECK(yse_dsp_buffer_player_get_channels(bp) == YSE_DSP_PLAYER_MAX_CHANNELS);
    CHECK(yse_dsp_buffer_player_get_interp_time(bp) == YSE_DSP_PLAYER_DEFAULT_INTERP_TIME);
    yse_dsp_buffer_player_set_loop(bp, 1);
    yse_dsp_buffer_player_set_loop_interp(bp, 1);
    yse_dsp_buffer_player_set_interp_time(bp, NaN);
    CHECK(yse_dsp_buffer_player_get_loop(bp) == 1);
    CHECK(yse_dsp_buffer_player_get_loop_interp(bp) == 1);
    CHECK(yse_dsp_buffer_player_get_interp_time(bp) == 0.f);
    CHECK(yse_dsp_buffer_player_get_playing(bp) == 0);
    yse_dsp_buffer_player_start(bp, 0.f, -1.f, 0.f);
    yse_dsp_buffer_player_pause(bp);
    CHECK(yse_dsp_buffer_player_get_paused(bp) == 1);
    yse_dsp_buffer_player_resume(bp);
    CHECK(yse_dsp_buffer_player_get_paused(bp) == 0);
    CHECK(yse_dsp_buffer_player_get_playing(bp) == 1);
    yse_dsp_buffer_player_stop(bp);
    CHECK(yse_dsp_buffer_player_get_playing(bp) == 0);
    yse_dsp_processor_destroy(bp);

    YseDspProcessor* gp = yse_dsp_groove_player_create(3);
    CHECK(yse_dsp_groove_player_get_channels(gp) == 3u);
    CHECK(yse_dsp_groove_player_get_playing(gp) == 1);
    CHECK(yse_dsp_groove_player_get_loop(gp) == YSE_DSP_GROOVE_LOOP_OFF);
    yse_dsp_groove_player_set_loop(gp, YSE_DSP_GROOVE_LOOP_PENDULUM);
    yse_dsp_groove_player_set_loop(gp, static_cast<YseDspGrooveLoop>(3));
    yse_dsp_groove_player_set_loop_points(gp, 5.f, 50.f);
    yse_dsp_groove_player_set_loop_interp(gp, 1);
    yse_dsp_groove_player_set_interp_time(gp, 12.f);
    yse_dsp_groove_player_set_position(gp, -3.f);
    CHECK(yse_dsp_groove_player_get_loop(gp) == YSE_DSP_GROOVE_LOOP_PENDULUM);
    CHECK(yse_dsp_groove_player_get_loop_start(gp) == 5.f);
    CHECK(yse_dsp_groove_player_get_loop_end(gp) == 50.f);
    CHECK(yse_dsp_groove_player_get_loop_interp(gp) == 1);
    CHECK(yse_dsp_groove_player_get_interp_time(gp) == 12.f);
    CHECK(yse_dsp_groove_player_get_position(gp) == 0.0);
    yse_dsp_groove_player_set_loop_start(gp, 1.f);
    yse_dsp_groove_player_set_loop_end(gp, 2.f);
    CHECK(yse_dsp_groove_player_get_loop_start(gp) == 1.f);
    CHECK(yse_dsp_groove_player_get_loop_end(gp) == 2.f);
    yse_dsp_groove_player_reset(gp);
    CHECK(yse_dsp_groove_player_get_loop_end(gp) == 0.f);
    yse_dsp_groove_player_stop(gp);
    CHECK(yse_dsp_groove_player_get_playing(gp) == 0);
    yse_dsp_groove_player_start_loop(gp);
    CHECK(yse_dsp_groove_player_get_playing(gp) == 1);
    yse_dsp_processor_destroy(gp);

    YseDspProcessor* ts = yse_dsp_time_stretch_create();
    CHECK(yse_dsp_time_stretch_get_stretch(ts) == 1.f);
    CHECK(yse_dsp_time_stretch_get_quality(ts) == YSE_DSP_STRETCH_BETTER);
    yse_dsp_time_stretch_set_stretch(ts, 100.f);
    CHECK(yse_dsp_time_stretch_get_stretch(ts) == YSE_DSP_STRETCH_MAX_STRETCH);
    yse_dsp_time_stretch_set_stretch(ts, NaN); // ignored
    CHECK(yse_dsp_time_stretch_get_stretch(ts) == YSE_DSP_STRETCH_MAX_STRETCH);
    yse_dsp_time_stretch_set_pitch(ts, 0.01f);
    CHECK(yse_dsp_time_stretch_get_pitch(ts) == YSE_DSP_STRETCH_MIN_PITCH);
    yse_dsp_time_stretch_set_cents(ts, 1200.f);
    CHECK(yse_dsp_time_stretch_get_pitch(ts) == doctest::Approx(2.f));
    yse_dsp_time_stretch_set_quality(ts, YSE_DSP_STRETCH_BASIC);
    yse_dsp_time_stretch_set_quality(ts, static_cast<YseDspStretchQuality>(4));
    yse_dsp_time_stretch_set_mode(ts, YSE_DSP_STRETCH_PADS);
    yse_dsp_time_stretch_set_mode(ts, static_cast<YseDspStretchMode>(8));
    yse_dsp_time_stretch_set_pitch_correction(ts, 1);
    yse_dsp_time_stretch_set_standard_pitch(ts, 1000.f);
    yse_dsp_time_stretch_set_slur_time(ts, -3.f);
    CHECK(yse_dsp_time_stretch_get_quality(ts) == YSE_DSP_STRETCH_BASIC);
    CHECK(yse_dsp_time_stretch_get_mode(ts) == YSE_DSP_STRETCH_PADS);
    CHECK(yse_dsp_time_stretch_get_pitch_correction(ts) == 1);
    CHECK(yse_dsp_time_stretch_get_standard_pitch(ts) == YSE_DSP_STRETCH_MAX_STANDARD_PITCH);
    CHECK(yse_dsp_time_stretch_get_slur_time(ts) == 0.f);
    DSP::timeStretch e;
    e.stretch(YSE_DSP_STRETCH_MAX_STRETCH).cents(1200.f).quality(DSP::timeStretch::BASIC);
    e.mode(DSP::timeStretch::PADS);
    CHECK(yse_dsp_time_stretch_output_frames(ts, 1000) == e.outputFrames(1000));
    CHECK(yse_dsp_time_stretch_frame_size(ts, 96000.f) == e.frameSize(96000.f));
    CHECK(yse_dsp_time_stretch_overlap(ts) == e.overlap());

    // Markers: a list setter with the engine's validation.
    const YseDspStretchMarker good[2] = {{100.0, 200.0, 0.f}, {300.0, 350.0, 1.5f}};
    YseDspStretchMarkerError err = YSE_DSP_MARKER_PITCH;
    size_t at = 99;
    CHECK(yse_dsp_time_stretch_set_markers(ts, good, 2, &err, &at) == 1);
    CHECK(err == YSE_DSP_MARKERS_OK);
    YseDspStretchMarker back[3] = {};
    CHECK(yse_dsp_time_stretch_get_markers(ts, back, 1) == 2u); // the size, one written
    CHECK(back[0].destination == 200.0);
    CHECK(back[1].source == 0.0);
    CHECK(yse_dsp_time_stretch_get_markers(ts, back, 3) == 2u);
    CHECK(back[1].pitch == 1.5f);
    const YseDspStretchMarker bad[2] = {{100.0, 200.0, 0.f}, {50.0, 350.0, 0.f}};
    CHECK(yse_dsp_time_stretch_set_markers(ts, bad, 2, &err, &at) == 0);
    CHECK(err == YSE_DSP_MARKER_SOURCE_ORDER);
    CHECK(at == 1u);
    CHECK(yse_dsp_time_stretch_get_markers(ts, nullptr, 0) == 2u); // kept
    CHECK(std::string(yse_dsp_time_stretch_describe(YSE_DSP_MARKERS_OK)) == "accepted");
    CHECK(std::string(yse_dsp_time_stretch_describe(static_cast<YseDspStretchMarkerError>(42))) ==
          "unknown marker error");
    yse_dsp_time_stretch_clear_markers(ts);
    CHECK(yse_dsp_time_stretch_get_markers(ts, nullptr, 0) == 0u);
    CHECK(yse_dsp_time_stretch_set_markers(ts, good, 2, nullptr, nullptr) == 1);
    CHECK(yse_dsp_time_stretch_set_markers(ts, nullptr, 0, nullptr, nullptr) == 1); // clears
    CHECK(yse_dsp_time_stretch_get_markers(ts, nullptr, 0) == 0u);
    yse_dsp_processor_destroy(ts);

    YseDspProcessor* wv = yse_dsp_waveform_view_create();
    CHECK(yse_dsp_waveform_view_get_mode(wv) == YSE_DSP_WAVEFORM_SELECT);
    CHECK(yse_dsp_waveform_view_get_output(wv) == YSE_DSP_WAVEFORM_OUTPUT_CONTINUOUS);
    CHECK(yse_dsp_waveform_view_get_grid(wv) == YSE_DSP_WAVEFORM_DEFAULT_GRID);
    CHECK(yse_dsp_waveform_view_get_tempo(wv) == YSE_DSP_WAVEFORM_DEFAULT_TEMPO);
    CHECK(yse_dsp_waveform_view_get_beats(wv) == YSE_DSP_WAVEFORM_DEFAULT_BEATS);
    CHECK(yse_dsp_waveform_view_get_sample_rate(wv) == 48000.f);
    yse_dsp_waveform_view_set_shape(wv, 4800, 24000.f);
    CHECK(yse_dsp_waveform_view_get_frames(wv) == 4800u);
    CHECK(yse_dsp_waveform_view_get_buffer_length(wv) == 200.0);
    yse_dsp_waveform_view_set_mode(wv, YSE_DSP_WAVEFORM_DRAW);
    yse_dsp_waveform_view_set_mode(wv, static_cast<YseDspWaveformMode>(5));
    yse_dsp_waveform_view_set_output(wv, YSE_DSP_WAVEFORM_OUTPUT_UP);
    yse_dsp_waveform_view_set_output(wv, static_cast<YseDspWaveformOutput>(5));
    yse_dsp_waveform_view_set_snap(wv, YSE_DSP_WAVEFORM_SNAP_TICK);
    yse_dsp_waveform_view_set_snap(wv, static_cast<YseDspWaveformSnap>(4));
    yse_dsp_waveform_view_set_unit(wv, YSE_DSP_WAVEFORM_SAMPLES);
    yse_dsp_waveform_view_set_unit(wv, static_cast<YseDspWaveformUnit>(4));
    yse_dsp_waveform_view_set_line_unit(wv, YSE_DSP_WAVEFORM_PHASE);
    yse_dsp_waveform_view_set_quiet(wv, 1);
    yse_dsp_waveform_view_set_grid(wv, 480.0);
    yse_dsp_waveform_view_set_ticks(wv, 4);
    yse_dsp_waveform_view_set_offset(wv, 5.0);
    yse_dsp_waveform_view_set_tempo(wv, 90.0, 3);
    yse_dsp_waveform_view_set_vertical_zoom(wv, 0.f);
    yse_dsp_waveform_view_set_vertical_offset(wv, 0.25f);
    yse_dsp_waveform_view_set_clip_draw(wv, 1);
    yse_dsp_waveform_view_set_zoom_down(wv, 1);
    yse_dsp_waveform_view_set_channel(wv, 2);
    yse_dsp_waveform_view_set_line(wv, 0.5);
    CHECK(yse_dsp_waveform_view_get_mode(wv) == YSE_DSP_WAVEFORM_DRAW);
    CHECK(yse_dsp_waveform_view_get_output(wv) == YSE_DSP_WAVEFORM_OUTPUT_UP);
    CHECK(yse_dsp_waveform_view_get_snap(wv) == YSE_DSP_WAVEFORM_SNAP_TICK);
    CHECK(yse_dsp_waveform_view_get_unit(wv) == YSE_DSP_WAVEFORM_SAMPLES);
    CHECK(yse_dsp_waveform_view_get_line_unit(wv) == YSE_DSP_WAVEFORM_PHASE);
    CHECK(yse_dsp_waveform_view_get_quiet(wv) == 1);
    CHECK(yse_dsp_waveform_view_get_grid(wv) == 480.0);
    CHECK(yse_dsp_waveform_view_get_grid_spacing(wv) == 20.0); // 480 samples at 24 kHz
    CHECK(yse_dsp_waveform_view_get_ticks(wv) == 4u);
    CHECK(yse_dsp_waveform_view_get_offset(wv) == 5.0);
    CHECK(yse_dsp_waveform_view_get_tempo(wv) == 90.0);
    CHECK(yse_dsp_waveform_view_get_beats(wv) == 3u);
    CHECK(yse_dsp_waveform_view_get_vertical_zoom(wv) == YSE_DSP_WAVEFORM_MIN_VERTICAL_ZOOM);
    CHECK(yse_dsp_waveform_view_get_vertical_offset(wv) == 0.25f);
    CHECK(yse_dsp_waveform_view_get_clip_draw(wv) == 1);
    CHECK(yse_dsp_waveform_view_get_zoom_down(wv) == 1);
    CHECK(yse_dsp_waveform_view_get_channel(wv) == 2u);
    CHECK(yse_dsp_waveform_view_get_line(wv) == 100.0); // half of 200 ms
    YseDspWaveformEvent ev{};
    CHECK(yse_dsp_waveform_view_set_display_length(wv, 50.0, &ev) == 1);
    CHECK(ev.link == 1); // the length changed
    CHECK(yse_dsp_waveform_view_get_whole_buffer(wv) == 0);
    CHECK(yse_dsp_waveform_view_set_display_start(wv, 10.0, nullptr) == 1); // event optional
    CHECK(yse_dsp_waveform_view_get_display_start(wv) == 10.0);
    CHECK(yse_dsp_waveform_view_get_display_length(wv) == 50.0);
    CHECK(yse_dsp_waveform_view_set_selection_start(wv, 30.0, &ev) == 1);
    CHECK(yse_dsp_waveform_view_set_selection_end(wv, 60.0, &ev) == 1);
    CHECK(yse_dsp_waveform_view_get_selection_start(wv) == 30.0);
    CHECK(yse_dsp_waveform_view_get_selection_end(wv) == 60.0);
    CHECK(yse_dsp_waveform_view_mouse(wv, 0.5f, 0.f, static_cast<YseDspWaveformMouse>(3), nullptr,
                                      &ev) == 0); // not a mouse state
    yse_dsp_processor_destroy(wv);
  }

  TEST_CASE("c api sampling: every process entry point matches the engine class") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::vector<float> in = Signal(LENGTH);
    std::vector<float> out(LENGTH), ref(LENGTH);

    SUBCASE("sampleIndexReader") {
      Buf buf(2, 300);
      const std::vector<float> idx = Ramp(LENGTH, -20.f, 330.f);
      YseDspProcessor* p = yse_dsp_sample_index_reader_create();
      REQUIRE(yse_dsp_sample_index_reader_set_buffer(p, buf.h) == YSE_OK);
      yse_dsp_sample_index_reader_set_channel(p, 1);
      DSP::sampleIndexReader e;
      e.channel(1);
      DSP::sampleBufferReader r(buf.engine);
      DSP::buffer s;
      CHECK(yse_dsp_sample_index_reader_process(p, idx.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        Put(e(v, Stage(s, idx, o, n)), ref, o, n);
      });
      REQUIRE(Moves(ref));
      CheckSame(out, ref);
      CHECK(yse_dsp_sample_index_reader_process_index(p, 17.9f, out.data(), LENGTH) == LENGTH);
      const float at17 = buf.channel(1)[17];
      CHECK(std::all_of(out.begin(), out.end(), [&](float v) { return Same(v, at17); }));
      const DSP::sampleView v = r.pin();
      CHECK(Same(yse_dsp_sample_index_reader_read(p, 250.5f), e.read(v, 250.5f)));
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("sampleIndexWriter and sampleAccess write what the engine writes") {
      Buf a(2, 400), b(2, 400);
      const std::vector<float> idx = Ramp(LENGTH, -10.f, 420.f);
      YseDspProcessor* p = yse_dsp_sample_index_writer_create();
      REQUIRE(yse_dsp_sample_index_writer_set_buffer(p, a.h) == YSE_OK);
      yse_dsp_sample_index_writer_set_channel(p, 1);
      DSP::sampleIndexWriter e;
      e.channel(1);
      DSP::sampleBufferWriter w(b.engine);
      DSP::buffer s0, s1;
      unsigned mine = yse_dsp_sample_index_writer_process(p, in.data(), idx.data(), LENGTH);
      unsigned theirs = 0;
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::sampleWriteView v = w.pin();
        theirs += e(v, Stage(s0, in, o, n), Stage(s1, idx, o, n));
      });
      CHECK(mine == theirs);
      CHECK(mine > 0u);
      mine = yse_dsp_sample_index_writer_process_value(p, 0.75f, idx.data(), 300);
      theirs = 0;
      Blocks(300, [&](unsigned o, unsigned n) {
        DSP::sampleWriteView v = w.pin();
        theirs += e(v, 0.75f, Stage(s1, idx, o, n));
      });
      CHECK(mine == theirs);
      // Values at one index: each block writes its last value.
      mine = yse_dsp_sample_index_writer_process_index(p, in.data(), 5.f, LENGTH);
      theirs = 0;
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::sampleWriteView v = w.pin();
        theirs += e(v, Stage(s0, in, o, n), 5.f);
      });
      CHECK(mine == theirs);
      CHECK(yse_dsp_sample_index_writer_write(p, -3.f, 399.f) == 1u);
      CHECK(yse_dsp_sample_index_writer_write(p, -3.f, 400.f) == 0u);
      {
        DSP::sampleWriteView v = w.pin();
        e(v, -3.f, 399.f);
      }
      CheckSame(a.channel(1), b.channel(1));
      CheckSame(a.channel(0), b.channel(0)); // channel 0 untouched in both
      CHECK(a.channel(1)[5] == in[LENGTH - 1]);

      // sampleAccess: one read and one clipped write through a writer.
      YseDspProcessor* acc = yse_dsp_sample_access_create();
      YseDspProcessor* aw = yse_dsp_sample_writer_create(a.h);
      yse_dsp_sample_access_set_channel(acc, 0);
      float got = 0.f;
      CHECK(yse_dsp_sample_access_read(acc, aw, 12, &got) == 1);
      CHECK(Same(got, a.channel(0)[12]));
      CHECK(yse_dsp_sample_access_read(acc, aw, 400, &got) == 0);
      CHECK(yse_dsp_sample_access_read(acc, aw, -1, &got) == 0);
      CHECK(yse_dsp_sample_access_write(acc, aw, 12, 5.f) == 1);
      CHECK(a.channel(0)[12] == 1.f); // clipped
      yse_dsp_sample_access_set_clip(acc, 0);
      CHECK(yse_dsp_sample_access_write(acc, aw, 13, 5.f) == 1);
      CHECK(a.channel(0)[13] == 5.f);
      CHECK(yse_dsp_sample_access_write(acc, aw, 4000, 5.f) == 0);
      DSP::sampleAccess ea;
      DSP::sampleWriteView bv = w.pin();
      CHECK(ea.write(bv, 12, 5.f));
      float egot = 0.f;
      CHECK(ea.read(bv, 12, egot));
      CHECK(egot == 1.f);
      yse_dsp_processor_destroy(aw);
      yse_dsp_processor_destroy(acc);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("tableLookup in every mode") {
      Buf buf(2, 200, 0.f, 2.f);
      const std::vector<float> idx = Ramp(LENGTH, -0.5f, 1.5f);
      // A trigger every 7 samples.
      std::vector<float> trig(LENGTH);
      for (unsigned i = 0; i < LENGTH; ++i)
        trig[i] = (i % 7) == 0 ? 1.f : 0.f;
      struct Setup {
        YseDspTableMode mode;
        DSP::tableLookup::inputMode emode;
        const std::vector<float>* input;
      };
      for (const Setup& set :
           {Setup{YSE_DSP_TABLE_LOOKUP, DSP::tableLookup::inputMode::LOOKUP, &idx},
            Setup{YSE_DSP_TABLE_INCREMENT, DSP::tableLookup::inputMode::INCREMENT, &trig},
            Setup{YSE_DSP_TABLE_RANDOM, DSP::tableLookup::inputMode::RANDOM, &trig}}) {
        INFO("mode " << static_cast<int>(set.mode));
        YseDspProcessor* p = yse_dsp_table_lookup_create();
        REQUIRE(yse_dsp_table_lookup_set_buffer(p, buf.h) == YSE_OK);
        yse_dsp_table_lookup_set_channel(p, 1);
        yse_dsp_table_lookup_set_interp(p, YSE_DSP_TABLE_INTERP_LINEAR);
        yse_dsp_table_lookup_set_extend(p, YSE_DSP_TABLE_WRAP);
        yse_dsp_table_lookup_set_mode(p, set.mode);
        yse_dsp_table_lookup_set_input_map(p, 0.f, 1.f);
        yse_dsp_table_lookup_set_output_scale(p, -1.f, 3.f);
        yse_dsp_table_lookup_set_signed_range(p, 1);
        yse_dsp_table_lookup_set_range(p, 4);
        yse_dsp_table_lookup_seed(p, 99u);
        DSP::tableLookup e;
        e.channel(1).interp(DSP::tableLookup::interpolation::LINEAR);
        e.extend(DSP::tableLookup::outOfRange::WRAP).mode(set.emode).inputMap(0.f, 1.f);
        e.outputScale(-1.f, 3.f).signedRange(true).range(4).seed(99u);
        DSP::sampleBufferReader r(buf.engine);
        DSP::buffer s;
        CHECK(yse_dsp_table_lookup_process(p, set.input->data(), out.data(), LENGTH) == LENGTH);
        Blocks(LENGTH, [&](unsigned o, unsigned n) {
          const DSP::sampleView v = r.pin();
          Put(e(v, Stage(s, *set.input, o, n)), ref, o, n);
        });
        REQUIRE(Moves(ref));
        CheckSame(out, ref);
        // The position calls, then a block read at the position.
        const DSP::sampleView v = r.pin();
        yse_dsp_table_lookup_set_value(p, 0.3f);
        e.set(v, 0.3f);
        yse_dsp_table_lookup_next(p);
        e.next(v);
        yse_dsp_table_lookup_go_to(p, 40.f);
        e.goTo(40.f);
        yse_dsp_table_lookup_prev(p);
        e.prev(v);
        CHECK(yse_dsp_table_lookup_get_position(p) == e.position(v));
        yse_dsp_table_lookup_draw(p);
        e.draw(v);
        CHECK(yse_dsp_table_lookup_get_position(p) == e.position(v));
        CHECK(yse_dsp_table_lookup_process_position(p, out.data(), LENGTH) == LENGTH);
        Blocks(LENGTH, [&](unsigned o, unsigned n) {
          const DSP::sampleView bv = r.pin();
          Put(e(bv, n), ref, o, n);
        });
        CheckSame(out, ref);
        CHECK(Same(yse_dsp_table_lookup_read(p, 77.25), e.read(v, 77.25)));
        yse_dsp_processor_destroy(p);
      }
    }

    SUBCASE("transferLookup") {
      Buf buf(1, 700);
      const std::vector<float> x = Ramp(LENGTH, -1.2f, 1.2f);
      YseDspProcessor* p = yse_dsp_transfer_lookup_create();
      REQUIRE(yse_dsp_transfer_lookup_set_buffer(p, buf.h) == YSE_OK);
      yse_dsp_transfer_lookup_set_offset(p, 40);
      yse_dsp_transfer_lookup_set_size(p, 600);
      DSP::transferLookup e;
      e.offset(40).size(600);
      DSP::sampleBufferReader r(buf.engine);
      DSP::buffer s;
      CHECK(yse_dsp_transfer_lookup_process(p, x.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        Put(e(v, Stage(s, x, o, n)), ref, o, n);
      });
      REQUIRE(Moves(ref));
      CheckSame(out, ref);
      CHECK(yse_dsp_transfer_lookup_process_value(p, 0.3f, out.data(), 50) == 50u);
      const DSP::sampleView v = r.pin();
      CHECK(Same(out[49], e.read(v, 0.3f)));
      CHECK(Same(yse_dsp_transfer_lookup_read(p, -0.7f), e.read(v, -0.7f)));
      CHECK(yse_dsp_transfer_lookup_read(p, 1.5f) == 0.f);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("waveReader, planar, one row and several") {
      Buf buf(2, 960); // 20 ms
      const std::vector<float> phase = Phasor(LENGTH, 97.f);
      const std::vector<float> rows = Ramp(LENGTH, 0.f, 1.f);
      std::vector<float> o2(LENGTH, 9.f), o3(LENGTH, 9.f), r1(LENGTH), r2(LENGTH);
      YseDspProcessor* p = yse_dsp_wave_reader_create(2);
      REQUIRE(yse_dsp_wave_reader_set_buffer(p, buf.h) == YSE_OK);
      yse_dsp_wave_reader_set_start(p, 1.f);
      yse_dsp_wave_reader_set_end(p, 18.f);
      yse_dsp_wave_reader_set_interp(p, YSE_DSP_WAVE_INTERP_CUBIC);
      DSP::waveReader e(2);
      e.start(1.f).end(18.f).interp(DSP::waveReader::interpolation::CUBIC);
      DSP::sampleBufferReader r(buf.engine);
      DSP::buffer s0, s1;
      // Three outputs for a two-channel reader: the third is silence.
      float* outs[3] = {out.data(), o2.data(), o3.data()};
      CHECK(yse_dsp_wave_reader_process(p, phase.data(), outs, 3, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        e(v, Stage(s0, phase, o, n));
        Put(e.out(0), r1, o, n);
        Put(e.out(1), r2, o, n);
      });
      REQUIRE(Moves(r2));
      CheckSame(out, r1);
      CheckSame(o2, r2);
      CHECK(std::all_of(o3.begin(), o3.end(), [](float v) { return v == 0.f; }));

      yse_dsp_wave_reader_set_rows(p, 4);
      e.rows(4);
      float* two[2] = {nullptr, o2.data()}; // a NULL entry is skipped
      std::fill(out.begin(), out.end(), 9.f);
      CHECK(yse_dsp_wave_reader_process_rows(p, phase.data(), rows.data(), two, 2, LENGTH) ==
            LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        e(v, Stage(s0, phase, o, n), Stage(s1, rows, o, n));
        Put(e.out(1), r2, o, n);
      });
      CheckSame(o2, r2);
      CHECK(out[0] == 9.f);
      const DSP::sampleView v = r.pin();
      CHECK(Same(yse_dsp_wave_reader_read(p, 1, 0.3f, 0.6f), e.read(v, 1, 0.3f, 0.6f)));

      // set_channels keeps the settings.
      CHECK(yse_dsp_wave_reader_set_channels(p, 1) == YSE_OK);
      CHECK(yse_dsp_wave_reader_get_rows(p) == 4u);
      CHECK(yse_dsp_wave_reader_get_start(p) == 1.f);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("firFilter") {
      Buf buf(2, 200);
      YseDspProcessor* p = yse_dsp_fir_filter_create();
      REQUIRE(yse_dsp_fir_filter_set_buffer(p, buf.h) == YSE_OK);
      yse_dsp_fir_filter_set_channel(p, 1);
      yse_dsp_fir_filter_set_offset(p, 50);
      yse_dsp_fir_filter_set_size(p, 300); // cut to 150 at the end of the buffer
      DSP::firFilter e;
      e.channel(1).offset(50).size(300);
      DSP::sampleBufferReader r(buf.engine);
      DSP::buffer s;
      CHECK(yse_dsp_fir_filter_process(p, in.data(), out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        Put(e(v, Stage(s, in, o, n)), ref, o, n);
      });
      REQUIRE(Moves(ref));
      CheckSame(out, ref);
      CHECK(yse_dsp_fir_filter_get_taps(p) == 150u);
      CHECK(yse_dsp_fir_filter_process_value(p, 0.5f, out.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        Put(e(v, 0.5f, n), ref, o, n);
      });
      CheckSame(out, ref);
      yse_dsp_fir_filter_clear(p);
      e.clear();
      CHECK(yse_dsp_fir_filter_process(p, in.data(), out.data(), 64) == 64u);
      Blocks(64, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        Put(e(v, Stage(s, in, o, n)), ref, o, n);
      });
      CheckSame(std::vector<float>(out.begin(), out.begin() + 64),
                std::vector<float>(ref.begin(), ref.begin() + 64));
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("stutter, phases per output, copy_to") {
      std::vector<float> trig(LENGTH, 0.f);
      for (unsigned i = 100; i < LENGTH; i += 211)
        trig[i] = 1.f;
      const std::vector<float> ph0 = Phasor(LENGTH, 61.f);
      const std::vector<float> ph1 = Ramp(LENGTH, 0.9f, -0.3f);
      std::vector<float> o2(LENGTH), o3(LENGTH, 9.f), r1(LENGTH), r2(LENGTH);
      YseDspProcessor* p = yse_dsp_stutter_create(4096, 2);
      yse_dsp_stutter_set_size(p, 300);
      yse_dsp_stutter_set_copy_rate(p, 40);
      yse_dsp_stutter_set_amp_variation(p, 0.5f);
      yse_dsp_stutter_seed(p, 1234u);
      DSP::stutter e(4096, 2);
      e.size(300).copyRate(40).ampVariation(0.5f).seed(1234u);
      const float* phases[2] = {ph0.data(), ph1.data()};
      float* outs[3] = {out.data(), o2.data(), o3.data()};
      CHECK(yse_dsp_stutter_process(p, in.data(), trig.data(), phases, 2, outs, 3, LENGTH) ==
            LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::stutter::signal ps[DSP::stutter::MAX_OUTPUTS];
        ps[0].samples = ph0.data() + o;
        ps[1].samples = ph1.data() + o;
        DSP::stutter::signal sigIn;
        sigIn.samples = in.data() + o;
        DSP::stutter::signal sigTrig;
        sigTrig.samples = trig.data() + o;
        e(n, sigIn, sigTrig, ps);
        Put(e.out(0), r1, o, n);
        Put(e.out(1), r2, o, n);
      });
      REQUIRE(Moves(r2));
      CheckSame(out, r1);
      CheckSame(o2, r2);
      CHECK(std::all_of(o3.begin(), o3.end(), [](float v) { return v == 0.f; }));
      CHECK(yse_dsp_stutter_get_length(p) == e.length());
      CHECK(yse_dsp_stutter_get_gain(p) == e.gain());
      CHECK(yse_dsp_stutter_get_copying(p) == (e.copying() ? 1 : 0));

      // One phase for both, a trigger() and no trigger signal.
      yse_dsp_stutter_trigger(p);
      e.trigger();
      CHECK(yse_dsp_stutter_process_phase(p, in.data(), nullptr, ph1.data(), outs, 2, LENGTH) ==
            LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::stutter::signal ps[DSP::stutter::MAX_OUTPUTS];
        ps[0].samples = ph1.data() + o;
        ps[1].samples = ph1.data() + o;
        DSP::stutter::signal sigIn;
        sigIn.samples = in.data() + o;
        e(n, sigIn, DSP::stutter::signal(0.f), ps);
        Put(e.out(1), r2, o, n);
      });
      CheckSame(o2, r2);

      std::vector<float> frag(400, 9.f);
      CHECK(yse_dsp_stutter_get_fragment(p, frag.data(), 400) == 300u);
      for (unsigned i = 0; i < 300; ++i)
        CHECK(Same(frag[i], e.fragment(i)));
      CHECK(frag[300] == 9.f);
      CHECK(yse_dsp_stutter_get_fragment(p, nullptr, 0) == 300u);

      Buf dst(1, 1000), edst(1, 1000);
      YseDspProcessor* w = yse_dsp_sample_writer_create(dst.h);
      CHECK(yse_dsp_stutter_copy_to(p, w, 0, 800) == 200u); // fewer at the end
      DSP::sampleBufferWriter ew(edst.engine);
      DSP::sampleWriteView ev = ew.pin();
      CHECK(e.copyTo(ev, 0, 800) == 200u);
      CheckSame(dst.channel(0), edst.channel(0));
      yse_dsp_stutter_clear(p);
      CHECK(yse_dsp_stutter_get_length(p) == 0u);
      CHECK(yse_dsp_stutter_copy_to(p, w, 0, 0) == 0u);
      yse_dsp_processor_destroy(w);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("bufferRecorder, planar, with a loop") {
      Buf a(2, 500), b(2, 500);
      const std::vector<float> two = Signal(LENGTH, 0.5f, 0.f, 4242u);
      std::vector<float> sync(LENGTH), esync(LENGTH);
      YseDspProcessor* p = yse_dsp_buffer_recorder_create();
      REQUIRE(yse_dsp_buffer_recorder_set_buffer(p, a.h) == YSE_OK);
      yse_dsp_buffer_recorder_set_loop(p, 1);
      yse_dsp_buffer_recorder_set_loop_points(p, 1.f, 9.f);
      yse_dsp_buffer_recorder_record(p, 1);
      DSP::bufferRecorder e;
      e.loop(true).loopPoints(1.f, 9.f).record(true);
      DSP::sampleBufferWriter w(b.engine);
      const float* ins[2] = {in.data(), two.data()};
      CHECK(yse_dsp_buffer_recorder_process_channels(p, ins, 2, sync.data(), LENGTH) == LENGTH);
      DSP::buffer s0, s1;
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        DSP::sampleWriteView v = w.pin();
        DSP::buffer* bufs[2] = {&Stage(s0, in, o, n), &Stage(s1, two, o, n)};
        Put(e(v, bufs, 2), esync, o, n);
      });
      REQUIRE(Moves(esync));
      CheckSame(sync, esync);
      CheckSame(a.channel(0), b.channel(0));
      CheckSame(a.channel(1), b.channel(1));
      CHECK(yse_dsp_buffer_recorder_get_position(p) == e.position());
      unsigned start = 0, end = 0;
      CHECK(yse_dsp_buffer_recorder_get_region(p, &start, &end) == 1);
      CHECK(start == 48u);
      CHECK(end == 432u);

      // One input, no sync array, a NULL entry recording silence.
      yse_dsp_buffer_recorder_set_loop(p, 0);
      yse_dsp_buffer_recorder_record(p, 1);
      e.loop(false).record(true);
      CHECK(yse_dsp_buffer_recorder_process(p, two.data(), nullptr, 200) == 200u);
      Blocks(200, [&](unsigned o, unsigned n) {
        DSP::sampleWriteView v = w.pin();
        e(v, Stage(s0, two, o, n));
      });
      const float* holes[2] = {nullptr, in.data()};
      CHECK(yse_dsp_buffer_recorder_process_channels(p, holes, 2, sync.data(), 150) == 150u);
      Blocks(150, [&](unsigned o, unsigned n) {
        DSP::sampleWriteView v = w.pin();
        s0.resize(n);
        std::fill(s0.getPtr(), s0.getPtr() + n, 0.f);
        DSP::buffer* bufs[2] = {&s0, &Stage(s1, in, o, n)};
        e(v, bufs, 2);
      });
      CheckSame(a.channel(0), b.channel(0));
      CheckSame(a.channel(1), b.channel(1));
      CHECK(yse_dsp_buffer_recorder_get_recording(p) == (e.recording() ? 1 : 0));
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("bufferPlayer, planar, loop crossfade and positions") {
      Buf buf(3, 4800); // 100 ms, three channels into two outputs
      std::vector<float> o2(LENGTH), r1(LENGTH), r2(LENGTH);
      YseDspProcessor* p = yse_dsp_buffer_player_create(2);
      REQUIRE(yse_dsp_buffer_player_set_buffer(p, buf.h) == YSE_OK);
      yse_dsp_buffer_player_set_loop(p, 1);
      yse_dsp_buffer_player_set_loop_interp(p, 1);
      yse_dsp_buffer_player_set_interp_time(p, 3.f);
      yse_dsp_buffer_player_start(p, 2.f, 9.f, 4.f);
      DSP::bufferPlayer e(2);
      e.loop(true).loopInterp(true).interpTime(3.f).start(2.f, 9.f, 4.f);
      DSP::sampleBufferReader r(buf.engine);
      float* outs[2] = {out.data(), o2.data()};
      CHECK(yse_dsp_buffer_player_process(p, outs, 2, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        e(v, n);
        Put(e.out(0), r1, o, n);
        Put(e.out(1), r2, o, n);
      });
      REQUIRE(Moves(r2));
      CheckSame(out, r1);
      CheckSame(o2, r2);
      CHECK(yse_dsp_buffer_player_get_position(p) == e.position());
      CHECK(yse_dsp_buffer_player_get_done(p) == 0);

      const std::vector<float> pos = Ramp(LENGTH, 80.f, 3.f);
      DSP::buffer s;
      CHECK(yse_dsp_buffer_player_process_positions(p, pos.data(), outs, 2, LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        const DSP::sampleView v = r.pin();
        e(v, Stage(s, pos, o, n));
        Put(e.out(1), r2, o, n);
      });
      CheckSame(o2, r2);

      // Done over the whole call: the end is reached in the second block of
      // five, and the call still reports it.
      yse_dsp_buffer_player_set_loop(p, 0);
      yse_dsp_buffer_player_start(p, 0.f, 4.f, 0.f); // 192 samples
      CHECK(yse_dsp_buffer_player_get_done(p) == 0);
      CHECK(yse_dsp_buffer_player_process(p, outs, 2, LENGTH) == LENGTH);
      CHECK(yse_dsp_buffer_player_get_done(p) == 1);
      CHECK(yse_dsp_buffer_player_get_playing(p) == 0);
      CHECK(yse_dsp_buffer_player_process(p, outs, 2, LENGTH) == LENGTH);
      CHECK(yse_dsp_buffer_player_get_done(p) == 0); // the next call did not
      yse_dsp_buffer_player_start(p, 0.f, 4.f, 0.f);
      CHECK(yse_dsp_buffer_player_process(p, outs, 2, LENGTH) == LENGTH);
      yse_dsp_buffer_player_stop(p);
      CHECK(yse_dsp_buffer_player_get_done(p) == 0); // stop is not an end
      // set_channels keeps the playback state.
      CHECK(yse_dsp_buffer_player_set_channels(p, 3) == YSE_OK);
      CHECK(yse_dsp_buffer_player_get_channels(p) == 3u);
      CHECK(yse_dsp_buffer_player_get_position(p) == doctest::Approx(4.0));
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("groovePlayer, every drive, with sync") {
      Buf buf(2, 4800);
      std::vector<float> o2(LENGTH), sync(LENGTH), r1(LENGTH), r2(LENGTH), rs(LENGTH);
      const std::vector<float> speed = Ramp(LENGTH, 1.5f, -2.f);
      const std::vector<float> phases = Phasor(LENGTH, 300.f);
      float* outs[2] = {out.data(), o2.data()};
      using Drive = std::function<unsigned(YseDspProcessor*)>;
      using Ref = std::function<void(DSP::groovePlayer&, const DSP::sampleView&, DSP::buffer&,
                                     unsigned, unsigned)>;
      struct Case {
        const char* name;
        Drive c;
        Ref engine;
      };
      const std::vector<Case> cases = {
          {"speed signal",
           [&](YseDspProcessor* p) {
             return yse_dsp_groove_player_process(p, speed.data(), outs, 2, sync.data(), LENGTH);
           },
           [&](DSP::groovePlayer& e, const DSP::sampleView& v, DSP::buffer& s, unsigned o,
               unsigned n) { e(v, Stage(s, speed, o, n)); }},
          {"constant speed",
           [&](YseDspProcessor* p) {
             return yse_dsp_groove_player_process_speed(p, 2.5f, outs, 2, sync.data(), LENGTH);
           },
           [&](DSP::groovePlayer& e, const DSP::sampleView& v, DSP::buffer&, unsigned, unsigned n) {
             e(v, 2.5f, n);
           }},
          {"phase signal",
           [&](YseDspProcessor* p) {
             return yse_dsp_groove_player_process_phase(p, phases.data(), outs, 2, sync.data(),
                                                        LENGTH);
           },
           [&](DSP::groovePlayer& e, const DSP::sampleView& v, DSP::buffer& s, unsigned o,
               unsigned n) { e.phase(v, Stage(s, phases, o, n)); }},
          {"constant phase",
           [&](YseDspProcessor* p) {
             return yse_dsp_groove_player_process_phase_value(p, 0.4f, outs, 2, sync.data(),
                                                              LENGTH);
           },
           [&](DSP::groovePlayer& e, const DSP::sampleView& v, DSP::buffer&, unsigned, unsigned n) {
             e.phase(v, 0.4f, n);
           }},
      };
      for (const Case& c : cases) {
        INFO("drive: " << std::string(c.name));
        YseDspProcessor* p = yse_dsp_groove_player_create(2);
        REQUIRE(yse_dsp_groove_player_set_buffer(p, buf.h) == YSE_OK);
        yse_dsp_groove_player_set_loop(p, YSE_DSP_GROOVE_LOOP_ON);
        yse_dsp_groove_player_set_loop_points(p, 10.f, 30.f);
        yse_dsp_groove_player_set_loop_interp(p, 1);
        yse_dsp_groove_player_set_interp_time(p, 2.f);
        yse_dsp_groove_player_set_position(p, 15.f);
        DSP::groovePlayer e(2);
        e.loop(DSP::GROOVE_LOOP::ON).loopPoints(10.f, 30.f).loopInterp(true).interpTime(2.f);
        e.position(15.f);
        DSP::sampleBufferReader r(buf.engine);
        DSP::buffer s;
        CHECK(c.c(p) == LENGTH);
        Blocks(LENGTH, [&](unsigned o, unsigned n) {
          const DSP::sampleView v = r.pin();
          c.engine(e, v, s, o, n);
          Put(e.out(0), r1, o, n);
          Put(e.out(1), r2, o, n);
          Put(e.sync(), rs, o, n);
        });
        REQUIRE((Moves(r1) || r1[0] != 0.f)); // a constant phase holds one sample
        CheckSame(out, r1);
        CheckSame(o2, r2);
        CheckSame(sync, rs);
        CHECK(yse_dsp_groove_player_get_position(p) == e.position());
        yse_dsp_processor_destroy(p);
      }
      // The sync array is optional.
      YseDspProcessor* p = yse_dsp_groove_player_create(2);
      REQUIRE(yse_dsp_groove_player_set_buffer(p, buf.h) == YSE_OK);
      CHECK(yse_dsp_groove_player_process_speed(p, 1.f, outs, 2, nullptr, LENGTH) == LENGTH);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("timeStretch render and process, with progress") {
      const unsigned frames = 4800;
      const std::vector<float> src = Signal(frames, 0.5f);
      YseDspProcessor* p = yse_dsp_time_stretch_create();
      yse_dsp_time_stretch_set_stretch(p, 1.5f);
      yse_dsp_time_stretch_set_cents(p, -200.f);
      yse_dsp_time_stretch_set_quality(p, YSE_DSP_STRETCH_BASIC);
      DSP::timeStretch e;
      e.stretch(1.5f).cents(-200.f).quality(DSP::timeStretch::BASIC);
      std::vector<float> expect;
      REQUIRE(e.render(src.data(), frames, 48000.f, expect));
      const unsigned n = yse_dsp_time_stretch_output_frames(p, frames);
      REQUIRE(n == expect.size());
      std::vector<float> got(n + 10, 9.f);
      Stop prog;
      CHECK(yse_dsp_time_stretch_render(p, src.data(), frames, 48000.f, got.data(), n + 10,
                                        &Progress, &prog) == n);
      CHECK(prog.calls > 0);
      CheckSame(std::vector<float>(got.begin(), got.begin() + n), expect);
      CHECK(got[n] == 9.f);
      // A short array gets what fits, and the full length back.
      std::vector<float> few(10);
      CHECK(yse_dsp_time_stretch_render(p, src.data(), frames, 48000.f, few.data(), 10, nullptr,
                                        nullptr) == n);
      CHECK(Same(few[9], expect[9]));
      // A callback that stops makes render fail.
      Stop halt;
      halt.stopAt = 1;
      CHECK(yse_dsp_time_stretch_render(p, src.data(), frames, 48000.f, got.data(), n, &Progress,
                                        &halt) == 0u);

      // process: one buffer into another, then in place.
      Buf a(2, frames), b(1, 10);
      Buf ea(2, frames), eb(1, 10); // the same contents: the seeds match
      CHECK(yse_dsp_time_stretch_process(p, a.h, b.h, nullptr, nullptr) == YSE_OK);
      REQUIRE(e.process(*ea.engine, *eb.engine));
      CHECK(yse_dsp_sample_buffer_get_channels(b.h) == 2u);
      CheckSame(b.channel(1), eb.channel(1));
      const unsigned long long before = yse_dsp_sample_buffer_get_version(a.h);
      Stop stopper;
      stopper.stopAt = 1;
      CHECK(yse_dsp_time_stretch_process(p, a.h, a.h, &Progress, &stopper) == YSE_ERR_GENERIC);
      CHECK(yse_dsp_sample_buffer_get_version(a.h) == before); // unchanged
      Stop full;
      CHECK(yse_dsp_time_stretch_process(p, a.h, a.h, &Progress, &full) == YSE_OK);
      CHECK(full.last == 1.f);
      CHECK(yse_dsp_sample_buffer_get_frames(a.h) == n);
      YseDspSampleBuffer* empty = yse_dsp_sample_buffer_create(1, 0, 0.f);
      CHECK(yse_dsp_time_stretch_process(p, empty, b.h, nullptr, nullptr) == YSE_ERR_GENERIC);
      yse_dsp_sample_buffer_destroy(empty);
      yse_dsp_processor_destroy(p);
    }

    SUBCASE("waveformView events, drawing and snapping") {
      Buf buf(1, 1000, 1000.f);
      Buf ebuf(1, 1000, 1000.f);
      YseDspProcessor* p = yse_dsp_waveform_view_create();
      YseDspProcessor* w = yse_dsp_sample_writer_create(buf.h);
      DSP::waveformView e;
      DSP::sampleBufferWriter ew(ebuf.engine);
      auto same = [&](const YseDspWaveformEvent& c, const DSP::waveformView::event& x) {
        CHECK(c.display == (x.display ? 1 : 0));
        CHECK(c.selection == (x.selection ? 1 : 0));
        CHECK(c.link == (x.link ? 1 : 0));
        CHECK(c.mouse == (x.mouse ? 1 : 0));
        CHECK(c.edited == (x.edited ? 1 : 0));
        CHECK(c.tempo == (x.tempo ? 1 : 0));
        CHECK(Same(c.x, x.x));
        CHECK(Same(c.y, x.y));
        CHECK(static_cast<int>(c.state) == static_cast<int>(x.state));
      };
      YseDspWaveformEvent ev{};
      // A selection gesture with samples, then without.
      struct Move {
        float x, y;
        YseDspWaveformMouse c;
        DSP::waveformView::MOUSE m;
      };
      const Move select[] = {{0.2f, 0.f, YSE_DSP_WAVEFORM_DOWN, DSP::waveformView::DOWN},
                             {0.35f, 0.1f, YSE_DSP_WAVEFORM_DRAG, DSP::waveformView::DRAG},
                             {0.5f, 0.2f, YSE_DSP_WAVEFORM_UP, DSP::waveformView::UP}};
      for (const Move& m : select) {
        REQUIRE(yse_dsp_waveform_view_mouse(p, m.x, m.y, m.c, w, &ev) == 1);
        DSP::sampleWriteView v = ew.pin();
        same(ev, e.mouse(m.x, m.y, m.m, &v));
      }
      CHECK(yse_dsp_waveform_view_get_frames(p) == 1000u); // the shape was taken
      CHECK(yse_dsp_waveform_view_get_selection_start(p) == e.selectionStart());
      CHECK(yse_dsp_waveform_view_get_selection_end(p) == e.selectionEnd());
      REQUIRE(yse_dsp_waveform_view_undo(p, &ev) == 1);
      same(ev, e.undo());
      REQUIRE(yse_dsp_waveform_view_link(p, 100.0, 400.0, NaN, 700.0, &ev) == 1);
      same(ev, e.link(100.0, 400.0, NaN, 700.0));
      REQUIRE(yse_dsp_waveform_view_fit_tempo(p, &ev) == 1);
      same(ev, e.fitTempo());
      CHECK(yse_dsp_waveform_view_get_tempo(p) == e.tempo());

      // DRAW writes the same samples into both buffers.
      yse_dsp_waveform_view_set_mode(p, YSE_DSP_WAVEFORM_DRAW);
      e.mode(DSP::waveformView::DRAW);
      const Move draw[] = {{0.1f, 0.5f, YSE_DSP_WAVEFORM_DOWN, DSP::waveformView::DOWN},
                           {0.3f, -0.5f, YSE_DSP_WAVEFORM_DRAG, DSP::waveformView::DRAG},
                           {0.31f, 0.9f, YSE_DSP_WAVEFORM_UP, DSP::waveformView::UP}};
      for (const Move& m : draw) {
        REQUIRE(yse_dsp_waveform_view_mouse(p, m.x, m.y, m.c, w, &ev) == 1);
        DSP::sampleWriteView v = ew.pin();
        same(ev, e.mouse(m.x, m.y, m.m, &v));
      }
      CHECK(ev.edited == 1);
      CheckSame(buf.channel(0), ebuf.channel(0));
      // No samples: nothing written.
      const std::vector<float> before = buf.channel(0);
      REQUIRE(yse_dsp_waveform_view_mouse(p, 0.6f, 0.5f, YSE_DSP_WAVEFORM_DOWN, nullptr, &ev) == 1);
      same(ev, e.mouse(0.6f, 0.5f, DSP::waveformView::DOWN));
      CHECK(ev.edited == 0);
      CheckSame(buf.channel(0), before);

      // Snapping, also to a zero crossing read through the writer.
      yse_dsp_waveform_view_set_snap(p, YSE_DSP_WAVEFORM_SNAP_ZERO);
      e.snap(DSP::waveformView::SNAP_ZERO);
      for (double ms : {12.3, 456.7, 2000.0}) {
        INFO("ms " << ms);
        DSP::sampleWriteView v = ew.pin();
        CHECK(yse_dsp_waveform_view_snapped(p, ms, w) == e.snapped(ms, &v));
        CHECK(yse_dsp_waveform_view_snapped(p, ms, nullptr) == e.snapped(ms));
      }
      CHECK(yse_dsp_waveform_view_amplitude(p, 0.3f) == e.amplitude(0.3f));
      REQUIRE(yse_dsp_waveform_view_reset(p, &ev) == 1);
      same(ev, e.reset());
      yse_dsp_processor_destroy(w);
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api sampling: a processor keeps the buffer it binds, and sees edits next block") {
    TestHelpers::ScopedSampleRate rate(48000);
    std::vector<float> out(LENGTH);
    float* outs[1] = {out.data()};
    YseDspSampleBuffer* h = yse_dsp_sample_buffer_create(1, 4800, 0.f);
    REQUIRE(yse_dsp_sample_buffer_fill(h, 0.5f) == YSE_OK);
    const unsigned long long id = yse_dsp_sample_buffer_get_id(h);
    YseDspProcessor* p = yse_dsp_buffer_player_create(1);
    REQUIRE(yse_dsp_buffer_player_set_buffer(p, h) == YSE_OK);
    yse_dsp_buffer_player_set_loop(p, 1);
    yse_dsp_buffer_player_start(p, 0.f, -1.f, 0.f);
    yse_dsp_sample_buffer_destroy(h); // the player outlives every handle
    CHECK((DSP::sampleBufferRegistry::findById(id) != nullptr));
    CHECK(yse_dsp_buffer_player_process(p, outs, 1, LENGTH) == LENGTH);
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.5f; }));
    // An edit through a handle found again is heard from the next call.
    YseDspSampleBuffer* again = yse_dsp_sample_buffer_find_by_id(id);
    REQUIRE(again != nullptr);
    REQUIRE(yse_dsp_sample_buffer_fill(again, -0.25f) == YSE_OK);
    yse_dsp_sample_buffer_destroy(again);
    CHECK(yse_dsp_buffer_player_process(p, outs, 1, LENGTH) == LENGTH);
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == -0.25f; }));
    // The player's share is the last: destroying it frees the buffer.
    yse_dsp_processor_destroy(p);
    CHECK((DSP::sampleBufferRegistry::findById(id) == nullptr));
  }

  TEST_CASE("c api sampling: set_buffer from a control thread while the audio thread plays") {
    TestHelpers::ScopedSampleRate rate(48000);
    // The audio thread plays two looping players without pause; the control
    // thread rebinds them between two buffers of different constant values,
    // refills one, and waits for audio progress between steps (no deadline:
    // a hang is the ctest timeout's to report). A call takes its binding at
    // its start and pins the buffer once per 128-sample block, so every
    // engine block of the output is one value; a torn binding, a half-made
    // change or a freed storage would show here, and under TSan.
    constexpr unsigned STEPS = 150;
    YseDspSampleBuffer* a = yse_dsp_sample_buffer_create(1, 4800, 0.f);
    YseDspSampleBuffer* b = yse_dsp_sample_buffer_create(2, 2400, 0.f);
    REQUIRE(yse_dsp_sample_buffer_fill(a, 0.5f) == YSE_OK);
    REQUIRE(yse_dsp_sample_buffer_fill(b, -0.5f) == YSE_OK);
    YseDspProcessor* play = yse_dsp_buffer_player_create(1);
    YseDspProcessor* groove = yse_dsp_groove_player_create(1);
    REQUIRE(yse_dsp_buffer_player_set_buffer(play, a) == YSE_OK);
    REQUIRE(yse_dsp_groove_player_set_buffer(groove, a) == YSE_OK);
    yse_dsp_buffer_player_set_loop(play, 1);
    yse_dsp_buffer_player_start(play, 0.f, -1.f, 0.f);
    yse_dsp_groove_player_set_loop(groove, YSE_DSP_GROOVE_LOOP_ON);

    std::atomic<bool> stop{false};
    std::atomic<unsigned> calls{0}, torn{0}, allocs{0};
    std::thread audio([&] {
      std::vector<float> o(300);
      float* outs[1] = {o.data()};
      TestHelpers::ProbeScope probe;
      auto uniform = [&]() {
        for (unsigned b = 0; b < o.size(); b += BLOCK) {
          const unsigned end = std::min<unsigned>(b + BLOCK, static_cast<unsigned>(o.size()));
          for (unsigned i = b; i < end; ++i)
            if (o[i] != o[b]) return false;
        }
        return true;
      };
      while (!stop.load()) {
        yse_dsp_buffer_player_process(play, outs, 1, 300);
        if (!uniform()) torn.fetch_add(1);
        yse_dsp_groove_player_process_speed(groove, 1.f, outs, 1, nullptr, 300);
        if (!uniform()) torn.fetch_add(1);
        calls.fetch_add(1, std::memory_order_relaxed);
      }
      allocs.store(static_cast<unsigned>(TestHelpers::g_alloc_count.load()));
    });
    for (unsigned k = 1; k <= STEPS; ++k) {
      waitForProgress(calls);
      calls.store(0, std::memory_order_relaxed);
      YseDspSampleBuffer* to = (k % 2) != 0 ? b : a;
      CHECK(yse_dsp_buffer_player_set_buffer(play, to) == YSE_OK);
      CHECK(yse_dsp_groove_player_set_buffer(groove, to) == YSE_OK);
      if (k % 10 == 0)
        CHECK(yse_dsp_sample_buffer_fill(a, static_cast<float>(k) / 1000.f) == YSE_OK);
      yse_dsp_sample_buffer_registry_collect();
    }
    waitForProgress(calls);
    stop.store(true);
    audio.join();
    CHECK(torn.load() == 0u);
    CHECK(allocs.load() == 0u); // the audio thread never allocated, rebinds included
    yse_dsp_processor_destroy(play);
    yse_dsp_processor_destroy(groove);
    yse_dsp_sample_buffer_destroy(a);
    yse_dsp_sample_buffer_destroy(b);
  }

  TEST_CASE("c api sampling: every call but a constructor or an allocating setter allocates "
            "nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    Buf buf(2, 4800);
    Buf rec(2, 4800);
    const std::vector<float> in = Signal(LENGTH);
    const std::vector<float> idx = Ramp(LENGTH, 0.f, 4000.f);
    const std::vector<float> phase = Phasor(LENGTH, 77.f);
    std::vector<float> o1(LENGTH), o2(LENGTH), frag(5000);
    float* outs[2] = {o1.data(), o2.data()};
    const float* ins[2] = {in.data(), nullptr};
    const float* phases[2] = {phase.data(), nullptr};

    YseDspProcessor* ac = yse_dsp_sample_access_create();
    YseDspProcessor* iw = yse_dsp_sample_index_writer_create();
    YseDspProcessor* ir = yse_dsp_sample_index_reader_create();
    YseDspProcessor* tl = yse_dsp_table_lookup_create();
    YseDspProcessor* tr = yse_dsp_transfer_lookup_create();
    YseDspProcessor* wr = yse_dsp_wave_reader_create(2);
    YseDspProcessor* fir = yse_dsp_fir_filter_create();
    YseDspProcessor* st = yse_dsp_stutter_create(8192, 2);
    YseDspProcessor* br = yse_dsp_buffer_recorder_create();
    YseDspProcessor* bp = yse_dsp_buffer_player_create(2);
    YseDspProcessor* gp = yse_dsp_groove_player_create(2);
    YseDspProcessor* wv = yse_dsp_waveform_view_create();
    YseDspProcessor* w = yse_dsp_sample_writer_create(rec.h);
    // Bindings waiting to be taken by the first call inside the probe.
    REQUIRE(yse_dsp_sample_index_writer_set_buffer(iw, rec.h) == YSE_OK);
    REQUIRE(yse_dsp_sample_index_reader_set_buffer(ir, buf.h) == YSE_OK);
    REQUIRE(yse_dsp_table_lookup_set_buffer(tl, buf.h) == YSE_OK);
    REQUIRE(yse_dsp_transfer_lookup_set_buffer(tr, buf.h) == YSE_OK);
    REQUIRE(yse_dsp_wave_reader_set_buffer(wr, buf.h) == YSE_OK);
    REQUIRE(yse_dsp_fir_filter_set_buffer(fir, buf.h) == YSE_OK);
    REQUIRE(yse_dsp_buffer_recorder_set_buffer(br, rec.h) == YSE_OK);
    REQUIRE(yse_dsp_buffer_player_set_buffer(bp, buf.h) == YSE_OK);
    REQUIRE(yse_dsp_groove_player_set_buffer(gp, buf.h) == YSE_OK);
    YseDspWaveformEvent ev{};
    float value = 0.f;
    unsigned s = 0, e = 0;
    {
      TestHelpers::ProbeScope probe;
      yse_dsp_sample_access_set_clip(ac, 0);
      (void)yse_dsp_sample_access_read(ac, w, 10, &value);
      (void)yse_dsp_sample_access_write(ac, w, 10, 0.5f);
      (void)yse_dsp_sample_index_writer_process(iw, in.data(), idx.data(), LENGTH);
      (void)yse_dsp_sample_index_writer_process_value(iw, 0.1f, idx.data(), LENGTH);
      (void)yse_dsp_sample_index_writer_process_index(iw, in.data(), 3.f, LENGTH);
      (void)yse_dsp_sample_index_writer_write(iw, 0.2f, 4.f);
      (void)yse_dsp_sample_index_reader_process(ir, idx.data(), o1.data(), LENGTH);
      (void)yse_dsp_sample_index_reader_process_index(ir, 9.f, o1.data(), LENGTH);
      (void)yse_dsp_sample_index_reader_read(ir, 9.f);
      yse_dsp_table_lookup_set_mode(tl, YSE_DSP_TABLE_RANDOM);
      yse_dsp_table_lookup_set_input_map(tl, 0.f, 1.f);
      (void)yse_dsp_table_lookup_process(tl, phase.data(), o1.data(), LENGTH);
      (void)yse_dsp_table_lookup_process_position(tl, o1.data(), LENGTH);
      yse_dsp_table_lookup_set_value(tl, 0.5f);
      yse_dsp_table_lookup_next(tl);
      yse_dsp_table_lookup_prev(tl);
      yse_dsp_table_lookup_draw(tl);
      (void)yse_dsp_table_lookup_get_position(tl);
      (void)yse_dsp_table_lookup_read(tl, 4.5);
      yse_dsp_transfer_lookup_set_size(tr, 1000);
      (void)yse_dsp_transfer_lookup_process(tr, in.data(), o1.data(), LENGTH);
      (void)yse_dsp_transfer_lookup_process_value(tr, 0.3f, o1.data(), LENGTH);
      (void)yse_dsp_transfer_lookup_read(tr, 0.3f);
      yse_dsp_wave_reader_set_rows(wr, 3);
      (void)yse_dsp_wave_reader_process(wr, phase.data(), outs, 2, LENGTH);
      (void)yse_dsp_wave_reader_process_rows(wr, phase.data(), phase.data(), outs, 2, LENGTH);
      (void)yse_dsp_wave_reader_read(wr, 0, 0.5f, 0.5f);
      yse_dsp_fir_filter_set_size(fir, 64);
      (void)yse_dsp_fir_filter_process(fir, in.data(), o1.data(), LENGTH);
      (void)yse_dsp_fir_filter_process_value(fir, 0.5f, o1.data(), LENGTH);
      yse_dsp_fir_filter_clear(fir);
      yse_dsp_stutter_set_size(st, 500);
      yse_dsp_stutter_trigger(st);
      (void)yse_dsp_stutter_process(st, in.data(), in.data(), phases, 2, outs, 2, LENGTH);
      (void)yse_dsp_stutter_process_phase(st, in.data(), nullptr, phase.data(), outs, 2, LENGTH);
      (void)yse_dsp_stutter_get_fragment(st, frag.data(), 5000);
      (void)yse_dsp_stutter_copy_to(st, w, 1, 0);
      yse_dsp_stutter_clear(st);
      yse_dsp_buffer_recorder_set_loop(br, 1);
      yse_dsp_buffer_recorder_record(br, 1);
      (void)yse_dsp_buffer_recorder_process_channels(br, ins, 2, o1.data(), LENGTH);
      (void)yse_dsp_buffer_recorder_process(br, in.data(), nullptr, LENGTH);
      (void)yse_dsp_buffer_recorder_get_region(br, &s, &e);
      yse_dsp_buffer_player_set_loop(bp, 1);
      yse_dsp_buffer_player_set_loop_interp(bp, 1);
      yse_dsp_buffer_player_start(bp, 1.f, 50.f, 0.f);
      (void)yse_dsp_buffer_player_process(bp, outs, 2, LENGTH);
      (void)yse_dsp_buffer_player_process_positions(bp, idx.data(), outs, 2, LENGTH);
      (void)yse_dsp_buffer_player_get_done(bp);
      yse_dsp_groove_player_set_loop(gp, YSE_DSP_GROOVE_LOOP_PENDULUM);
      yse_dsp_groove_player_set_loop_points(gp, 5.f, 50.f);
      (void)yse_dsp_groove_player_process(gp, in.data(), outs, 2, o2.data(), LENGTH);
      (void)yse_dsp_groove_player_process_speed(gp, 1.f, outs, 2, o2.data(), LENGTH);
      (void)yse_dsp_groove_player_process_phase(gp, phase.data(), outs, 2, o2.data(), LENGTH);
      (void)yse_dsp_groove_player_process_phase_value(gp, 0.5f, outs, 2, o2.data(), LENGTH);
      yse_dsp_waveform_view_set_mode(wv, YSE_DSP_WAVEFORM_DRAW);
      (void)yse_dsp_waveform_view_mouse(wv, 0.1f, 0.5f, YSE_DSP_WAVEFORM_DOWN, w, &ev);
      (void)yse_dsp_waveform_view_mouse(wv, 0.4f, -0.5f, YSE_DSP_WAVEFORM_DRAG, w, &ev);
      (void)yse_dsp_waveform_view_mouse(wv, 0.4f, -0.5f, YSE_DSP_WAVEFORM_UP, w, &ev);
      yse_dsp_waveform_view_set_snap(wv, YSE_DSP_WAVEFORM_SNAP_ZERO);
      (void)yse_dsp_waveform_view_snapped(wv, 10.0, w);
      (void)yse_dsp_waveform_view_link(wv, 0.0, 10.0, 1.0, 2.0, &ev);
      (void)yse_dsp_waveform_view_fit_tempo(wv, &ev);
      // Refused calls too.
      (void)yse_dsp_buffer_player_process(gp, outs, 2, LENGTH);
      (void)yse_dsp_stutter_copy_to(st, ir, 0, 0);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    for (YseDspProcessor* p : {ac, iw, ir, tl, tr, wr, fir, st, br, bp, gp, wv, w})
      yse_dsp_processor_destroy(p);
  }

} // TEST_SUITE("dsp")
