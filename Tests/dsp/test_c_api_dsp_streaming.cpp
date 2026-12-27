// C-API tests for the disk-streaming processors of the MSP port (issue
// #1304): yse_c/yse_dsp_streaming.h (fileStreamCues, fileStreamPlayer,
// filePlaylist, fileRecorder, sfzSampler), on the shared YseDspProcessor
// handle of #1173, and its file tasks.
//
// The DSP itself is covered by each class's own suite (test_file_stream_player
// .cpp, ...). What these cases pin is the bridge:
//
//   * Ownership — every constructor pairs with yse_dsp_processor_destroy and
//     frees what it allocated; a cue table handle is a share, the last one
//     frees the table.
//   * The class check, NULL handles and NULL arrays — refused like NULL,
//     nothing written.
//   * Round-trips — every setter / getter pair, enum setters ignoring a value
//     out of range.
//   * File tasks — a result once and then UNKNOWN, failures counted, the slot
//     capacity with the refusals counted, submission order, detached tasks,
//     and destroy failing the tasks that wait without running them.
//   * Parity — every process entry point produces exactly what the engine
//     class produces when driven in 128-sample blocks, for a length that is
//     not a multiple of 128, with the per-block events gathered over the call;
//     a recording is the same file the engine writes.
//   * The background jobs — a recorder's file is written and finished, and
//     what the audio side lets go is collected, without the host calling
//     either.
//   * Across threads — tasks submitted and polled from a control thread while
//     an audio thread plays (run under TSan), the audio thread allocation-free.
//   * Real-time safety — every audio-side call, and poll, allocates nothing.
//
// The files are generated float WAVs (and an .sfz) in a temporary folder,
// removed afterwards. Every case pins SAMPLERATE to 1000 Hz, the files' rate,
// so a millisecond is a sample and playback at speed 1 is exact. A task's
// result is waited for by polling with a deadline, never by sleeping a fixed
// time.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <sndfile.hh>

#include "support/alloc_probe.hpp"
#include "support/audio_helpers.hpp"
#include "support/temp_root.hpp"

#include "yse_c/yse_dsp_filters.h"
#include "yse_c/yse_dsp_processor.h"
#include "yse_c/yse_dsp_streaming.h"
#include "yse_c/yse_instrument.h"

#include "dsp/buffer.hpp"
#include "dsp/sampling/filePlaylist.hpp"
#include "dsp/sampling/fileRecorder.hpp"
#include "dsp/sampling/fileStreamPlayer.hpp"
#include "dsp/sampling/sfzSampler.hpp"
#include "headers/constants.hpp"
#include "internal/global.h"
#include "internal/threadPool.h"

namespace {
  namespace DSP = YSE::DSP;
  namespace fs = std::filesystem;
  using TestHelpers::ScopedSampleRate;
  constexpr unsigned BLOCK = YSE::STANDARD_BUFFERSIZE;
  // Not a multiple of the block size: the last block is short.
  constexpr unsigned LENGTH = 5 * BLOCK + 37;
  constexpr unsigned RATE = 1000;
  const float NaN = std::numeric_limits<float>::quiet_NaN();

  struct TempFolder {
    fs::path path;
    explicit TempFolder(const char* name) : path(TestHelpers::tempRoot() / name) {
      std::error_code ec;
      fs::remove_all(path, ec);
      fs::create_directories(path);
    }
    ~TempFolder() {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
    TempFolder(const TempFolder&) = delete;
    TempFolder& operator=(const TempFolder&) = delete;
    std::string operator/(const char* file) const {
      return (path / file).string();
    }
  };

  // Sample n of channel c in the ramp fixtures: never 0.
  float Ramp(long n, int c = 0) {
    return static_cast<float>(n + 1) / 4096.f + static_cast<float>(c);
  }

  // A float WAV of `frames` frames at RATE: channel c's sample n is Ramp(n, c).
  void WriteRamp(const std::string& path, long frames, int channels = 1) {
    SndfileHandle h(path.c_str(), SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, channels,
                    static_cast<int>(RATE));
    REQUIRE(h);
    std::vector<float> samples(static_cast<std::size_t>(frames) * channels);
    for (long n = 0; n < frames; ++n)
      for (int c = 0; c < channels; ++c)
        samples[static_cast<std::size_t>(n) * channels + c] = Ramp(n, c);
    REQUIRE(h.writef(samples.data(), frames) == frames);
  }

  void WriteConstant(const std::string& path, float value, long frames) {
    SndfileHandle h(path.c_str(), SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                    static_cast<int>(RATE));
    REQUIRE(h);
    std::vector<float> samples(static_cast<std::size_t>(frames), value);
    REQUIRE(h.writef(samples.data(), frames) == frames);
  }

  void WriteText(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
  }

  // A file read back: interleaved samples.
  struct readBack {
    int channels = 0;
    int format = 0;
    std::vector<float> samples;
  };
  readBack Read(const std::string& path) {
    SndfileHandle h(path.c_str());
    readBack r;
    REQUIRE(h);
    r.channels = h.channels();
    r.format = h.format();
    r.samples.resize(static_cast<std::size_t>(h.frames()) * h.channels());
    REQUIRE(h.readf(r.samples.data(), h.frames()) == h.frames());
    return r;
  }

