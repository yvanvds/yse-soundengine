#include "yse_c/yse_dsp_streaming.h"
#include "yse_dsp_processor_internal.hpp"
#include "yse_instrument_internal.hpp"

#include "../dsp/sampling/filePlaylist.hpp"
#include "../dsp/sampling/fileRecorder.hpp"
#include "../dsp/sampling/fileStreamPlayer.hpp"
#include "../dsp/sampling/sfzSampler.hpp"
#include "../internal/global.h"
#include "../internal/threadPool.h"
#include "../patcher/io/fileScheduler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

/*
  The file tasks (yse_dsp_streaming.h, issue #1304).

  The four classes do their file work on their control side, which blocks on
  the disk. The patcher keeps that off a message handler's thread with its
  fileScheduler: a request is copied into a slot, the background file thread
  runs it and the patcher's next block delivers the result to the object. A
  standalone processor has no patcher, no object to deliver to and no block
  the bridge runs, so the scheduler itself cannot be reused (it needs a
  pObject target and a GraphState). fileTasks is the same idea, with a polled
  result in place of the delivery:

  * CAPACITY slots per processor, each with a job made with the slot, so
    arming one only pushes onto the background pool's ring. A slot holds its
    work as a std::function built on the submitting (control) thread, which
    may allocate; the background job calls it and frees it there.
  * One atomic word per slot holds the task id and the slot's state, so a
    compare-exchange on it can never act on a slot that has been reused for
    another task since (no ABA between a late "the pool refused it" check and
    a new task in the same slot).

        FREE --submit--> CLAIMED --publish--> ARMED --job--> RUNNING --> DONE
          ^                                     \--refused / drained--/     |
          +------------------- poll takes the result (READING) ------------+
          +------------------- or at once, for a detached task -------------+

  * The background pool has one worker, so the tasks of a processor run one at
    a time, in submission order; the engine's control lock orders them against
    the host's direct control calls.
  * A job the pool never runs (it was not running, or was shut down with the
    job still queued) is failed by whoever notices first: the submit, or a
    poll that finds the slot ARMED with its job no longer queued. The job's
    own compare-exchange from ARMED loses then, so it never runs late.
  * The destructor raises `closing` and joins every job: the one that runs
    finishes, the ones that wait run without touching the processor. A
    handle's State is destroyed before its object, so the engine object
    outlives every job.

  The service job is the other half of the patcher's CALC(): what the audio
  side let go is freed, and what a recorder recorded is written, on the
  background thread. The process call arms it (wait-free: one exchange and a
  ring push, as fileScheduler arms a request from the audio thread) when the
  engine reports work, and the job clears its flag before it works, so a
  process call during the work arms it again. It uses no task slot.
*/

struct YseDspFileStreamCues {
  std::shared_ptr<YSE::DSP::fileStreamCues> table;
};

namespace {
  namespace DSP = YSE::DSP;
  using yse_c::guard;
  using yse_c::guard_string;
  using yse_c::processor::at;
  using yse_c::processor::blocks;
  using yse_c::processor::emit;
  using yse_c::processor::emit_planar;
  using yse_c::processor::get;
  using yse_c::processor::handle;
  using yse_c::processor::in_enum;
  using yse_c::processor::make;
  using yse_c::processor::object;
  using yse_c::processor::query;
  using yse_c::processor::set_list;
  using yse_c::processor::stage_channel;
  using yse_c::processor::with;

  static_assert(YSE_DSP_FILE_TASK_CAPACITY == YSE::PATCHER::fileScheduler::CAPACITY,
                "yse_dsp_streaming.h: YSE_DSP_FILE_TASK_CAPACITY drifted from the patcher's "
                "file scheduler");
  static_assert(YSE_DSP_STREAM_FIRST_CUE == DSP::fileStreamCues::FIRST_CUE &&
                    YSE_DSP_STREAM_LAST_CUE == DSP::fileStreamCues::LAST_CUE,
                "yse_dsp_streaming.h: a YSE_DSP_STREAM_ cue number drifted");
  static_assert(YSE_DSP_STREAM_MAX_CHANNELS == DSP::fileStreamPlayer::MAX_CHANNELS &&
                    YSE_DSP_STREAM_MAX_CHANNELS == DSP::filePlaylist::MAX_CHANNELS,
                "yse_dsp_streaming.h: YSE_DSP_STREAM_MAX_CHANNELS drifted");
  static_assert(YSE_DSP_STREAM_MAX_LIST == DSP::fileStreamPlayer::MAX_LIST,
                "yse_dsp_streaming.h: YSE_DSP_STREAM_MAX_LIST drifted");
  static_assert(YSE_DSP_PLAYLIST_MAX_CLIPS == DSP::filePlaylist::MAX_CLIPS &&
                    YSE_DSP_PLAYLIST_PROGRESS_MS == DSP::filePlaylist::PROGRESS_MS,
                "yse_dsp_streaming.h: a YSE_DSP_PLAYLIST_ constant drifted");
  static_assert(YSE_DSP_FILE_RECORDER_MAX_CHANNELS == DSP::fileRecorder::MAX_CHANNELS &&
                    YSE_DSP_FILE_RECORDER_DEFAULT_RING == DSP::fileRecorder::DEFAULT_RING_FRAMES &&
                    YSE_DSP_FILE_RECORDER_MIN_RING == DSP::fileRecorder::MIN_RING_FRAMES,
                "yse_dsp_streaming.h: a YSE_DSP_FILE_RECORDER_ constant drifted");
  static_assert(YSE_DSP_SFZ_DEFAULT_VOICES == DSP::sfzSampler::DEFAULT_VOICES &&
                    YSE_DSP_SFZ_MAX_VOICES == DSP::sfzSampler::MAX_VOICES &&
                    YSE_DSP_SFZ_MAX_DEGREES == DSP::sfzSampler::MAX_DEGREES,
                "yse_dsp_streaming.h: a YSE_DSP_SFZ_ constant drifted");
  static_assert(sizeof(YseDspPlaylistClip::settings) / sizeof(float) == DSP::filePlaylist::SETTINGS,
                "yse_dsp_streaming.h: YseDspPlaylistClip::settings has the wrong length");

  // ── The task table ───────────────────────────────────────────────────

  class fileTasks {
  public:
    // A task's work: the engine call, with its result value; true is DONE.
    using work = std::function<bool(int&)>;
    // The service job's work, on the engine object.
    using service_fn = void (*)(void*);

    fileTasks() noexcept {
      for (slot& s : slots) {
        s.job.owner = this;
        s.job.target = &s;
      }
      service.owner = this;
    }
    ~fileTasks() {
      closing.store(true, std::memory_order_release);
      service.join();
      for (slot& s : slots)
        s.job.join();
    }
    fileTasks(const fileTasks&) = delete;
    fileTasks& operator=(const fileTasks&) = delete;
    fileTasks(fileTasks&&) = delete;
    fileTasks& operator=(fileTasks&&) = delete;

    // Control thread, once, before any other thread sees the processor.
    void wire(service_fn fn, void* target) noexcept {
      service.fn = fn;
      service.target = target;
    }

