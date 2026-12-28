// Tests for the patcher's file-I/O scheduler (issue #683) — the shared plumbing
// under `.coll`'s read/write and, next, `.textfile` (#687), `.qlist` (#689),
// `.mtr` (#691) and `.seq` (#692).
//
// The user-visible behaviour it enables is asserted end to end in
// test_patcher_coll.cpp, where a real collection round-trips through a real file
// on disk. What is left for here is the part no consumer can show on its own,
// and every one of these is a rule a plausible implementation drops silently:
//
//   - **a request never blocks and never grows.** The table is fixed, an
//     over-long path or an over-large payload is refused rather than truncated
//     or allocated for, and a full table refuses instead of waiting. Refusals
//     are counted, not logged, because the requesting thread may be the audio
//     callback.
//   - **a request outliving its object is safe by construction.** The
//     background job holds no pObject at all, and delivery re-resolves the
//     target against the block's pinned snapshot — so deleting an object with a
//     read in flight drops the result rather than writing into freed memory.
//     This is the case that would otherwise be a use-after-free found in
//     production rather than here.
//   - **a patcher pays nothing for plumbing it does not use.** The slot table is
//     half a megabyte, so it is built only when an object that can read or write
//     files joins.
//
// No audio device required.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "internal/global.h"
#include "internal/threadPool.h"
#include "patcher/graphState.h"
#include "patcher/io/fileScheduler.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObject.h"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "log.hpp"
#include "support/log_sink_mutex.hpp"
#include "support/pool_blocker.hpp"
#include "support/scoped_cwd.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "patcher/sinks.hpp"

using YSE::PATCHER::fileScheduler;
using YSE::PATCHER::patcherImplementation;

namespace {

  // A target for a request. The scheduler only ever reads its id, never
  // dereferences it after the request is made, so this is all a target needs to
  // be for the refusal and capacity cases.
  struct Target : TestHelpers::SinkBase {
    Target() : SinkBase(false) {}
    const char* Type() const override {
      return "file_io_target";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}
  };

  std::string TempFile(const char* name) {
    const std::filesystem::path path = TestHelpers::tempRoot() / name;
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return path.string();
  }

  // A scheduler as an object that reads or writes whole files has it.
  struct wholeFileScheduler : fileScheduler {
    wholeFileScheduler() {
      AddLargePlaces();
    }
  };

  std::string ReadAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }

  // A host's path resolver (issue #1255) that writes down every request and,
  // when told to, answers it from inside Resolve the way a synchronous C/C++
  // host would. Otherwise the test answers later, as an asynchronous host does.
  struct RecordingResolver : YSE::pathResolver {
    struct Seen {
      unsigned int id;
      std::string name;
      YSE::PATH_ACCESS access;
      std::string objectType;
      unsigned int objectId;
    };
    std::mutex mutex;
    std::vector<Seen> seen;
    std::string answerInline; // empty: answer later

    void Resolve(const YSE::pathRequest& r) override {
      {
        const std::lock_guard<std::mutex> lock(mutex);
        seen.push_back({r.id, r.name, r.access, r.objectType, r.objectId});
      }
      if (!answerInline.empty()) {
        CHECK(YSE::patcher::ResolveReply(r.id, answerInline.c_str()));
      }
    }

    Seen last() {
      const std::lock_guard<std::mutex> lock(mutex);
      REQUIRE_FALSE(seen.empty());
      return seen.back();
    }
    std::size_t count() {
      const std::lock_guard<std::mutex> lock(mutex);
      return seen.size();
    }
    // The id the request for @p name was posted under.
    unsigned int idOf(const std::string& name) {
      const std::lock_guard<std::mutex> lock(mutex);
      for (const Seen& s : seen) {
        if (s.name == name) return s.id;
      }
      FAIL("never asked about " << name);
      return 0;
    }
  };

  // A target that writes down the tags of the results handed to it, in the
  // order they come (issue #1376).
  struct OrderTarget : Target {
    std::string delivered;
    std::string failed;
    void DeliverFileResult(const YSE::PATCHER::fileResult& r, YSE::THREAD) override {
      delivered.push_back(static_cast<char>('0' + r.tag));
      if (!r.ok) failed.push_back(static_cast<char>('0' + r.tag));
    }
  };

  // The order the tasks of an ordering test ran in, written on the
  // background pool and read after WaitIdle has joined them (issue #1376).
  std::string gRan;
  bool AppendTask(char* args, std::size_t bytes) {
    gRan.append(args, bytes);
    return true;
  }
  bool AppendPathTask(char* args, std::size_t bytes, const char*) {
    gRan.append(args, bytes);
    return true;
  }

  // What a path task was handed, written by the task on the background pool
  // and read after WaitIdle has joined it.
  std::string gTaskPath;
  bool gTaskGotNull = false;
  int gTaskCalls = 0;
  bool RecordPathTask(char*, std::size_t, const char* path) {
    gTaskCalls++;
    gTaskGotNull = path == nullptr;
    gTaskPath = path != nullptr ? path : "";
    return true;
  }

  using TestHelpers::PoolBlocker;

} // namespace