  std::vector<float> Signal(unsigned length, unsigned seed = 12345u) {
    std::vector<float> v(length);
    unsigned state = seed;
    for (unsigned i = 0; i < length; ++i) {
      state = state * 1103515245u + 12345u;
      v[i] = static_cast<float>((state >> 9) & 0xFFFF) / 65536.f - 0.5f;
    }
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

  bool Moves(const std::vector<float>& v) {
    return std::any_of(v.begin(), v.end(), [&](float x) { return !Same(x, v[0]); });
  }

  bool Silent(const std::vector<float>& v) {
    return std::all_of(v.begin(), v.end(), [](float x) { return x == 0.f; });
  }

  void Put(DSP::buffer& b, std::vector<float>& dst, unsigned offset, unsigned n) {
    REQUIRE(b.getLength() == n);
    std::memcpy(dst.data() + offset, b.getPtr(), sizeof(float) * n);
  }

  template <typename F> void Blocks(unsigned length, F&& body) {
    for (unsigned offset = 0; offset < length; offset += BLOCK)
      body(offset, std::min(BLOCK, length - offset));
  }

  using clock_type = std::chrono::steady_clock;
  constexpr auto DEADLINE = std::chrono::seconds(20);

  // Poll until `done()`, or the deadline. True when it came true.
  template <typename F> bool Until(F&& done) {
    const auto end = clock_type::now() + DEADLINE;
    while (!done()) {
      if (clock_type::now() > end) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }

  // The final state of task `id`, polled with a deadline (PENDING if it never
  // finished in time).
  YseDspFileTaskState Wait(YseDspProcessor* p, unsigned id, int* value = nullptr) {
    YseDspFileTaskState s = YSE_DSP_FILE_TASK_PENDING;
    Until([&] {
      s = yse_dsp_file_task_poll(p, id, value);
      return s != YSE_DSP_FILE_TASK_PENDING;
    });
    return s;
  }

  // Submit through `call` and wait for its result: DONE expected.
  template <typename F> int Done(YseDspProcessor* p, F&& call) {
    unsigned id = 0;
    REQUIRE(call(&id) == YSE_OK);
    REQUIRE(id != 0u);
    int value = -1;
    REQUIRE(Wait(p, id, &value) == YSE_DSP_FILE_TASK_DONE);
    return value;
  }

  struct emptyJob : YSE::INTERNAL::threadPoolJob {
    void run() override {}
  };

  // Every job queued on the background thread so far has run (one worker).
  void Drain() {
    emptyJob job;
    YSE::INTERNAL::Global().addSlowJob(&job);
    job.join();
  }

  // Holds the background thread until released, so tasks queue behind it.
  // `then` runs on the background thread once released.
  struct gateJob : YSE::INTERNAL::threadPoolJob {
    std::atomic<bool> started{false};
    std::atomic<bool> go{false};
    std::function<void()> then;
    void run() override {
      started.store(true);
      while (!go.load())
        std::this_thread::yield();
      if (then) then();
    }
    void hold() {
      YSE::INTERNAL::Global().addSlowJob(this);
      REQUIRE(Until([&] { return started.load(); }));
    }
    void release() {
      go.store(true);
      join();
    }
    // Never leaves the background thread held, a failed REQUIRE included.
    ~gateJob() override {
      go.store(true);
      join();
    }
    gateJob() = default;
    gateJob(const gateJob&) = delete;
    gateJob& operator=(const gateJob&) = delete;
    gateJob(gateJob&&) = delete;
    gateJob& operator=(gateJob&&) = delete;
  };

  template <typename... Counters> void waitForProgress(const Counters&... counters) {
    while (!((counters.load(std::memory_order_relaxed) > 0) && ...))
      std::this_thread::yield();
  }

  using Ctor = std::function<YseDspProcessor*()>;
  struct Named {
    const char* name;
    Ctor make;
  };
  std::vector<Named> AllCtors() {
    return {
        {"file_stream_player", [] { return yse_dsp_file_stream_player_create(2); }},
        {"file_playlist", [] { return yse_dsp_file_playlist_create(2); }},
        {"file_recorder", [] { return yse_dsp_file_recorder_create(2, 0); }},
        {"sfz_sampler", [] { return yse_dsp_sfz_sampler_create(8); }},
    };
  }

  // Engine blocks of the player over `length` samples: outputs 0 .. 1 and the
  // position, with done / looped gathered as the C call gathers them.
  struct played {
    std::vector<float> a, b, position;
    bool done = false;
    unsigned looped = 0;
  };
  played Engine(DSP::fileStreamPlayer& f, unsigned length) {
    played r;
    r.a.resize(length);
    r.b.resize(length);
    r.position.resize(length);
    Blocks(length, [&](unsigned o, unsigned n) {
      f(n);
      Put(f.out(0), r.a, o, n);
      Put(f.out(1), r.b, o, n);
      Put(f.position(), r.position, o, n);
      r.done = r.done || f.done();
      r.looped += f.looped();
    });
    return r;
  }
  played Bridge(YseDspProcessor* p, unsigned length) {
    played r;
    r.a.assign(length, 9.f);
    r.b.assign(length, 9.f);
    r.position.assign(length, 9.f);
    std::vector<float> third(length, 9.f);
    float* outs[4] = {r.a.data(), r.b.data(), nullptr, third.data()};
    REQUIRE(yse_dsp_file_stream_player_process(p, outs, 4, r.position.data(), length) == length);
    CHECK(Silent(third)); // past the channels
    r.done = yse_dsp_file_stream_player_get_done(p) != 0;
    r.looped = yse_dsp_file_stream_player_get_looped(p);
    return r;
  }
  void CheckPlayed(const played& c, const played& e, int line = __builtin_LINE()) {
    INFO("checked at line " << line);
    INFO("output 0");
    CheckSame(c.a, e.a);
    INFO("output 1");
    CheckSame(c.b, e.b);
    INFO("position");
    CheckSame(c.position, e.position);
    CHECK(c.done == e.done);
    CHECK(c.looped == e.looped);
  }

  // `blocks` blocks of both players, one block per call (issue #1307).
  //
  // A stream that was cut (a seek, a cue that faded out or ended) has an empty
  // front buffer, and reads its new start from disk on the background thread.
  // A block that finds the read not landed yet plays silence and asks again
  // next block. The two players have two streams, so whether each read has
  // landed by a given block is a race with the background thread, and inside
  // one multi-block call nothing can wait for it. Here every block of both
  // players runs with the background thread held, so no read lands during a
  // block on either side, and every read either side asked for lands before
  // the next block (one worker: Drain() runs after them). Each block then
  // sees the same disk state on both sides, and parity stays exact.
  //
  // Calls that span several blocks are compared where no stream needs the
  // disk (cues primed when they were preloaded, loops inside the primed
  // buffer), which is where the gathering of done / looped over a call is
  // checked.
  played Stepped(YseDspProcessor* p, DSP::fileStreamPlayer& f, unsigned blocks,
                 int line = __builtin_LINE()) {
    played all;
    for (unsigned b = 0; b < blocks; ++b) {
      gateJob gate;
      gate.hold();
      const played c = Bridge(p, BLOCK);
      const played r = Engine(f, BLOCK);
      gate.release();
      Drain();
      CheckPlayed(c, r, line);
      all.a.insert(all.a.end(), c.a.begin(), c.a.end());
      all.b.insert(all.b.end(), c.b.begin(), c.b.end());
      all.position.insert(all.position.end(), c.position.begin(), c.position.end());
      all.done = all.done || c.done;
      all.looped += c.looped;
    }
    return all;
  }
} // namespace

TEST_SUITE("dsp") {

  TEST_CASE("c api streaming: every constructor pairs with destroy and frees what it allocated") {
    ScopedSampleRate rate(RATE);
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

  TEST_CASE("c api streaming: a cue table handle is one share of a table shared by name") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_cues_1304");
    WriteRamp(dir / "a.wav", 1000);
    WriteRamp(dir / "b.wav", 500);

    YseDspFileStreamCues* a = yse_dsp_file_stream_cues_acquire("capi_cues_1304");
    REQUIRE(a != nullptr);
    YseDspFileStreamCues* again = yse_dsp_file_stream_cues_acquire("capi_cues_1304");
    YseDspFileStreamCues* found = yse_dsp_file_stream_cues_find("capi_cues_1304");
    YseDspFileStreamCues* share = yse_dsp_file_stream_cues_share(a);
    CHECK(yse_dsp_file_stream_cues_same(a, again) == 1);
    CHECK(yse_dsp_file_stream_cues_same(a, found) == 1);
    CHECK(yse_dsp_file_stream_cues_same(a, share) == 1);
    YseDspFileStreamCues* unnamed1 = yse_dsp_file_stream_cues_acquire(nullptr);
    YseDspFileStreamCues* unnamed2 = yse_dsp_file_stream_cues_acquire("");
    CHECK(yse_dsp_file_stream_cues_same(unnamed1, unnamed2) == 0);
    CHECK(yse_dsp_file_stream_cues_find("") == nullptr);
    CHECK(yse_dsp_file_stream_cues_find(nullptr) == nullptr);
    char name[64];
    CHECK(yse_dsp_file_stream_cues_get_name(a, name, sizeof name) == 14u);
    CHECK(std::string(name) == "capi_cues_1304");
    CHECK(yse_dsp_file_stream_cues_get_name(unnamed1, name, sizeof name) == 0u);

    // Edits, matched against the engine table they reach.
    std::shared_ptr<DSP::fileStreamCues> engine = DSP::fileStreamCues::find("capi_cues_1304");
    REQUIRE((engine != nullptr));
    const unsigned long long v0 = yse_dsp_file_stream_cues_get_version(a);
    CHECK(yse_dsp_file_stream_cues_open(a, (dir / "a.wav").c_str()) == YSE_OK);
    CHECK(yse_dsp_file_stream_cues_open(a, (dir / "missing.wav").c_str()) ==
          YSE_ERR_FILE_NOT_FOUND);
    CHECK(yse_dsp_file_stream_cues_open(a, nullptr) == YSE_ERR_INVALID_ARGUMENT);
    char file[512];
    CHECK(yse_dsp_file_stream_cues_get_file(a, file, sizeof file) == (dir / "a.wav").size());
    CHECK(std::string(file) == dir / "a.wav");
    CHECK(yse_dsp_file_stream_cues_preload(a, 3, nullptr, 100.f, 300.f, 1.f, 0, 0) == YSE_OK);
    CHECK(yse_dsp_file_stream_cues_preload(a, 2, (dir / "b.wav").c_str(), 0.25f, 0.75f, 2.f, 1,
                                           1) == YSE_OK);
    CHECK(yse_dsp_file_stream_cues_preload(a, 1, nullptr, 0.f, 0.f, 1.f, 0, 0) ==
          YSE_ERR_INVALID_ARGUMENT); // cue 1 is the player's
    CHECK(yse_dsp_file_stream_cues_preload(a, 4, nullptr, 0.f, 0.f, 0.f, 0, 0) ==
          YSE_ERR_INVALID_ARGUMENT); // speed
    CHECK(yse_dsp_file_stream_cues_preload(a, 4, nullptr, 0.f, 0.f, NaN, 0, 0) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_file_stream_cues_preload(a, 4, (dir / "missing.wav").c_str(), 0.f, 0.f, 1.f, 0,
                                           0) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_file_stream_cues_preload(a, 4, nullptr, 500.f, 200.f, 1.f, 0, 0) ==
          YSE_ERR_INVALID_ARGUMENT); // an empty span
    CHECK(yse_dsp_file_stream_cues_get_count(a) == 2u);
    CHECK(yse_dsp_file_stream_cues_get_version(a) > v0);
    CHECK(yse_dsp_file_stream_cues_get_version(a) == engine->version());

    CHECK(yse_dsp_file_stream_cues_get_cues(a, nullptr, 0) == 2u);
    YseDspStreamCue cues[3];
    std::memset(cues, 0x7F, sizeof cues);
    CHECK(yse_dsp_file_stream_cues_get_cues(a, cues, 1) == 2u); // whole entries up to capacity
    CHECK(cues[1].number == 0x7F7F7F7F);
    REQUIRE(yse_dsp_file_stream_cues_get_cues(a, cues, 3) == 2u);
    const std::vector<DSP::fileStreamCues::cue> ref = engine->cues();
    for (unsigned i = 0; i < 2; ++i) {
      CHECK(cues[i].number == ref[i].number);
      CHECK(Same(cues[i].start_ms, ref[i].startMs));
      CHECK(Same(cues[i].end_ms, ref[i].endMs));
      CHECK(Same(cues[i].speed, ref[i].speed));
      CHECK(cues[i].start_frame == ref[i].startFrame);
      CHECK(cues[i].end_frame == ref[i].endFrame);
      CHECK(cues[i].reverse == (ref[i].reverse ? 1 : 0));
    }
    CHECK(cues[0].number == 2);
    CHECK(cues[0].reverse == 1);
    CHECK(cues[0].start_frame == 125);
    CHECK(cues[1].start_frame == 100);
    CHECK(yse_dsp_file_stream_cues_get_cue_file(a, 2, file, sizeof file) == (dir / "b.wav").size());
    CHECK(std::string(file) == dir / "b.wav");
    CHECK(yse_dsp_file_stream_cues_get_cue_file(a, 3, file, sizeof file) == (dir / "a.wav").size());
    CHECK(yse_dsp_file_stream_cues_get_cue_file(a, 9, file, sizeof file) == 0u);
    CHECK(file[0] == '\0');

    CHECK(yse_dsp_file_stream_cues_remove(a, 9) == 0);
    CHECK(yse_dsp_file_stream_cues_remove(a, 2) == 1);
    CHECK(yse_dsp_file_stream_cues_close(a, (dir / "a.wav").c_str()) == 1u);
    CHECK(yse_dsp_file_stream_cues_get_file(a, file, sizeof file) == 0u);
    CHECK(yse_dsp_file_stream_cues_preload(share, 5, (dir / "b.wav").c_str(), 0.f, 0.f, 1.f, 0,
                                           0) == YSE_OK);
    CHECK(yse_dsp_file_stream_cues_get_count(again) == 1u); // the same table
    CHECK(yse_dsp_file_stream_cues_clear(a) == 1u);
    CHECK(yse_dsp_file_stream_cues_get_count(a) == 0u);

    // The last share frees the table, and its name with it.
    engine.reset();
    for (YseDspFileStreamCues* c : {a, again, found})
      yse_dsp_file_stream_cues_destroy(c);
    YseDspFileStreamCues* held = yse_dsp_file_stream_cues_find("capi_cues_1304");
    CHECK(held != nullptr); // `share` holds it
    yse_dsp_file_stream_cues_destroy(held);
    yse_dsp_file_stream_cues_destroy(share);
    CHECK(yse_dsp_file_stream_cues_find("capi_cues_1304") == nullptr);
    CHECK(DSP::fileStreamCues::find("capi_cues_1304") == nullptr);
    yse_dsp_file_stream_cues_destroy(unnamed1);
    yse_dsp_file_stream_cues_destroy(unnamed2);
    yse_dsp_file_stream_cues_destroy(nullptr);

    // NULL handles.
    CHECK(yse_dsp_file_stream_cues_share(nullptr) == nullptr);
    CHECK(yse_dsp_file_stream_cues_same(nullptr, nullptr) == 0);
    std::strcpy(name, "x");
    CHECK(yse_dsp_file_stream_cues_get_name(nullptr, name, sizeof name) == 0u);
    CHECK(name[0] == '\0');
    CHECK(yse_dsp_file_stream_cues_open(nullptr, "a") == YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_file_stream_cues_preload(nullptr, 2, nullptr, 0.f, 0.f, 1.f, 0, 0) ==
          YSE_ERR_INVALID_HANDLE);
    CHECK(yse_dsp_file_stream_cues_get_file(nullptr, file, sizeof file) == 0u);
    CHECK(yse_dsp_file_stream_cues_remove(nullptr, 2) == 0);
    CHECK(yse_dsp_file_stream_cues_close(nullptr, "a") == 0u);
    CHECK(yse_dsp_file_stream_cues_clear(nullptr) == 0u);
    CHECK(yse_dsp_file_stream_cues_get_cues(nullptr, cues, 3) == 0u);
    CHECK(yse_dsp_file_stream_cues_get_cue_file(nullptr, 2, file, sizeof file) == 0u);
    CHECK(yse_dsp_file_stream_cues_get_count(nullptr) == 0u);
    CHECK(yse_dsp_file_stream_cues_get_version(nullptr) == 0u);
  }

  TEST_CASE("c api streaming: a handle of another class, or NULL, is refused") {
    ScopedSampleRate rate(RATE);
    std::vector<float> o1(LENGTH, 9.f), o2(LENGTH, 9.f);
    float* outs[2] = {o1.data(), o2.data()};
    const float* ins[2] = {o1.data(), o2.data()};
    YseDspProcessor* filter = yse_dsp_one_pole_create();
    YseDspProcessor* player = yse_dsp_file_stream_player_create(2);
    YseDspProcessor* playlist = yse_dsp_file_playlist_create(2);
    YseDspProcessor* recorder = yse_dsp_file_recorder_create(2, 0);
    YseDspProcessor* sampler = yse_dsp_sfz_sampler_create(4);
    YseDspFileStreamCues* cues = yse_dsp_file_stream_cues_acquire(nullptr);
    char buf[16];
    unsigned id = 77;
    int value = 5;
    const int numbers[2] = {2, 3};
    const float cents[2] = {100.f, 1200.f};

    // Each class's functions, given NULL, the filter and every other class.
    auto refusesPlayer = [&](YseDspProcessor* w) {
      CHECK(yse_dsp_file_stream_player_set_channels(w, 1) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_stream_player_get_channels(w) == 0u);
      CHECK(yse_dsp_file_stream_player_open(w, "a.wav", &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_stream_player_close(w, nullptr, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_stream_player_preload(w, 2, nullptr, 0.f, 0.f, 1.f, 0, 0, &id) ==
            YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_stream_player_clear(w, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_stream_player_clear_cues(w, numbers, 2, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_stream_player_set_cue_list(w, cues, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_stream_player_sync(w, &id) == YSE_ERR_INVALID_HANDLE);
      std::strcpy(buf, "x");
      CHECK(yse_dsp_file_stream_player_get_file(w, buf, sizeof buf) == 0u);
      CHECK(buf[0] == '\0');
      CHECK(yse_dsp_file_stream_player_get_cue_list(w) == nullptr);
      yse_dsp_file_stream_player_collect(w);
      CHECK(yse_dsp_file_stream_player_get_release_pending(w) == 0);
      yse_dsp_file_stream_player_play(w, 1);
      yse_dsp_file_stream_player_play_list(w, numbers, 2);
      yse_dsp_file_stream_player_seek(w, 1.f, 2.f);
      yse_dsp_file_stream_player_stop(w);
      yse_dsp_file_stream_player_pause(w);
      yse_dsp_file_stream_player_resume(w);
      yse_dsp_file_stream_player_set_loop(w, 1);
      CHECK(yse_dsp_file_stream_player_get_loop(w) == 0);
      yse_dsp_file_stream_player_set_loop_one(w, 3);
      CHECK(yse_dsp_file_stream_player_get_loop_one(w) == 0);
      yse_dsp_file_stream_player_set_speed(w, 2.f);
      CHECK(yse_dsp_file_stream_player_get_speed(w) == 0.f);
      yse_dsp_file_stream_player_set_modout(w, 1);
      CHECK(yse_dsp_file_stream_player_get_modout(w) == 0);
      yse_dsp_file_stream_player_set_pitch_shift(w, 2.f);
      CHECK(yse_dsp_file_stream_player_get_pitch_shift(w) == 0.f);
      yse_dsp_file_stream_player_set_pitch_shift_cents(w, 5.f);
      CHECK(yse_dsp_file_stream_player_get_pitch_shift_cents(w) == 0.f);
      yse_dsp_file_stream_player_set_time_stretch(w, 1);
      CHECK(yse_dsp_file_stream_player_get_time_stretch(w) == 0);
      yse_dsp_file_stream_player_set_quality(w, YSE_DSP_PITCH_BEST);
      CHECK(yse_dsp_file_stream_player_get_quality(w) == YSE_DSP_PITCH_BASIC);
      CHECK(yse_dsp_file_stream_player_process(w, outs, 2, o1.data(), LENGTH) == 0u);
      CHECK(yse_dsp_file_stream_player_get_done(w) == 0);
      CHECK(yse_dsp_file_stream_player_get_looped(w) == 0u);
      CHECK(yse_dsp_file_stream_player_get_playing(w) == 0);
      CHECK(yse_dsp_file_stream_player_get_paused(w) == 0);
      CHECK(yse_dsp_file_stream_player_get_cue(w) == 0);
      CHECK(yse_dsp_file_stream_player_has_cue(w, 1) == 0);
      CHECK(yse_dsp_file_stream_player_get_stale(w) == 0);
    };
    auto refusesPlaylist = [&](YseDspProcessor* w) {
      CHECK(yse_dsp_file_playlist_set_channels(w, 1) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_get_channels(w) == 0u);
      CHECK(yse_dsp_file_playlist_append(w, "a.wav", 0, nullptr, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_remove(w, 1, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_clear(w, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_move(w, 1, 2, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_selection(w, 1, 0.f, 1.f, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_selection_ms(w, 1, 0.f, 1.f, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_clear_selection(w, 1, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_playlist_set_setting(w, 1, YSE_DSP_PLAYLIST_LOOP, 1.f, &id) ==
            YSE_ERR_INVALID_HANDLE);
      YseDspPlaylistClip clip{};
      CHECK(yse_dsp_file_playlist_get_clips(w, &clip, 1) == 0u);
      CHECK(yse_dsp_file_playlist_get_clip_file(w, 1, buf, sizeof buf) == 0u);
      CHECK(yse_dsp_file_playlist_get_clip_name(w, 1, buf, sizeof buf) == 0u);
      CHECK(yse_dsp_file_playlist_get_count(w) == 0u);
      CHECK(yse_dsp_file_playlist_get_version(w) == 0u);
      yse_dsp_file_playlist_collect(w);
      CHECK(yse_dsp_file_playlist_get_release_pending(w) == 0);
      yse_dsp_file_playlist_play(w, 1);
      yse_dsp_file_playlist_next(w);
      yse_dsp_file_playlist_stop(w);
      yse_dsp_file_playlist_pause(w);
      yse_dsp_file_playlist_resume(w);
      yse_dsp_file_playlist_set_loop(w, 1);
      CHECK(yse_dsp_file_playlist_get_loop(w) == 0);
      yse_dsp_file_playlist_set_speed(w, 2.f);
      CHECK(yse_dsp_file_playlist_get_speed(w) == 0.f);
      yse_dsp_file_playlist_set_pitch_shift(w, 2.f);
      CHECK(yse_dsp_file_playlist_get_pitch_shift(w) == 0.f);
      yse_dsp_file_playlist_set_pitch_shift_cents(w, 2.f);
      CHECK(yse_dsp_file_playlist_get_pitch_shift_cents(w) == 0.f);
      yse_dsp_file_playlist_set_time_stretch(w, 1);
      CHECK(yse_dsp_file_playlist_get_time_stretch(w) == 0);
      yse_dsp_file_playlist_set_quality(w, YSE_DSP_PITCH_GOOD);
      CHECK(yse_dsp_file_playlist_get_quality(w) == YSE_DSP_PITCH_BASIC);
      yse_dsp_file_playlist_set_report_progress(w, 1);
      CHECK(yse_dsp_file_playlist_get_report_progress(w) == 0);
      CHECK(yse_dsp_file_playlist_process(w, outs, 2, o1.data(), LENGTH) == 0u);
      CHECK(yse_dsp_file_playlist_get_started(w) == 0);
      CHECK(yse_dsp_file_playlist_get_done(w) == 0);
      CHECK(yse_dsp_file_playlist_get_looped(w) == 0);
      CHECK(yse_dsp_file_playlist_get_progress_due(w) == 0);
      CHECK(yse_dsp_file_playlist_get_progress(w) == 0.f);
      CHECK(yse_dsp_file_playlist_get_playing(w) == 0);
      CHECK(yse_dsp_file_playlist_get_paused(w) == 0);
      CHECK(yse_dsp_file_playlist_get_where(w) == 0.f);
    };
    auto refusesRecorder = [&](YseDspProcessor* w) {
      CHECK(yse_dsp_file_recorder_resize(w, 1, 0) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_recorder_get_inputs(w) == 0u);
      CHECK(yse_dsp_file_recorder_get_ring_frames(w) == 0u);
      yse_dsp_file_recorder_set_sample_type(w, YSE_DSP_RECORDER_FLOAT32);
      CHECK(yse_dsp_file_recorder_get_sample_type(w) == YSE_DSP_RECORDER_INT8);
      yse_dsp_file_recorder_set_byte_swap(w, 1);
      CHECK(yse_dsp_file_recorder_get_byte_swap(w) == 0);
      yse_dsp_file_recorder_set_file_channels(w, 3);
      CHECK(yse_dsp_file_recorder_get_file_channels(w) == 0u);
      yse_dsp_file_recorder_set_dither(w, YSE_DSP_RECORDER_DITHER_TRIANGULAR);
      CHECK(yse_dsp_file_recorder_get_dither(w) == YSE_DSP_RECORDER_DITHER_OFF);
      yse_dsp_file_recorder_set_quantization(w, YSE_DSP_RECORDER_FLOOR);
      CHECK(yse_dsp_file_recorder_get_quantization(w) == YSE_DSP_RECORDER_ROUND);
      yse_dsp_file_recorder_set_sort_loop(w, 1);
      CHECK(yse_dsp_file_recorder_get_sort_loop(w) == 0);
      CHECK(yse_dsp_file_recorder_open(w, "a.wav", YSE_DSP_RECORDER_FILE_AUTO, &id) ==
            YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_recorder_close(w, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_file_recorder_write(w) == 0u);
      CHECK(yse_dsp_file_recorder_get_file(w, buf, sizeof buf) == 0u);
      CHECK(yse_dsp_file_recorder_get_frames_written(w) == 0);
      CHECK(yse_dsp_file_recorder_get_open(w) == 0);
      CHECK(yse_dsp_file_recorder_get_pending(w) == 0);
      CHECK(yse_dsp_file_recorder_get_failures(w) == 0u);
      CHECK(yse_dsp_file_recorder_get_dropped(w) == 0u);
      yse_dsp_file_recorder_record(w, 1);
      yse_dsp_file_recorder_record_for(w, 10.f);
      yse_dsp_file_recorder_loop(w, 10.f);
      yse_dsp_file_recorder_set_begin_ramp(w, 5.f);
      CHECK(yse_dsp_file_recorder_get_begin_ramp(w) == 0.f);
      yse_dsp_file_recorder_set_end_ramp(w, 5.f);
      CHECK(yse_dsp_file_recorder_get_end_ramp(w) == 0.f);
      CHECK(yse_dsp_file_recorder_process(w, ins, 2, o1.data(), LENGTH) == 0u);
      CHECK(yse_dsp_file_recorder_get_recording(w) == 0);
    };
    auto refusesSampler = [&](YseDspProcessor* w) {
      CHECK(yse_dsp_sfz_sampler_load(w, "a.sfz", &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_sfz_sampler_reload(w, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_sfz_sampler_set_voices(w, 3, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_sfz_sampler_set_instrument(w, nullptr, nullptr, &id) == YSE_ERR_INVALID_HANDLE);
      CHECK(yse_dsp_sfz_sampler_get_file(w, buf, sizeof buf) == 0u);
      CHECK(yse_dsp_sfz_sampler_get_voices(w) == 0u);
      CHECK(yse_dsp_sfz_sampler_get_loaded(w) == 0);
      CHECK(yse_dsp_sfz_sampler_get_regions(w) == 0u);
      CHECK(yse_dsp_sfz_sampler_get_version(w) == 0u);
      yse_dsp_sfz_sampler_collect(w);
      CHECK(yse_dsp_sfz_sampler_get_collect_pending(w) == 0);
      yse_dsp_sfz_sampler_note_on(w, 60, 1.f);
      yse_dsp_sfz_sampler_note_off(w, 60);
      yse_dsp_sfz_sampler_set_sustain(w, 1);
      CHECK(yse_dsp_sfz_sampler_get_sustain(w) == 0);
      yse_dsp_sfz_sampler_set_controller(w, 1, 0.5f);
      CHECK(yse_dsp_sfz_sampler_get_controller(w, 1) == 0.f);
      yse_dsp_sfz_sampler_set_pitch_bend(w, 0.5f);
      CHECK(yse_dsp_sfz_sampler_get_pitch_bend(w) == 0.f);
      yse_dsp_sfz_sampler_all_notes_off(w);
      yse_dsp_sfz_sampler_all_sound_off(w);
      yse_dsp_sfz_sampler_midi(w, 0x90, 60, 100);
      yse_dsp_sfz_sampler_set_volume(w, -6.f);
      CHECK(yse_dsp_sfz_sampler_get_volume(w) == 0.f);
      yse_dsp_sfz_sampler_set_offline(w, 1);
      CHECK(yse_dsp_sfz_sampler_get_offline(w) == 0);
      yse_dsp_sfz_sampler_set_base(w, 415.f);
      CHECK(yse_dsp_sfz_sampler_get_base(w) == 0.f);
      yse_dsp_sfz_sampler_set_reference(w, 57);
      CHECK(yse_dsp_sfz_sampler_get_reference(w) == 0);
      yse_dsp_sfz_sampler_set_middle(w, 62);
      CHECK(yse_dsp_sfz_sampler_get_middle(w) == 0);
      CHECK(yse_dsp_sfz_sampler_set_scale(w, cents, 2) == 0);
      CHECK(yse_dsp_sfz_sampler_get_scale_size(w) == 0u);
      CHECK(yse_dsp_sfz_sampler_pitch(w, 69) == 0.f);
      CHECK(yse_dsp_sfz_sampler_process(w, o1.data(), o2.data(), LENGTH) == 0u);
      CHECK(yse_dsp_sfz_sampler_get_active(w) == 0u);
    };
    auto refusesTasks = [&](YseDspProcessor* w) {
      CHECK(yse_dsp_file_task_poll(w, 1, &value) == YSE_DSP_FILE_TASK_UNKNOWN);
      CHECK(yse_dsp_file_task_pending(w) == 0u);
      CHECK(yse_dsp_file_task_dropped(w) == 0u);
      CHECK(yse_dsp_file_task_failed(w) == 0u);
    };

    for (YseDspProcessor* w :
         {static_cast<YseDspProcessor*>(nullptr), filter, playlist, recorder, sampler})
      refusesPlayer(w);
    for (YseDspProcessor* w :
         {static_cast<YseDspProcessor*>(nullptr), filter, player, recorder, sampler})
      refusesPlaylist(w);
    for (YseDspProcessor* w :
         {static_cast<YseDspProcessor*>(nullptr), filter, player, playlist, sampler})
      refusesRecorder(w);
    for (YseDspProcessor* w :
         {static_cast<YseDspProcessor*>(nullptr), filter, player, playlist, recorder})
      refusesSampler(w);
    for (YseDspProcessor* w : {static_cast<YseDspProcessor*>(nullptr), filter})
      refusesTasks(w);
    CHECK(id == 77u); // no task was made
    CHECK(value == 5);
    CHECK(o1[0] == 9.f); // nothing written by a refused call
    CHECK(o2[0] == 9.f);
    for (YseDspProcessor* p : {player, playlist, recorder, sampler}) {
      CHECK(yse_dsp_file_task_pending(p) == 0u);
      CHECK(yse_dsp_file_task_dropped(p) == 0u);
    }

    // NULL arguments of the right class.
    CHECK(yse_dsp_file_stream_player_open(player, nullptr, &id) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_file_stream_player_clear_cues(player, nullptr, 2, &id) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_file_playlist_append(playlist, nullptr, 0, nullptr, &id) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_file_playlist_set_setting(playlist, 1, static_cast<YseDspPlaylistSetting>(6), 1.f,
                                            &id) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_file_recorder_open(recorder, nullptr, YSE_DSP_RECORDER_FILE_AUTO, &id) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_file_recorder_open(recorder, "a.wav", static_cast<YseDspRecorderFileType>(9),
                                     &id) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sfz_sampler_load(sampler, nullptr, &id) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(yse_dsp_sfz_sampler_set_instrument(sampler, nullptr, nullptr, &id) ==
          YSE_ERR_INVALID_ARGUMENT);
    CHECK(id == 77u);
    CHECK(yse_dsp_file_stream_player_process(player, nullptr, 2, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_file_playlist_process(playlist, nullptr, 2, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_file_recorder_process(recorder, nullptr, 2, nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_sfz_sampler_process(sampler, o1.data(), nullptr, LENGTH) == 0u);
    CHECK(yse_dsp_sfz_sampler_process(sampler, nullptr, o2.data(), LENGTH) == 0u);
    CHECK(yse_dsp_sfz_sampler_set_scale(sampler, nullptr, 2) == 0);
    CHECK(o1[0] == 9.f);
    CHECK(o2[0] == 9.f);
    // No arrays at all is a valid call that writes nothing.
    CHECK(yse_dsp_file_stream_player_process(player, nullptr, 0, nullptr, LENGTH) == LENGTH);
    CHECK(yse_dsp_file_playlist_process(playlist, nullptr, 0, nullptr, LENGTH) == LENGTH);
    CHECK(yse_dsp_file_recorder_process(recorder, nullptr, 0, nullptr, LENGTH) == LENGTH);
    CHECK(yse_dsp_file_task_poll(player, 0, &value) == YSE_DSP_FILE_TASK_UNKNOWN);
    CHECK(yse_dsp_file_task_poll(player, 12345, &value) == YSE_DSP_FILE_TASK_UNKNOWN);

    // The scala helpers.
    float c = 0.f;
    CHECK(yse_dsp_sfz_scala_pitch(nullptr, 3, &c) == 0);
    CHECK(yse_dsp_sfz_scala_pitch("3/2", 3, nullptr) == 0);
    CHECK(yse_dsp_sfz_scala_degrees(nullptr, &c, 1) == 0u);
    CHECK(yse_dsp_sfz_scala_degrees("t\n1\n100.0\n", nullptr, 1) == 0u);

    yse_dsp_file_stream_cues_destroy(cues);
    for (YseDspProcessor* p : {filter, player, playlist, recorder, sampler})
      yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api streaming: setters and getters round-trip") {
    ScopedSampleRate rate(RATE);
    SUBCASE("fileStreamPlayer") {
      YseDspProcessor* p = yse_dsp_file_stream_player_create(0);
      CHECK(yse_dsp_file_stream_player_get_channels(p) == 1u); // held at 1
      yse_dsp_processor_destroy(p);
      p = yse_dsp_file_stream_player_create(1000);
      CHECK(yse_dsp_file_stream_player_get_channels(p) == YSE_DSP_STREAM_MAX_CHANNELS);
      CHECK(yse_dsp_file_stream_player_set_channels(p, 3) == YSE_OK);
      CHECK(yse_dsp_file_stream_player_get_channels(p) == 3u);
      CHECK(yse_dsp_file_stream_player_get_loop(p) == 0);
      yse_dsp_file_stream_player_set_loop(p, 7);
      CHECK(yse_dsp_file_stream_player_get_loop(p) == 1);
      yse_dsp_file_stream_player_set_loop_one(p, 4);
      CHECK(yse_dsp_file_stream_player_get_loop_one(p) == 4);
      CHECK(yse_dsp_file_stream_player_get_speed(p) == 1.f);
      yse_dsp_file_stream_player_set_speed(p, -0.5f);
      CHECK(yse_dsp_file_stream_player_get_speed(p) == -0.5f);
      yse_dsp_file_stream_player_set_speed(p, NaN);
      CHECK(yse_dsp_file_stream_player_get_speed(p) == 0.f);
      yse_dsp_file_stream_player_set_modout(p, 1);
      CHECK(yse_dsp_file_stream_player_get_modout(p) == 1);
      CHECK(yse_dsp_file_stream_player_get_pitch_shift(p) == 1.f);
      yse_dsp_file_stream_player_set_pitch_shift(p, 1.5f);
      yse_dsp_file_stream_player_set_pitch_shift(p, -1.f);
      CHECK(yse_dsp_file_stream_player_get_pitch_shift(p) == 1.5f);
      yse_dsp_file_stream_player_set_pitch_shift_cents(p, 25.f);
      yse_dsp_file_stream_player_set_pitch_shift_cents(p, NaN);
      CHECK(yse_dsp_file_stream_player_get_pitch_shift_cents(p) == 25.f);
      yse_dsp_file_stream_player_set_time_stretch(p, 1);
      CHECK(yse_dsp_file_stream_player_get_time_stretch(p) == 1);
      CHECK(yse_dsp_file_stream_player_get_quality(p) == YSE_DSP_PITCH_BASIC);
      yse_dsp_file_stream_player_set_quality(p, YSE_DSP_PITCH_BETTER);
      yse_dsp_file_stream_player_set_quality(p, static_cast<YseDspPitchQuality>(4));
      yse_dsp_file_stream_player_set_quality(p, static_cast<YseDspPitchQuality>(-1));
      CHECK(yse_dsp_file_stream_player_get_quality(p) == YSE_DSP_PITCH_BETTER);
      CHECK(yse_dsp_file_stream_player_get_release_pending(p) == 0);
      CHECK(yse_dsp_file_stream_player_get_stale(p) == 0);
      char buf[8] = "x";
      CHECK(yse_dsp_file_stream_player_get_file(p, buf, sizeof buf) == 0u);
      CHECK(buf[0] == '\0');
      YseDspFileStreamCues* own = yse_dsp_file_stream_player_get_cue_list(p);
      REQUIRE(own != nullptr);
      CHECK(yse_dsp_file_stream_cues_get_name(own, nullptr, 0) == 0u); // its own, unnamed
      yse_dsp_file_stream_cues_destroy(own);
      yse_dsp_processor_destroy(p);
    }
    SUBCASE("filePlaylist") {
      YseDspProcessor* p = yse_dsp_file_playlist_create(2);
      CHECK(yse_dsp_file_playlist_get_channels(p) == 2u);
      CHECK(yse_dsp_file_playlist_set_channels(p, 1) == YSE_OK);
      CHECK(yse_dsp_file_playlist_get_channels(p) == 1u);
      yse_dsp_file_playlist_set_loop(p, 1);
      CHECK(yse_dsp_file_playlist_get_loop(p) == 1);
      CHECK(yse_dsp_file_playlist_get_speed(p) == 1.f);
      yse_dsp_file_playlist_set_speed(p, 0.5f);
      yse_dsp_file_playlist_set_speed(p, NaN);
      CHECK(yse_dsp_file_playlist_get_speed(p) == 0.5f);
      yse_dsp_file_playlist_set_pitch_shift(p, 2.f);
      yse_dsp_file_playlist_set_pitch_shift(p, 0.f);
      CHECK(yse_dsp_file_playlist_get_pitch_shift(p) == 2.f);
      yse_dsp_file_playlist_set_pitch_shift_cents(p, -10.f);
      CHECK(yse_dsp_file_playlist_get_pitch_shift_cents(p) == -10.f);
      yse_dsp_file_playlist_set_time_stretch(p, 1);
      CHECK(yse_dsp_file_playlist_get_time_stretch(p) == 1);
      yse_dsp_file_playlist_set_quality(p, YSE_DSP_PITCH_BEST);
      yse_dsp_file_playlist_set_quality(p, static_cast<YseDspPitchQuality>(9));
      CHECK(yse_dsp_file_playlist_get_quality(p) == YSE_DSP_PITCH_BEST);
      yse_dsp_file_playlist_set_report_progress(p, 1);
      CHECK(yse_dsp_file_playlist_get_report_progress(p) == 1);
      CHECK(yse_dsp_file_playlist_get_count(p) == 0u);
      CHECK(yse_dsp_file_playlist_get_clips(p, nullptr, 0) == 0u);
      CHECK(yse_dsp_file_playlist_get_version(p) == 0u);
      yse_dsp_processor_destroy(p);
    }
    SUBCASE("fileRecorder") {
      YseDspProcessor* p = yse_dsp_file_recorder_create(3, 0);
      CHECK(yse_dsp_file_recorder_get_inputs(p) == 3u);
      CHECK(yse_dsp_file_recorder_get_ring_frames(p) == YSE_DSP_FILE_RECORDER_DEFAULT_RING);
      CHECK(yse_dsp_file_recorder_resize(p, 2, 10) == YSE_OK);
      CHECK(yse_dsp_file_recorder_get_inputs(p) == 2u);
      CHECK(yse_dsp_file_recorder_get_ring_frames(p) == YSE_DSP_FILE_RECORDER_MIN_RING);
      CHECK(yse_dsp_file_recorder_get_sample_type(p) == YSE_DSP_RECORDER_INT16);
      yse_dsp_file_recorder_set_sample_type(p, YSE_DSP_RECORDER_ALAW);
      yse_dsp_file_recorder_set_sample_type(p, static_cast<YseDspRecorderSampleType>(8));
      CHECK(yse_dsp_file_recorder_get_sample_type(p) == YSE_DSP_RECORDER_ALAW);
      yse_dsp_file_recorder_set_byte_swap(p, 1);
      CHECK(yse_dsp_file_recorder_get_byte_swap(p) == 1);
      yse_dsp_file_recorder_set_file_channels(p, 1000);
      CHECK(yse_dsp_file_recorder_get_file_channels(p) == YSE_DSP_FILE_RECORDER_MAX_CHANNELS);
      yse_dsp_file_recorder_set_dither(p, YSE_DSP_RECORDER_DITHER_NOISE_SHAPED);
      yse_dsp_file_recorder_set_dither(p, static_cast<YseDspRecorderDither>(3));
      CHECK(yse_dsp_file_recorder_get_dither(p) == YSE_DSP_RECORDER_DITHER_NOISE_SHAPED);
      yse_dsp_file_recorder_set_quantization(p, YSE_DSP_RECORDER_FLOOR);
      yse_dsp_file_recorder_set_quantization(p, static_cast<YseDspRecorderQuantize>(2));
      CHECK(yse_dsp_file_recorder_get_quantization(p) == YSE_DSP_RECORDER_FLOOR);
      yse_dsp_file_recorder_set_sort_loop(p, 1);
      CHECK(yse_dsp_file_recorder_get_sort_loop(p) == 1);
      yse_dsp_file_recorder_set_begin_ramp(p, 12.f);
      CHECK(yse_dsp_file_recorder_get_begin_ramp(p) == 12.f);
      yse_dsp_file_recorder_set_end_ramp(p, -3.f);
      CHECK(yse_dsp_file_recorder_get_end_ramp(p) == 0.f);
      CHECK(yse_dsp_file_recorder_get_open(p) == 0);
      CHECK(yse_dsp_file_recorder_get_pending(p) == 0);
      CHECK(yse_dsp_file_recorder_get_recording(p) == 0);
      yse_dsp_processor_destroy(p);
    }
    SUBCASE("sfzSampler") {
      YseDspProcessor* p = yse_dsp_sfz_sampler_create(0);
      CHECK(yse_dsp_sfz_sampler_get_voices(p) == 1u);
      yse_dsp_processor_destroy(p);
      p = yse_dsp_sfz_sampler_create(YSE_DSP_SFZ_DEFAULT_VOICES);
      CHECK(yse_dsp_sfz_sampler_get_voices(p) == YSE_DSP_SFZ_DEFAULT_VOICES);
      yse_dsp_sfz_sampler_set_sustain(p, 1);
      CHECK(yse_dsp_sfz_sampler_get_sustain(p) == 1);
      yse_dsp_sfz_sampler_set_pitch_bend(p, 3.f);
      CHECK(yse_dsp_sfz_sampler_get_pitch_bend(p) == 1.f);
      yse_dsp_sfz_sampler_set_volume(p, -6.f);
      CHECK(yse_dsp_sfz_sampler_get_volume(p) == -6.f);
      CHECK(yse_dsp_sfz_sampler_get_offline(p) == 0);
      yse_dsp_sfz_sampler_set_offline(p, 1);
      CHECK(yse_dsp_sfz_sampler_get_offline(p) == 1);
      yse_dsp_sfz_sampler_set_offline(p, 0);
      CHECK(yse_dsp_sfz_sampler_get_offline(p) == 0);
      CHECK(yse_dsp_sfz_sampler_get_base(p) == 440.f);
      yse_dsp_sfz_sampler_set_base(p, 415.f);
      yse_dsp_sfz_sampler_set_base(p, -1.f);
      CHECK(yse_dsp_sfz_sampler_get_base(p) == 415.f);
      CHECK(yse_dsp_sfz_sampler_get_reference(p) == 69);
      yse_dsp_sfz_sampler_set_reference(p, 57);
      CHECK(yse_dsp_sfz_sampler_get_reference(p) == 57);
      CHECK(yse_dsp_sfz_sampler_get_middle(p) == 60);
      yse_dsp_sfz_sampler_set_middle(p, 62);
      CHECK(yse_dsp_sfz_sampler_get_middle(p) == 62);
      CHECK(yse_dsp_sfz_sampler_pitch(p, 57) == doctest::Approx(415.f));
      const float cents[3] = {200.f, 700.f, 1200.f};
      CHECK(yse_dsp_sfz_sampler_set_scale(p, cents, 3) == 1);
      CHECK(yse_dsp_sfz_sampler_get_scale_size(p) == 3u);
      // The pitch matches the engine's tuning with the same settings.
      DSP::sfzSampler e;
      e.base(415.f).reference(57).middle(62).scale(cents, 3);
      for (int k : {40, 57, 62, 63, 64, 75, 90})
        CHECK(Same(yse_dsp_sfz_sampler_pitch(p, k), e.pitch(k)));
      CHECK(yse_dsp_sfz_sampler_set_scale(p, nullptr, 0) == 1);
      CHECK(yse_dsp_sfz_sampler_get_scale_size(p) == 0u);
      CHECK(yse_dsp_sfz_sampler_get_loaded(p) == 0);
      CHECK(yse_dsp_sfz_sampler_get_regions(p) == 0u);
      CHECK(yse_dsp_sfz_sampler_get_version(p) == 0u);
      CHECK(yse_dsp_sfz_sampler_get_collect_pending(p) == 0);

      float c = 0.f;
      CHECK(yse_dsp_sfz_scala_pitch("3/2", 3, &c) == 1);
      float e3 = 0.f;
      REQUIRE(DSP::sfzSampler::scalaPitch("3/2", 3, e3));
      CHECK(Same(c, e3));
      CHECK(yse_dsp_sfz_scala_pitch("abc", 3, &c) == 0);
      const char* scl = "! a scale\ntitle\n3\n100.0\n5/4\n2/1\n";
      CHECK(yse_dsp_sfz_scala_degrees(scl, nullptr, 0) == 3u);
      float degrees[3] = {-1.f, -1.f, -1.f};
      CHECK(yse_dsp_sfz_scala_degrees(scl, degrees, 2) == 3u); // the size, two written
      CHECK(degrees[0] == doctest::Approx(100.f));
      CHECK(degrees[2] == -1.f);
      CHECK(yse_dsp_sfz_scala_degrees(scl, degrees, 3) == 3u);
      CHECK(degrees[2] == doctest::Approx(1200.f));
      CHECK(yse_dsp_sfz_scala_degrees("title\nmany\n", degrees, 3) == 0u);
      yse_dsp_processor_destroy(p);
    }
  }

  TEST_CASE("c api streaming: a task reports its result once; failures and refusals are "
            "counted; tasks run in order") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_tasks_1304");
    WriteRamp(dir / "a.wav", 1000);
    YseDspProcessor* p = yse_dsp_file_playlist_create(1);

    // A result once, then UNKNOWN.
    unsigned id = 0;
    REQUIRE(yse_dsp_file_playlist_append(p, (dir / "a.wav").c_str(), 0, "first", &id) == YSE_OK);
    CHECK(id != 0u);
    int value = 0;
    CHECK(Wait(p, id, &value) == YSE_DSP_FILE_TASK_DONE);
    CHECK(value == 1); // the clip's number
    CHECK(yse_dsp_file_task_poll(p, id, &value) == YSE_DSP_FILE_TASK_UNKNOWN);
    CHECK(yse_dsp_file_task_pending(p) == 0u);
    CHECK(yse_dsp_file_playlist_get_count(p) == 1u);

    // A refused engine call is FAILED, and counted.
    unsigned bad = 0;
    REQUIRE(yse_dsp_file_playlist_append(p, (dir / "missing.wav").c_str(), 0, nullptr, &bad) ==
            YSE_OK);
    CHECK(bad != id);
    value = 9;
    CHECK(Wait(p, bad, &value) == YSE_DSP_FILE_TASK_FAILED);
    CHECK(value == 0);
    CHECK(yse_dsp_file_task_failed(p) == 1u);
    CHECK(yse_dsp_file_task_dropped(p) == 0u);

    // Held on the background thread, the tasks wait: CAPACITY of them, and
    // the next is refused and counted.
    gateJob gate;
    gate.hold();
    std::vector<unsigned> ids(YSE_DSP_FILE_TASK_CAPACITY);
    for (unsigned k = 0; k < YSE_DSP_FILE_TASK_CAPACITY; ++k) {
      const std::string name = "clip" + std::to_string(k);
      REQUIRE(yse_dsp_file_playlist_append(p, (dir / "a.wav").c_str(), 1, name.c_str(), &ids[k]) ==
              YSE_OK);
    }
    CHECK(yse_dsp_file_task_pending(p) == YSE_DSP_FILE_TASK_CAPACITY);
    for (unsigned k : ids)
      CHECK(yse_dsp_file_task_poll(p, k, nullptr) == YSE_DSP_FILE_TASK_PENDING);
    unsigned refused = 77;
    CHECK(yse_dsp_file_playlist_clear(p, &refused) == YSE_ERR_GENERIC);
    CHECK(refused == 77u);
    CHECK(yse_dsp_file_task_dropped(p) == 1u);
    gate.release();

    // In submission order: each appended at place 1, so the last is first.
    for (unsigned k : ids)
      CHECK(Wait(p, k, &value) == YSE_DSP_FILE_TASK_DONE);
    CHECK(yse_dsp_file_playlist_get_count(p) == 1u + YSE_DSP_FILE_TASK_CAPACITY);
    char name[16];
    for (unsigned k = 0; k < YSE_DSP_FILE_TASK_CAPACITY; ++k) {
      yse_dsp_file_playlist_get_clip_name(p, static_cast<int>(YSE_DSP_FILE_TASK_CAPACITY - k), name,
                                          sizeof name);
      CHECK(std::string(name) == "clip" + std::to_string(k));
    }
    yse_dsp_file_playlist_get_clip_name(p, 1 + YSE_DSP_FILE_TASK_CAPACITY, name, sizeof name);
    CHECK(std::string(name) == "first");

    // A finished task holds its slot until its result is taken.
    for (unsigned k = 0; k < YSE_DSP_FILE_TASK_CAPACITY; ++k)
      REQUIRE(yse_dsp_file_playlist_selection(p, 1, 0.f, 0.5f, &ids[k]) == YSE_OK);
    REQUIRE(Until([&] { return yse_dsp_file_task_pending(p) == 0u; }));
    CHECK(yse_dsp_file_playlist_selection(p, 1, 0.f, 0.5f, &id) == YSE_ERR_GENERIC);
    CHECK(yse_dsp_file_task_dropped(p) == 2u);
    for (unsigned k : ids)
      CHECK(yse_dsp_file_task_poll(p, k, nullptr) == YSE_DSP_FILE_TASK_DONE);

    // A detached task frees its slot when it finishes: many more than the
    // slots, one after the other.
    for (int k = 0; k < 3 * static_cast<int>(YSE_DSP_FILE_TASK_CAPACITY); ++k) {
      REQUIRE(yse_dsp_file_playlist_set_setting(p, 1, YSE_DSP_PLAYLIST_SPEED,
                                                1.f + static_cast<float>(k), nullptr) == YSE_OK);
      REQUIRE(Until([&] { return yse_dsp_file_task_pending(p) == 0u; }));
    }
    YseDspPlaylistClip clip{};
    REQUIRE(yse_dsp_file_playlist_get_clips(p, &clip, 1) == 1u + YSE_DSP_FILE_TASK_CAPACITY);
    CHECK(clip.settings[YSE_DSP_PLAYLIST_SPEED] ==
          1.f + static_cast<float>(3 * YSE_DSP_FILE_TASK_CAPACITY - 1));
    // A detached failure is counted too.
    REQUIRE(yse_dsp_file_playlist_remove(p, 99, nullptr) == YSE_OK);
    REQUIRE(Until([&] { return yse_dsp_file_task_failed(p) == 2u; }));
    CHECK(yse_dsp_file_task_dropped(p) == 2u);
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api streaming: destroy fails the tasks that wait, and waits for the one that "
            "runs") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_destroy_1304");
    WriteRamp(dir / "a.wav", 1000);
    YseDspFileStreamCues* table = yse_dsp_file_stream_cues_acquire(nullptr);

    SUBCASE("a queued task never runs") {
      // The background thread is held, a preload into the shared table
      // waits behind it, and the job holding the thread destroys the player
      // once released: the destroy reaches the queued task before it ran.
      YseDspProcessor* p = yse_dsp_file_stream_player_create(1);
      Done(p, [&](unsigned* id) { return yse_dsp_file_stream_player_set_cue_list(p, table, id); });
      gateJob gate;
      gate.then = [&] { yse_dsp_processor_destroy(p); };
      gate.hold();
      unsigned id = 0;
      REQUIRE(yse_dsp_file_stream_player_preload(p, 2, (dir / "a.wav").c_str(), 0.f, 0.f, 1.f, 0, 0,
                                                 &id) == YSE_OK);
      gate.release();
      CHECK(yse_dsp_file_stream_cues_get_count(table) == 0u); // the preload did not run
    }
    SUBCASE("a destroy on another thread waits") {
      YseDspProcessor* p = yse_dsp_file_stream_player_create(1);
      gateJob gate;
      gate.hold();
      for (int k = 0; k < 3; ++k)
        REQUIRE(yse_dsp_file_stream_player_preload(p, 2 + k, (dir / "a.wav").c_str(), 0.f, 0.f, 1.f,
                                                   0, 0, nullptr) == YSE_OK);
      std::atomic<bool> destroyed{false};
      std::thread control([&] {
        yse_dsp_processor_destroy(p);
        destroyed.store(true);
      });
      // Run or skipped, the tasks never outlive the player (ASan would see a
      // task that touched a freed player).
      gate.release();
      control.join();
      CHECK(destroyed.load());
      Drain();
    }
    yse_dsp_file_stream_cues_destroy(table);
  }

  TEST_CASE("c api streaming: the player's tasks and blocks match the engine class") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_player_1304");
    WriteRamp(dir / "a.wav", 1000, 2);
    WriteRamp(dir / "b.wav", 600, 1);
    YseDspProcessor* p = yse_dsp_file_stream_player_create(2);
    DSP::fileStreamPlayer e(2);

    // Opening: a task here, a call there.
    unsigned id = 0;
    REQUIRE(yse_dsp_file_stream_player_open(p, (dir / "missing.wav").c_str(), &id) == YSE_OK);
    CHECK(Wait(p, id) == YSE_DSP_FILE_TASK_FAILED);
    Done(p, [&](unsigned* t) {
      return yse_dsp_file_stream_player_open(p, (dir / "a.wav").c_str(), t);
    });
    REQUIRE(e.open(dir / "a.wav"));
    Done(p, [&](unsigned* t) {
      return yse_dsp_file_stream_player_preload(p, 2, nullptr, 100.f, 150.f, 1.f, 0, 0, t);
    });
    REQUIRE(e.preload(2, "", 100.f, 150.f));
    Done(p, [&](unsigned* t) {
      return yse_dsp_file_stream_player_preload(p, 3, (dir / "b.wav").c_str(), 0.f, 0.f, 1.f, 0, 0,
                                                t);
    });
    REQUIRE(e.preload(3, dir / "b.wav"));
    char file[512];
    CHECK(yse_dsp_file_stream_player_get_file(p, file, sizeof file) == (dir / "a.wav").size());
    CHECK(std::string(file) == dir / "a.wav");

    // The open file to its end, across calls that span several blocks.
    CheckPlayed(Bridge(p, LENGTH), Engine(e, LENGTH));
    CHECK(yse_dsp_file_stream_player_has_cue(p, 1) == 1);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 3) == 1);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 4) == 0);
    yse_dsp_file_stream_player_play(p, 1);
    e.play(1);
    for (int call = 0; call < 3; ++call) {
      INFO("call " << call);
      const played c = Bridge(p, LENGTH);
      const played r = Engine(e, LENGTH);
      CheckPlayed(c, r);
      if (call == 0) {
        CHECK(Moves(c.a));
        CHECK(yse_dsp_file_stream_player_get_playing(p) == 1);
        CHECK(yse_dsp_file_stream_player_get_cue(p) == 1);
      }
      if (call == 1) CHECK(c.done); // the end, in a block inside the call
      if (call == 2) CHECK_FALSE(c.done);
    }
    CHECK(yse_dsp_file_stream_player_get_playing(p) == 0);

    // A looping cue: every loop of the call counted.
    yse_dsp_file_stream_player_set_loop(p, 1);
    e.loop(true);
    yse_dsp_file_stream_player_play(p, 2);
    e.play(2);
    const played loopC = Bridge(p, 10 * BLOCK);
    const played loopE = Engine(e, 10 * BLOCK);
    CheckPlayed(loopC, loopE);
    CHECK(loopC.looped >= 20u);

    // A list, a seek and the settings, with pause and resume.
    yse_dsp_file_stream_player_set_loop(p, 0);
    e.loop(false);
    const int list[2] = {3, 2};
    // From here on the cues read from disk as they go (cue 2 fades out when
    // cue 3 starts, is cut, and reads its start again before the list plays
    // it; a seek reads from its start), so both players are stepped a block
    // at a time with the disk state the same on both sides (issue #1307).
    yse_dsp_file_stream_player_play_list(p, list, 2);
    e.play(list, 2);
    const played listed = Stepped(p, e, 8);
    CHECK(listed.done); // cue 3, then cue 2's 50 ms, then the end of the list
    yse_dsp_file_stream_player_play_list(p, list, 2);
    e.play(list, 2);
    (void)Stepped(p, e, 2);
    yse_dsp_file_stream_player_pause(p);
    e.pause();
    (void)Stepped(p, e, 3);
    CHECK(yse_dsp_file_stream_player_get_paused(p) == (e.paused() ? 1 : 0));
    CHECK(yse_dsp_file_stream_player_get_paused(p) == 1);
    yse_dsp_file_stream_player_resume(p);
    e.resume();
    (void)Stepped(p, e, 6);
    yse_dsp_file_stream_player_seek(p, 200.f, 900.f);
    e.seek(200.f, 900.f);
    const played sought = Stepped(p, e, 4);
    CHECK(Moves(sought.position));
    yse_dsp_file_stream_player_set_modout(p, 1);
    e.modout(true);
    yse_dsp_file_stream_player_set_speed(p, 0.75f);
    e.speed(0.75f);
    yse_dsp_file_stream_player_play(p, 3); // mono: modout repeats it on output 1
    e.play(3);
    const played mod = Stepped(p, e, 6);
    // Once the stereo cue it replaced has faded out (200 samples), both
    // outputs play the mono file.
    CheckSame(std::vector<float>(mod.a.begin() + 300, mod.a.end()),
              std::vector<float>(mod.b.begin() + 300, mod.b.end()));
    CHECK(Moves(mod.a));
    yse_dsp_file_stream_player_stop(p);
    e.stop();
    const played stopped = Stepped(p, e, 3);
    CHECK(stopped.done);

    // Cues are cleared and closed by tasks too.
    const int gone[1] = {3};
    Done(p, [&](unsigned* t) { return yse_dsp_file_stream_player_clear_cues(p, gone, 1, t); });
    (void)Bridge(p, BLOCK);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 3) == 0);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 2) == 1);
    Done(p, [&](unsigned* t) { return yse_dsp_file_stream_player_clear(p, t); });
    (void)Bridge(p, BLOCK);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 2) == 0);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 1) == 1);
    Done(p, [&](unsigned* t) { return yse_dsp_file_stream_player_close(p, nullptr, t); });
    REQUIRE(yse_dsp_file_stream_player_close(p, nullptr, &id) == YSE_OK);
    CHECK(Wait(p, id) == YSE_DSP_FILE_TASK_FAILED); // nothing left to close
    (void)Bridge(p, BLOCK);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 1) == 0);
    CHECK(yse_dsp_file_stream_player_get_file(p, file, sizeof file) == 0u);

    // What the audio side let go is freed by the background job the block
    // queued, without a collect.
    REQUIRE(Until([&] { return yse_dsp_file_stream_player_get_release_pending(p) == 0; }));
    yse_dsp_file_stream_player_collect(p);
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api streaming: a shared cue table, followed by sync") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_sync_1304");
    WriteRamp(dir / "a.wav", 1000);
    YseDspFileStreamCues* table = yse_dsp_file_stream_cues_acquire("capi_sync_1304");
    REQUIRE(yse_dsp_file_stream_cues_preload(table, 2, (dir / "a.wav").c_str(), 0.f, 100.f, 1.f, 0,
                                             0) == YSE_OK);
    YseDspProcessor* p = yse_dsp_file_stream_player_create(1);
    Done(p, [&](unsigned* t) { return yse_dsp_file_stream_player_set_cue_list(p, table, t); });
    YseDspFileStreamCues* in_use = yse_dsp_file_stream_player_get_cue_list(p);
    CHECK(yse_dsp_file_stream_cues_same(in_use, table) == 1);
    yse_dsp_file_stream_cues_destroy(in_use);
    (void)yse_dsp_file_stream_player_process(p, nullptr, 0, nullptr, BLOCK);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 2) == 1);
    CHECK(yse_dsp_file_stream_player_get_stale(p) == 0);

    // The table is edited elsewhere: the player is stale until it syncs.
    REQUIRE(yse_dsp_file_stream_cues_preload(table, 3, (dir / "a.wav").c_str(), 500.f, 0.f, 1.f, 0,
                                             0) == YSE_OK);
    (void)yse_dsp_file_stream_player_process(p, nullptr, 0, nullptr, BLOCK);
    CHECK(yse_dsp_file_stream_player_get_stale(p) == 1);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 3) == 0);
    Done(p, [&](unsigned* t) { return yse_dsp_file_stream_player_sync(p, t); });
    (void)yse_dsp_file_stream_player_process(p, nullptr, 0, nullptr, BLOCK);
    CHECK(yse_dsp_file_stream_player_get_stale(p) == 0);
    CHECK(yse_dsp_file_stream_player_has_cue(p, 3) == 1);

    // The player holds its own share: the table outlives the handle.
    yse_dsp_file_stream_cues_destroy(table);
    YseDspFileStreamCues* found = yse_dsp_file_stream_cues_find("capi_sync_1304");
    CHECK(found != nullptr);
    yse_dsp_file_stream_cues_destroy(found);
    // A table of its own again: the old one goes once the block has let go of
    // the streams that name it and they are collected.
    Done(p, [&](unsigned* t) { return yse_dsp_file_stream_player_set_cue_list(p, nullptr, t); });
    (void)yse_dsp_file_stream_player_process(p, nullptr, 0, nullptr, BLOCK);
    yse_dsp_file_stream_player_collect(p);
    CHECK(yse_dsp_file_stream_cues_find("capi_sync_1304") == nullptr);
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api streaming: the playlist's tasks and blocks match the engine class") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_playlist_1304");
    WriteRamp(dir / "a.wav", 1000, 2);
    WriteRamp(dir / "b.wav", 800, 1);
    YseDspProcessor* p = yse_dsp_file_playlist_create(2);
    DSP::filePlaylist e(2);
    yse_dsp_file_playlist_set_report_progress(p, 1);
    e.reportProgress(true);

    CHECK(Done(p, [&](unsigned* t) {
            return yse_dsp_file_playlist_append(p, (dir / "a.wav").c_str(), 0, nullptr, t);
          }) == 1);
    CHECK(e.append(dir / "a.wav") == 1);
    CHECK(Done(p, [&](unsigned* t) {
            return yse_dsp_file_playlist_append(p, (dir / "b.wav").c_str(), 0, "bee", t);
          }) == 2);
    CHECK(e.append(dir / "b.wav", 0, "bee") == 2);
    Done(p, [&](unsigned* t) { return yse_dsp_file_playlist_selection_ms(p, 2, 100.f, 500.f, t); });
    REQUIRE(e.selectionMs(2, 100.f, 500.f));
    Done(p, [&](unsigned* t) { return yse_dsp_file_playlist_selection(p, 1, 0.5f, 0.f, t); });
    REQUIRE(e.selection(1, 0.5f, 0.f));
    Done(p, [&](unsigned* t) {
      return yse_dsp_file_playlist_set_setting(p, 1, YSE_DSP_PLAYLIST_LOOP, 1.f, t);
    });
    REQUIRE(e.setting(1, DSP::filePlaylist::LOOP, 1.f));
    unsigned id = 0;
    REQUIRE(yse_dsp_file_playlist_set_setting(p, 1, YSE_DSP_PLAYLIST_PITCHSHIFT, -1.f, &id) ==
            YSE_OK);
    CHECK(Wait(p, id) == YSE_DSP_FILE_TASK_FAILED); // the engine refuses the value
    CHECK(yse_dsp_file_playlist_get_version(p) == e.version());

    // The list, as the host reads it.
    CHECK(yse_dsp_file_playlist_get_count(p) == 2u);
    YseDspPlaylistClip clips[2];
    REQUIRE(yse_dsp_file_playlist_get_clips(p, clips, 2) == 2u);
    const std::vector<DSP::filePlaylist::clip> ref = e.clips();
    for (unsigned i = 0; i < 2; ++i) {
      CHECK(Same(clips[i].length_ms, ref[i].lengthMs));
      CHECK(Same(clips[i].start_ms, ref[i].startMs));
      CHECK(Same(clips[i].end_ms, ref[i].endMs));
      CHECK(clips[i].selected == (ref[i].selected ? 1 : 0));
      for (unsigned s = 0; s < YSE_DSP_PLAYLIST_SETTINGS; ++s)
        CHECK(Same(clips[i].settings[s], ref[i].settings[s]));
    }
    CHECK(clips[0].settings[YSE_DSP_PLAYLIST_LOOP] == 1.f);
    CHECK(std::isnan(clips[1].settings[YSE_DSP_PLAYLIST_LOOP]));
    char text[512];
    CHECK(yse_dsp_file_playlist_get_clip_file(p, 2, text, sizeof text) == (dir / "b.wav").size());
    CHECK(std::string(text) == dir / "b.wav");
    CHECK(yse_dsp_file_playlist_get_clip_name(p, 2, text, sizeof text) == 3u);
    CHECK(std::string(text) == "bee");
    CHECK(yse_dsp_file_playlist_get_clip_name(p, 1, text, sizeof text) == 5u); // "a.wav"
    CHECK(yse_dsp_file_playlist_get_clip_name(p, 3, text, sizeof text) == 0u);
    CHECK(yse_dsp_file_playlist_get_clip_name(p, 0, text, sizeof text) == 0u);
    CHECK(yse_dsp_file_playlist_get_clip_name(p, -1, text, sizeof text) == 0u);
    CHECK(yse_dsp_file_playlist_get_clip_file(p, 1, text, sizeof text) == (dir / "a.wav").size());
    CHECK(std::string(text) == dir / "a.wav");
    CHECK(yse_dsp_file_playlist_get_clip_file(p, 3, text, sizeof text) == 0u);
    CHECK(yse_dsp_file_playlist_get_clip_file(p, 0, text, sizeof text) == 0u);

    // Playing, with the events of each call gathered.
    struct events {
      std::vector<float> a, b, position;
      int started = 0, done = 0, looped = 0;
      bool due = false;
    };
    auto engine = [&](unsigned length) {
      events r;
      r.a.resize(length);
      r.b.resize(length);
      r.position.resize(length);
      Blocks(length, [&](unsigned o, unsigned n) {
        e(n);
        Put(e.out(0), r.a, o, n);
        Put(e.out(1), r.b, o, n);
        Put(e.position(), r.position, o, n);
        if (e.started() != 0) r.started = e.started();
        if (e.done() != 0) r.done = e.done();
        if (e.looped() != 0) r.looped = e.looped();
        r.due = r.due || e.progressDue();
      });
      return r;
    };
    auto bridge = [&](unsigned length) {
      events r;
      r.a.assign(length, 9.f);
      r.b.assign(length, 9.f);
      r.position.assign(length, 9.f);
      float* outs[2] = {r.a.data(), r.b.data()};
      REQUIRE(yse_dsp_file_playlist_process(p, outs, 2, r.position.data(), length) == length);
      r.started = yse_dsp_file_playlist_get_started(p);
      r.done = yse_dsp_file_playlist_get_done(p);
      r.looped = yse_dsp_file_playlist_get_looped(p);
      r.due = yse_dsp_file_playlist_get_progress_due(p) != 0;
      return r;
    };
    auto same = [&](const events& c, const events& r) {
      CheckSame(c.a, r.a);
      CheckSame(c.b, r.b);
      CheckSame(c.position, r.position);
      CHECK(c.started == r.started);
      CHECK(c.done == r.done);
      CHECK(c.looped == r.looped);
      CHECK(c.due == r.due);
      CHECK(Same(yse_dsp_file_playlist_get_progress(p), e.progress()));
      CHECK(yse_dsp_file_playlist_get_playing(p) == e.playing());
      CHECK(Same(yse_dsp_file_playlist_get_where(p), e.where()));
    };

    yse_dsp_file_playlist_play(p, 2);
    e.play(2);
    const events first = bridge(LENGTH);
    same(first, engine(LENGTH));
    CHECK(first.started == 2); // in the first block, reported for the call
    CHECK(first.due);
    CHECK(Moves(first.a));
    bool sawDone = first.done == 2; // a 400 ms selection ends inside the first call
    for (int call = 0; call < 3; ++call) {
      const events c = bridge(LENGTH);
      same(c, engine(LENGTH));
      sawDone = sawDone || c.done == 2;
    }
    CHECK(sawDone);
    // Clip 1 loops from the middle of its file.
    yse_dsp_file_playlist_next(p); // after clip 2: wraps to clip 1
    e.next();
    bool sawLoop = false;
    for (int call = 0; call < 3; ++call) {
      const events c = bridge(LENGTH);
      same(c, engine(LENGTH));
      sawLoop = sawLoop || c.looped == 1;
    }
    CHECK(sawLoop);
    yse_dsp_file_playlist_set_speed(p, 0.5f);
    e.speed(0.5f);
    yse_dsp_file_playlist_pause(p);
    e.pause();
    same(bridge(LENGTH), engine(LENGTH));
    CHECK(yse_dsp_file_playlist_get_paused(p) == 1);
    yse_dsp_file_playlist_resume(p);
    e.resume();
    same(bridge(LENGTH), engine(LENGTH));
    yse_dsp_file_playlist_stop(p);
    e.stop();
    same(bridge(LENGTH), engine(LENGTH));

    // move, remove and clear.
    Done(p, [&](unsigned* t) { return yse_dsp_file_playlist_move(p, 2, 1, t); });
    CHECK(yse_dsp_file_playlist_get_clip_name(p, 1, text, sizeof text) == 3u);
    Done(p, [&](unsigned* t) { return yse_dsp_file_playlist_clear_selection(p, 0, t); });
    REQUIRE(yse_dsp_file_playlist_get_clips(p, clips, 2) == 2u);
    CHECK(clips[0].selected == 0);
    CHECK(clips[1].selected == 0);
    Done(p, [&](unsigned* t) { return yse_dsp_file_playlist_remove(p, 1, t); });
    CHECK(yse_dsp_file_playlist_get_count(p) == 1u);
    CHECK(Done(p, [&](unsigned* t) { return yse_dsp_file_playlist_clear(p, t); }) == 1);
    CHECK(yse_dsp_file_playlist_get_count(p) == 0u);
    (void)bridge(BLOCK);
    REQUIRE(Until([&] { return yse_dsp_file_playlist_get_release_pending(p) == 0; }));
    yse_dsp_file_playlist_collect(p);
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api streaming: a recording is the file the engine writes; the background job "
            "writes and finishes it") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_record_1304");
    const std::string cFile = dir / "c.wav";
    const std::string eFile = dir / "e.wav";
    const std::vector<float> left = Signal(4 * LENGTH, 11u);
    YseDspProcessor* p = yse_dsp_file_recorder_create(2, 0);
    DSP::fileRecorder e(2);
    yse_dsp_file_recorder_set_sample_type(p, YSE_DSP_RECORDER_FLOAT32);
    e.sampleType(DSP::fileRecorder::SAMPLE_TYPE::FLOAT32);
    yse_dsp_file_recorder_set_begin_ramp(p, 20.f);
    e.beginRamp(20.f);
    yse_dsp_file_recorder_set_end_ramp(p, 30.f);
    e.endRamp(30.f);