    // Control thread. Takes `w` (swapped out, so nothing here throws).
    YseStatus submit(work& w, unsigned int* task) noexcept {
      for (slot& s : slots) {
        std::uint64_t word = s.word.load(std::memory_order_relaxed);
        if (state_of(word) != FREE) continue;
        const unsigned id = NextId();
        if (!s.word.compare_exchange_strong(word, pack(id, CLAIMED), std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
          continue;
        }
        s.fn.swap(w);
        s.detached = task == nullptr;
        s.ok = false;
        s.value = 0;
        if (task != nullptr) *task = id;
        s.word.store(pack(id, ARMED), std::memory_order_release);
        YSE::INTERNAL::Global().addSlowJob(&s.job);
        // A pool that is not running drops the job: nothing would move the
        // slot again. The word carries the id, so this cannot fail a later
        // task that reuses the slot.
        if (!s.job.isQueued()) Fail(s, id);
        return YSE_OK;
      }
      dropped.fetch_add(1, std::memory_order_relaxed);
      yse_c::set_last_error("file task refused: every task slot of the processor is taken "
                            "(poll the finished ones)");
      return YSE_ERR_GENERIC;
    }

    // Any thread: lock-free, allocation-free.
    YseDspFileTaskState poll(unsigned int id, int* value) noexcept {
      if (id == 0) return YSE_DSP_FILE_TASK_UNKNOWN;
      for (slot& s : slots) {
        std::uint64_t word = s.word.load(std::memory_order_acquire);
        if (id_of(word) != id) continue;
        if (state_of(word) == ARMED && !s.job.isQueued()) {
          // Drained from a pool that was shut down: it never runs.
          Fail(s, id);
          word = s.word.load(std::memory_order_acquire);
          if (id_of(word) != id) return YSE_DSP_FILE_TASK_UNKNOWN;
        }
        switch (state_of(word)) {
        case CLAIMED:
        case ARMED:
        case RUNNING:
          return YSE_DSP_FILE_TASK_PENDING;
        case DONE: {
          if (!s.word.compare_exchange_strong(word, pack(id, READING), std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
            return YSE_DSP_FILE_TASK_UNKNOWN; // another thread took it
          }
          const bool ok = s.ok;
          if (value != nullptr) *value = s.value;
          s.word.store(pack(0, FREE), std::memory_order_release);
          return ok ? YSE_DSP_FILE_TASK_DONE : YSE_DSP_FILE_TASK_FAILED;
        }
        default:
          return YSE_DSP_FILE_TASK_UNKNOWN;
        }
      }
      return YSE_DSP_FILE_TASK_UNKNOWN;
    }

    unsigned int pending() const noexcept {
      unsigned int n = 0;
      for (const slot& s : slots) {
        const std::uint64_t state = state_of(s.word.load(std::memory_order_acquire));
        if (state == CLAIMED || state == ARMED || state == RUNNING) ++n;
      }
      return n;
    }
    unsigned long long dropped_count() const noexcept {
      return dropped.load(std::memory_order_relaxed);
    }
    unsigned long long failed_count() const noexcept {
      return failed.load(std::memory_order_relaxed);
    }

    // The audio thread, after a block that left work for the service job.
    // Wait-free: one exchange and a ring push; no allocation, no lock.
    void arm() noexcept {
      if (service.fn == nullptr || service.armed.exchange(true, std::memory_order_acq_rel)) return;
      YSE::INTERNAL::Global().addSlowJob(&service);
      // Not running: let the next call try again.
      if (!service.isQueued()) service.armed.store(false, std::memory_order_release);
    }

  private:
    static constexpr std::uint64_t FREE = 0;
    static constexpr std::uint64_t CLAIMED = 1;
    static constexpr std::uint64_t ARMED = 2;
    static constexpr std::uint64_t RUNNING = 3;
    static constexpr std::uint64_t DONE = 4;
    static constexpr std::uint64_t READING = 5;

    static std::uint64_t pack(unsigned id, std::uint64_t state) noexcept {
      return (static_cast<std::uint64_t>(id) << 8U) | state;
    }
    static unsigned id_of(std::uint64_t word) noexcept {
      return static_cast<unsigned>(word >> 8U);
    }
    static std::uint64_t state_of(std::uint64_t word) noexcept {
      return word & 0xFFU;
    }

    struct slot;
    struct taskJob : YSE::INTERNAL::threadPoolJob {
      fileTasks* owner = nullptr;
      slot* target = nullptr;
      void run() override {
        owner->Run(*target);
      }
    };
    struct slot {
      std::atomic<std::uint64_t> word{FREE};
      // Written in CLAIMED, read in RUNNING, cleared before DONE; the result
      // fields are written before DONE and read in READING.
      work fn;
      bool detached = false;
      bool ok = false;
      int value = 0;
      taskJob job;
    };
    struct serviceJob : YSE::INTERNAL::threadPoolJob {
      fileTasks* owner = nullptr;
      service_fn fn = nullptr;
      void* target = nullptr;
      std::atomic<bool> armed{false};
      void run() override {
        // Cleared first: a block that leaves more work while this runs arms
        // the job again.
        armed.store(false, std::memory_order_release);
        if (owner->closing.load(std::memory_order_acquire)) return;
        try {
          fn(target);
        } catch (...) { // NOLINT(bugprone-empty-catch): a background job may not throw, and the
                        // engine call it makes already counts its own failures
        }
      }
    };

    // Ids count up from 1 and wrap past 0, which is no task.
    unsigned NextId() noexcept {
      unsigned id = 0;
      while (id == 0)
        id = nextId.fetch_add(1, std::memory_order_relaxed) + 1;
      return id;
    }

    // The background thread: run the slot's task, unless the processor is
    // being destroyed.
    void Run(slot& s) noexcept {
      std::uint64_t word = s.word.load(std::memory_order_acquire);
      if (state_of(word) != ARMED) return;
      const unsigned id = id_of(word);
      if (!s.word.compare_exchange_strong(word, pack(id, RUNNING), std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
        return; // failed meanwhile as never run
      }
      bool ok = false;
      int value = 0;
      if (!closing.load(std::memory_order_acquire)) {
        try {
          ok = s.fn(value);
        } catch (...) { // NOLINT(bugprone-empty-catch): reported as the task failing
          ok = false;
        }
      }
      Complete(s, id, ok, value);
    }

    // Fail a task that never ran, if it is still ARMED under `id`.
    void Fail(slot& s, unsigned id) noexcept {
      std::uint64_t word = pack(id, ARMED);
      if (s.word.compare_exchange_strong(word, pack(id, RUNNING), std::memory_order_acquire,
                                         std::memory_order_relaxed)) {
        Complete(s, id, false, 0);
      }
    }

    // The slot is RUNNING and ours.
    void Complete(slot& s, unsigned id, bool ok, int value) noexcept {
      s.fn = nullptr; // frees what the task captured, here and not on the audio thread
      s.ok = ok;
      s.value = value;
      if (!ok) failed.fetch_add(1, std::memory_order_relaxed);
      s.word.store(s.detached ? pack(0, FREE) : pack(id, DONE), std::memory_order_release);
    }

    std::array<slot, YSE_DSP_FILE_TASK_CAPACITY> slots;
    serviceJob service;
    std::atomic<unsigned> nextId{0};
    std::atomic<unsigned long long> dropped{0};
    std::atomic<unsigned long long> failed{0};
    std::atomic<bool> closing{false};
  };

  // ── The handles ──────────────────────────────────────────────────────

  // What a player gathers over a process call, beside its tasks.
  struct playerState {
    fileTasks tasks;
    bool done = false;
    unsigned looped = 0;
  };
  struct playlistState {
    fileTasks tasks;
    int started = 0;
    int done = 0;
    int looped = 0;
    bool progressDue = false;
  };
  struct taskState {
    fileTasks tasks;
  };

  using Player = handle<DSP::fileStreamPlayer, 0, playerState>;
  using Playlist = handle<DSP::filePlaylist, 0, playlistState>;
  using Recorder = handle<DSP::fileRecorder, DSP::fileRecorder::MAX_CHANNELS, taskState>;
  using Sampler = handle<DSP::sfzSampler, 0, taskState>;

  // The task table of a processor of any class that has one, else NULL.
  fileTasks* tasks_of(YseDspProcessor* p) noexcept {
    if (Player* h = get<Player>(p)) return &h->state.tasks;
    if (Playlist* h = get<Playlist>(p)) return &h->state.tasks;
    if (Recorder* h = get<Recorder>(p)) return &h->state.tasks;
    if (Sampler* h = get<Sampler>(p)) return &h->state.tasks;
    return nullptr;
  }

  // The service job's entry: `Work` on the engine object behind `object`.
  template <typename T, void (*Work)(T&)> void serve(void* object) {
    Work(*static_cast<T*>(object));
  }

  // Make an H and wire its service job to `Work` on its engine object.
  template <typename H, void (*Work)(typename H::object_type&), typename... Args>
  YseDspProcessor* make_streamer(const char* where, Args&&... args) noexcept {
    YseDspProcessor* p = make<H>(where, std::forward<Args>(args)...);
    if (H* h = get<H>(p)) h->state.tasks.wire(&serve<typename H::object_type, Work>, &h->object);
    return p;
  }

  // Submit a task to an H: `build(object)` returns its work. Control thread.
  template <typename H, typename F>
  YseStatus submit(const char* where, YseDspProcessor* p, unsigned int* task, F&& build) noexcept {
    H* h = get<H>(p);
    if (h == nullptr) {
      yse_c::set_last_error(std::string(where) + ": not a handle of this class");
      return YSE_ERR_INVALID_HANDLE;
    }
    return guard<YseStatus>(where, YSE_ERR_EXCEPTION, [&]() {
      fileTasks::work w = build(h->object);
      return h->state.tasks.submit(w, task);
    });
  }

  // A required string argument.
  bool require(const char* where, const char* value) {
    if (value != nullptr) return true;
    yse_c::set_last_error(std::string(where) + ": NULL argument");
    return false;
  }

  // An optional string argument: NULL is "".
  std::string text(const char* value) {
    return value != nullptr ? std::string(value) : std::string();
  }

  // snprintf-style copy: at most cap - 1 bytes and a terminator; returns the
  // full length.
  std::size_t copy_out(const std::string& s, char* buf, std::size_t cap) noexcept {
    if (buf != nullptr && cap > 0) {
      const std::size_t n = std::min(s.size(), cap - 1);
      std::memcpy(buf, s.data(), n);
      buf[n] = '\0';
    }
    return s.size();
  }

  // A string getter of an H on its control side.
  template <typename H, typename F>
  std::size_t string_of(const char* where, YseDspProcessor* p, char* buf, std::size_t cap,
                        F&& read) noexcept {
    auto* o = object<H>(p);
    if (o == nullptr) {
      if (buf != nullptr && cap > 0) buf[0] = '\0';
      return 0;
    }
    return guard_string(where, buf, cap, [&]() { return copy_out(read(*o), buf, cap); });
  }

  // The service jobs.
  void collect_player(DSP::fileStreamPlayer& o) {
    o.collect();
  }
  void collect_playlist(DSP::filePlaylist& o) {
    o.collect();
  }
  void write_recorder(DSP::fileRecorder& o) {
    o.write();
  }
  void collect_sampler(DSP::sfzSampler& o) {
    o.collect();
  }

} // namespace

// ─── file tasks ─────────────────────────────────────────────────────────────

YSE_C_API YseDspFileTaskState yse_dsp_file_task_poll(YseDspProcessor* p, unsigned int task,
                                                     int* value) {
  fileTasks* t = tasks_of(p);
  return t != nullptr ? t->poll(task, value) : YSE_DSP_FILE_TASK_UNKNOWN;
}
YSE_C_API unsigned int yse_dsp_file_task_pending(YseDspProcessor* p) {
  fileTasks* t = tasks_of(p);
  return t != nullptr ? t->pending() : 0u;
}
YSE_C_API unsigned long long yse_dsp_file_task_dropped(YseDspProcessor* p) {
  fileTasks* t = tasks_of(p);
  return t != nullptr ? t->dropped_count() : 0ULL;
}
YSE_C_API unsigned long long yse_dsp_file_task_failed(YseDspProcessor* p) {
  fileTasks* t = tasks_of(p);
  return t != nullptr ? t->failed_count() : 0ULL;
}

// ─── fileStreamCues ─────────────────────────────────────────────────────────

namespace {
  YseDspFileStreamCues* wrap_cues(std::shared_ptr<DSP::fileStreamCues> table) {
    if (table == nullptr) return nullptr;
    return new YseDspFileStreamCues{std::move(table)}; // NOLINT(cppcoreguidelines-owning-memory)
  }
  DSP::fileStreamCues* table_of(YseDspFileStreamCues* c) noexcept {
    return c != nullptr ? c->table.get() : nullptr;
  }
} // namespace

YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_cues_acquire(const char* name) {
  return guard<YseDspFileStreamCues*>("yse_dsp_file_stream_cues_acquire", nullptr, [&]() {
    return wrap_cues(DSP::fileStreamCues::acquire(text(name)));
  });
}
YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_cues_find(const char* name) {
  if (name == nullptr || name[0] == '\0') return nullptr;
  return guard<YseDspFileStreamCues*>("yse_dsp_file_stream_cues_find", nullptr,
                                      [&]() { return wrap_cues(DSP::fileStreamCues::find(name)); });
}
YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_cues_share(YseDspFileStreamCues* cues) {
  if (cues == nullptr) return nullptr;
  return guard<YseDspFileStreamCues*>("yse_dsp_file_stream_cues_share", nullptr,
                                      [&]() { return wrap_cues(cues->table); });
}
YSE_C_API void yse_dsp_file_stream_cues_destroy(YseDspFileStreamCues* cues) {
  delete cues; // NOLINT(cppcoreguidelines-owning-memory)
}
YSE_C_API int yse_dsp_file_stream_cues_same(YseDspFileStreamCues* a, YseDspFileStreamCues* b) {
  return a != nullptr && b != nullptr && a->table == b->table ? 1 : 0;
}
YSE_C_API size_t yse_dsp_file_stream_cues_get_name(YseDspFileStreamCues* cues, char* buf,
                                                   size_t cap) {
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) {
    if (buf != nullptr && cap > 0) buf[0] = '\0';
    return 0;
  }
  return guard_string("yse_dsp_file_stream_cues_get_name", buf, cap,
                      [&]() { return copy_out(t->name(), buf, cap); });
}
YSE_C_API YseStatus yse_dsp_file_stream_cues_open(YseDspFileStreamCues* cues, const char* file) {
  constexpr const char* where = "yse_dsp_file_stream_cues_open";
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) return YSE_ERR_INVALID_HANDLE;
  if (!require(where, file)) return YSE_ERR_INVALID_ARGUMENT;
  return guard<YseStatus>(where, YSE_ERR_EXCEPTION, [&]() {
    if (t->open(file)) return YSE_OK;
    yse_c::set_last_error(std::string(where) + ": cannot open " + file);
    return YSE_ERR_FILE_NOT_FOUND;
  });
}
YSE_C_API size_t yse_dsp_file_stream_cues_get_file(YseDspFileStreamCues* cues, char* buf,
                                                   size_t cap) {
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) {
    if (buf != nullptr && cap > 0) buf[0] = '\0';
    return 0;
  }
  return guard_string("yse_dsp_file_stream_cues_get_file", buf, cap,
                      [&]() { return copy_out(t->file(), buf, cap); });
}
YSE_C_API YseStatus yse_dsp_file_stream_cues_preload(YseDspFileStreamCues* cues, int number,
                                                     const char* file, float start_ms, float end_ms,
                                                     float speed, int normalized, int reverse) {
  constexpr const char* where = "yse_dsp_file_stream_cues_preload";
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) return YSE_ERR_INVALID_HANDLE;
  return guard<YseStatus>(where, YSE_ERR_EXCEPTION, [&]() {
    if (number < DSP::fileStreamCues::FIRST_CUE || number > DSP::fileStreamCues::LAST_CUE) {
      yse_c::set_last_error(std::string(where) + ": cue number out of range");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    if (!(std::isfinite(speed) && speed > 0.f)) {
      yse_c::set_last_error(std::string(where) + ": speed must be a number above 0");
      return YSE_ERR_INVALID_ARGUMENT;
    }
    if (t->preload(number, text(file), start_ms, end_ms, speed, normalized != 0, reverse != 0))
      return YSE_OK;
    yse_c::set_last_error(std::string(where) +
                          ": the file cannot be opened, or the span holds nothing");
    return YSE_ERR_INVALID_ARGUMENT;
  });
}
YSE_C_API int yse_dsp_file_stream_cues_remove(YseDspFileStreamCues* cues, int number) {
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) return 0;
  return guard<int>("yse_dsp_file_stream_cues_remove", 0,
                    [&]() { return t->remove(number) ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_file_stream_cues_close(YseDspFileStreamCues* cues,
                                                      const char* file) {
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr || file == nullptr) return 0;
  return guard<unsigned>("yse_dsp_file_stream_cues_close", 0u, [&]() { return t->close(file); });
}
YSE_C_API unsigned int yse_dsp_file_stream_cues_clear(YseDspFileStreamCues* cues) {
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) return 0;
  return guard<unsigned>("yse_dsp_file_stream_cues_clear", 0u, [&]() { return t->clear(); });
}
YSE_C_API unsigned int yse_dsp_file_stream_cues_get_cues(YseDspFileStreamCues* cues,
                                                         YseDspStreamCue* out,
                                                         unsigned int capacity) {
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) return 0;
  return guard<unsigned>("yse_dsp_file_stream_cues_get_cues", 0u, [&]() {
    const std::vector<DSP::fileStreamCues::cue> all = t->cues();
    const auto n = static_cast<unsigned>(all.size());
    if (out != nullptr) {
      for (unsigned i = 0; i < std::min(n, capacity); ++i) {
        const DSP::fileStreamCues::cue& c = all[i];
        out[i] = YseDspStreamCue{c.number,     c.startMs,  c.endMs,          c.speed,
                                 c.startFrame, c.endFrame, c.reverse ? 1 : 0};
      }
    }
    return n;
  });
}
YSE_C_API size_t yse_dsp_file_stream_cues_get_cue_file(YseDspFileStreamCues* cues, int number,
                                                       char* buf, size_t cap) {
  DSP::fileStreamCues* t = table_of(cues);
  if (t == nullptr) {
    if (buf != nullptr && cap > 0) buf[0] = '\0';
    return 0;
  }
  return guard_string("yse_dsp_file_stream_cues_get_cue_file", buf, cap, [&]() {
    for (const DSP::fileStreamCues::cue& c : t->cues())
      if (c.number == number) return copy_out(c.file, buf, cap);
    return copy_out(std::string(), buf, cap);
  });
}
YSE_C_API unsigned int yse_dsp_file_stream_cues_get_count(YseDspFileStreamCues* cues) {
  DSP::fileStreamCues* t = table_of(cues);
  return t != nullptr ? t->count() : 0u;
}
YSE_C_API unsigned long long yse_dsp_file_stream_cues_get_version(YseDspFileStreamCues* cues) {
  DSP::fileStreamCues* t = table_of(cues);
  return t != nullptr ? static_cast<unsigned long long>(t->version()) : 0ULL;
}

