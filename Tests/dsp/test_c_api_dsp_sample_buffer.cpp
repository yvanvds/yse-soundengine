// C-API tests for the shared sample buffers of the MSP port (issue #1303):
// yse_c/yse_dsp_sample_buffer.h (YseDspSampleBuffer, YseDspSampleSet, the
// registry, and the sample reader and writer processors).
//
// The buffers themselves are covered by test_sampleBuffer.cpp and
// test_sample_buffer_set.cpp. What these cases pin is the bridge:
//
//   * Ownership — a handle is one share: handles, readers and writers keep a
//     buffer alive, the last share frees it, a name is free again after.
//   * Changes — every change and query lands on the engine buffer the handle
//     holds, and matches the same change made on an engine buffer.
//   * Files and sets — read / replace / write and the set's append, folder
//     read and write round-trip through files.
//   * Readers and writers — the class check, NULL, unbound; reads match the
//     engine view; writes are in place, seen by readers, and leave the
//     version.
//   * Binding — set_buffer takes effect at the next call, also when the two
//     overlap (#1606); a rebind from a control thread while another thread
//     reads never shows a torn read; a reader on one thread while a control
//     thread changes the buffer, and a writer on a third, all run under TSan.
//   * Real-time safety — every reader and writer call but the constructor and
//     set_buffer allocates nothing.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/stepped_atomic.hpp"
#include "support/temp_root.hpp"

#include "yse_c/yse_common.h"
#include "yse_c/yse_dsp_filters.h"
#include "yse_c/yse_dsp_processor.h"
#include "yse_c/yse_dsp_sample_buffer.h"

#include "c_api/yse_dsp_sample_buffer_internal.hpp"
#include "dsp/sampling/sampleBuffer.hpp"
#include "dsp/sampling/sampleBufferSet.hpp"

namespace {
  namespace DSP = YSE::DSP;

  // YseDspSampleBufferInfo shipped in v3.2.0 and the host allocates it: a
  // field appended to it makes yse_dsp_sample_buffer_get_info write past the
  // end of a struct a host built against an older header passes (#1369). The
  // instrument stays its last field; new values get their own getters.
  constexpr std::size_t RoundUp(std::size_t n, std::size_t to) {
    return (n + to - 1) / to * to;
  }
  static_assert(sizeof(YseDspSampleBufferInfo) ==
                    RoundUp(offsetof(YseDspSampleBufferInfo, instrument) +
                                sizeof(YseDspSampleInstrument),
                            alignof(YseDspSampleBufferInfo)),
                "YseDspSampleBufferInfo is caller-allocated ABI: do not append fields");

  std::string TempPath(const char* name) {
    const std::filesystem::path path = TestHelpers::tempRoot() / name;
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    return path.string();
  }

  std::shared_ptr<DSP::sampleBuffer> Engine(YseDspSampleBuffer* h) {
    return DSP::sampleBufferRegistry::findById(yse_dsp_sample_buffer_get_id(h));
  }

  std::vector<float> Channel(YseDspSampleBuffer* h, unsigned channel) {
    std::vector<float> out(yse_dsp_sample_buffer_get_frames(h));
    out.resize(yse_dsp_sample_buffer_get_samples(h, channel, 0, out.data(),
                                                 static_cast<unsigned>(out.size())));
    return out;
  }

  std::vector<float> Channel(const DSP::sampleBuffer& b, unsigned channel) {
    std::vector<float> out(b.frames());
    out.resize(b.getSamples(channel, 0, out.data(), b.frames()));
    return out;
  }