    unsigned id = 0;
    REQUIRE(yse_dsp_file_recorder_open(p, (dir / "no/such/folder.wav").c_str(),
                                       YSE_DSP_RECORDER_FILE_AUTO, &id) == YSE_OK);
    CHECK(Wait(p, id) == YSE_DSP_FILE_TASK_FAILED);
    Done(p, [&](unsigned* t) {
      return yse_dsp_file_recorder_open(p, cFile.c_str(), YSE_DSP_RECORDER_FILE_WAV, t);
    });
    REQUIRE(e.open(eFile, DSP::fileRecorder::FILE_TYPE::WAV));
    CHECK(yse_dsp_file_recorder_get_open(p) == 1);
    char file[512];
    CHECK(yse_dsp_file_recorder_get_file(p, file, sizeof file) == cFile.size());

    // Input 1 is a NULL entry: silence, as the engine records a silent input.
    std::vector<float> silence(BLOCK, 0.f);
    DSP::buffer l(BLOCK), r(BLOCK);
    auto engineCall = [&](unsigned from, unsigned length) {
      std::vector<float> time(length);
      Blocks(length, [&](unsigned o, unsigned n) {
        l.resize(n);
        r.resize(n);
        std::memcpy(l.getPtr(), left.data() + from + o, sizeof(float) * n);
        std::memset(r.getPtr(), 0, sizeof(float) * n);
        DSP::buffer* in[2] = {&l, &r};
        Put(e(in, 2), time, o, n);
      });
      e.write();
      return time;
    };
    auto bridgeCall = [&](unsigned from, unsigned length) {
      std::vector<float> time(length, 9.f);
      const float* ins[2] = {left.data() + from, nullptr};
      REQUIRE(yse_dsp_file_recorder_process(p, ins, 2, time.data(), length) == length);
      return time;
    };