// ─── fileStreamPlayer ───────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_file_stream_player_create(unsigned int outputs) {
  return make_streamer<Player, &collect_player>(
      "yse_dsp_file_stream_player_create",
      std::max(1u, std::min(outputs, DSP::fileStreamPlayer::MAX_CHANNELS)));
}
YSE_C_API YseStatus yse_dsp_file_stream_player_set_channels(YseDspProcessor* p,
                                                            unsigned int outputs) {
  auto* o = object<Player>(p);
  if (o == nullptr) return YSE_ERR_INVALID_HANDLE;
  return guard<YseStatus>("yse_dsp_file_stream_player_set_channels", YSE_ERR_EXCEPTION, [&]() {
    o->channels(outputs);
    return YSE_OK;
  });
}
YSE_C_API unsigned int yse_dsp_file_stream_player_get_channels(YseDspProcessor* p) {
  return query<Player>(p, 0u, [](DSP::fileStreamPlayer& f) { return f.channels(); });
}
YSE_C_API YseStatus yse_dsp_file_stream_player_open(YseDspProcessor* p, const char* file,
                                                    unsigned int* task) {
  constexpr const char* where = "yse_dsp_file_stream_player_open";
  if (get<Player>(p) != nullptr && !require(where, file)) return YSE_ERR_INVALID_ARGUMENT;
  return submit<Player>(where, p, task, [&](DSP::fileStreamPlayer& o) -> fileTasks::work {
    return [f = &o, name = std::string(file)](int&) { return f->open(name); };
  });
}
YSE_C_API YseStatus yse_dsp_file_stream_player_close(YseDspProcessor* p, const char* file,
                                                     unsigned int* task) {
  return submit<Player>("yse_dsp_file_stream_player_close", p, task,
                        [&](DSP::fileStreamPlayer& o) -> fileTasks::work {
                          return [f = &o, name = text(file)](int&) { return f->close(name); };
                        });
}
YSE_C_API YseStatus yse_dsp_file_stream_player_preload(YseDspProcessor* p, int number,
                                                       const char* file, float start_ms,
                                                       float end_ms, float speed, int normalized,
                                                       int reverse, unsigned int* task) {
  return submit<Player>("yse_dsp_file_stream_player_preload", p, task,
                        [&](DSP::fileStreamPlayer& o) -> fileTasks::work {
                          return [f = &o, number, name = text(file), start_ms, end_ms, speed,
                                  n = normalized != 0, r = reverse != 0](int&) {
                            return f->preload(number, name, start_ms, end_ms, speed, n, r);
                          };
                        });
}
YSE_C_API YseStatus yse_dsp_file_stream_player_clear(YseDspProcessor* p, unsigned int* task) {
  return submit<Player>("yse_dsp_file_stream_player_clear", p, task,
                        [&](DSP::fileStreamPlayer& o) -> fileTasks::work {
                          return [f = &o](int&) {
                            f->clear();
                            return true;
                          };
                        });
}
YSE_C_API YseStatus yse_dsp_file_stream_player_clear_cues(YseDspProcessor* p, const int* numbers,
                                                          unsigned int count, unsigned int* task) {
  constexpr const char* where = "yse_dsp_file_stream_player_clear_cues";
  if (get<Player>(p) != nullptr && numbers == nullptr && count > 0) {
    yse_c::set_last_error(std::string(where) + ": NULL numbers");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return submit<Player>(where, p, task, [&](DSP::fileStreamPlayer& o) -> fileTasks::work {
    std::vector<Int> list(numbers, numbers + (numbers != nullptr ? count : 0u));
    return [f = &o, list = std::move(list)](int&) {
      f->clear(list);
      return true;
    };
  });
}
YSE_C_API YseStatus yse_dsp_file_stream_player_set_cue_list(YseDspProcessor* p,
                                                            YseDspFileStreamCues* cues,
                                                            unsigned int* task) {
  return submit<Player>("yse_dsp_file_stream_player_set_cue_list", p, task,
                        [&](DSP::fileStreamPlayer& o) -> fileTasks::work {
                          std::shared_ptr<DSP::fileStreamCues> table =
                              cues != nullptr ? cues->table : nullptr;
                          return [f = &o, table = std::move(table)](int&) {
                            f->cueList(table);
                            return true;
                          };
                        });
}
YSE_C_API YseStatus yse_dsp_file_stream_player_sync(YseDspProcessor* p, unsigned int* task) {
  return submit<Player>("yse_dsp_file_stream_player_sync", p, task,
                        [&](DSP::fileStreamPlayer& o) -> fileTasks::work {
                          return [f = &o](int&) { return f->sync(); };
                        });
}
YSE_C_API size_t yse_dsp_file_stream_player_get_file(YseDspProcessor* p, char* buf, size_t cap) {
  return string_of<Player>("yse_dsp_file_stream_player_get_file", p, buf, cap,
                           [](DSP::fileStreamPlayer& f) { return f.file(); });
}
YSE_C_API YseDspFileStreamCues* yse_dsp_file_stream_player_get_cue_list(YseDspProcessor* p) {
  auto* o = object<Player>(p);
  if (o == nullptr) return nullptr;
  return guard<YseDspFileStreamCues*>("yse_dsp_file_stream_player_get_cue_list", nullptr,
                                      [&]() { return wrap_cues(o->cueList()); });
}
YSE_C_API void yse_dsp_file_stream_player_collect(YseDspProcessor* p) {
  auto* o = object<Player>(p);
  if (o != nullptr)
    yse_c::guard_void("yse_dsp_file_stream_player_collect", [&]() { o->collect(); });
}
YSE_C_API int yse_dsp_file_stream_player_get_release_pending(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.releasePending() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_stream_player_play(YseDspProcessor* p, int number) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.play(number); });
}
YSE_C_API void yse_dsp_file_stream_player_play_list(YseDspProcessor* p, const int* numbers,
                                                    unsigned int count) {
  if (numbers == nullptr) return;
  static_assert(std::is_same<Int, int>::value, "Int is not int");
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.play(numbers, count); });
}
YSE_C_API void yse_dsp_file_stream_player_seek(YseDspProcessor* p, float start_ms, float end_ms) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.seek(start_ms, end_ms); });
}
YSE_C_API void yse_dsp_file_stream_player_stop(YseDspProcessor* p) {
  with<Player>(p, [](DSP::fileStreamPlayer& f) { f.stop(); });
}
YSE_C_API void yse_dsp_file_stream_player_pause(YseDspProcessor* p) {
  with<Player>(p, [](DSP::fileStreamPlayer& f) { f.pause(); });
}
YSE_C_API void yse_dsp_file_stream_player_resume(YseDspProcessor* p) {
  with<Player>(p, [](DSP::fileStreamPlayer& f) { f.resume(); });
}
YSE_C_API void yse_dsp_file_stream_player_set_loop(YseDspProcessor* p, int on) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.loop(on != 0); });
}
YSE_C_API int yse_dsp_file_stream_player_get_loop(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.loop() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_stream_player_set_loop_one(YseDspProcessor* p, int number) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.loopOne(number); });
}
YSE_C_API int yse_dsp_file_stream_player_get_loop_one(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.loopOne(); });
}
YSE_C_API void yse_dsp_file_stream_player_set_speed(YseDspProcessor* p, float speed) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.speed(speed); });
}
YSE_C_API float yse_dsp_file_stream_player_get_speed(YseDspProcessor* p) {
  return query<Player>(p, 0.f, [](DSP::fileStreamPlayer& f) { return f.speed(); });
}
YSE_C_API void yse_dsp_file_stream_player_set_modout(YseDspProcessor* p, int on) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.modout(on != 0); });
}
YSE_C_API int yse_dsp_file_stream_player_get_modout(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.modout() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_stream_player_set_pitch_shift(YseDspProcessor* p, float ratio) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.pitchShift(ratio); });
}
YSE_C_API float yse_dsp_file_stream_player_get_pitch_shift(YseDspProcessor* p) {
  return query<Player>(p, 0.f, [](DSP::fileStreamPlayer& f) { return f.pitchShift(); });
}
YSE_C_API void yse_dsp_file_stream_player_set_pitch_shift_cents(YseDspProcessor* p, float cents) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.pitchShiftCents(cents); });
}
YSE_C_API float yse_dsp_file_stream_player_get_pitch_shift_cents(YseDspProcessor* p) {
  return query<Player>(p, 0.f, [](DSP::fileStreamPlayer& f) { return f.pitchShiftCents(); });
}
YSE_C_API void yse_dsp_file_stream_player_set_time_stretch(YseDspProcessor* p, int on) {
  with<Player>(p, [&](DSP::fileStreamPlayer& f) { f.timeStretch(on != 0); });
}
YSE_C_API int yse_dsp_file_stream_player_get_time_stretch(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.timeStretch() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_stream_player_set_quality(YseDspProcessor* p,
                                                      YseDspPitchQuality quality) {
  if (!in_enum(quality, YSE_DSP_PITCH_BEST)) return;
  with<Player>(p, [&](DSP::fileStreamPlayer& f) {
    f.quality(static_cast<DSP::pitchShifter::QUALITY>(quality));
  });
}
YSE_C_API YseDspPitchQuality yse_dsp_file_stream_player_get_quality(YseDspProcessor* p) {
  return query<Player>(p, YSE_DSP_PITCH_BASIC, [](DSP::fileStreamPlayer& f) {
    return static_cast<YseDspPitchQuality>(f.quality());
  });
}
YSE_C_API unsigned int yse_dsp_file_stream_player_process(YseDspProcessor* p, float* const* outs,
                                                          unsigned int count, float* position,
                                                          unsigned int length) {
  Player* h = get<Player>(p);
  if (h == nullptr || (outs == nullptr && count > 0)) return 0;
  DSP::fileStreamPlayer& f = h->object;
  h->state.done = false;
  h->state.looped = 0;
  blocks(length, [&](unsigned o, unsigned n) {
    f(n);
    emit_planar([&](unsigned k) -> DSP::buffer& { return f.out(k); }, f.channels(), outs, count, o,
                n);
    emit(f.position(), at(position, o), n);
    if (f.done()) h->state.done = true;
    h->state.looped += f.looped();
  });
  if (f.releasePending()) h->state.tasks.arm();
  return length;
}
YSE_C_API int yse_dsp_file_stream_player_get_done(YseDspProcessor* p) {
  Player* h = get<Player>(p);
  return h != nullptr && h->state.done ? 1 : 0;
}
YSE_C_API unsigned int yse_dsp_file_stream_player_get_looped(YseDspProcessor* p) {
  Player* h = get<Player>(p);
  return h != nullptr ? h->state.looped : 0u;
}
YSE_C_API int yse_dsp_file_stream_player_get_playing(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.playing() ? 1 : 0; });
}
YSE_C_API int yse_dsp_file_stream_player_get_paused(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.paused() ? 1 : 0; });
}
YSE_C_API int yse_dsp_file_stream_player_get_cue(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.cue(); });
}
YSE_C_API int yse_dsp_file_stream_player_has_cue(YseDspProcessor* p, int number) {
  return query<Player>(p, 0, [&](DSP::fileStreamPlayer& f) { return f.hasCue(number) ? 1 : 0; });
}
YSE_C_API int yse_dsp_file_stream_player_get_stale(YseDspProcessor* p) {
  return query<Player>(p, 0, [](DSP::fileStreamPlayer& f) { return f.stale() ? 1 : 0; });
}