  // Planar: channel c, frame n is c * 1000 + n * 0.5 - 7.
  std::vector<float> Planar(unsigned channels, unsigned frames) {
    std::vector<float> v(static_cast<std::size_t>(channels) * frames);
    for (unsigned c = 0; c < channels; ++c)
      for (unsigned n = 0; n < frames; ++n)
        v[static_cast<std::size_t>(c) * frames + n] =
            static_cast<float>(c) * 1000.f + static_cast<float>(n) * 0.5f - 7.f;
    return v;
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

  // Each counter has moved at least once.
  template <typename... Counters> void waitForProgress(const Counters&... counters) {
    while (!((counters.load(std::memory_order_relaxed) > 0) && ...))
      std::this_thread::yield();
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("c api sample buffer: a handle is one share of a reference-counted buffer") {
    TestHelpers::ScopedSampleRate rate(48000);
    int created = -1;
    YseDspSampleBuffer* a = yse_dsp_sample_buffer_acquire("capi_1303_share", &created);
    REQUIRE(a != nullptr);
    CHECK(created == 1);
    YseDspSampleBuffer* b = yse_dsp_sample_buffer_acquire("capi_1303_share", &created);
    CHECK(created == 0);
    CHECK(yse_dsp_sample_buffer_same(a, b) == 1);
    YseDspSampleBuffer* c = yse_dsp_sample_buffer_find("capi_1303_share");
    YseDspSampleBuffer* d = yse_dsp_sample_buffer_share(a);
    YseDspSampleBuffer* e = yse_dsp_sample_buffer_find_by_id(yse_dsp_sample_buffer_get_id(a));
    CHECK(yse_dsp_sample_buffer_same(a, c) == 1);
    CHECK(yse_dsp_sample_buffer_same(a, d) == 1);
    CHECK(yse_dsp_sample_buffer_same(a, e) == 1);
    char name[64];
    CHECK(yse_dsp_sample_buffer_get_name(a, name, sizeof name) == 15u);
    CHECK(std::string(name) == "capi_1303_share");
    CHECK(yse_dsp_sample_buffer_get_name(a, name, 5) == 15u); // cut, terminated
    CHECK(std::string(name) == "capi");

    // A private buffer is a different one, without a name.
    YseDspSampleBuffer* priv = yse_dsp_sample_buffer_create(2, 10, 22050.f);
    CHECK(yse_dsp_sample_buffer_same(a, priv) == 0);
    CHECK(yse_dsp_sample_buffer_get_name(priv, name, sizeof name) == 0u);
    CHECK(yse_dsp_sample_buffer_get_channels(priv) == 2u);
    CHECK(yse_dsp_sample_buffer_get_frames(priv) == 10u);
    CHECK(yse_dsp_sample_buffer_get_sample_rate(priv) == 22050.f);
    CHECK(yse_dsp_sample_buffer_get_id(priv) != yse_dsp_sample_buffer_get_id(a));

    // A writer and a reader each hold a share: every handle can go and the
    // buffer stays, readable by name.
    const float values[3] = {0.25f, 0.5f, 0.75f};
    REQUIRE(yse_dsp_sample_buffer_set_size(a, 3, 1) == YSE_OK);
    YseDspProcessor* writer = yse_dsp_sample_writer_create(a);
    YseDspProcessor* reader = yse_dsp_sample_reader_create(b);
    REQUIRE(writer != nullptr);
    REQUIRE(reader != nullptr);
    for (YseDspSampleBuffer* h : {a, b, c, d, e})
      yse_dsp_sample_buffer_destroy(h);
    YseDspSampleBuffer* again = yse_dsp_sample_buffer_find("capi_1303_share");
    REQUIRE(again != nullptr);
    yse_dsp_sample_buffer_destroy(again);
    CHECK(yse_dsp_sample_writer_write(writer, 0, 0, values, 3) == 3u);
    float got[3] = {};
    CHECK(yse_dsp_sample_reader_read(reader, 0, 0, got, 3) == 3u);
    CHECK(got[2] == 0.75f);
    yse_dsp_processor_destroy(writer);
    YseDspSampleBuffer* held = yse_dsp_sample_buffer_find("capi_1303_share");
    CHECK(held != nullptr); // the reader's share
    yse_dsp_sample_buffer_destroy(held);
    yse_dsp_processor_destroy(reader);
    // The last share is gone, so is the name: acquire makes a new buffer.
    CHECK(yse_dsp_sample_buffer_find("capi_1303_share") == nullptr);
    YseDspSampleBuffer* fresh = yse_dsp_sample_buffer_acquire("capi_1303_share", &created);
    CHECK(created == 1);
    CHECK(yse_dsp_sample_buffer_get_frames(fresh) == 0u);
    yse_dsp_sample_buffer_destroy(fresh);
    yse_dsp_sample_buffer_destroy(priv);

    // The C handles meet the engine registry both ways.
    auto engine = DSP::sampleBufferRegistry::acquire("capi_1303_engine");
    YseDspSampleBuffer* found = yse_dsp_sample_buffer_find("capi_1303_engine");
    REQUIRE(found != nullptr);
    CHECK(yse_dsp_sample_buffer_get_id(found) == engine->id());
    yse_dsp_sample_buffer_destroy(found);

    // Sized delete for the two processor constructors.
    YseDspSampleBuffer* h = yse_dsp_sample_buffer_create(1, 8, 0.f);
    for (int which = 0; which < 2; ++which) {
      TestHelpers::AllocWatch watch;
      YseDspProcessor* p = which == 0 ? yse_dsp_sample_reader_create(nullptr)
                                      : yse_dsp_sample_writer_create(nullptr);
      REQUIRE(p != nullptr);
      const std::size_t allocated = watch.newSize();
      yse_dsp_processor_destroy(p);
      if (allocated == 0) {
        MESSAGE("alloc probe watch inactive (sanitizer owns new/delete): size check skipped");
        continue;
      }
      if (watch.sawSizedDelete()) CHECK(watch.deleteSize() == allocated);
    }
    yse_dsp_sample_buffer_destroy(h);
  }

  TEST_CASE("c api sample buffer: NULL handles and arguments are refused") {
    float v[4] = {};
    char text[8] = "x";
    YseDspSampleBufferInfo info{};
    CHECK(yse_dsp_sample_buffer_acquire(nullptr, nullptr) == nullptr);
    CHECK(std::string(yse_last_error()).find("NULL name") != std::string::npos);
    CHECK(yse_dsp_sample_buffer_find(nullptr) == nullptr);
    CHECK(yse_dsp_sample_buffer_find("capi_1303_nobody") == nullptr);
    CHECK(yse_dsp_sample_buffer_find_by_id(0) == nullptr);
    CHECK(yse_dsp_sample_buffer_share(nullptr) == nullptr);
    yse_dsp_sample_buffer_destroy(nullptr);
    CHECK(yse_dsp_sample_buffer_same(nullptr, nullptr) == 0);
    CHECK(yse_dsp_sample_buffer_get_name(nullptr, text, sizeof text) == 0u);
    CHECK(text[0] == '\0');
    CHECK(yse_dsp_sample_buffer_get_id(nullptr) == 0u);
    CHECK(yse_dsp_sample_buffer_get_channels(nullptr) == 0u);
    CHECK(yse_dsp_sample_buffer_get_frames(nullptr) == 0u);
    CHECK(yse_dsp_sample_buffer_get_sample_rate(nullptr) == 0.f);
    CHECK(yse_dsp_sample_buffer_get_length_ms(nullptr) == 0.f);
    CHECK(yse_dsp_sample_buffer_get_version(nullptr) == 0u);
    CHECK(yse_dsp_sample_buffer_get_writes(nullptr) == 0u);
    CHECK(yse_dsp_sample_buffer_get_info(nullptr, &info) == 0);
    CHECK(yse_dsp_sample_buffer_get_file_path(nullptr, text, sizeof text) == 0u);
    CHECK(yse_dsp_sample_buffer_get_file_name(nullptr, text, sizeof text) == 0u);
    CHECK(yse_dsp_sample_buffer_read(nullptr, "x.wav", 0.f, -1.f, -1) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_replace(nullptr, "x.wav") == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_write(nullptr, "x.wav", YSE_DSP_SAMPLE_FILE_WAV) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_set_size(nullptr, 4, 1) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_set_size_ms(nullptr, 4.f, 1) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_set_sample_rate(nullptr, 4.f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_crop(nullptr, 0, 1) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_crop_ms(nullptr, 0.f, 1.f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_clear(nullptr) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_fill(nullptr, 1.f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_fill_sine(nullptr, 1.f, 1.f, 0) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_apply_window(nullptr, YSE_DSP_WINDOW_HANNING, 0, 6.f) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_apply_gain(nullptr, 1.f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_apply_offset(nullptr, 1.f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_apply_deltas(nullptr) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_normalize(nullptr, 1.f) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_set_samples(nullptr, 0, 0, v, 4) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_set_contents(nullptr, 1, 4, v) == 0u);
    CHECK(yse_dsp_sample_buffer_get_samples(nullptr, 0, 0, v, 4) == 0u);
    CHECK(yse_dsp_sample_buffer_peaks(nullptr, 0, 0, 4, 2, v, v + 2) == 0u);
    CHECK(yse_dsp_sample_buffer_peaks_ms(nullptr, 0, 0.f, 4.f, 2, v, v + 2) == 0u);
    yse_dsp_sample_buffer_collect(nullptr);
    CHECK(yse_dsp_sample_buffer_get_retired_count(nullptr) == 0u);

    YseDspSampleBuffer* h = yse_dsp_sample_buffer_create(1, 4, 0.f);
    CHECK(yse_dsp_sample_buffer_read(h, nullptr, 0.f, -1.f, -1) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sample_buffer_replace(h, nullptr) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sample_buffer_write(h, nullptr, YSE_DSP_SAMPLE_FILE_WAV) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sample_buffer_write(h, "x.wav", static_cast<YseDspSampleFile>(4)) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sample_buffer_apply_window(h, static_cast<YseDspSampleWindow>(6), 0, 6.f) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sample_buffer_set_samples(h, 0, 0, nullptr, 2) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sample_buffer_set_samples(h, 0, 0, nullptr, 0) == YSE_OK);
    CHECK(yse_dsp_sample_buffer_copy_from(h, nullptr) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_copy_from(nullptr, h) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_buffer_get_info(h, nullptr) == 0);
    CHECK(yse_dsp_sample_buffer_get_samples(h, 0, 0, nullptr, 4) == 0u);
    CHECK(yse_dsp_sample_buffer_get_version(h) == 0u); // nothing changed it
    yse_dsp_sample_buffer_destroy(h);

    CHECK(yse_dsp_sample_set_acquire(nullptr, nullptr) == nullptr);
    CHECK(yse_dsp_sample_set_find(nullptr) == nullptr);
    CHECK(yse_dsp_sample_set_find("capi_1303_noset") == nullptr);
    yse_dsp_sample_set_destroy(nullptr);
    CHECK(yse_dsp_sample_set_get_name(nullptr, text, sizeof text) == 0u);
    CHECK(yse_dsp_sample_set_get_id(nullptr) == 0u);
    CHECK(yse_dsp_sample_set_get_count(nullptr) == 0u);
    CHECK(yse_dsp_sample_set_get_version(nullptr) == 0u);
    CHECK(yse_dsp_sample_set_get_buffer(nullptr, 1) == nullptr);
    CHECK(yse_dsp_sample_set_get_buffer_name(nullptr, 1, text, sizeof text) == 0u);
    CHECK(yse_dsp_sample_set_name_of(nullptr, 1, text, sizeof text) == 0u);
    CHECK(yse_dsp_sample_set_get_short_name(nullptr, 1, text, sizeof text) == 0u);
    CHECK(yse_dsp_sample_set_get_memory_bytes(nullptr) == 0u);
    CHECK(yse_dsp_sample_set_append(nullptr, "x.wav") == nullptr);
    CHECK(yse_dsp_sample_set_append_empty(nullptr, 1.f, 1) == nullptr);
    CHECK(yse_dsp_sample_set_read_folder(nullptr, ".") == 0u);
    CHECK(yse_dsp_sample_set_write_to_folder(nullptr, ".", YSE_DSP_SAMPLE_FILE_WAV) == 0u);
    CHECK(yse_dsp_sample_set_clear(nullptr) == YSE_ERR_INVALID_HANDLE);

    YseDspSampleShape shape{};
    CHECK(yse_dsp_sample_reader_set_buffer(nullptr, nullptr) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_reader_get_shape(nullptr, &shape) == 0);
    CHECK(yse_dsp_sample_reader_read(nullptr, 0, 0, v, 4) == 0u);
    CHECK(yse_dsp_sample_reader_at(nullptr, 0, 0) == 0.f);
    CHECK(yse_dsp_sample_reader_linear(nullptr, 0, 0.5) == 0.f);
    CHECK(yse_dsp_sample_reader_cubic(nullptr, 0, 0.5) == 0.f);
    CHECK(yse_dsp_sample_writer_set_buffer(nullptr, nullptr) == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_sample_writer_get_shape(nullptr, &shape) == 0);
    CHECK(yse_dsp_sample_writer_read(nullptr, 0, 0, v, 4) == 0u);
    CHECK(yse_dsp_sample_writer_write(nullptr, 0, 0, v, 4) == 0u);
    CHECK(yse_dsp_sample_writer_at(nullptr, 0, 0) == 0.f);
    CHECK(yse_dsp_sample_writer_set(nullptr, 0, 0, 1.f) == 0);
  }

  TEST_CASE("c api sample buffer: every change matches the same change on an engine buffer") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspSampleBuffer* h = yse_dsp_sample_buffer_create(2, 64, 0.f);
    auto mine = Engine(h);
    REQUIRE((mine != nullptr));
    auto ref = DSP::sampleBuffer::create(2, 64, 0.f);
    const std::vector<float> planar = Planar(2, 64);

    auto same = [&]() {
      REQUIRE(yse_dsp_sample_buffer_get_channels(h) == ref->channels());
      REQUIRE(yse_dsp_sample_buffer_get_frames(h) == ref->frames());
      CHECK(yse_dsp_sample_buffer_get_sample_rate(h) == ref->sampleRate());
      CHECK(yse_dsp_sample_buffer_get_length_ms(h) == ref->lengthMs());
      for (unsigned c = 0; c < ref->channels(); ++c)
        CheckSame(Channel(h, c), Channel(*ref, c));
    };

    const unsigned long long v1 = yse_dsp_sample_buffer_set_contents(h, 2, 64, planar.data());
    ref->setContents(2, 64, planar.data());
    CHECK(v1 == 1u);
    CHECK(yse_dsp_sample_buffer_get_version(h) == 1u);
    same();

    SUBCASE("contents edits") {
      CHECK(yse_dsp_sample_buffer_apply_gain(h, -0.5f) == YSE_OK);
      ref->applyGain(-0.5f);
      CHECK(yse_dsp_sample_buffer_apply_offset(h, 3.f) == YSE_OK);
      ref->applyOffset(3.f);
      same();
      CHECK(yse_dsp_sample_buffer_apply_deltas(h) == YSE_OK);
      ref->applyDeltas();
      same();
      CHECK(yse_dsp_sample_buffer_normalize(h, 0.8f) == YSE_OK);
      ref->normalize(0.8f);
      same();
      CHECK(yse_dsp_sample_buffer_apply_window(h, YSE_DSP_WINDOW_KAISER, 1, 3.f) == YSE_OK);
      ref->applyWindow(DSP::SAMPLE_WINDOW::KAISER, true, 3.f);
      same();
      CHECK(yse_dsp_sample_buffer_apply_window(h, YSE_DSP_WINDOW_BLACKMAN, 0, 6.f) == YSE_OK);
      ref->applyWindow(DSP::SAMPLE_WINDOW::BLACKMAN, false, 6.f);
      same();
      CHECK(yse_dsp_sample_buffer_fill_sine(h, 3.f, 2.f, 1) == YSE_OK);
      ref->fillSine(3.f, 2.f, true);
      same();
      CHECK(yse_dsp_sample_buffer_fill(h, 0.125f) == YSE_OK);
      ref->fill(0.125f);
      same();
      const float three[3] = {9.f, 8.f, 7.f};
      CHECK(yse_dsp_sample_buffer_set_samples(h, 1, 62, three, 3) == YSE_OK); // one dropped
      ref->setSamples(1, 62, three, 3);
      same();
      CHECK(yse_dsp_sample_buffer_clear(h) == YSE_OK);
      ref->clear();
      same();
      // Every change counted: set_contents and the 10 above.
      CHECK(yse_dsp_sample_buffer_get_version(h) == 11u);
    }
    SUBCASE("shape edits") {
      CHECK(yse_dsp_sample_buffer_set_size(h, 100, 3) == YSE_OK);
      ref->setSize(100, 3);
      same();
      CHECK(yse_dsp_sample_buffer_set_size(h, 50, -1) == YSE_OK);
      ref->setSize(50, -1);
      same();
      CHECK(yse_dsp_sample_buffer_set_sample_rate(h, 32000.f) == YSE_OK);
      ref->setSampleRate(32000.f);
      CHECK(yse_dsp_sample_buffer_set_size_ms(h, 2.f, 1) == YSE_OK);
      ref->setSizeMs(2.f, 1);
      same();
      CHECK(yse_dsp_sample_buffer_get_frames(h) == 64u); // 2 ms at 32 kHz
      CHECK(yse_dsp_sample_buffer_crop(h, 10, 40) == YSE_OK);
      ref->crop(10, 40);
      same();
      CHECK(yse_dsp_sample_buffer_crop(h, 20, 20) == YSE_ERR_INVALID_ARGUMENT);
      CHECK(yse_dsp_sample_buffer_crop_ms(h, 0.f, 0.5f) == YSE_OK);
      ref->cropMs(0.f, 0.5f);
      same();
      CHECK(yse_dsp_sample_buffer_crop_ms(h, 5.f, 6.f) == YSE_ERR_INVALID_ARGUMENT);
      same(); // a refused crop changes nothing
    }
    SUBCASE("copy_from, get_samples and peaks") {
      YseDspSampleBuffer* other = yse_dsp_sample_buffer_create(1, 7, 11025.f);
      CHECK(yse_dsp_sample_buffer_copy_from(other, h) == YSE_OK);
      CHECK(yse_dsp_sample_buffer_get_channels(other) == 2u);
      CHECK(yse_dsp_sample_buffer_get_frames(other) == 64u);
      CheckSame(Channel(other, 1), Channel(*ref, 1));
      yse_dsp_sample_buffer_destroy(other);

      float out[8] = {};
      CHECK(yse_dsp_sample_buffer_get_samples(h, 1, 60, out, 8) == 4u);
      CHECK(out[0] == planar[64 + 60]);
      CHECK(yse_dsp_sample_buffer_get_samples(h, 2, 0, out, 8) == 0u);

      std::vector<float> lo(5), hi(5), elo(5), ehi(5);
      CHECK(yse_dsp_sample_buffer_peaks(h, 1, 3, 50, 5, lo.data(), hi.data()) == 5u);
      CHECK(ref->peaks(1, 3, 50, 5, elo.data(), ehi.data()) == 5u);
      CheckSame(lo, elo);
      CheckSame(hi, ehi);
      CHECK(yse_dsp_sample_buffer_peaks_ms(h, 0, 0.1f, 0.f, 5, lo.data(), hi.data()) == 5u);
      CHECK(ref->peaksMs(0, 0.1f, 0.f, 5, elo.data(), ehi.data()) == 5u);
      CheckSame(lo, elo);
      CheckSame(hi, ehi);
      CHECK(yse_dsp_sample_buffer_peaks(h, 4, 0, 50, 5, lo.data(), hi.data()) == 0u);
    }

    yse_dsp_sample_buffer_destroy(h);
  }

  TEST_CASE("c api sample buffer: files read, replace and write round-trip") {
    TestHelpers::ScopedSampleRate rate(48000);
    const std::string path = TempPath("yse_capi_1303.wav");
    YseDspSampleBuffer* src = yse_dsp_sample_buffer_create(2, 300, 32000.f);
    const std::vector<float> planar = Planar(2, 300);
    REQUIRE(yse_dsp_sample_buffer_set_contents(src, 2, 300, planar.data()) > 0u);
    REQUIRE(yse_dsp_sample_buffer_write(src, path.c_str(), YSE_DSP_SAMPLE_FILE_AUTO) == YSE_OK);

    YseDspSampleBuffer* dst = yse_dsp_sample_buffer_create(1, 10, 0.f);
    CHECK(yse_dsp_sample_buffer_replace(dst, path.c_str()) == YSE_OK);
    CHECK(yse_dsp_sample_buffer_get_channels(dst) == 2u);
    CHECK(yse_dsp_sample_buffer_get_frames(dst) == 300u);
    CHECK(yse_dsp_sample_buffer_get_sample_rate(dst) == 32000.f);
    CheckSame(Channel(dst, 1), Channel(src, 1));

    YseDspSampleBufferInfo info{};
    REQUIRE(yse_dsp_sample_buffer_get_info(dst, &info) == 1);
    CHECK(info.channels == 2u);
    CHECK(info.frames == 300u);
    CHECK(info.sample_rate == 32000.f);
    CHECK(info.has_file == 1);
    CHECK(info.file_channels == 2u);
    CHECK(info.version == yse_dsp_sample_buffer_get_version(dst));
    const DSP::sampleBufferInfo engine = Engine(dst)->info();
    CHECK(info.length_ms == engine.lengthMs);
    CHECK(info.instrument.defined == (engine.instrument.defined ? 1 : 0));
    CHECK(info.instrument.base_note == engine.instrument.baseNote);
    CHECK(info.instrument.key_high == engine.instrument.keyHigh);
    char text[512];
    CHECK(yse_dsp_sample_buffer_get_file_path(dst, text, sizeof text) == path.size());
    CHECK(std::string(text) == path);
    CHECK(yse_dsp_sample_buffer_get_file_name(dst, text, sizeof text) == 17u);
    CHECK(std::string(text) == "yse_capi_1303.wav");

    // A partial read keeps the buffer's length and channel count.
    YseDspSampleBuffer* part = yse_dsp_sample_buffer_create(1, 20, 0.f);
    CHECK(yse_dsp_sample_buffer_read(part, path.c_str(), 1.f, 0.f, -1) == YSE_OK);
    auto ref = DSP::sampleBuffer::create(1, 20, 0.f);
    REQUIRE(ref->read(path.c_str(), 1.f, 0.f, -1));
    CHECK(yse_dsp_sample_buffer_get_frames(part) == 20u);
    CheckSame(Channel(part, 0), Channel(*ref, 0));

    // Failures report and change nothing.
    const unsigned long long before = yse_dsp_sample_buffer_get_version(part);
    yse_clear_last_error();
    CHECK(yse_dsp_sample_buffer_read(part, "no/such/file_1303.wav", 0.f, -1.f, -1) ==
          YSE_ERR_FILE_NOT_FOUND);
    CHECK(std::string(yse_last_error()).find("file_1303") != std::string::npos);
    CHECK(yse_dsp_sample_buffer_replace(part, "no/such/file_1303.wav") == YSE_ERR_FILE_NOT_FOUND);
    CHECK(yse_dsp_sample_buffer_get_version(part) == before);
    YseDspSampleBuffer* empty = yse_dsp_sample_buffer_create(1, 0, 0.f);
    CHECK(yse_dsp_sample_buffer_write(empty, TempPath("yse_capi_1303_empty.wav").c_str(),
                                      YSE_DSP_SAMPLE_FILE_WAV) == YSE_ERR_GENERIC);

    for (YseDspSampleBuffer* b : {src, dst, part, empty})
      yse_dsp_sample_buffer_destroy(b);
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  TEST_CASE("c api sample buffer: a sample set numbers its buffers and shares them by name") {
    TestHelpers::ScopedSampleRate rate(48000);
    int created = -1;
    YseDspSampleSet* kit = yse_dsp_sample_set_acquire("capi_1303_kit", &created);
    REQUIRE(kit != nullptr);
    CHECK(created == 1);
    YseDspSampleSet* same = yse_dsp_sample_set_acquire("capi_1303_kit", &created);
    CHECK(created == 0);
    CHECK(yse_dsp_sample_set_get_id(same) == yse_dsp_sample_set_get_id(kit));
    YseDspSampleSet* byId = yse_dsp_sample_set_find_by_id(yse_dsp_sample_set_get_id(kit));
    REQUIRE(byId != nullptr);
    char text[64];
    CHECK(yse_dsp_sample_set_get_name(byId, text, sizeof text) == 13u);
    CHECK(std::string(text) == "capi_1303_kit");
    CHECK(yse_dsp_sample_set_get_count(kit) == 0u);

    YseDspSampleBuffer* one = yse_dsp_sample_set_append_empty(kit, 2.f, 2);
    REQUIRE(one != nullptr);
    CHECK(yse_dsp_sample_buffer_get_frames(one) == 96u);
    CHECK(yse_dsp_sample_buffer_get_channels(one) == 2u);
    CHECK(yse_dsp_sample_set_get_count(kit) == 1u);
    CHECK(yse_dsp_sample_set_get_version(kit) == 1u);
    CHECK(yse_dsp_sample_buffer_get_name(one, text, sizeof text) == 15u);
    CHECK(std::string(text) == "capi_1303_kit.1");
    YseDspSampleBuffer* first = yse_dsp_sample_set_get_buffer(kit, 1);
    CHECK(yse_dsp_sample_buffer_same(first, one) == 1);
    CHECK(yse_dsp_sample_set_get_buffer(kit, 0) == nullptr);
    CHECK(yse_dsp_sample_set_get_buffer(kit, 2) == nullptr);
    CHECK(yse_dsp_sample_set_get_buffer_name(kit, 3, text, sizeof text) == 15u);
    CHECK(std::string(text) == "capi_1303_kit.3");
    CHECK(yse_dsp_sample_set_name_of("drums", 12, text, sizeof text) == 8u);
    CHECK(std::string(text) == "drums.12");
    CHECK(yse_dsp_sample_set_get_memory_bytes(kit) == 96u * 2u * sizeof(float));

    // Files: append one, read a folder of two, write the set out again.
    const std::string dir = TempPath("yse_capi_1303_kit");
    std::filesystem::create_directories(dir);
    YseDspSampleBuffer* w = yse_dsp_sample_buffer_create(1, 40, 8000.f);
    const std::vector<float> planar = Planar(1, 40);
    REQUIRE(yse_dsp_sample_buffer_set_contents(w, 1, 40, planar.data()) > 0u);
    REQUIRE(yse_dsp_sample_buffer_write(w, (dir + "/kick2.wav").c_str(), YSE_DSP_SAMPLE_FILE_WAV) ==
            YSE_OK);
    REQUIRE(yse_dsp_sample_buffer_write(w, (dir + "/kick10.wav").c_str(),
                                        YSE_DSP_SAMPLE_FILE_WAV) == YSE_OK);
    YseDspSampleBuffer* appended = yse_dsp_sample_set_append(kit, (dir + "/kick2.wav").c_str());
    REQUIRE(appended != nullptr);
    CHECK(yse_dsp_sample_buffer_get_frames(appended) == 40u);
    CHECK(yse_dsp_sample_set_get_short_name(kit, 2, text, sizeof text) == 5u);
    CHECK(std::string(text) == "kick2");
    yse_clear_last_error();
    CHECK(yse_dsp_sample_set_append(kit, "no/such/file_1303.wav") == nullptr);
    CHECK(std::string(yse_last_error()).find("file_1303") != std::string::npos);
    CHECK(yse_dsp_sample_set_get_count(kit) == 2u);
    CHECK(yse_dsp_sample_set_read_folder(kit, dir.c_str()) == 2u);
    CHECK(yse_dsp_sample_set_get_count(kit) == 4u);
    CHECK(yse_dsp_sample_set_get_short_name(kit, 4, text, sizeof text) == 6u);
    CHECK(std::string(text) == "kick10"); // natural order: kick2 before kick10
    const std::string out = TempPath("yse_capi_1303_kit_out");
    CHECK(yse_dsp_sample_set_write_to_folder(kit, out.c_str(), YSE_DSP_SAMPLE_FILE_WAV) == 4u);
    CHECK(yse_dsp_sample_set_write_to_folder(kit, out.c_str(), static_cast<YseDspSampleFile>(9)) ==
          0u);

    // clear empties every buffer, also one a handle still holds.
    CHECK(yse_dsp_sample_set_clear(kit) == YSE_OK);
    CHECK(yse_dsp_sample_set_get_count(kit) == 0u);
    CHECK(yse_dsp_sample_buffer_get_frames(one) == 0u);

    for (YseDspSampleBuffer* b : {one, first, appended, w})
      yse_dsp_sample_buffer_destroy(b);
    yse_dsp_sample_set_destroy(kit);
    yse_dsp_sample_set_destroy(same);
    yse_dsp_sample_set_destroy(byId);
    CHECK(yse_dsp_sample_set_find("capi_1303_kit") == nullptr);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::remove_all(out, ec);
  }

  TEST_CASE("c api sample buffer: readers and writers pin, read and write like the engine views") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspSampleBuffer* h = yse_dsp_sample_buffer_create(2, 50, 24000.f);
    const std::vector<float> planar = Planar(2, 50);
    REQUIRE(yse_dsp_sample_buffer_set_contents(h, 2, 50, planar.data()) > 0u);
    YseDspProcessor* r = yse_dsp_sample_reader_create(h);
    YseDspProcessor* w = yse_dsp_sample_writer_create(h);
    DSP::sampleBufferReader engine(Engine(h));
    const DSP::sampleView view = engine.pin();

    YseDspSampleShape shape{};
    REQUIRE(yse_dsp_sample_reader_get_shape(r, &shape) == 1);
    CHECK(shape.channels == 2u);
    CHECK(shape.frames == 50u);
    CHECK(shape.sample_rate == 24000.f);
    CHECK(shape.version == 1u);
    REQUIRE(yse_dsp_sample_writer_get_shape(w, &shape) == 1);
    CHECK(shape.frames == 50u);
    CHECK(yse_dsp_sample_reader_get_shape(r, nullptr) == 0);

    std::vector<float> out(60, -1.f);
    CHECK(yse_dsp_sample_reader_read(r, 1, 10, out.data(), 60) == 40u);
    for (unsigned i = 0; i < 40; ++i)
      CHECK(Same(out[i], view.at(1, 10 + i)));
    CHECK(out[40] == -1.f); // nothing past what was read
    CHECK(yse_dsp_sample_reader_read(r, 2, 0, out.data(), 4) == 0u);
    CHECK(yse_dsp_sample_reader_read(r, 0, 50, out.data(), 4) == 0u);
    CHECK(yse_dsp_sample_reader_read(r, 0, 0, nullptr, 4) == 0u);
    for (double pos : {-1.0, 0.0, 0.25, 7.5, 48.75, 49.0, 60.0}) {
      INFO("position " << pos);
      CHECK(Same(yse_dsp_sample_reader_linear(r, 1, pos), view.linear(1, pos)));
      CHECK(Same(yse_dsp_sample_reader_cubic(r, 1, pos), view.cubic(1, pos)));
    }
    CHECK(Same(yse_dsp_sample_reader_at(r, 1, 49), view.at(1, 49)));
    CHECK(yse_dsp_sample_reader_at(r, 1, 50) == 0.f);
    CHECK(yse_dsp_sample_writer_read(w, 0, 48, out.data(), 4) == 2u);
    CHECK(Same(out[1], view.at(0, 49)));

    // Writes are in place: the reader sees them, the version stays, and
    // each call that stored a sample counts once in writes (#1369).
    CHECK(yse_dsp_sample_buffer_get_writes(h) == 0u); // reads are not writes
    const float three[3] = {0.1f, 0.2f, 0.3f};
    CHECK(yse_dsp_sample_writer_write(w, 1, 48, three, 3) == 2u);
    CHECK(yse_dsp_sample_buffer_get_writes(h) == 1u);
    CHECK(yse_dsp_sample_writer_write(w, 2, 0, three, 3) == 0u);
    CHECK(yse_dsp_sample_writer_write(w, 0, 0, nullptr, 3) == 0u);
    CHECK(yse_dsp_sample_buffer_get_writes(h) == 1u);
    CHECK(yse_dsp_sample_writer_set(w, 0, 5, -2.f) == 1);
    CHECK(yse_dsp_sample_writer_set(w, 0, 50, -2.f) == 0);
    CHECK(yse_dsp_sample_buffer_get_writes(h) == 2u);
    CHECK(yse_dsp_sample_writer_at(w, 0, 5) == -2.f);
    CHECK(yse_dsp_sample_reader_at(r, 1, 49) == 0.2f);
    CHECK(yse_dsp_sample_reader_at(r, 0, 5) == -2.f);
    CHECK(yse_dsp_sample_buffer_get_version(h) == 1u);
    CHECK(yse_dsp_sample_buffer_get_writes(h) == 2u);
    YseDspSampleBufferInfo info{};
    REQUIRE(yse_dsp_sample_buffer_get_info(h, &info) == 1);
    CHECK(info.version == 1u);
    CHECK(Channel(h, 1)[48] == 0.1f); // the control side sees them too

    // The class check: a reader is not a writer, a filter is neither.
    YseDspProcessor* filter = yse_dsp_one_pole_create();
    for (YseDspProcessor* wrong : {w, filter}) {
      CHECK(yse_dsp_sample_reader_set_buffer(wrong, h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_sample_reader_get_shape(wrong, &shape) == 0);
      CHECK(yse_dsp_sample_reader_read(wrong, 0, 0, out.data(), 4) == 0u);
      CHECK(yse_dsp_sample_reader_at(wrong, 0, 1) == 0.f);
      CHECK(yse_dsp_sample_reader_linear(wrong, 0, 1.0) == 0.f);
      CHECK(yse_dsp_sample_reader_cubic(wrong, 0, 1.0) == 0.f);
    }
    for (YseDspProcessor* wrong : {r, filter}) {
      CHECK(yse_dsp_sample_writer_set_buffer(wrong, h) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_sample_writer_get_shape(wrong, &shape) == 0);
      CHECK(yse_dsp_sample_writer_read(wrong, 0, 0, out.data(), 4) == 0u);
      CHECK(yse_dsp_sample_writer_write(wrong, 0, 0, three, 3) == 0u);
      CHECK(yse_dsp_sample_writer_at(wrong, 0, 5) == 0.f);
      CHECK(yse_dsp_sample_writer_set(wrong, 0, 5, 1.f) == 0);
    }
    CHECK(yse_dsp_sample_reader_at(r, 0, 5) == -2.f); // untouched by the refusals
    yse_dsp_processor_destroy(filter);

    // Unbound: silence and an empty shape.
    YseDspProcessor* none = yse_dsp_sample_reader_create(nullptr);
    REQUIRE(yse_dsp_sample_reader_get_shape(none, &shape) == 1);
    CHECK(shape.channels == 0u);
    CHECK(shape.frames == 0u);
    CHECK(yse_dsp_sample_reader_read(none, 0, 0, out.data(), 4) == 0u);
    yse_dsp_processor_destroy(none);

    yse_dsp_processor_destroy(r);
    yse_dsp_processor_destroy(w);
    yse_dsp_sample_buffer_destroy(h);
  }

  TEST_CASE("c api sample buffer: set_buffer takes effect at the next call and lets go later") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspSampleBuffer* a = yse_dsp_sample_buffer_create(1, 4, 0.f);
    YseDspSampleBuffer* b = yse_dsp_sample_buffer_create(1, 8, 0.f);
    REQUIRE(yse_dsp_sample_buffer_fill(a, 1.f) == YSE_OK);
    REQUIRE(yse_dsp_sample_buffer_fill(b, 2.f) == YSE_OK);
    auto engineA = Engine(a);
    auto engineB = Engine(b);
    YseDspProcessor* r = yse_dsp_sample_reader_create(a);
    CHECK(yse_dsp_sample_reader_at(r, 0, 0) == 1.f);

    // Rebinding several times before a call: the last one wins, and the
    // ones never taken are freed on the control side.
    const long withReader = engineA.use_count(); // handle, engineA, the reader
    CHECK(yse_dsp_sample_reader_set_buffer(r, b) == YSE_OK);
    CHECK(yse_dsp_sample_reader_set_buffer(r, nullptr) == YSE_OK);
    CHECK(yse_dsp_sample_reader_set_buffer(r, b) == YSE_OK);
    CHECK(yse_dsp_sample_reader_at(r, 0, 0) == 1.f + 1.f); // b, taken by this call
    // The binding that call let go still holds `a`, on the control side,
    // until the next set_buffer frees it.
    CHECK(engineA.use_count() == withReader);
    CHECK(yse_dsp_sample_reader_set_buffer(r, nullptr) == YSE_OK);
    CHECK(engineA.use_count() == withReader - 1);
    CHECK(yse_dsp_sample_reader_at(r, 0, 0) == 0.f); // unbound
    const long heldB = engineB.use_count();
    CHECK(yse_dsp_sample_reader_set_buffer(r, nullptr) == YSE_OK);
    CHECK(engineB.use_count() == heldB - 1);
    yse_dsp_sample_buffer_destroy(a);

    yse_dsp_processor_destroy(r);
    yse_dsp_sample_buffer_destroy(b);
  }

  TEST_CASE("c api sample buffer: the buffer bound last does not wait for another set_buffer "
            "(#1606)") {
    using binding = yse_c::sampling::binding<DSP::sampleBufferReader, TestHelpers::steppedAtomic>;
    YseDspSampleBuffer first{DSP::sampleBuffer::create(1, 1)};
    YseDspSampleBuffer second{DSP::sampleBuffer::create(1, 2)};
    YseDspSampleBuffer last{DSP::sampleBuffer::create(1, 3)};
    // With `second` still to be taken, or taken and `first` not freed yet.
    for (const bool taken : {false, true}) {
      CAPTURE(taken);
      const auto start = [&](binding& b) {
        b.bind(&first);
        b.take();
        b.bind(&second);
        if (taken) b.take();
      };

      // bind() at every step of take(), then take() at every step of bind().
      for (const bool intoTake : {true, false}) {
        CAPTURE(intoTake);
        int step = 0;
        for (;; ++step) {
          CAPTURE(step);
          binding b;
          start(b);
          const std::function<void()> take = [&] { b.take(); };
          const std::function<void()> bind = [&] { b.bind(&last); };
          if (!TestHelpers::Interrupt(intoTake ? take : bind, step, intoTake ? bind : take)) break;
          CHECK(b.take().buffer() == last.buffer);
        }
        CHECK(step > 0);
      }
    }
    // Every binding was freed, and its share of the buffer with it.
    CHECK(first.buffer.use_count() == 1);
    CHECK(second.buffer.use_count() == 1);
    CHECK(last.buffer.use_count() == 1);
  }

  TEST_CASE("c api sample buffer: reader and writer calls allocate nothing") {
    TestHelpers::ScopedSampleRate rate(48000);
    YseDspSampleBuffer* a = yse_dsp_sample_buffer_create(2, 256, 0.f);
    YseDspSampleBuffer* b = yse_dsp_sample_buffer_create(1, 64, 0.f);
    YseDspProcessor* r = yse_dsp_sample_reader_create(a);
    YseDspProcessor* w = yse_dsp_sample_writer_create(a);
    YseDspProcessor* filter = yse_dsp_one_pole_create();
    std::vector<float> io(256, 0.5f);
    YseDspSampleShape shape{};
    // A binding waiting to be taken: the take itself is allocation-free.
    REQUIRE(yse_dsp_sample_reader_set_buffer(r, b) == YSE_OK);
    {
      TestHelpers::ProbeScope probe;
      (void)yse_dsp_sample_reader_get_shape(r, &shape);
      (void)yse_dsp_sample_reader_read(r, 0, 0, io.data(), 64);
      (void)yse_dsp_sample_reader_at(r, 0, 3);
      (void)yse_dsp_sample_reader_linear(r, 0, 3.5);
      (void)yse_dsp_sample_reader_cubic(r, 0, 3.5);
      (void)yse_dsp_sample_writer_get_shape(w, &shape);
      (void)yse_dsp_sample_writer_write(w, 1, 0, io.data(), 256);
      (void)yse_dsp_sample_writer_read(w, 1, 0, io.data(), 256);
      (void)yse_dsp_sample_writer_at(w, 1, 3);
      (void)yse_dsp_sample_writer_set(w, 1, 3, 0.25f);
      (void)yse_dsp_sample_buffer_get_channels(a);
      (void)yse_dsp_sample_buffer_get_frames(a);
      (void)yse_dsp_sample_buffer_get_sample_rate(a);
      (void)yse_dsp_sample_buffer_get_length_ms(a);
      (void)yse_dsp_sample_buffer_get_version(a);
      (void)yse_dsp_sample_buffer_get_writes(a);
      (void)yse_dsp_sample_buffer_get_id(a);
      char name[8];
      (void)yse_dsp_sample_buffer_get_name(a, name, sizeof name);
      // Refused calls too.
      (void)yse_dsp_sample_reader_read(filter, 0, 0, io.data(), 64);
      (void)yse_dsp_sample_writer_write(r, 0, 0, io.data(), 64);
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    CHECK(shape.frames == 256u);
    yse_dsp_processor_destroy(filter);
    yse_dsp_processor_destroy(r);
    yse_dsp_processor_destroy(w);
    yse_dsp_sample_buffer_destroy(a);
    yse_dsp_sample_buffer_destroy(b);
  }

  TEST_CASE("c api sample buffer: a reader on one thread while a control thread changes and "
            "rebinds it") {
    TestHelpers::ScopedSampleRate rate(48000);
    // Every change makes the buffer uniform: all of it one value. A read
    // copies a stretch from one pinned storage, so it must be uniform too;
    // a read that mixed two storages, or read freed memory, would show (and
    // TSan would see the race). The control thread waits for the reader to
    // have made progress between steps; no deadline, a hang is the ctest
    // timeout's to report.
    constexpr unsigned STEPS = 200;
    constexpr unsigned FRAMES = 512;
    YseDspSampleBuffer* a = yse_dsp_sample_buffer_create(1, FRAMES, 0.f);
    YseDspSampleBuffer* b = yse_dsp_sample_buffer_create(1, FRAMES, 0.f);
    REQUIRE(yse_dsp_sample_buffer_fill(b, -1.f) == YSE_OK);
    YseDspProcessor* reader = yse_dsp_sample_reader_create(a);
    YseDspProcessor* writer = yse_dsp_sample_writer_create(a);

    std::atomic<bool> stop{false};
    std::atomic<unsigned> reads{0}, writes{0}, torn{0};
    std::thread audio([&] {
      std::vector<float> block(FRAMES);
      while (!stop.load()) {
        const unsigned n = yse_dsp_sample_reader_read(reader, 0, 0, block.data(), FRAMES);
        for (unsigned i = 1; i < n; ++i) {
          // The writer thread's in-place writes land in frames 0 .. 3 only.
          if (i >= 4 && block[i] != block[4]) {
            torn.fetch_add(1);
            break;
          }
        }
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread poke([&] {
      const float marks[4] = {7.f, 7.f, 7.f, 7.f};
      while (!stop.load()) {
        yse_dsp_sample_writer_write(writer, 0, 0, marks, 4);
        writes.fetch_add(1, std::memory_order_relaxed);
      }
    });

    for (unsigned k = 1; k <= STEPS; ++k) {
      waitForProgress(reads, writes);
      reads.store(0, std::memory_order_relaxed);
      switch (k % 4) {
      case 0:
        CHECK(yse_dsp_sample_buffer_fill(a, static_cast<float>(k)) == YSE_OK);
        break;
      case 1: {
        std::vector<float> flat(FRAMES + k, static_cast<float>(k));
        CHECK(yse_dsp_sample_buffer_set_contents(a, 1, FRAMES + k, flat.data()) > 0u);
        break;
      }
      case 2:
        CHECK(yse_dsp_sample_reader_set_buffer(reader, b) == YSE_OK);
        break;
      default:
        CHECK(yse_dsp_sample_reader_set_buffer(reader, a) == YSE_OK);
        break;
      }
      yse_dsp_sample_buffer_registry_collect();
    }
    waitForProgress(reads);
    stop.store(true);
    audio.join();
    poke.join();
    CHECK(torn.load() == 0u);

    // Old storage the reader held at a change was freed once it let go.
    yse_dsp_sample_buffer_collect(a);
    CHECK(yse_dsp_sample_buffer_get_retired_count(a) == 0u);
    yse_dsp_processor_destroy(reader);
    yse_dsp_processor_destroy(writer);
    yse_dsp_sample_buffer_destroy(a);
    yse_dsp_sample_buffer_destroy(b);
    CHECK(yse_dsp_sample_buffer_registry_count() < 1000000u); // callable from here
  }

} // TEST_SUITE("dsp")