    yse_dsp_file_recorder_record(p, 1);
    e.record(true);
    unsigned at = 0;
    for (int call = 0; call < 3; ++call, at += LENGTH)
      CheckSame(bridgeCall(at, LENGTH), engineCall(at, LENGTH));
    CHECK(yse_dsp_file_recorder_get_recording(p) == 1);
    yse_dsp_file_recorder_record(p, 0);
    e.record(false);
    CheckSame(bridgeCall(at, LENGTH), engineCall(at, LENGTH)); // the end ramp runs on
    CHECK(yse_dsp_file_recorder_get_recording(p) == 0);
    while (e.pending())
      e.write();

    // The host never called write: the background job wrote it and closed it.
    REQUIRE(Until([&] { return yse_dsp_file_recorder_get_open(p) == 0; }));
    CHECK(yse_dsp_file_recorder_get_pending(p) == 0);
    CHECK(yse_dsp_file_recorder_get_frames_written(p) == e.framesWritten());
    CHECK(yse_dsp_file_recorder_get_dropped(p) == 0u);
    CHECK(yse_dsp_file_recorder_get_failures(p) == 0u);
    const readBack c = Read(cFile);
    const readBack ref = Read(eFile);
    CHECK(c.channels == 2);
    CHECK(c.format == ref.format);
    CheckSame(c.samples, ref.samples);
    CHECK(c.samples.size() > 3u * LENGTH * 2u);