// ─── filePlaylist ───────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_file_playlist_create(unsigned int outputs) {
  return make_streamer<Playlist, &collect_playlist>(
      "yse_dsp_file_playlist_create",
      std::max(1u, std::min(outputs, DSP::filePlaylist::MAX_CHANNELS)));
}
YSE_C_API YseStatus yse_dsp_file_playlist_set_channels(YseDspProcessor* p, unsigned int outputs) {
  auto* o = object<Playlist>(p);
  if (o == nullptr) return YSE_ERR_INVALID_HANDLE;
  return guard<YseStatus>("yse_dsp_file_playlist_set_channels", YSE_ERR_EXCEPTION, [&]() {
    o->channels(outputs);
    return YSE_OK;
  });
}
YSE_C_API unsigned int yse_dsp_file_playlist_get_channels(YseDspProcessor* p) {
  return query<Playlist>(p, 0u, [](DSP::filePlaylist& f) { return f.channels(); });
}
YSE_C_API YseStatus yse_dsp_file_playlist_append(YseDspProcessor* p, const char* file, int at_,
                                                 const char* name, unsigned int* task) {
  constexpr const char* where = "yse_dsp_file_playlist_append";
  if (get<Playlist>(p) != nullptr && !require(where, file)) return YSE_ERR_INVALID_ARGUMENT;
  return submit<Playlist>(where, p, task, [&](DSP::filePlaylist& o) -> fileTasks::work {
    return [f = &o, path = std::string(file), at_, label = text(name)](int& value) {
      value = f->append(path, at_, label);
      return value != 0;
    };
  });
}
YSE_C_API YseStatus yse_dsp_file_playlist_remove(YseDspProcessor* p, int number,
                                                 unsigned int* task) {
  return submit<Playlist>("yse_dsp_file_playlist_remove", p, task,
                          [&](DSP::filePlaylist& o) -> fileTasks::work {
                            return [f = &o, number](int&) { return f->remove(number); };
                          });
}
YSE_C_API YseStatus yse_dsp_file_playlist_clear(YseDspProcessor* p, unsigned int* task) {
  return submit<Playlist>("yse_dsp_file_playlist_clear", p, task,
                          [&](DSP::filePlaylist& o) -> fileTasks::work {
                            return [f = &o](int& value) {
                              value = static_cast<int>(f->clear());
                              return true;
                            };
                          });
}
YSE_C_API YseStatus yse_dsp_file_playlist_move(YseDspProcessor* p, int from, int to,
                                               unsigned int* task) {
  return submit<Playlist>("yse_dsp_file_playlist_move", p, task,
                          [&](DSP::filePlaylist& o) -> fileTasks::work {
                            return [f = &o, from, to](int&) { return f->move(from, to); };
                          });
}
YSE_C_API YseStatus yse_dsp_file_playlist_selection(YseDspProcessor* p, int number, float start,
                                                    float end, unsigned int* task) {
  return submit<Playlist>(
      "yse_dsp_file_playlist_selection", p, task, [&](DSP::filePlaylist& o) -> fileTasks::work {
        return [f = &o, number, start, end](int&) { return f->selection(number, start, end); };
      });
}
YSE_C_API YseStatus yse_dsp_file_playlist_selection_ms(YseDspProcessor* p, int number,
                                                       float start_ms, float end_ms,
                                                       unsigned int* task) {
  return submit<Playlist>("yse_dsp_file_playlist_selection_ms", p, task,
                          [&](DSP::filePlaylist& o) -> fileTasks::work {
                            return [f = &o, number, start_ms, end_ms](int&) {
                              return f->selectionMs(number, start_ms, end_ms);
                            };
                          });
}
YSE_C_API YseStatus yse_dsp_file_playlist_clear_selection(YseDspProcessor* p, int number,
                                                          unsigned int* task) {
  return submit<Playlist>("yse_dsp_file_playlist_clear_selection", p, task,
                          [&](DSP::filePlaylist& o) -> fileTasks::work {
                            return [f = &o, number](int&) { return f->clearSelection(number); };
                          });
}
YSE_C_API YseStatus yse_dsp_file_playlist_set_setting(YseDspProcessor* p, int number,
                                                      YseDspPlaylistSetting which, float value,
                                                      unsigned int* task) {
  constexpr const char* where = "yse_dsp_file_playlist_set_setting";
  if (get<Playlist>(p) != nullptr && !in_enum(which, YSE_DSP_PLAYLIST_QUALITY)) {
    yse_c::set_last_error(std::string(where) + ": not a setting");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return submit<Playlist>(where, p, task, [&](DSP::filePlaylist& o) -> fileTasks::work {
    return [f = &o, number, s = static_cast<DSP::filePlaylist::SETTING>(which), value](int&) {
      return f->setting(number, s, value);
    };
  });
}
YSE_C_API unsigned int yse_dsp_file_playlist_get_clips(YseDspProcessor* p, YseDspPlaylistClip* out,
                                                       unsigned int capacity) {
  auto* o = object<Playlist>(p);
  if (o == nullptr) return 0;
  return guard<unsigned>("yse_dsp_file_playlist_get_clips", 0u, [&]() {
    const std::vector<DSP::filePlaylist::clip> all = o->clips();
    const auto n = static_cast<unsigned>(all.size());
    if (out != nullptr) {
      for (unsigned i = 0; i < std::min(n, capacity); ++i) {
        const DSP::filePlaylist::clip& c = all[i];
        YseDspPlaylistClip& d = out[i];
        d.length_ms = c.lengthMs;
        d.start_ms = c.startMs;
        d.end_ms = c.endMs;
        d.selected = c.selected ? 1 : 0;
        std::copy(c.settings, c.settings + DSP::filePlaylist::SETTINGS, d.settings);
      }
    }
    return n;
  });
}
namespace {
  // A string field of clip `number`, or "" for no such clip.
  template <typename F>
  std::size_t clip_string(const char* where, YseDspProcessor* p, int number, char* buf,
                          std::size_t cap, F&& field) noexcept {
    return string_of<Playlist>(where, p, buf, cap, [&](DSP::filePlaylist& f) {
      // One clip, not the list: a host reading every clip by number would
      // otherwise copy the whole list once per clip (#1404).
      DSP::filePlaylist::clip one;
      if (!f.clipCopy(number, one)) return std::string();
      return std::string(field(one));
    });
  }
} // namespace
YSE_C_API size_t yse_dsp_file_playlist_get_clip_file(YseDspProcessor* p, int number, char* buf,
                                                     size_t cap) {
  return clip_string("yse_dsp_file_playlist_get_clip_file", p, number, buf, cap,
                     [](const DSP::filePlaylist::clip& c) -> const std::string& { return c.file; });
}
YSE_C_API size_t yse_dsp_file_playlist_get_clip_name(YseDspProcessor* p, int number, char* buf,
                                                     size_t cap) {
  return clip_string("yse_dsp_file_playlist_get_clip_name", p, number, buf, cap,
                     [](const DSP::filePlaylist::clip& c) -> const std::string& { return c.name; });
}
YSE_C_API unsigned int yse_dsp_file_playlist_get_count(YseDspProcessor* p) {
  auto* o = object<Playlist>(p);
  if (o == nullptr) return 0;
  return guard<unsigned>("yse_dsp_file_playlist_get_count", 0u, [&]() { return o->count(); });
}
YSE_C_API unsigned long long yse_dsp_file_playlist_get_version(YseDspProcessor* p) {
  return query<Playlist>(
      p, 0ULL, [](DSP::filePlaylist& f) { return static_cast<unsigned long long>(f.version()); });
}
YSE_C_API void yse_dsp_file_playlist_collect(YseDspProcessor* p) {
  auto* o = object<Playlist>(p);
  if (o != nullptr) yse_c::guard_void("yse_dsp_file_playlist_collect", [&]() { o->collect(); });
}
YSE_C_API int yse_dsp_file_playlist_get_release_pending(YseDspProcessor* p) {
  return query<Playlist>(p, 0, [](DSP::filePlaylist& f) { return f.releasePending() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_playlist_play(YseDspProcessor* p, int number) {
  with<Playlist>(p, [&](DSP::filePlaylist& f) { f.play(number); });
}
YSE_C_API void yse_dsp_file_playlist_next(YseDspProcessor* p) {
  with<Playlist>(p, [](DSP::filePlaylist& f) { f.next(); });
}
YSE_C_API void yse_dsp_file_playlist_stop(YseDspProcessor* p) {
  with<Playlist>(p, [](DSP::filePlaylist& f) { f.stop(); });
}
YSE_C_API void yse_dsp_file_playlist_pause(YseDspProcessor* p) {
  with<Playlist>(p, [](DSP::filePlaylist& f) { f.pause(); });
}
YSE_C_API void yse_dsp_file_playlist_resume(YseDspProcessor* p) {
  with<Playlist>(p, [](DSP::filePlaylist& f) { f.resume(); });
}
YSE_C_API void yse_dsp_file_playlist_set_loop(YseDspProcessor* p, int on) {
  with<Playlist>(p, [&](DSP::filePlaylist& f) { f.loop(on != 0); });
}
YSE_C_API int yse_dsp_file_playlist_get_loop(YseDspProcessor* p) {
  return query<Playlist>(p, 0, [](DSP::filePlaylist& f) { return f.loop() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_playlist_set_speed(YseDspProcessor* p, float speed) {
  with<Playlist>(p, [&](DSP::filePlaylist& f) { f.speed(speed); });
}
YSE_C_API float yse_dsp_file_playlist_get_speed(YseDspProcessor* p) {
  return query<Playlist>(p, 0.f, [](DSP::filePlaylist& f) { return f.speed(); });
}
YSE_C_API void yse_dsp_file_playlist_set_pitch_shift(YseDspProcessor* p, float ratio) {
  with<Playlist>(p, [&](DSP::filePlaylist& f) { f.pitchShift(ratio); });
}
YSE_C_API float yse_dsp_file_playlist_get_pitch_shift(YseDspProcessor* p) {
  return query<Playlist>(p, 0.f, [](DSP::filePlaylist& f) { return f.pitchShift(); });
}
YSE_C_API void yse_dsp_file_playlist_set_pitch_shift_cents(YseDspProcessor* p, float cents) {
  with<Playlist>(p, [&](DSP::filePlaylist& f) { f.pitchShiftCents(cents); });
}
YSE_C_API float yse_dsp_file_playlist_get_pitch_shift_cents(YseDspProcessor* p) {
  return query<Playlist>(p, 0.f, [](DSP::filePlaylist& f) { return f.pitchShiftCents(); });
}
YSE_C_API void yse_dsp_file_playlist_set_time_stretch(YseDspProcessor* p, int on) {
  with<Playlist>(p, [&](DSP::filePlaylist& f) { f.timeStretch(on != 0); });
}
YSE_C_API int yse_dsp_file_playlist_get_time_stretch(YseDspProcessor* p) {
  return query<Playlist>(p, 0, [](DSP::filePlaylist& f) { return f.timeStretch() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_playlist_set_quality(YseDspProcessor* p, YseDspPitchQuality quality) {
  if (!in_enum(quality, YSE_DSP_PITCH_BEST)) return;
  with<Playlist>(p, [&](DSP::filePlaylist& f) {
    f.quality(static_cast<DSP::pitchShifter::QUALITY>(quality));
  });
}
YSE_C_API YseDspPitchQuality yse_dsp_file_playlist_get_quality(YseDspProcessor* p) {
  return query<Playlist>(p, YSE_DSP_PITCH_BASIC, [](DSP::filePlaylist& f) {
    return static_cast<YseDspPitchQuality>(f.quality());
  });
}
YSE_C_API void yse_dsp_file_playlist_set_report_progress(YseDspProcessor* p, int on) {
  with<Playlist>(p, [&](DSP::filePlaylist& f) { f.reportProgress(on != 0); });
}
YSE_C_API int yse_dsp_file_playlist_get_report_progress(YseDspProcessor* p) {
  return query<Playlist>(p, 0, [](DSP::filePlaylist& f) { return f.reportProgress() ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_file_playlist_process(YseDspProcessor* p, float* const* outs,
                                                     unsigned int count, float* position,
                                                     unsigned int length) {
  Playlist* h = get<Playlist>(p);
  if (h == nullptr || (outs == nullptr && count > 0)) return 0;
  DSP::filePlaylist& f = h->object;
  playlistState& s = h->state;
  s.started = 0;
  s.done = 0;
  s.looped = 0;
  s.progressDue = false;
  blocks(length, [&](unsigned o, unsigned n) {
    f(n);
    emit_planar([&](unsigned k) -> DSP::buffer& { return f.out(k); }, f.channels(), outs, count, o,
                n);
    emit(f.position(), at(position, o), n);
    if (f.started() != 0) s.started = f.started();
    if (f.done() != 0) s.done = f.done();
    if (f.looped() != 0) s.looped = f.looped();
    if (f.progressDue()) s.progressDue = true;
  });
  if (f.releasePending()) s.tasks.arm();
  return length;
}
YSE_C_API int yse_dsp_file_playlist_get_started(YseDspProcessor* p) {
  Playlist* h = get<Playlist>(p);
  return h != nullptr ? h->state.started : 0;
}
YSE_C_API int yse_dsp_file_playlist_get_done(YseDspProcessor* p) {
  Playlist* h = get<Playlist>(p);
  return h != nullptr ? h->state.done : 0;
}
YSE_C_API int yse_dsp_file_playlist_get_looped(YseDspProcessor* p) {
  Playlist* h = get<Playlist>(p);
  return h != nullptr ? h->state.looped : 0;
}
YSE_C_API int yse_dsp_file_playlist_get_progress_due(YseDspProcessor* p) {
  Playlist* h = get<Playlist>(p);
  return h != nullptr && h->state.progressDue ? 1 : 0;
}
YSE_C_API float yse_dsp_file_playlist_get_progress(YseDspProcessor* p) {
  return query<Playlist>(p, 0.f, [](DSP::filePlaylist& f) { return f.progress(); });
}
YSE_C_API int yse_dsp_file_playlist_get_playing(YseDspProcessor* p) {
  return query<Playlist>(p, 0, [](DSP::filePlaylist& f) { return f.playing(); });
}
YSE_C_API int yse_dsp_file_playlist_get_paused(YseDspProcessor* p) {
  return query<Playlist>(p, 0, [](DSP::filePlaylist& f) { return f.paused() ? 1 : 0; });
}
YSE_C_API float yse_dsp_file_playlist_get_where(YseDspProcessor* p) {
  return query<Playlist>(p, 0.f, [](DSP::filePlaylist& f) { return f.where(); });
}

// ─── fileRecorder ───────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_file_recorder_create(unsigned int inputs,
                                                        unsigned int ring_frames) {
  return make_streamer<Recorder, &write_recorder>(
      "yse_dsp_file_recorder_create",
      std::max(1u, std::min(inputs, DSP::fileRecorder::MAX_CHANNELS)),
      ring_frames == 0 ? DSP::fileRecorder::DEFAULT_RING_FRAMES : ring_frames);
}
YSE_C_API YseStatus yse_dsp_file_recorder_resize(YseDspProcessor* p, unsigned int inputs,
                                                 unsigned int ring_frames) {
  auto* o = object<Recorder>(p);
  if (o == nullptr) return YSE_ERR_INVALID_HANDLE;
  return guard<YseStatus>("yse_dsp_file_recorder_resize", YSE_ERR_EXCEPTION, [&]() {
    o->resize(inputs, ring_frames == 0 ? DSP::fileRecorder::DEFAULT_RING_FRAMES : ring_frames);
    return YSE_OK;
  });
}
YSE_C_API unsigned int yse_dsp_file_recorder_get_inputs(YseDspProcessor* p) {
  return query<Recorder>(p, 0u, [](DSP::fileRecorder& f) { return f.inputs(); });
}
YSE_C_API unsigned int yse_dsp_file_recorder_get_ring_frames(YseDspProcessor* p) {
  return query<Recorder>(p, 0u, [](DSP::fileRecorder& f) { return f.ringFrames(); });
}
YSE_C_API void yse_dsp_file_recorder_set_sample_type(YseDspProcessor* p,
                                                     YseDspRecorderSampleType type) {
  if (!in_enum(type, YSE_DSP_RECORDER_ALAW)) return;
  with<Recorder>(p, [&](DSP::fileRecorder& f) {
    f.sampleType(static_cast<DSP::fileRecorder::SAMPLE_TYPE>(type));
  });
}
YSE_C_API YseDspRecorderSampleType yse_dsp_file_recorder_get_sample_type(YseDspProcessor* p) {
  return query<Recorder>(p, YSE_DSP_RECORDER_INT8, [](DSP::fileRecorder& f) {
    return static_cast<YseDspRecorderSampleType>(f.sampleType());
  });
}
YSE_C_API void yse_dsp_file_recorder_set_byte_swap(YseDspProcessor* p, int on) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.byteSwap(on != 0); });
}
YSE_C_API int yse_dsp_file_recorder_get_byte_swap(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::fileRecorder& f) { return f.byteSwap() ? 1 : 0; });
}
YSE_C_API void yse_dsp_file_recorder_set_file_channels(YseDspProcessor* p, unsigned int channels) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.fileChannels(channels); });
}
YSE_C_API unsigned int yse_dsp_file_recorder_get_file_channels(YseDspProcessor* p) {
  return query<Recorder>(p, 0u, [](DSP::fileRecorder& f) { return f.fileChannels(); });
}
YSE_C_API void yse_dsp_file_recorder_set_dither(YseDspProcessor* p, YseDspRecorderDither mode) {
  if (!in_enum(mode, YSE_DSP_RECORDER_DITHER_NOISE_SHAPED)) return;
  with<Recorder>(
      p, [&](DSP::fileRecorder& f) { f.dither(static_cast<DSP::fileRecorder::DITHER>(mode)); });
}
YSE_C_API YseDspRecorderDither yse_dsp_file_recorder_get_dither(YseDspProcessor* p) {
  return query<Recorder>(p, YSE_DSP_RECORDER_DITHER_OFF, [](DSP::fileRecorder& f) {
    return static_cast<YseDspRecorderDither>(f.dither());
  });
}
YSE_C_API void yse_dsp_file_recorder_set_quantization(YseDspProcessor* p,
                                                      YseDspRecorderQuantize rule) {
  if (!in_enum(rule, YSE_DSP_RECORDER_FLOOR)) return;
  with<Recorder>(p, [&](DSP::fileRecorder& f) {
    f.quantization(static_cast<DSP::fileRecorder::QUANTIZE>(rule));
  });
}
YSE_C_API YseDspRecorderQuantize yse_dsp_file_recorder_get_quantization(YseDspProcessor* p) {
  return query<Recorder>(p, YSE_DSP_RECORDER_ROUND, [](DSP::fileRecorder& f) {
    return static_cast<YseDspRecorderQuantize>(f.quantization());
  });
}
YSE_C_API void yse_dsp_file_recorder_set_sort_loop(YseDspProcessor* p, int on) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.sortLoop(on != 0); });
}
YSE_C_API int yse_dsp_file_recorder_get_sort_loop(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::fileRecorder& f) { return f.sortLoop() ? 1 : 0; });
}
YSE_C_API YseStatus yse_dsp_file_recorder_open(YseDspProcessor* p, const char* path,
                                               YseDspRecorderFileType type, unsigned int* task) {
  constexpr const char* where = "yse_dsp_file_recorder_open";
  if (get<Recorder>(p) != nullptr) {
    if (!require(where, path)) return YSE_ERR_INVALID_ARGUMENT;
    if (!in_enum(type, YSE_DSP_RECORDER_FILE_RAW)) {
      yse_c::set_last_error(std::string(where) + ": not a file type");
      return YSE_ERR_INVALID_ARGUMENT;
    }
  }
  return submit<Recorder>(where, p, task, [&](DSP::fileRecorder& o) -> fileTasks::work {
    return [f = &o, name = std::string(path),
            t = static_cast<DSP::fileRecorder::FILE_TYPE>(type)](int&) { return f->open(name, t); };
  });
}
YSE_C_API YseStatus yse_dsp_file_recorder_close(YseDspProcessor* p, unsigned int* task) {
  return submit<Recorder>("yse_dsp_file_recorder_close", p, task,
                          [&](DSP::fileRecorder& o) -> fileTasks::work {
                            return [f = &o](int&) { return f->close(); };
                          });
}
YSE_C_API unsigned int yse_dsp_file_recorder_write(YseDspProcessor* p) {
  auto* o = object<Recorder>(p);
  if (o == nullptr) return 0;
  return guard<unsigned>("yse_dsp_file_recorder_write", 0u, [&]() { return o->write(); });
}
YSE_C_API size_t yse_dsp_file_recorder_get_file(YseDspProcessor* p, char* buf, size_t cap) {
  return string_of<Recorder>("yse_dsp_file_recorder_get_file", p, buf, cap,
                             [](DSP::fileRecorder& f) { return f.file(); });
}
YSE_C_API long long yse_dsp_file_recorder_get_frames_written(YseDspProcessor* p) {
  auto* o = object<Recorder>(p);
  if (o == nullptr) return 0;
  return guard<long long>("yse_dsp_file_recorder_get_frames_written", 0LL,
                          [&]() { return static_cast<long long>(o->framesWritten()); });
}
YSE_C_API int yse_dsp_file_recorder_get_open(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::fileRecorder& f) { return f.isOpen() ? 1 : 0; });
}
YSE_C_API int yse_dsp_file_recorder_get_pending(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::fileRecorder& f) { return f.pending() ? 1 : 0; });
}
YSE_C_API unsigned long long yse_dsp_file_recorder_get_failures(YseDspProcessor* p) {
  return query<Recorder>(
      p, 0ULL, [](DSP::fileRecorder& f) { return static_cast<unsigned long long>(f.failures()); });
}
YSE_C_API unsigned long long yse_dsp_file_recorder_get_dropped(YseDspProcessor* p) {
  return query<Recorder>(
      p, 0ULL, [](DSP::fileRecorder& f) { return static_cast<unsigned long long>(f.dropped()); });
}
YSE_C_API void yse_dsp_file_recorder_record(YseDspProcessor* p, int on) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.record(on != 0); });
}
YSE_C_API void yse_dsp_file_recorder_record_for(YseDspProcessor* p, float ms) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.recordFor(ms); });
}
YSE_C_API void yse_dsp_file_recorder_loop(YseDspProcessor* p, float ms) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.loop(ms); });
}
YSE_C_API void yse_dsp_file_recorder_set_begin_ramp(YseDspProcessor* p, float ms) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.beginRamp(ms); });
}
YSE_C_API float yse_dsp_file_recorder_get_begin_ramp(YseDspProcessor* p) {
  return query<Recorder>(p, 0.f, [](DSP::fileRecorder& f) { return f.beginRamp(); });
}
YSE_C_API void yse_dsp_file_recorder_set_end_ramp(YseDspProcessor* p, float ms) {
  with<Recorder>(p, [&](DSP::fileRecorder& f) { f.endRamp(ms); });
}
YSE_C_API float yse_dsp_file_recorder_get_end_ramp(YseDspProcessor* p) {
  return query<Recorder>(p, 0.f, [](DSP::fileRecorder& f) { return f.endRamp(); });
}
YSE_C_API unsigned int yse_dsp_file_recorder_process(YseDspProcessor* p, const float* const* ins,
                                                     unsigned int count, float* time,
                                                     unsigned int length) {
  Recorder* h = get<Recorder>(p);
  if (h == nullptr || (ins == nullptr && count > 0)) return 0;
  DSP::fileRecorder& f = h->object;
  blocks(length, [&](unsigned o, unsigned n) {
    // The recorder's own inputs, each staged or silent: a host array past
    // them is not recorded, and the engine reads the block length from them.
    const unsigned width = f.inputs();
    std::array<DSP::buffer*, DSP::fileRecorder::MAX_CHANNELS> staged{};
    for (unsigned c = 0; c < width; ++c)
      staged[c] = &stage_channel(h->scratch[c], ins, count, c, o, n);
    emit(f(staged.data(), width), at(time, o), n);
  });
  if (f.pending()) h->state.tasks.arm();
  return length;
}
YSE_C_API int yse_dsp_file_recorder_get_recording(YseDspProcessor* p) {
  return query<Recorder>(p, 0, [](DSP::fileRecorder& f) { return f.recording() ? 1 : 0; });
}