TEST_SUITE("patcher") {

  // ─── what a request refuses ─────────────────────────────────────────────────

  TEST_CASE("fileScheduler: a malformed request is refused and counted (#683)") {
    wholeFileScheduler io;
    Target target;
    const std::string ok = "somewhere.txt";
    const std::string tooLong(fileScheduler::PATH_CAPACITY, 'x');

    CHECK_FALSE(io.RequestRead(nullptr, 0, ok.c_str(), ok.size()));
    CHECK_FALSE(io.RequestRead(&target, 0, nullptr, 0));
    CHECK_FALSE(io.RequestRead(&target, 0, ok.c_str(), 0));
    CHECK_FALSE(io.RequestRead(&target, 0, tooLong.c_str(), tooLong.size()));
    // Refused rather than truncated: a path cut short names a different file,
    // and a payload cut short is a different file's worth of contents.
    CHECK_FALSE(io.RequestWrite(&target, 0, ok.c_str(), ok.size(), tooLong.c_str(),
                                fileScheduler::BYTES_CAPACITY + 1));

    CHECK(io.Dropped() == 5);
    CHECK(io.PendingCount() == 0);
  }

  TEST_CASE("fileScheduler: a full table refuses rather than waits (#683)") {
    // Nothing here calls DeliverComplete, so every finished request stays in its
    // slot: exactly the state a patcher that is not rendering ends up in. The
    // point is that the request past the bound comes back false — a message
    // handler that may be the audio callback cannot be made to wait for a disk.
    wholeFileScheduler io;
    Target target;
    const std::string path = TempFile("yse_file_io_absent_683.txt");

    for (std::size_t i = 0; i < fileScheduler::CAPACITY; i++) {
      CHECK(io.RequestRead(&target, (int)i, path.c_str(), path.size()));
    }
    CHECK(io.PendingCount() == fileScheduler::CAPACITY);

    CHECK_FALSE(io.RequestRead(&target, 99, path.c_str(), path.size()));
    CHECK(io.Dropped() == 1);

    io.WaitIdle();
  }

  // ─── the disk half ──────────────────────────────────────────────────────────

  TEST_CASE("fileScheduler: a write lands on disk and reads back byte for byte (#683)") {
    // The plumbing on its own, with no object in the way: what goes into a
    // request is what ends up in the file. Binary rather than text, because a
    // consumer that writes a standard MIDI file (#692) needs the bytes untouched.
    // Relative, inside the working directory: without a resolver an absolute
    // write is refused (issue #1315).
    const TestHelpers::ScopedWorkingDirectory cwd("yse_file_io_bytes_683");
    const std::string path = "yse_file_io_bytes_683.bin";
    std::string payload;
    for (int i = 0; i < 256; i++)
      payload.push_back((char)i);

    wholeFileScheduler io;
    Target target;
    REQUIRE(io.RequestWrite(&target, 0, path.c_str(), path.size(), payload.data(), payload.size()));
    io.WaitIdle();

    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    const std::string written((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    CHECK(written.size() == payload.size());
    CHECK(written == payload);
  }

  // ─── tasks (issue #1039) ────────────────────────────────────────────────────

  TEST_CASE("fileScheduler: a task without a function or with too many bytes is refused (#1039)") {
    fileScheduler io;
    Target target;
    const std::string big(fileScheduler::BYTES_CAPACITY + 1, 'x');
    auto task = [](char*, std::size_t) { return true; };
    CHECK_FALSE(io.RequestTask(&target, 0, nullptr, "a", 1));
    CHECK_FALSE(io.RequestTask(nullptr, 0, task, "a", 1));
    CHECK_FALSE(io.RequestTask(&target, 0, task, big.data(), big.size()));
    CHECK_FALSE(io.RequestTask(&target, 0, task, nullptr, 4));
    CHECK(io.Dropped() == 4);
    // No arguments at all is a valid task.
    CHECK(io.RequestTask(&target, 0, task, nullptr, 0));
    io.WaitIdle();
  }

  TEST_CASE("fileScheduler: tasks run in request order on a copy of their arguments (#1039)") {
    // ~buffer relies on the order: `clear` then `fill` then a query must not be
    // reordered. The arguments are copied at request time, so the caller's
    // buffer can change at once.
    static std::string order;
    order.clear();
    auto task = [](char* args, std::size_t bytes) {
      order.append(args, bytes);
      args[0] = '!'; // a reply, in place
      return true;
    };
    fileScheduler io;
    Target target;
    char word[2] = {'a', '\0'};
    for (char c : {'a', 'b', 'c', 'd'}) {
      word[0] = c;
      REQUIRE(io.RequestTask(&target, 0, task, word, 1));
    }
    word[0] = 'z';
    io.WaitIdle();
    CHECK(order == "abcd");
  }

  // ─── the places for whole files (issue #1482) ───────────────────────────────

  TEST_CASE("fileScheduler: whole files and large tasks need the large places (#1482)") {
    fileScheduler io;
    Target target;
    const std::string path = TempFile("yse_file_io_places_1482.txt");
    auto task = [](char*, std::size_t) { return true; };
    const std::string small(fileScheduler::SMALL_CAPACITY, 'x');
    const std::string large(fileScheduler::SMALL_CAPACITY + 1, 'x');

    CHECK_FALSE(io.HasLargePlaces());
    CHECK_FALSE(io.RequestRead(&target, 0, path.c_str(), path.size()));
    CHECK_FALSE(io.RequestWrite(&target, 0, path.c_str(), path.size(), "a", 1));
    CHECK_FALSE(io.RequestTask(&target, 0, task, large.data(), large.size()));
    CHECK(io.Dropped() == 3);
    CHECK(io.PendingCount() == 0);
    CHECK(io.RequestTask(&target, 0, task, small.data(), small.size()));

    io.AddLargePlaces();
    CHECK(io.HasLargePlaces());
    CHECK(io.RequestTask(&target, 0, task, large.data(), large.size()));
    CHECK(io.RequestRead(&target, 0, path.c_str(), path.size()));
    CHECK(io.Dropped() == 3);
    io.WaitIdle();
  }

  TEST_CASE("fileScheduler: the large places come while a task waits, and leave it alone (#1482)") {
    // The object that reads a file can join while the tasks of others are on their
    // way: each keeps the arguments it has.
    static std::string ran;
    ran.clear();
    auto task = [](char* args, std::size_t bytes) {
      ran += std::string(args, 1) + std::to_string(bytes) + " ";
      return true;
    };
    fileScheduler io;
    Target target;
    const std::string large(fileScheduler::BYTES_CAPACITY, 'c');
    {
      const PoolBlocker blocker;
      REQUIRE(io.RequestTask(&target, 0, task, "ab", 2));
      io.AddLargePlaces();
      io.AddLargePlaces();
      REQUIRE(io.RequestTask(&target, 0, task, large.data(), large.size()));
      REQUIRE(io.RequestTask(&target, 0, task, "bcd", 3));
      REQUIRE(io.RequestTask(&target, 0, task, large.data(), large.size()));
    }
    io.WaitIdle();
    CHECK(ran == "a2 c131072 b3 c131072 ");
  }

  TEST_CASE("fileScheduler: the large places come while another thread asks for tasks (#1482)") {
    // The audio thread asks, a control thread adds the object. For TSan.
    auto task = [](char* args, std::size_t bytes) { return bytes == 0 || args[bytes - 1] == 'z'; };
    fileScheduler io;
    Target target;
    const std::string small(8, 'z');
    const std::string large(fileScheduler::SMALL_CAPACITY + 8, 'z');
    std::atomic<bool> stop{false};
    std::atomic<int> largeOnes{0};
    std::thread asking([&] {
      while (!stop.load()) {
        io.RequestTask(&target, 0, task, small.data(), small.size());
        if (io.RequestTask(&target, 0, task, large.data(), large.size())) largeOnes++;
        io.DeliverComplete(nullptr, YSE::T_GUI);
      }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(largeOnes.load() == 0);
    io.AddLargePlaces();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (largeOnes.load() < 20 && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop = true;
    asking.join();
    CHECK(largeOnes.load() >= 20);
    io.WaitIdle();
  }

  TEST_CASE("fileScheduler: only an object with whole files brings the large places (#1482)") {
    patcherImplementation p(1, nullptr);
    REQUIRE(p.CreateObject("~groove", "no_buffer_1482") != nullptr);
    REQUIRE(p.CreateObject("~cycle", "") != nullptr);
    fileScheduler* io = p.FileIO();
    REQUIRE(io != nullptr);
    CHECK_FALSE(io->HasLargePlaces());

    // The table stays: what is in it goes on.
    REQUIRE(p.CreateObject(YSE::OBJ::G_COLL, "") != nullptr);
    CHECK(p.FileIO() == io);
    CHECK(io->HasLargePlaces());

    for (const char* type : {".textfile", ".qlist", ".mtr", ".seq", ".dict.serialize",
                             ".dict.deserialize", "~seq", "~capture", "~polybuffer"}) {
      INFO(type);
      patcherImplementation other(1, nullptr);
      REQUIRE(other.CreateObject(type, "") != nullptr);
      REQUIRE(other.FileIO() != nullptr);
      CHECK(other.FileIO()->HasLargePlaces());
    }
  }

  // ─── lifetime ───────────────────────────────────────────────────────────────

  TEST_CASE("fileScheduler: a patcher has no file table until a file-capable object joins (#683)") {
    // A patch of oscillators and arithmetic should not carry the table, so it is
    // built by the first object that needs it — `.coll` asks from its SetParent
    // override.
    patcherImplementation p(1, nullptr);
    CHECK(p.FileIO() == nullptr);

    REQUIRE(p.CreateObject(YSE::OBJ::G_FLOAT, "") != nullptr);
    CHECK(p.FileIO() == nullptr);

    REQUIRE(p.CreateObject(YSE::OBJ::G_COLL, "") != nullptr);
    fileScheduler* io = p.FileIO();
    CHECK(io != nullptr);

    // And exactly one: a second file-capable object finds the table that exists.
    REQUIRE(p.CreateObject(YSE::OBJ::G_COLL, "") != nullptr);
    CHECK(p.FileIO() == io);
  }

  TEST_CASE("fileScheduler: a result for an object deleted mid-flight is dropped (#683)") {
    // The lifetime guarantee, and the reason the job holds no pObject: a live
    // edit can retire the requesting object between the `read` and the block
    // that would deliver it. Delivery re-resolves the target against the pinned
    // snapshot, so a deleted object is simply absent and its result goes
    // nowhere — and the slot still comes back.
    const std::string path = TempFile("yse_file_io_deleted_683.txt");
    {
      std::ofstream out(path, std::ios::binary);
      out << "0, gone;\n";
    }

    patcherImplementation p(1, nullptr);
    YSE::pHandle* coll = p.CreateObject(YSE::OBJ::G_COLL, "");
    REQUIRE(coll != nullptr);
    fileScheduler* io = p.FileIO();
    REQUIRE(io != nullptr);

    coll->SetListData(0, "read " + path);
    CHECK(io->PendingCount() == 1);

    // Retired while the read is still in flight.
    p.DeleteObject(coll);

    io->WaitIdle();
    p.Calculate(YSE::T_DSP);
    CHECK(io->PendingCount() == 0);

    // Still usable afterwards: the dropped result freed its slot rather than
    // stranding it.
    YSE::pHandle* fresh = p.CreateObject(YSE::OBJ::G_COLL, "");
    REQUIRE(fresh != nullptr);
    fresh->SetListData(0, "read " + path);
    CHECK(io->PendingCount() == 1);
    io->WaitIdle();
    p.Calculate(YSE::T_DSP);
    CHECK(io->PendingCount() == 0);

    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  TEST_CASE("fileScheduler: a request still on the pool survives the teardown (#706)") {
    // The scheduler used to leave the join to ~threadPoolJob, which runs in the
    // *base* destructor — after ~fileJob has reset the vtable to one whose
    // run() is pure virtual, and after ~unique_ptr has nulled `entries_`. A
    // worker picking the job up inside that window aborted with "pure virtual
    // function called" (both faults reproduced in the #688 bridge, which has the
    // same construction). Nothing in the suite hit it because a request always
    // finished long before the patcher went away.
    //
    // So make the window instead of waiting for it. The background pool has
    // exactly one worker: park it in a blocker job, arm a read behind it, and
    // only let the blocker go once teardown is under way. On the unfixed code
    // the worker then reaches the job with the derived half already gone and the
    // process aborts; with the join moved to the top of ~fileScheduler the job
    // runs against a whole object and the destructor simply waits for it.
    struct Blocker : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> running{false};
      std::atomic<bool> release{false};
      void run() override {
        running.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire))
          std::this_thread::yield();
      }
    };

    const std::string path = TempFile("yse_file_io_teardown_706.txt");
    {
      std::ofstream out(path, std::ios::binary);
      out << "0, teardown;\n";
    }

    Blocker blocker;
    YSE::INTERNAL::Global().addSlowJob(&blocker);
    // Bounded rather than an open spin: a pool that never started would
    // otherwise hang the suite instead of reporting that it cannot run this. The
    // bound is counted in deliveries of the suite's reference timer rather than
    // in milliseconds (issue #753), so a box too loaded to schedule the worker
    // in time gets proportionally longer while a pool that never runs still
    // fails the REQUIRE below.
    TestHelpers::pacedUntil(5000, [&] { return blocker.running.load(std::memory_order_acquire); });
    REQUIRE(blocker.running.load(std::memory_order_acquire));

    wholeFileScheduler* io = new wholeFileScheduler();
    Target target;
    REQUIRE(io->RequestRead(&target, 0, path.c_str(), path.size()));
    // Queued behind the blocker on the one worker, so it cannot have run yet.
    CHECK(io->PendingCount() == 1);

    std::atomic<bool> tearingDown{false};
    std::thread releaser([&] {
      while (!tearingDown.load(std::memory_order_acquire))
        std::this_thread::yield();
      // Long enough for the destructor to get past the vtable reset (three
      // no-op ~Entry calls away), short enough that the pool is not held up.
      // In reference-timer ticks (issue #753), so the window grows with machine
      // load rather than closing early on a box that has descheduled the
      // destructor.
      TestHelpers::paceWindow(25);
      blocker.release.store(true, std::memory_order_release);
    });

    tearingDown.store(true, std::memory_order_release);
    delete io; // aborted here before #706

    releaser.join();
    blocker.join();

    std::error_code ec;
    std::filesystem::remove(path, ec);
  }

  // ─── the host's path resolver (issue #1255) ─────────────────────────────────

  TEST_CASE("fileScheduler: a resolver places a write, and the request waits for it (#1255)") {
    // The asynchronous shape a Dart host needs: the job posts the name and
    // parks, the answer comes later from another thread, and only then does the
    // disk work happen — at the path the host gave, not the one the patch named.
    const std::string mapped = TempFile("yse_resolver_write_1255.txt");
    wholeFileScheduler io;
    RecordingResolver resolver;
    io.SetResolver(&resolver, 0);
    Target target;
    target.SetStorageID(7);

    const std::string name = "notes_1255.txt";
    REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "abc", 3));
    io.WaitIdle();

    REQUIRE(resolver.count() == 1);
    const RecordingResolver::Seen asked = resolver.last();
    CHECK(asked.id != 0u);
    CHECK(asked.name == name);
    CHECK(asked.access == YSE::PA_WRITE);
    CHECK(asked.objectType == "file_io_target");
    CHECK(asked.objectId == 7u);
    // Parked, not failed and not written: the slot waits for the host.
    CHECK(io.PendingCount() == 1);
    CHECK_FALSE(std::filesystem::exists(mapped));

    // The reply may come from any thread.
    bool answered = false;
    std::thread host([&] { answered = YSE::patcher::ResolveReply(asked.id, mapped.c_str()); });
    host.join();
    CHECK(answered);
    io.WaitIdle();
    CHECK(ReadAll(mapped) == "abc");
    // Answered once: a second answer finds nothing waiting.
    CHECK_FALSE(YSE::patcher::ResolveReply(asked.id, mapped.c_str()));

    io.DeliverComplete(nullptr, YSE::T_GUI);
    CHECK(io.PendingCount() == 0);
    std::error_code ec;
    std::filesystem::remove(mapped, ec);
  }

  TEST_CASE("fileScheduler: a synchronous resolver answers from inside Resolve (#1255)") {
    // A C/C++ host answers before Resolve returns. The reply lands while the
    // job is still running; the job runs again and opens the answer. Absolute
    // names are asked about too, and a path task gets the answer as its path.
    const std::string mapped = TempFile("yse_resolver_sync_1255.wav");
    const std::string absolute = TempFile("yse_resolver_absolute_1255.wav");
    wholeFileScheduler io;
    RecordingResolver resolver;
    resolver.answerInline = mapped;
    io.SetResolver(&resolver, 0);
    Target target;

    gTaskPath.clear();
    gTaskGotNull = true;
    REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_READ, absolute.c_str(), absolute.size(),
                               &RecordPathTask, nullptr, 0));
    io.WaitIdle();
    REQUIRE(resolver.count() == 1);
    CHECK(resolver.last().name == absolute);
    CHECK(resolver.last().access == YSE::PA_READ);
    CHECK_FALSE(gTaskGotNull);
    CHECK(gTaskPath == mapped);
    io.DeliverComplete(nullptr, YSE::T_GUI);
    CHECK(io.PendingCount() == 0);

    // Without a resolver nothing is asked, and the task is told so with a null
    // path: it opens the name it carries, as before #1255. (A read: an
    // absolute write is refused without a resolver since #1321.)
    io.SetResolver(nullptr, 0);
    CHECK_FALSE(io.HasResolver());
    REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_READ, absolute.c_str(), absolute.size(),
                               &RecordPathTask, nullptr, 0));
    io.WaitIdle();
    CHECK(resolver.count() == 1);
    CHECK(gTaskGotNull);
    io.DeliverComplete(nullptr, YSE::T_GUI);

    // A path task needs a path and a function.
    CHECK_FALSE(
        io.RequestPathTask(&target, 0, YSE::PA_READ, nullptr, 0, &RecordPathTask, nullptr, 0));
    CHECK_FALSE(io.RequestPathTask(&target, 0, YSE::PA_READ, "x", 1, nullptr, nullptr, 0));
  }

  TEST_CASE("fileScheduler: a refused, unanswered or orphaned request fails cleanly (#1255)") {
    const std::string mapped = TempFile("yse_resolver_fail_1255.txt");
    const std::string name = "fail_1255.txt";
    RecordingResolver resolver;
    Target target;

    SUBCASE("refused") {
      wholeFileScheduler io;
      io.SetResolver(&resolver, 0);
      REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "x", 1));
      io.WaitIdle();
      const unsigned int id = resolver.last().id;
      CHECK(YSE::patcher::ResolveReply(id, nullptr));
      io.WaitIdle();
      CHECK_FALSE(std::filesystem::exists(mapped));
      // Completed as a failure: the next block frees the slot.
      io.DeliverComplete(nullptr, YSE::T_GUI);
      CHECK(io.PendingCount() == 0);
      CHECK_FALSE(YSE::patcher::ResolveReply(id, mapped.c_str()));
    }

    SUBCASE("an empty or over-long answer refuses") {
      wholeFileScheduler io;
      io.SetResolver(&resolver, 0);
      const std::string tooLong(fileScheduler::PATH_CAPACITY, 'x');
      for (const std::string& answer : {std::string(), tooLong}) {
        REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "x", 1));
        io.WaitIdle();
        CHECK(YSE::patcher::ResolveReply(resolver.last().id, answer.c_str()));
        io.WaitIdle();
        io.DeliverComplete(nullptr, YSE::T_GUI);
        CHECK(io.PendingCount() == 0);
      }
    }

    SUBCASE("timed out") {
      wholeFileScheduler io;
      io.SetResolver(&resolver, 1);
      REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "x", 1));
      io.WaitIdle();
      const unsigned int id = resolver.last().id;
      // Before the deadline a block leaves it parked; after it, the block
      // fails it. Paced rather than slept for one fixed span (#753).
      TestHelpers::pacedUntil(5000, [&] {
        io.DeliverComplete(nullptr, YSE::T_GUI);
        return io.PendingCount() == 0;
      });
      CHECK(io.PendingCount() == 0);
      // Too late: nothing waits under the id any more, and nothing is written.
      CHECK_FALSE(YSE::patcher::ResolveReply(id, mapped.c_str()));
      io.WaitIdle();
      CHECK_FALSE(std::filesystem::exists(mapped));
    }

    SUBCASE("its scheduler is gone") {
      unsigned int id = 0;
      {
        wholeFileScheduler io;
        io.SetResolver(&resolver, 0);
        REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "x", 1));
        io.WaitIdle();
        id = resolver.last().id;
      }
      CHECK_FALSE(YSE::patcher::ResolveReply(id, mapped.c_str()));
      CHECK_FALSE(std::filesystem::exists(mapped));
    }

    CHECK_FALSE(YSE::patcher::ResolveReply(0, mapped.c_str()));
  }

  TEST_CASE("fileScheduler: a patcher hands its resolver to a file table built later (#1255)") {
    // The host installs the resolver on a fresh patch, before any file-capable
    // object has joined it and built the table.
    const std::string mapped = TempFile("yse_resolver_patcher_1255.txt");
    RecordingResolver resolver;
    patcherImplementation p(1, nullptr);
    p.SetPathResolver(&resolver, 0);
    YSE::pHandle* text = p.CreateObject(YSE::OBJ::G_TEXTFILE, "");
    REQUIRE(text != nullptr);
    fileScheduler* io = p.FileIO();
    REQUIRE(io != nullptr);
    CHECK(io->HasResolver());

    text->SetListData(0, "kept");
    text->SetListData(0, "write later_1255.txt");
    io->WaitIdle();
    REQUIRE(resolver.count() == 1);
    CHECK(resolver.last().name == "later_1255.txt");
    CHECK(resolver.last().objectType == YSE::OBJ::G_TEXTFILE);
    CHECK(resolver.last().objectId == text->GetID());
    CHECK(YSE::patcher::ResolveReply(resolver.last().id, mapped.c_str()));
    io->WaitIdle();
    CHECK(ReadAll(mapped) == "kept");

    p.SetPathResolver(nullptr, 0);
    CHECK_FALSE(io->HasResolver());
    std::error_code ec;
    std::filesystem::remove(mapped, ec);
  }

  TEST_CASE("fileScheduler: the in-flight count covers every request not finished yet (#1371)") {
    // What a host polls before destroying a patcher: a request waiting for the
    // pool, one parked on the resolver, and one being answered all count; a
    // finished one waiting only for a render to deliver it does not, since an
    // unmounted patcher never renders.
    const std::string mapped = TempFile("yse_in_flight_1371.txt");
    wholeFileScheduler io;
    CHECK(io.InFlightCount() == 0);
    RecordingResolver resolver;
    io.SetResolver(&resolver, 0);
    Target target;
    const std::string name = "in_flight_1371.txt";

    PoolBlocker blocker;
    REQUIRE(blocker.Park());
    REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "abc", 3));
    // Queued behind the blocker: armed, not run.
    CHECK(io.InFlightCount() == 1);
    CHECK(resolver.count() == 0);
    blocker.Unpark();
    io.WaitIdle();

    // Parked on the resolver.
    REQUIRE(resolver.count() == 1);
    CHECK(io.InFlightCount() == 1);
    CHECK(YSE::patcher::ResolveReply(resolver.last().id, mapped.c_str()));
    io.WaitIdle();
    CHECK(ReadAll(mapped) == "abc");

    // Finished: no longer in flight, though it still waits for delivery.
    CHECK(io.InFlightCount() == 0);
    CHECK(io.PendingCount() == 1);
    io.DeliverComplete(nullptr, YSE::T_GUI);
    CHECK(io.PendingCount() == 0);
    CHECK(io.InFlightCount() == 0);
    std::error_code ec;
    std::filesystem::remove(mapped, ec);
  }

  TEST_CASE("fileScheduler: a request made under a resolver never falls back when it goes "
            "(#1371)") {
    // The host removes its resolver at teardown while a request made under it
    // is still queued on the pool. The job then finds no resolver. It used to
    // take the unresolved path and write the name into the working directory,
    // a place the host never agreed to; now it fails like an unanswered one.
    const TestHelpers::ScopedWorkingDirectory cwd("yse_unasked_1371");
    RecordingResolver resolver;
    Target target;
    const std::string name = "unasked_1371.txt";

    SUBCASE("a write") {
      wholeFileScheduler io;
      io.SetResolver(&resolver, 0);
      PoolBlocker blocker;
      REQUIRE(blocker.Park());
      REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "lost", 4));
      io.SetResolver(nullptr, 0);
      blocker.Unpark();
      io.WaitIdle();
      CHECK(resolver.count() == 0);
      CHECK_FALSE(std::filesystem::exists(cwd.path() / name));
      CHECK(io.InFlightCount() == 0);
      io.DeliverComplete(nullptr, YSE::T_GUI);
      CHECK(io.PendingCount() == 0);

      // Made without a resolver, the same name is the engine's to place.
      REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "kept", 4));
      io.WaitIdle();
      CHECK(ReadAll((cwd.path() / name).string()) == "kept");
      io.DeliverComplete(nullptr, YSE::T_GUI);
    }

    SUBCASE("a path task, written or read") {
      for (const YSE::PATH_ACCESS access : {YSE::PA_WRITE, YSE::PA_READ}) {
        CAPTURE(access);
        wholeFileScheduler io;
        io.SetResolver(&resolver, 0);
        gTaskCalls = 0;
        PoolBlocker blocker;
        REQUIRE(blocker.Park());
        REQUIRE(io.RequestPathTask(&target, 0, access, name.c_str(), name.size(), &RecordPathTask,
                                   nullptr, 0));
        io.SetResolver(nullptr, 0);
        blocker.Unpark();
        io.WaitIdle();
        // Failed without running: the task would have opened the bare name.
        CHECK(gTaskCalls == 0);
        CHECK(resolver.count() == 0);
        io.DeliverComplete(nullptr, YSE::T_GUI);
        CHECK(io.PendingCount() == 0);
      }
    }
  }

  TEST_CASE("fileScheduler: the line for an unasked request is one line, whatever the type "
            "says (#1388)") {
    // FailUnasked() formats the requester's type into its log line. A type is
    // a literal, but one carrying a line break must still not forge a line.
    struct ForgingTarget : Target {
      const char* Type() const override {
        return "evil\n(Error) forged";
      }
    };
    struct Capture : YSE::logHandler {
      void AddMessage(const std::string& message) override {
        const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
        lines.push_back(message);
      }
      std::vector<std::string> Matching(const std::string& needle) {
        const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
        std::vector<std::string> found;
        for (const std::string& line : lines) {
          if (line.find(needle) != std::string::npos) found.push_back(line);
        }
        return found;
      }
      TestHelpers::LogSinkMutex mutex; // not std::mutex: see log_sink_mutex.hpp (#1308)
      std::vector<std::string> lines;
    };

    const TestHelpers::ScopedWorkingDirectory cwd("yse_unasked_1388");
    const YSE::ERROR_LEVEL previous = YSE::Log().getLevel();
    YSE::Log().setLevel(YSE::EL_DEBUG);
    Capture capture;
    YSE::Log().setHandler(&capture);
    {
      RecordingResolver resolver;
      ForgingTarget target;
      const std::string name = "unasked_1388.txt";
      wholeFileScheduler io;
      io.SetResolver(&resolver, 0);
      PoolBlocker blocker;
      REQUIRE(blocker.Park());
      REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "lost", 4));
      io.SetResolver(nullptr, 0);
      blocker.Unpark();
      io.WaitIdle();
      io.DeliverComplete(nullptr, YSE::T_GUI);
    }
    YSE::Log().setHandler(nullptr);
    YSE::Log().setLevel(previous);

    const std::vector<std::string> lines = capture.Matching("path resolver was removed");
    REQUIRE(lines.size() == 1);
    CHECK(lines.front().find("patcher: a evil\\n(Error) forged file request failed") !=
          std::string::npos);
    CHECK(lines.front().find('\n') == std::string::npos);
    CHECK(capture.Matching("(Error) forged").size() == 1);
  }

  // ─── unresolved writes are confined (issue #1315) ───────────────────────────
  //
  // A patch is data the user may have downloaded, and a write truncates what it
  // names. Without a host resolver the engine applies its own policy: a write
  // stays inside the working directory. Reads stay permissive.

  TEST_CASE("fileScheduler: without a resolver, an absolute or escaping write is refused (#1315)") {
    const TestHelpers::ScopedWorkingDirectory cwd("yse_confine_refused_1315");
    std::filesystem::create_directories("songs");
    const std::filesystem::path outside = cwd.path().parent_path() / "yse_confine_escape_1315.txt";
    std::error_code ec;
    std::filesystem::remove(outside, ec);
    const std::string absolute = TempFile("yse_confine_absolute_1315.txt");

    wholeFileScheduler io;
    Target target;
    const std::vector<std::string> refused = {
        absolute,
        "../yse_confine_escape_1315.txt",
        "songs/../../yse_confine_escape_1315.txt",
        "./songs/../../yse_confine_escape_1315.txt",
#ifdef _WIN32
        // A root of any kind: drive-relative, rooted and UNC names.
        "C:yse_confine_drive_1315.txt",
        "\\yse_confine_rooted_1315.txt",
        "\\\\server\\share\\yse_confine_unc_1315.txt",
        "songs\\..\\..\\yse_confine_escape_1315.txt",
#endif
        // Names that normalise to the working directory itself.
        ".",
        "songs/..",
    };
    for (const std::string& name : refused) {
      CAPTURE(name);
      // Accepted as a request: the refusal is the disk half's, on the pool.
      REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "pwned", 5));
      io.WaitIdle();
      io.DeliverComplete(nullptr, YSE::T_GUI);
      CHECK(io.PendingCount() == 0);
    }
    CHECK_FALSE(std::filesystem::exists(absolute));
    CHECK_FALSE(std::filesystem::exists(outside));
    // Nothing landed inside either, under any of the names above. (Not a count
    // of entries: the first log line of a fresh process opens its log file in
    // the working directory.)
    for (const auto& entry : std::filesystem::directory_iterator(cwd.path())) {
      CAPTURE(entry.path().string());
      CHECK(entry.path().filename().string().find("1315") == std::string::npos);
    }

    // Reads are not confined: an absolute name still reads (the maintainer's
    // decision on #1315).
    {
      std::ofstream seed(absolute, std::ios::binary);
      seed << "readable";
    }
    REQUIRE(io.RequestRead(&target, 0, absolute.c_str(), absolute.size()));
    io.WaitIdle();
    CHECK(ReadAll(absolute) == "readable");
    io.DeliverComplete(nullptr, YSE::T_GUI);
    std::filesystem::remove(absolute, ec);
  }

  TEST_CASE(
      "fileScheduler: without a resolver, a write inside the working directory lands (#1315)") {
    const TestHelpers::ScopedWorkingDirectory cwd("yse_confine_allowed_1315");
    std::filesystem::create_directories("songs");

    wholeFileScheduler io;
    Target target;
    const std::vector<std::pair<std::string, std::filesystem::path>> allowed = {
        {"plain_1315.txt", cwd.path() / "plain_1315.txt"},
        {"songs/nested_1315.txt", cwd.path() / "songs" / "nested_1315.txt"},
        {"./songs/../dotted_1315.txt", cwd.path() / "dotted_1315.txt"},
        // On POSIX a backslash is part of the name, not a separator: this is
        // one file in songs/, and its `..` is no parent.
        {"songs/..\\x_1315.txt", cwd.path() / "songs" / "..\\x_1315.txt"},
    };
    for (const auto& entry : allowed) {
      const std::string& name = entry.first;
      const std::filesystem::path& landed = entry.second;
      CAPTURE(name);
#ifdef _WIN32
      if (name.find('\\') != std::string::npos) continue; // a separator there
#endif
      REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "abc", 3));
      io.WaitIdle();
      io.DeliverComplete(nullptr, YSE::T_GUI);
      CHECK(ReadAll(landed.string()) == "abc");
    }
  }

  TEST_CASE("fileScheduler: with a resolver, the host decides, absolute or not (#1315)") {
    // The confinement is the engine's policy for when the host has none. With
    // a resolver installed the host owns the policy: a name that climbs out is
    // asked about like any other, and an absolute answer is written.
    const std::string mapped = TempFile("yse_confine_resolved_1315.txt");
    wholeFileScheduler io;
    RecordingResolver resolver;
    resolver.answerInline = mapped;
    io.SetResolver(&resolver, 0);
    Target target;

    const std::string name = "../../escape_1315.txt";
    REQUIRE(io.RequestWrite(&target, 0, name.c_str(), name.size(), "host", 4));
    io.WaitIdle();
    REQUIRE(resolver.count() == 1);
    CHECK(resolver.last().name == name);
    CHECK(ReadAll(mapped) == "host");
    io.DeliverComplete(nullptr, YSE::T_GUI);

    // An absolute name from the patch, answered with itself, is written too.
    const std::string absolute = TempFile("yse_confine_resolved_abs_1315.txt");
    resolver.answerInline = absolute;
    REQUIRE(io.RequestWrite(&target, 0, absolute.c_str(), absolute.size(), "also", 4));
    io.WaitIdle();
    CHECK(resolver.count() == 2);
    CHECK(ReadAll(absolute) == "also");
    io.DeliverComplete(nullptr, YSE::T_GUI);

    io.SetResolver(nullptr, 0);
    std::error_code ec;
    std::filesystem::remove(mapped, ec);
    std::filesystem::remove(absolute, ec);
  }

  // ─── unresolved sound-file writes are confined too (issue #1321) ───────────
  //
  // ~sfrecord's open and ~buffer's and ~polybuffer's write are path tasks, not
  // WRITE requests. Without a resolver a PA_WRITE task gets the same check, in
  // the scheduler, before the task runs: refused, the task is never called.

  TEST_CASE("fileScheduler: without a resolver, a write task outside the working directory is "
            "refused (#1321)") {
    const TestHelpers::ScopedWorkingDirectory cwd("yse_confine_task_1321");
    std::filesystem::create_directories("songs");
    const std::string absolute = TempFile("yse_confine_task_abs_1321.wav");
    wholeFileScheduler io;
    Target target;

    const std::vector<std::string> refused = {
        absolute,
        "../escape_1321.wav",
        "songs/../../escape_1321.wav",
#ifdef _WIN32
        "C:drive_1321.wav",
        "\\rooted_1321.wav",
        "\\\\server\\share\\unc_1321.wav",
#endif
        ".",
        "songs/..",
    };
    for (const std::string& name : refused) {
      CAPTURE(name);
      gTaskCalls = 0;
      REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_WRITE, name.c_str(), name.size(),
                                 &RecordPathTask, nullptr, 0));
      io.WaitIdle();
      CHECK(gTaskCalls == 0);
      io.DeliverComplete(nullptr, YSE::T_GUI);
      CHECK(io.PendingCount() == 0);
    }

    // Inside the working directory the task runs and opens its own name.
    for (const char* name : {"take_1321.wav", "songs/take_1321.wav", "./songs/../take_1321.wav"}) {
      CAPTURE(name);
      gTaskCalls = 0;
      gTaskGotNull = false;
      REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_WRITE, name, std::strlen(name),
                                 &RecordPathTask, nullptr, 0));
      io.WaitIdle();
      CHECK(gTaskCalls == 1);
      CHECK(gTaskGotNull);
      io.DeliverComplete(nullptr, YSE::T_GUI);
    }

    // Reads are not confined: an absolute read task still runs.
    gTaskCalls = 0;
    REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_READ, absolute.c_str(), absolute.size(),
                               &RecordPathTask, nullptr, 0));
    io.WaitIdle();
    CHECK(gTaskCalls == 1);
    io.DeliverComplete(nullptr, YSE::T_GUI);
  }

  TEST_CASE("fileScheduler: with a resolver, a write task goes where the host says (#1321)") {
    // The host owns the policy: a name that climbs out is asked about, and the
    // task gets the answer, absolute or not.
    const std::string mapped = TempFile("yse_confine_task_resolved_1321.wav");
    wholeFileScheduler io;
    RecordingResolver resolver;
    resolver.answerInline = mapped;
    io.SetResolver(&resolver, 0);
    Target target;

    for (const std::string& name : {std::string("../../escape_1321.wav"), mapped}) {
      CAPTURE(name);
      gTaskCalls = 0;
      gTaskPath.clear();
      REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_WRITE, name.c_str(), name.size(),
                                 &RecordPathTask, nullptr, 0));
      io.WaitIdle();
      CHECK(resolver.last().name == name);
      CHECK(resolver.last().access == YSE::PA_WRITE);
      CHECK(gTaskCalls == 1);
      CHECK(gTaskPath == mapped);
      io.DeliverComplete(nullptr, YSE::T_GUI);
    }
    CHECK(resolver.count() == 2);
    io.SetResolver(nullptr, 0);
  }

  // ─── the order of a patcher's requests (issue #1376) ───────────────────────
  //
  // A request the host's resolver has not answered parks its slot so the
  // pool's one worker moves on. It must not move on to the patcher's *later*
  // requests: ~sflist's `open note.wav` then `preload 2` lost cue 2 because
  // the preload ran while the open waited for the host.

  TEST_CASE("fileScheduler: a request waits for every one made before it, answered or not "
            "(#1376)") {
    wholeFileScheduler io;
    RecordingResolver resolver;
    io.SetResolver(&resolver, 0);
    OrderTarget target;
    YSE::PATCHER::GraphState graph;
    graph.objects.push_back(&target);
    gRan.clear();

    REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_READ, "a.wav", 5, &AppendPathTask, "a", 1));
    REQUIRE(io.RequestTask(&target, 1, &AppendTask, "b", 1));
    REQUIRE(io.RequestPathTask(&target, 2, YSE::PA_READ, "c.wav", 5, &AppendPathTask, "c", 1));
    REQUIRE(io.RequestTask(&target, 3, &AppendTask, "d", 1));
    io.WaitIdle();
    // Both names are put to the host at once, but nothing has run: the plain
    // task waits for the path task before it.
    CHECK(resolver.count() == 2);
    CHECK(gRan.empty());
    CHECK(io.InFlightCount() == 4);

    // The host answers the later name first. It still waits for `a` and `b`.
    CHECK(YSE::patcher::ResolveReply(resolver.idOf("c.wav"), "/host/c.wav"));
    io.WaitIdle();
    CHECK(gRan.empty());
    io.DeliverComplete(&graph, YSE::T_GUI);
    CHECK(target.delivered.empty());
    CHECK(io.InFlightCount() == 4);

    CHECK(YSE::patcher::ResolveReply(resolver.idOf("a.wav"), "/host/a.wav"));
    io.WaitIdle();
    CHECK(gRan == "abcd");
    CHECK(io.InFlightCount() == 0);
    io.DeliverComplete(&graph, YSE::T_GUI);
    CHECK(target.delivered == "0123");
    CHECK(target.failed.empty());
    CHECK(io.PendingCount() == 0);
    io.SetResolver(nullptr, 0);
  }

  TEST_CASE("fileScheduler: results come back in request order, whichever slots they took "
            "(#1376)") {
    // `x` frees slot 0 while `y` still waits for the host in slot 1, so `z`
    // takes slot 0. Walking the slots would hand `z` out before `y`.
    wholeFileScheduler io;
    RecordingResolver resolver;
    io.SetResolver(&resolver, 0);
    OrderTarget target;
    YSE::PATCHER::GraphState graph;
    graph.objects.push_back(&target);
    gRan.clear();

    REQUIRE(io.RequestTask(&target, 0, &AppendTask, "x", 1));
    REQUIRE(io.RequestPathTask(&target, 1, YSE::PA_READ, "y.wav", 5, &AppendPathTask, "y", 1));
    io.WaitIdle();
    io.DeliverComplete(&graph, YSE::T_GUI);
    CHECK(target.delivered == "0");
    REQUIRE(io.RequestTask(&target, 2, &AppendTask, "z", 1));
    io.WaitIdle();
    CHECK(gRan == "x");

    CHECK(YSE::patcher::ResolveReply(resolver.idOf("y.wav"), "/host/y.wav"));
    io.WaitIdle();
    CHECK(gRan == "xyz");
    io.DeliverComplete(&graph, YSE::T_GUI);
    CHECK(target.delivered == "012");
    CHECK(io.PendingCount() == 0);
    io.SetResolver(nullptr, 0);
  }

  TEST_CASE("fileScheduler: a request refused or timed out by the host lets the next one go "
            "(#1376)") {
    OrderTarget target;
    YSE::PATCHER::GraphState graph;
    graph.objects.push_back(&target);
    RecordingResolver resolver;
    gRan.clear();

    SUBCASE("refused") {
      wholeFileScheduler io;
      io.SetResolver(&resolver, 0);
      REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_READ, "a.wav", 5, &AppendPathTask, "a", 1));
      REQUIRE(io.RequestTask(&target, 1, &AppendTask, "b", 1));
      io.WaitIdle();
      CHECK(gRan.empty());
      CHECK(YSE::patcher::ResolveReply(resolver.idOf("a.wav"), nullptr));
      io.WaitIdle();
      CHECK(gRan == "b");
      io.DeliverComplete(&graph, YSE::T_GUI);
      CHECK(target.delivered == "01");
      CHECK(target.failed == "0");
      io.SetResolver(nullptr, 0);
    }

    SUBCASE("timed out") {
      wholeFileScheduler io;
      io.SetResolver(&resolver, 1);
      REQUIRE(io.RequestPathTask(&target, 0, YSE::PA_READ, "a.wav", 5, &AppendPathTask, "a", 1));
      REQUIRE(io.RequestTask(&target, 1, &AppendTask, "b", 1));
      io.WaitIdle();
      CHECK(gRan.empty());
      // The block that fails `a` at its deadline sends `b` to the pool.
      TestHelpers::pacedUntil(5000, [&] {
        io.DeliverComplete(&graph, YSE::T_GUI);
        io.WaitIdle();
        return io.PendingCount() == 0;
      });
      CHECK(gRan == "b");
      CHECK(target.delivered == "01");
      CHECK(target.failed == "0");
      io.SetResolver(nullptr, 0);
    }
  }
}