    // A recording into a new file, cut by close from the control side, which
    // keeps what was recorded; a second close has nothing to close.
    yse_dsp_file_recorder_set_begin_ramp(p, 0.f);
    yse_dsp_file_recorder_set_end_ramp(p, 0.f);
    Done(p, [&](unsigned* t) {
      return yse_dsp_file_recorder_open(p, (dir / "d.aiff").c_str(), YSE_DSP_RECORDER_FILE_AUTO, t);
    });
    yse_dsp_file_recorder_record(p, 1);
    (void)bridgeCall(0, LENGTH);
    Done(p, [&](unsigned* t) { return yse_dsp_file_recorder_close(p, t); });
    CHECK(yse_dsp_file_recorder_get_open(p) == 0);
    REQUIRE(yse_dsp_file_recorder_close(p, &id) == YSE_OK);
    CHECK(Wait(p, id) == YSE_DSP_FILE_TASK_FAILED);
    const readBack d = Read(dir / "d.aiff");
    REQUIRE(d.samples.size() == 2u * LENGTH);
    for (unsigned k = 0; k < LENGTH; ++k) {
      if (!Same(d.samples[2 * k], left[k]) || d.samples[2 * k + 1] != 0.f) {
        INFO("frame " << k);
        CHECK(Same(d.samples[2 * k], left[k]));
        CHECK(d.samples[2 * k + 1] == 0.f);
        break;
      }
    }
    CHECK((d.format & SF_FORMAT_TYPEMASK) == SF_FORMAT_AIFF);
    CHECK(yse_dsp_file_recorder_write(p) == 0u);
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api streaming: the sampler's tasks and blocks match the engine class") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_sfz_1304");
    WriteConstant(dir / "a.wav", 0.25f, 4000);
    WriteRamp(dir / "b.wav", 4000);
    WriteText(dir / "a.sfz", "<region> sample=a.wav lokey=0 hikey=63 pitch_keycenter=60 "
                             "amp_veltrack=0 pan=-50\n"
                             "<region> sample=b.wav lokey=64 hikey=127 pitch_keycenter=64 "
                             "amp_veltrack=0 ampeg_release=0.05\n");
    YseDspProcessor* p = yse_dsp_sfz_sampler_create(8);
    DSP::sfzSampler e(8);