// ─── sfzSampler ─────────────────────────────────────────────────────────────

YSE_C_API YseDspProcessor* yse_dsp_sfz_sampler_create(unsigned int voices) {
  return make_streamer<Sampler, &collect_sampler>(
      "yse_dsp_sfz_sampler_create", std::max(1u, std::min(voices, DSP::sfzSampler::MAX_VOICES)));
}
YSE_C_API YseStatus yse_dsp_sfz_sampler_load(YseDspProcessor* p, const char* path,
                                             unsigned int* task) {
  constexpr const char* where = "yse_dsp_sfz_sampler_load";
  if (get<Sampler>(p) != nullptr && !require(where, path)) return YSE_ERR_INVALID_ARGUMENT;
  return submit<Sampler>(where, p, task, [&](DSP::sfzSampler& o) -> fileTasks::work {
    return [f = &o, name = std::string(path)](int&) { return f->load(name); };
  });
}
YSE_C_API YseStatus yse_dsp_sfz_sampler_reload(YseDspProcessor* p, unsigned int* task) {
  return submit<Sampler>("yse_dsp_sfz_sampler_reload", p, task,
                         [&](DSP::sfzSampler& o) -> fileTasks::work {
                           return [f = &o](int&) { return f->reload(); };
                         });
}
YSE_C_API YseStatus yse_dsp_sfz_sampler_set_voices(YseDspProcessor* p, unsigned int count,
                                                   unsigned int* task) {
  return submit<Sampler>("yse_dsp_sfz_sampler_set_voices", p, task,
                         [&](DSP::sfzSampler& o) -> fileTasks::work {
                           return [f = &o, count](int& value) {
                             value = f->voices(count) ? 1 : 0;
                             return true;
                           };
                         });
}
YSE_C_API YseStatus yse_dsp_sfz_sampler_set_instrument(YseDspProcessor* p,
                                                       YseSfzInstrument* instrument,
                                                       const char* name, unsigned int* task) {
  constexpr const char* where = "yse_dsp_sfz_sampler_set_instrument";
  if (get<Sampler>(p) == nullptr) {
    yse_c::set_last_error(std::string(where) + ": not a handle of this class");
    return YSE_ERR_INVALID_HANDLE;
  }
  // The registry check logs and refuses a NULL or destroyed handle; the share
  // taken here keeps the instrument alive while the task waits.
  std::shared_ptr<YSE::SYNTH::samplerInstrument> playable =
      yse_c::sampler_instrument_from_handle(instrument);
  if (playable == nullptr) {
    yse_c::set_last_error(std::string(where) + ": not a live YseSfzInstrument");
    return YSE_ERR_INVALID_ARGUMENT;
  }
  return submit<Sampler>(where, p, task, [&](DSP::sfzSampler& o) -> fileTasks::work {
    return [f = &o, playable = std::move(playable), label = text(name)](int&) {
      return f->instrument(playable, label);
    };
  });
}
YSE_C_API size_t yse_dsp_sfz_sampler_get_file(YseDspProcessor* p, char* buf, size_t cap) {
  return string_of<Sampler>("yse_dsp_sfz_sampler_get_file", p, buf, cap,
                            [](DSP::sfzSampler& f) { return f.file(); });
}
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_voices(YseDspProcessor* p) {
  return query<Sampler>(p, 0u, [](DSP::sfzSampler& f) { return f.voices(); });
}
YSE_C_API int yse_dsp_sfz_sampler_get_loaded(YseDspProcessor* p) {
  return query<Sampler>(p, 0, [](DSP::sfzSampler& f) { return f.loaded() ? 1 : 0; });
}
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_regions(YseDspProcessor* p) {
  return query<Sampler>(p, 0u, [](DSP::sfzSampler& f) { return f.regions(); });
}
YSE_C_API unsigned long long yse_dsp_sfz_sampler_get_version(YseDspProcessor* p) {
  return query<Sampler>(
      p, 0ULL, [](DSP::sfzSampler& f) { return static_cast<unsigned long long>(f.version()); });
}
YSE_C_API void yse_dsp_sfz_sampler_collect(YseDspProcessor* p) {
  auto* o = object<Sampler>(p);
  if (o != nullptr) yse_c::guard_void("yse_dsp_sfz_sampler_collect", [&]() { o->collect(); });
}
YSE_C_API int yse_dsp_sfz_sampler_get_collect_pending(YseDspProcessor* p) {
  return query<Sampler>(p, 0, [](DSP::sfzSampler& f) { return f.collectPending() ? 1 : 0; });
}
YSE_C_API void yse_dsp_sfz_sampler_set_offline(YseDspProcessor* p, int on) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.offline(on != 0); });
}
YSE_C_API int yse_dsp_sfz_sampler_get_offline(YseDspProcessor* p) {
  return query<Sampler>(p, 0, [](DSP::sfzSampler& f) { return f.offline() ? 1 : 0; });
}
YSE_C_API void yse_dsp_sfz_sampler_note_on(YseDspProcessor* p, int note, float velocity) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.noteOn(note, velocity); });
}
YSE_C_API void yse_dsp_sfz_sampler_note_off(YseDspProcessor* p, int note) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.noteOff(note); });
}
YSE_C_API void yse_dsp_sfz_sampler_set_sustain(YseDspProcessor* p, int down) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.sustain(down != 0); });
}
YSE_C_API int yse_dsp_sfz_sampler_get_sustain(YseDspProcessor* p) {
  return query<Sampler>(p, 0, [](DSP::sfzSampler& f) { return f.sustain() ? 1 : 0; });
}
YSE_C_API void yse_dsp_sfz_sampler_set_controller(YseDspProcessor* p, int number, float value) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.controller(number, value); });
}
YSE_C_API float yse_dsp_sfz_sampler_get_controller(YseDspProcessor* p, int number) {
  return query<Sampler>(p, 0.f, [&](DSP::sfzSampler& f) { return f.controller(number); });
}
YSE_C_API void yse_dsp_sfz_sampler_set_pitch_bend(YseDspProcessor* p, float position) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.pitchBend(position); });
}
YSE_C_API float yse_dsp_sfz_sampler_get_pitch_bend(YseDspProcessor* p) {
  return query<Sampler>(p, 0.f, [](DSP::sfzSampler& f) { return f.pitchBend(); });
}
YSE_C_API void yse_dsp_sfz_sampler_all_notes_off(YseDspProcessor* p) {
  with<Sampler>(p, [](DSP::sfzSampler& f) { f.allNotesOff(); });
}
YSE_C_API void yse_dsp_sfz_sampler_all_sound_off(YseDspProcessor* p) {
  with<Sampler>(p, [](DSP::sfzSampler& f) { f.allSoundOff(); });
}
YSE_C_API void yse_dsp_sfz_sampler_midi(YseDspProcessor* p, int status, int data1, int data2) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.midi(status, data1, data2); });
}
YSE_C_API void yse_dsp_sfz_sampler_set_volume(YseDspProcessor* p, float decibels) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.volume(decibels); });
}
YSE_C_API float yse_dsp_sfz_sampler_get_volume(YseDspProcessor* p) {
  return query<Sampler>(p, 0.f, [](DSP::sfzSampler& f) { return f.volume(); });
}
YSE_C_API void yse_dsp_sfz_sampler_set_base(YseDspProcessor* p, float hz) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.base(hz); });
}
YSE_C_API float yse_dsp_sfz_sampler_get_base(YseDspProcessor* p) {
  return query<Sampler>(p, 0.f, [](DSP::sfzSampler& f) { return f.base(); });
}
YSE_C_API void yse_dsp_sfz_sampler_set_reference(YseDspProcessor* p, int note) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.reference(note); });
}
YSE_C_API int yse_dsp_sfz_sampler_get_reference(YseDspProcessor* p) {
  return query<Sampler>(p, 0, [](DSP::sfzSampler& f) { return f.reference(); });
}
YSE_C_API void yse_dsp_sfz_sampler_set_middle(YseDspProcessor* p, int note) {
  with<Sampler>(p, [&](DSP::sfzSampler& f) { f.middle(note); });
}
YSE_C_API int yse_dsp_sfz_sampler_get_middle(YseDspProcessor* p) {
  return query<Sampler>(p, 0, [](DSP::sfzSampler& f) { return f.middle(); });
}
YSE_C_API int yse_dsp_sfz_sampler_set_scale(YseDspProcessor* p, const float* cents,
                                            unsigned int count) {
  return set_list<Sampler>(
      p, cents, count, [&](DSP::sfzSampler& f) { f.scale(cents, cents != nullptr ? count : 0); });
}
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_scale_size(YseDspProcessor* p) {
  return query<Sampler>(p, 0u, [](DSP::sfzSampler& f) { return f.scaleSize(); });
}
YSE_C_API float yse_dsp_sfz_sampler_pitch(YseDspProcessor* p, int note) {
  return query<Sampler>(p, 0.f, [&](DSP::sfzSampler& f) { return f.pitch(note); });
}
YSE_C_API unsigned int yse_dsp_sfz_sampler_process(YseDspProcessor* p, float* left, float* right,
                                                   unsigned int length) {
  Sampler* h = get<Sampler>(p);
  if (h == nullptr || left == nullptr || right == nullptr) return 0;
  DSP::sfzSampler& f = h->object;
  blocks(length, [&](unsigned o, unsigned n) {
    f(n);
    emit(f.left(), left + o, n);
    emit(f.right(), right + o, n);
  });
  if (f.collectPending()) h->state.tasks.arm();
  return length;
}
YSE_C_API unsigned int yse_dsp_sfz_sampler_get_active(YseDspProcessor* p) {
  return query<Sampler>(p, 0u, [](DSP::sfzSampler& f) { return f.active(); });
}
YSE_C_API int yse_dsp_sfz_scala_pitch(const char* text, size_t length, float* cents) {
  if (text == nullptr || cents == nullptr) return 0;
  float value = 0.f;
  if (!DSP::sfzSampler::scalaPitch(text, length, value)) return 0;
  *cents = value;
  return 1;
}
YSE_C_API unsigned int yse_dsp_sfz_scala_degrees(const char* text, float* cents,
                                                 unsigned int capacity) {
  if (text == nullptr || (cents == nullptr && capacity > 0)) return 0;
  return guard<unsigned>("yse_dsp_sfz_scala_degrees", 0u, [&]() {
    std::array<float, DSP::sfzSampler::MAX_DEGREES> all{};
    const unsigned n =
        DSP::sfzSampler::scalaDegrees(text, all.data(), DSP::sfzSampler::MAX_DEGREES);
    if (cents != nullptr) std::copy(all.begin(), all.begin() + std::min(n, capacity), cents);
    return n;
  });
}