    unsigned id = 0;
    REQUIRE(yse_dsp_sfz_sampler_load(p, (dir / "missing.sfz").c_str(), &id) == YSE_OK);
    CHECK(Wait(p, id) == YSE_DSP_FILE_TASK_FAILED);
    REQUIRE(yse_dsp_sfz_sampler_reload(p, &id) == YSE_OK); // nothing loaded yet
    CHECK(Wait(p, id) == YSE_DSP_FILE_TASK_FAILED);
    Done(p, [&](unsigned* t) { return yse_dsp_sfz_sampler_load(p, (dir / "a.sfz").c_str(), t); });
    REQUIRE(e.load(dir / "a.sfz"));
    CHECK(yse_dsp_sfz_sampler_get_loaded(p) == 1);
    CHECK(yse_dsp_sfz_sampler_get_regions(p) == 2u);
    CHECK(yse_dsp_sfz_sampler_get_version(p) == e.version());
    char file[512];
    CHECK(yse_dsp_sfz_sampler_get_file(p, file, sizeof file) == (dir / "a.sfz").size());

    std::vector<float> cl(LENGTH), cr(LENGTH), el(LENGTH), er(LENGTH);
    auto run = [&]() {
      std::fill(cl.begin(), cl.end(), 9.f);
      std::fill(cr.begin(), cr.end(), 9.f);
      REQUIRE(yse_dsp_sfz_sampler_process(p, cl.data(), cr.data(), LENGTH) == LENGTH);
      Blocks(LENGTH, [&](unsigned o, unsigned n) {
        e(n);
        Put(e.left(), el, o, n);
        Put(e.right(), er, o, n);
      });
      CheckSame(cl, el);
      CheckSame(cr, er);
      CHECK(yse_dsp_sfz_sampler_get_active(p) == e.active());
    };
    yse_dsp_sfz_sampler_note_on(p, 60, 1.f);
    e.noteOn(60, 1.f);
    yse_dsp_sfz_sampler_midi(p, 0x91, 67, 100); // channel ignored
    e.midi(0x91, 67, 100);
    run();
    CHECK(Moves(cl));
    CHECK(yse_dsp_sfz_sampler_get_active(p) == 2u);
    yse_dsp_sfz_sampler_set_pitch_bend(p, 0.5f);
    e.pitchBend(0.5f);
    yse_dsp_sfz_sampler_set_volume(p, -6.f);
    e.volume(-6.f);
    run();
    yse_dsp_sfz_sampler_set_sustain(p, 1);
    e.sustain(true);
    yse_dsp_sfz_sampler_note_off(p, 67);
    e.noteOff(67);
    run();
    yse_dsp_sfz_sampler_set_sustain(p, 0);
    e.sustain(false);
    run();
    yse_dsp_sfz_sampler_all_notes_off(p);
    e.allNotesOff();
    run();
    yse_dsp_sfz_sampler_all_sound_off(p);
    e.allSoundOff();
    run();
    const float cents[2] = {150.f, 1200.f};
    yse_dsp_sfz_sampler_set_scale(p, cents, 2);
    e.scale(cents, 2);
    yse_dsp_sfz_sampler_set_base(p, 430.f);
    e.base(430.f);
    yse_dsp_sfz_sampler_note_on(p, 70, 0.5f);
    e.noteOn(70, 0.5f);
    run();

    // A voice count, the same count again, and a reload, each a new pool.
    CHECK(Done(p, [&](unsigned* t) { return yse_dsp_sfz_sampler_set_voices(p, 4, t); }) == 1);
    CHECK(Done(p, [&](unsigned* t) { return yse_dsp_sfz_sampler_set_voices(p, 4, t); }) == 0);
    CHECK(yse_dsp_sfz_sampler_get_voices(p) == 4u);
    REQUIRE(e.voices(4));
    run();
    Done(p, [&](unsigned* t) { return yse_dsp_sfz_sampler_reload(p, t); });
    REQUIRE(e.reload());
    CHECK(yse_dsp_sfz_sampler_get_version(p) == e.version());
    run();
    // The pool the block let go is freed by the background job.
    REQUIRE(Until([&] { return yse_dsp_sfz_sampler_get_collect_pending(p) == 0; }));
    e.collect();

    // An instrument made elsewhere, kept by the sampler past its handle.
    YseSfzInstrument* inst = yse_sfz_load((dir / "a.sfz").c_str());
    REQUIRE(inst != nullptr);
    Done(p, [&](unsigned* t) { return yse_dsp_sfz_sampler_set_instrument(p, inst, "mine", t); });
    yse_sfz_destroy(inst);
    REQUIRE(e.load(dir / "a.sfz"));
    CHECK(yse_dsp_sfz_sampler_get_file(p, file, sizeof file) == 4u);
    CHECK(std::string(file) == "mine");
    run(); // the new pool is taken: a note before it would sound from the old one
    yse_dsp_sfz_sampler_note_on(p, 60, 1.f);
    e.noteOn(60, 1.f);
    run();
    CHECK_FALSE(Silent(cl));
    CHECK(yse_dsp_sfz_sampler_set_instrument(p, inst, nullptr, &id) ==
          YSE_ERR_INVALID_ARGUMENT); // destroyed
    yse_dsp_sfz_sampler_collect(p);
    yse_dsp_processor_destroy(p);
  }

  TEST_CASE("c api streaming: tasks from a control thread while an audio thread plays") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_threads_1304");
    WriteRamp(dir / "a.wav", 1000);
    WriteRamp(dir / "b.wav", 700);
    YseDspProcessor* player = yse_dsp_file_stream_player_create(1);
    YseDspProcessor* list = yse_dsp_file_playlist_create(1);
    yse_dsp_file_stream_player_set_loop(player, 1);
    yse_dsp_file_playlist_set_loop(list, 1);

    // The audio thread plays both without pause, starting whatever has a
    // stream; the control thread edits through tasks and waits for audio
    // progress between steps. Each task must succeed while blocks run, and
    // the audio thread must never allocate.
    std::atomic<bool> stop{false};
    std::atomic<unsigned> calls{0}, allocs{0}, sounded{0};
    std::thread audio([&] {
      std::vector<float> o(300);
      float* outs[1] = {o.data()};
      TestHelpers::ProbeScope probe;
      while (!stop.load()) {
        if (yse_dsp_file_stream_player_get_playing(player) == 0 &&
            yse_dsp_file_stream_player_has_cue(player, 1) != 0)
          yse_dsp_file_stream_player_play(player, 1);
        (void)yse_dsp_file_stream_player_process(player, outs, 1, nullptr, 300);
        if (o[299] != 0.f) sounded.fetch_add(1, std::memory_order_relaxed);
        if (yse_dsp_file_playlist_get_playing(list) == 0) yse_dsp_file_playlist_play(list, 1);
        (void)yse_dsp_file_playlist_process(list, outs, 1, nullptr, 300);
        (void)yse_dsp_file_task_pending(player);
        calls.fetch_add(1, std::memory_order_relaxed);
      }
      allocs.store(static_cast<unsigned>(TestHelpers::g_alloc_count.load()));
    });
    constexpr int STEPS = 40;
    int ok = 0;
    for (int k = 0; k < STEPS; ++k) {
      waitForProgress(calls);
      calls.store(0, std::memory_order_relaxed);
      const std::string f = (k % 2) != 0 ? dir / "a.wav" : dir / "b.wav";
      unsigned a = 0, b = 0, c = 0;
      REQUIRE(yse_dsp_file_stream_player_open(player, f.c_str(), &a) == YSE_OK);
      REQUIRE(yse_dsp_file_stream_player_preload(player, 2 + k % 5, f.c_str(), 10.f, 200.f, 1.f, 0,
                                                 0, &b) == YSE_OK);
      REQUIRE(yse_dsp_file_playlist_append(list, f.c_str(), 1, nullptr, &c) == YSE_OK);
      waitForProgress(calls);
      ok += Wait(player, a) == YSE_DSP_FILE_TASK_DONE ? 1 : 0;
      ok += Wait(player, b) == YSE_DSP_FILE_TASK_DONE ? 1 : 0;
      ok += Wait(list, c) == YSE_DSP_FILE_TASK_DONE ? 1 : 0;
      if (yse_dsp_file_playlist_get_count(list) > 4) {
        unsigned r = 0;
        REQUIRE(yse_dsp_file_playlist_remove(list, 1, &r) == YSE_OK);
        ok += Wait(list, r) == YSE_DSP_FILE_TASK_DONE ? 0 : -100;
      }
      if (k % 10 == 0) {
        yse_dsp_file_stream_player_collect(player);
        yse_dsp_file_playlist_collect(list);
      }
    }
    waitForProgress(calls);
    REQUIRE(Until([&] { return sounded.load() > 0u; }));
    stop.store(true);
    audio.join();
    CHECK(ok == 3 * STEPS);
    CHECK(yse_dsp_file_task_failed(player) == 0u);
    CHECK(yse_dsp_file_task_failed(list) == 0u);
    CHECK(allocs.load() == 0u);
    yse_dsp_processor_destroy(player);
    yse_dsp_processor_destroy(list);
  }

  TEST_CASE("c api streaming: every audio-side call, and poll, allocates nothing") {
    ScopedSampleRate rate(RATE);
    TempFolder dir("yse_capi_alloc_1304");
    WriteRamp(dir / "a.wav", 1000, 2);
    WriteConstant(dir / "s.wav", 0.25f, 4000);
    WriteText(dir / "s.sfz", "<region> sample=s.wav pitch_keycenter=60 amp_veltrack=0\n");
    YseDspProcessor* player = yse_dsp_file_stream_player_create(2);
    YseDspProcessor* list = yse_dsp_file_playlist_create(2);
    YseDspProcessor* rec = yse_dsp_file_recorder_create(2, 0);
    YseDspProcessor* sfz = yse_dsp_sfz_sampler_create(8);
    YseDspProcessor* filter = yse_dsp_one_pole_create();
    Done(player, [&](unsigned* t) {
      return yse_dsp_file_stream_player_open(player, (dir / "a.wav").c_str(), t);
    });
    Done(player, [&](unsigned* t) {
      return yse_dsp_file_stream_player_preload(player, 2, nullptr, 10.f, 100.f, 1.f, 0, 0, t);
    });
    Done(list, [&](unsigned* t) {
      return yse_dsp_file_playlist_append(list, (dir / "a.wav").c_str(), 0, nullptr, t);
    });
    Done(rec, [&](unsigned* t) {
      return yse_dsp_file_recorder_open(rec, (dir / "r.wav").c_str(), YSE_DSP_RECORDER_FILE_AUTO,
                                        t);
    });
    Done(sfz,
         [&](unsigned* t) { return yse_dsp_sfz_sampler_load(sfz, (dir / "s.sfz").c_str(), t); });
    unsigned pendingTask = 0;
    REQUIRE(yse_dsp_file_playlist_selection(list, 1, 0.1f, 0.9f, &pendingTask) == YSE_OK);
    std::vector<float> o1(LENGTH), o2(LENGTH), pos(LENGTH);
    const std::vector<float> in = Signal(LENGTH);
    float* outs[3] = {o1.data(), o2.data(), nullptr};
    const float* ins[2] = {in.data(), nullptr};
    const int cues[2] = {2, 1};
    const float cents[2] = {100.f, 1200.f};
    {
      TestHelpers::ProbeScope probe;
      for (int round = 0; round < 3; ++round) {
        yse_dsp_file_stream_player_play(player, 1);
        yse_dsp_file_stream_player_set_loop(player, 1);
        yse_dsp_file_stream_player_set_loop_one(player, 2);
        yse_dsp_file_stream_player_set_speed(player, 1.f);
        yse_dsp_file_stream_player_set_modout(player, 1);
        yse_dsp_file_stream_player_set_pitch_shift(player, 1.f);
        yse_dsp_file_stream_player_set_pitch_shift_cents(player, 0.f);
        yse_dsp_file_stream_player_set_time_stretch(player, 0);
        yse_dsp_file_stream_player_set_quality(player, YSE_DSP_PITCH_GOOD);
        (void)yse_dsp_file_stream_player_process(player, outs, 3, pos.data(), LENGTH);
        yse_dsp_file_stream_player_play_list(player, cues, 2);
        (void)yse_dsp_file_stream_player_process(player, outs, 3, pos.data(), LENGTH);
        yse_dsp_file_stream_player_seek(player, 10.f, 500.f);
        yse_dsp_file_stream_player_pause(player);
        (void)yse_dsp_file_stream_player_process(player, outs, 2, nullptr, LENGTH);
        yse_dsp_file_stream_player_resume(player);
        yse_dsp_file_stream_player_stop(player);
        (void)yse_dsp_file_stream_player_process(player, outs, 2, nullptr, LENGTH);
        (void)yse_dsp_file_stream_player_get_done(player);
        (void)yse_dsp_file_stream_player_get_looped(player);
        (void)yse_dsp_file_stream_player_get_playing(player);
        (void)yse_dsp_file_stream_player_get_paused(player);
        (void)yse_dsp_file_stream_player_get_cue(player);
        (void)yse_dsp_file_stream_player_has_cue(player, 2);
        (void)yse_dsp_file_stream_player_get_stale(player);
        (void)yse_dsp_file_stream_player_get_release_pending(player);

        yse_dsp_file_playlist_play(list, 1);
        yse_dsp_file_playlist_set_loop(list, 1);
        yse_dsp_file_playlist_set_speed(list, 1.f);
        yse_dsp_file_playlist_set_pitch_shift(list, 1.f);
        yse_dsp_file_playlist_set_pitch_shift_cents(list, 0.f);
        yse_dsp_file_playlist_set_time_stretch(list, 0);
        yse_dsp_file_playlist_set_quality(list, YSE_DSP_PITCH_BASIC);
        yse_dsp_file_playlist_set_report_progress(list, 1);
        (void)yse_dsp_file_playlist_process(list, outs, 3, pos.data(), LENGTH);
        yse_dsp_file_playlist_next(list);
        yse_dsp_file_playlist_pause(list);
        yse_dsp_file_playlist_resume(list);
        (void)yse_dsp_file_playlist_process(list, outs, 2, nullptr, LENGTH);
        yse_dsp_file_playlist_stop(list);
        (void)yse_dsp_file_playlist_process(list, outs, 2, nullptr, LENGTH);
        (void)yse_dsp_file_playlist_get_started(list);
        (void)yse_dsp_file_playlist_get_done(list);
        (void)yse_dsp_file_playlist_get_looped(list);
        (void)yse_dsp_file_playlist_get_progress_due(list);
        (void)yse_dsp_file_playlist_get_progress(list);
        (void)yse_dsp_file_playlist_get_playing(list);
        (void)yse_dsp_file_playlist_get_paused(list);
        (void)yse_dsp_file_playlist_get_where(list);
        (void)yse_dsp_file_playlist_get_version(list);
        (void)yse_dsp_file_playlist_get_release_pending(list);

        yse_dsp_file_recorder_set_begin_ramp(rec, 5.f);
        yse_dsp_file_recorder_set_end_ramp(rec, 5.f);
        yse_dsp_file_recorder_set_sample_type(rec, YSE_DSP_RECORDER_INT24);
        yse_dsp_file_recorder_set_dither(rec, YSE_DSP_RECORDER_DITHER_TRIANGULAR);
        yse_dsp_file_recorder_set_quantization(rec, YSE_DSP_RECORDER_ROUND);
        yse_dsp_file_recorder_set_byte_swap(rec, 0);
        yse_dsp_file_recorder_set_file_channels(rec, 2);
        yse_dsp_file_recorder_set_sort_loop(rec, 0);
        yse_dsp_file_recorder_record(rec, 1);
        (void)yse_dsp_file_recorder_process(rec, ins, 2, o1.data(), LENGTH);
        yse_dsp_file_recorder_record_for(rec, 50.f);
        yse_dsp_file_recorder_loop(rec, 50.f);
        yse_dsp_file_recorder_record(rec, 0);
        (void)yse_dsp_file_recorder_process(rec, ins, 2, nullptr, LENGTH);
        (void)yse_dsp_file_recorder_get_recording(rec);
        (void)yse_dsp_file_recorder_get_open(rec);
        (void)yse_dsp_file_recorder_get_pending(rec);
        (void)yse_dsp_file_recorder_get_dropped(rec);
        (void)yse_dsp_file_recorder_get_failures(rec);

        yse_dsp_sfz_sampler_note_on(sfz, 60, 1.f);
        yse_dsp_sfz_sampler_midi(sfz, 0x90, 62, 80);
        yse_dsp_sfz_sampler_set_pitch_bend(sfz, 0.2f);
        yse_dsp_sfz_sampler_set_sustain(sfz, 1);
        yse_dsp_sfz_sampler_set_volume(sfz, -3.f);
        yse_dsp_sfz_sampler_set_base(sfz, 440.f);
        yse_dsp_sfz_sampler_set_reference(sfz, 69);
        yse_dsp_sfz_sampler_set_middle(sfz, 60);
        (void)yse_dsp_sfz_sampler_set_scale(sfz, cents, 2);
        (void)yse_dsp_sfz_sampler_process(sfz, o1.data(), o2.data(), LENGTH);
        yse_dsp_sfz_sampler_note_off(sfz, 60);
        yse_dsp_sfz_sampler_set_sustain(sfz, 0);
        yse_dsp_sfz_sampler_all_notes_off(sfz);
        yse_dsp_sfz_sampler_all_sound_off(sfz);
        (void)yse_dsp_sfz_sampler_process(sfz, o1.data(), o2.data(), LENGTH);
        (void)yse_dsp_sfz_sampler_pitch(sfz, 64);
        (void)yse_dsp_sfz_sampler_get_active(sfz);
        (void)yse_dsp_sfz_sampler_get_voices(sfz);
        (void)yse_dsp_sfz_sampler_get_loaded(sfz);
        (void)yse_dsp_sfz_sampler_get_regions(sfz);
        (void)yse_dsp_sfz_sampler_get_collect_pending(sfz);

        // The task counters and poll, pending or finished.
        for (YseDspProcessor* p : {player, list, rec, sfz, filter}) {
          (void)yse_dsp_file_task_pending(p);
          (void)yse_dsp_file_task_dropped(p);
          (void)yse_dsp_file_task_failed(p);
          (void)yse_dsp_file_task_poll(p, 99999, nullptr);
        }
        (void)yse_dsp_file_task_poll(list, pendingTask, nullptr);
        // Refused calls too.
        (void)yse_dsp_file_stream_player_process(filter, outs, 2, nullptr, LENGTH);
        (void)yse_dsp_sfz_sampler_process(list, o1.data(), o2.data(), LENGTH);
      }
      CHECK(TestHelpers::g_alloc_count.load() == 0);
    }
    (void)Wait(list, pendingTask);
    for (YseDspProcessor* p : {player, list, rec, sfz, filter})
      yse_dsp_processor_destroy(p);
  }

} // TEST_SUITE("dsp")
