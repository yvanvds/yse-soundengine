// Concurrency stress test for the patcher (issue #229) — the acceptance gate
// for epic #189 (wait-free graph rearchitecture).
//
// The races the epic fixes were found by code audit, not by a test: nothing
// exercised concurrent live editing of a *rendering* patcher, so a regression
// would slip through. This test drives one thread rendering blocks
// (`Calculate`, the audio-thread entry point) while other threads mutate the
// same patcher, and is meant to be run under ThreadSanitizer + AddressSanitizer
// (see the `tsan` / `asan` presets and the CI legs). On pre-epic code it trips
// TSan/ASan almost immediately; on post-epic code it must stay clean.
//
// Threading model — deliberately mirrors the ownership split the epic designed:
//   * one render thread  : the audio thread. Calls `Calculate` in a tight loop,
//                          lock-free, reading only the published GraphState.
//   * one editor thread  : the structural / file-handler control path. Owns the
//                          entire handle lifecycle (create/delete/connect/
//                          disconnect/ParseJSON/Clear/SetName), so no other
//                          thread can ever touch a freed handle. All of these
//                          serialise on the patcher's `mtx`.
//   * two value threads  : the value control path. PassBang/PassData address
//                          receivers by *name* (never by handle), so they are
//                          safe regardless of what the editor does to the graph,
//                          and two of them stress the multi-producer queue.
//
// Coverage is limited to the paths the epic already made safe. In-place
// `pHandle::SetParams` re-parse (which reallocates a live object's pins and is
// NOT routed through the swap) is a separate, still-open race tracked as #234;
// this harness is extended to drive it once that lands. Pin-count reallocation
// is exercised here only through the safe paths: creating `gGate`/`gSwitch`
// with varying pin counts (the `PARM_PARSE` grow runs off-thread under `mtx`
// before the swap) and re-parsing whole graphs via ParseJSON.
//
// doctest assertion macros are not thread-safe, so the worker threads call none
// of them: a race/UAF is caught by the sanitizer aborting the process, and the
// logical post-conditions are asserted on the main thread after every worker
// has joined. Logging is silenced for the duration — the engine logger writes a
// shared ofstream without a lock (a debug build logs on every edit), so leaving
// it on would trip TSan on the logger rather than on the code under test.
//
// No audio device required.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "patcher/patcherImplementation.h"
#include "patcher/namedStore.h"
#include "patcher/genericObjects/gColl.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "dsp/buffer.hpp"
#include "implementations/logImplementation.h"
#include "internal/global.h"
#include "internal/namedBus.h"
#include "internal/threadPool.h"
#include "support/null_device.hpp"
#include "support/pool_blocker.hpp"
#include "rendered_patcher.hpp"
#include "support/timer_pacing.hpp"

using YSE::PATCHER::patcherImplementation;

namespace {

  // Receiver names shared between the editor (which creates/destroys them) and
  // the value threads (which target them by name). A small pool keeps the "hit"
  // rate high while still racing creation/deletion, so both the delivered and
  // the not-found value paths are exercised.
  const char* const kReceiverNames[] = {"a", "b", "c"};
  constexpr int kReceiverCount = 3;

  // A raii guard that silences the global logger for the lifetime of the test
  // and restores the previous level on the way out. Set before any worker
  // thread starts and restored after all have joined, so the single write to
  // the shared `level` happens-before / happens-after every read.
  struct LogSilencer {
    YSE::ERROR_LEVEL previous;
    LogSilencer() : previous(YSE::INTERNAL::LogImpl().getLevel()) {
      YSE::INTERNAL::LogImpl().setLevel(YSE::EL_NONE);
    }
    ~LogSilencer() {
      YSE::INTERNAL::LogImpl().setLevel(previous);
    }
  };

  // The sound manager's delete job, reduced to the two calls that touch the
  // patcher: a patcher whose last owner is a sound goes on the background pool.
  struct SoundRelease : YSE::INTERNAL::threadPoolJob {
    patcherImplementation* graph = nullptr;
    void run() override {
      if (graph->ReleaseFromSound()) delete graph;
    }
  };

  // Whether the pool gets through what it has been handed so far, asked by
  // handing it one thing more. Bounded. Outlives whatever may hold the pool up:
  // destroying it joins it.
  struct PoolProbe : YSE::INTERNAL::threadPoolJob {
    std::atomic<bool> ran{false};
    void run() override {
      ran.store(true, std::memory_order_release);
    }
    bool Reached() {
      ran.store(false, std::memory_order_relaxed);
      YSE::INTERNAL::Global().addSlowJob(this);
      return TestHelpers::pacedUntil(5000, [this] { return ran.load(std::memory_order_acquire); });
    }
  };

  // A patcher's send handler that keeps the first timer tick to reach it until
  // the test lets it go (issue #1525). Bounded, so a test that fails still ends.
  // A send from the thread that made it, such as a .metro's start bang, passes.
  struct TickHolder : YSE::oscHandler {
    std::atomic<bool> inside{false};
    std::atomic<bool> release{false};
    std::atomic<bool> left{false};
    std::atomic<int> after{0};
    // Run by the tick once it is let go, still inside the callback.
    std::function<void()> then;

    void Send(const std::string&) override {
      Hold();
    }
    void Send(const std::string&, int) override {
      Hold();
    }
    void Send(const std::string&, float) override {
      Hold();
    }
    void Send(const std::string&, const std::string&) override {
      Hold();
    }

    bool WaitInside() {
      return TestHelpers::pacedUntil(5000, [this] { return inside.load(); });
    }

  private:
    const std::thread::id host_ = std::this_thread::get_id();

    void Hold() {
      if (std::this_thread::get_id() == host_) return;
      if (inside.exchange(true)) {
        after.fetch_add(1);
        return;
      }
      TestHelpers::pacedUntil(20000, [this] { return release.load(); });
      if (then) then();
      left.store(true);
    }
  };

  // Block the test thread until every worker counter has moved off zero, so the
  // fixed loop that follows overlaps work the workers are actually doing. A
  // spawned thread is not guaranteed to run before a short loop on the test
  // thread ends, and on a loaded box it often doesn't (#1182): the progress
  // check then fails although the behaviour under test is fine. Yields rather
  // than sleeps, and has no deadline: a worker that never starts is a hang,
  // which the ctest timeout reports.
  template <typename... Counters> void waitForProgress(const Counters&... counters) {
    while (!((counters.load(std::memory_order_relaxed) > 0) && ...))
      std::this_thread::yield();
  }

  // A small, self-contained graph (noise -> dac, plus a receiver named "a")
  // dumped once at setup. The editor re-parses this via ParseJSON to exercise
  // the file-handler swap path with a known, bounded object set.
  std::string makeSavedGraph() {
    patcherImplementation seed(1, nullptr);
    YSE::pHandle* noise = seed.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = seed.CreateObject(YSE::OBJ::D_DAC, "");
    seed.Connect(noise, 0, dac, 0);
    seed.CreateObject(YSE::OBJ::G_RECEIVE, "a");
    return seed.DumpJSON();
  }

  // A live object the editor owns: its handle plus a stable, monotonically
  // increasing creation order. Edges are only ever added from a lower `seq` to a
  // higher one, so the message/DSP graph the editor builds is always acyclic —
  // a value delivered into it can't feed back and recurse forever (patcher
  // objects have no message-loop guard; feedback recursion is a separate,
  // pre-existing hazard, tracked as #236). `seq` is a fixed total order, so the
  // acyclicity survives deletions (which shuffle vector positions).
  struct Node {
    YSE::pHandle* h;
    int seq;
  };

  // The editor thread body: a deterministic (fixed-seed) randomized mix of every
  // safe control-thread operation, run for `iterations` steps. It owns `live`,
  // the set of handles it has created and not yet deleted, so it never hands a
  // freed handle to any other thread (there is none) or reuses one itself.
  void runEditor(patcherImplementation& p, const std::string& savedGraph, int iterations) {
    // Fixed seed on purpose: a stress failure must be replayable bit-for-bit, so
    // the editor's operation stream is deterministic across runs.
    std::mt19937 rng(0xC0FFEE); // NOLINT(cert-msc51-cpp,bugprone-random-generator-seed)
    auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };

    std::vector<Node> live;
    live.reserve(32);
    int nextRecv = 0;
    int nextSeq = 0;

    for (int i = 0; i < iterations; ++i) {
      // Weighted operation choice: mostly cheap create/connect/disconnect churn,
      // with rarer heavyweight file-handler ops so the swap/retire/reclaim path
      // runs constantly without the object set exploding.
      int op = pick(100);

      if (op < 30 && live.size() < 20) {
        // CREATE — spread across plain, DSP and pin-reallocating generic types.
        // gSend/gReceive bus feedback is deliberately out of scope: gSend
        // publishes through the process-global NamedBus, a different subsystem
        // from the patcher GraphState epic. gReceive is kept (it is the value-
        // queue delivery target); gSend is not created here.
        int kind = pick(5);
        YSE::pHandle* h = nullptr;
        switch (kind) {
        case 0:
          h = p.CreateObject(YSE::OBJ::D_NOISE, "");
          break;
        case 1:
          h = p.CreateObject(YSE::OBJ::D_DAC, "");
          break;
        case 2:
          // gGate with 2..5 outlets: PARM_PARSE grows `outputs` at construction.
          h = p.CreateObject(YSE::OBJ::G_GATE, std::to_string(2 + pick(4)));
          break;
        case 3:
          // gSwitch with 2..5 inlets: PARM_PARSE grows `inputs` at construction.
          h = p.CreateObject(YSE::OBJ::G_SWITCH, std::to_string(2 + pick(4)));
          break;
        case 4:
          h = p.CreateObject(YSE::OBJ::G_RECEIVE, kReceiverNames[nextRecv++ % kReceiverCount]);
          break;
        default:
          break;
        }
        if (h != nullptr) live.push_back({h, nextSeq++});

      } else if (op < 55 && live.size() >= 2) {
        // CONNECT outlet 0 -> inlet 0, always from the lower-seq object to the
        // higher-seq one so the graph stays acyclic (see Node). Only when both
        // pins actually exist (a ~dac has no outlet, a ~noise no inlet). This
        // models a well-behaved editor; the harness targets concurrency, not
        // input validation — Disconnect with a missing pin is a separate latent
        // null-deref, tracked as #235.
        int a = pick(static_cast<int>(live.size()));
        int b = pick(static_cast<int>(live.size()));
        if (live[a].seq > live[b].seq) std::swap(a, b);
        if (a != b && live[a].h->GetOutputs() > 0 && live[b].h->GetInputs() > 0)
          p.Connect(live[a].h, 0, live[b].h, 0);

      } else if (op < 70 && live.size() >= 2) {
        // DISCONNECT — harmless if the pair was never connected, as long as both
        // pins exist and the direction matches a possible CONNECT (lower -> higher).
        int a = pick(static_cast<int>(live.size()));
        int b = pick(static_cast<int>(live.size()));
        if (live[a].seq > live[b].seq) std::swap(a, b);
        if (a != b && live[a].h->GetOutputs() > 0 && live[b].h->GetInputs() > 0)
          p.Disconnect(live[a].h, 0, live[b].h, 0);

      } else if (op < 82 && !live.empty()) {
        // DELETE a random live object and drop it from our set.
        int a = pick(static_cast<int>(live.size()));
        p.DeleteObject(live[a].h);
        live.erase(live.begin() + a);

      } else if (op < 90) {
        // RENAME — re-anchors every gReceive bus subscription.
        p.SetName("stress_" + std::to_string(pick(4)));

      } else if (op < 96) {
        // FILE-HANDLER: clear the whole graph then re-parse the saved one in a
        // single swap. Clear frees every handle we own, so reset `live` too;
        // the re-parsed objects are owned by the patcher (untracked here) and
        // reclaimed by the next Clear or at teardown.
        p.Clear();
        live.clear();
        p.ParseJSON(savedGraph);

      } else {
        // DUMP — reads the object set under mtx; cheap consistency exercise.
        volatile std::size_t n = p.DumpJSON().size();
        (void)n;
      }
    }
  }

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("concurrency: live-edit a rendering patcher under sanitizers") {
    LogSilencer silence;

    TestHelpers::RenderedPatcher p(1);

    // Seed a baseline so the very first rendered block has a graph to walk.
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise, 0, dac, 0);
    p.CreateObject(YSE::OBJ::G_RECEIVE, "a");

    const std::string savedGraph = makeSavedGraph();

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};

    // Audio thread: render continuously, lock-free.
    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });

    // Value threads: flood bang/int/float/list at the receiver-name pool. Names
    // are re-resolved against the pinned snapshot on the audio thread, so a
    // concurrently-deleted receiver simply drops the message.
    auto valueBody = [&](int seed) {
      std::mt19937 rng(static_cast<unsigned>(0xA5 + seed));
      while (!stop.load(std::memory_order_relaxed)) {
        const char* to = kReceiverNames[rng() % kReceiverCount];
        switch (rng() % 4) {
        case 0:
          p.PassBang(to, YSE::T_GUI);
          break;
        case 1:
          p.PassData(static_cast<int>(rng() % 1000), to, YSE::T_GUI);
          break;
        case 2:
          p.PassData(static_cast<float>(rng() % 1000) * 0.01f, to, YSE::T_GUI);
          break;
        case 3:
          p.PassData(std::string("v") + std::to_string(rng() % 100), to, YSE::T_GUI);
          break;
        default:
          break;
        }
      }
    };
    std::thread value0(valueBody, 0);
    std::thread value1(valueBody, 1);

    waitForProgress(blocks);

    // Editor thread: the structural / file-handler churn. When it finishes the
    // stress window is over.
    std::thread editor([&] { runEditor(p, savedGraph, 4000); });

    editor.join();
    stop.store(true, std::memory_order_relaxed);
    value0.join();
    value1.join();
    render.join();

    // The audio thread kept running throughout.
    CHECK(blocks.load() > 0);

    // The patcher is still fully functional after the storm: a known graph
    // renders audio again.
    p.Clear();
    YSE::pHandle* n2 = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* d2 = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(n2, 0, d2, 0);
    p.Calculate(YSE::T_DSP);
    CHECK_FALSE(p.output[0].isSilent());

    // Retired state drains on the background pool rather than piling up until
    // teardown. Keep the epoch advancing so any snapshot inside the +2 grace
    // can cross it, then assert only a handful remain pending. The budget is
    // counted in deliveries of the suite's reference timer rather than in
    // milliseconds (issue #753), so it stretches with machine load exactly as
    // the background pool does.
    TestHelpers::pacedPump(
        2000, [&] { return p.PendingRetired() <= 4; },
        [&] {
          p.Connect(n2, 0, d2, 0);
          p.Calculate(YSE::T_DSP);
          p.Disconnect(n2, 0, d2, 0);
          p.Calculate(YSE::T_DSP);
          p.Calculate(YSE::T_DSP);
        });
    CHECK(p.PendingRetired() <= 4);
  }

  // Issue #937: the three enumeration calls walked `objects` without mtx, so a
  // host reading the patch on one thread (an editor redrawing it) while another
  // thread edited it iterated a std::map that was being inserted into and erased
  // from. The reader never dereferences what it gets back: a handle it is
  // handed can be deleted by the editor a moment later, which is the host's
  // lifetime contract and not this issue. What must hold is that the lookup
  // itself never walks a tree another thread is rebalancing — TSan reports that
  // as a data race on the map nodes, ASan as a use-after-free of an erased one.
  TEST_CASE("concurrency: enumerating objects while another thread edits") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    const std::string savedGraph = makeSavedGraph();

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};

    std::thread reader([&] {
      std::uint64_t found = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        const unsigned int count = p.Objects();
        for (unsigned int i = 0; i <= count; i++) {
          if (p.GetHandleFromList(i) != nullptr) found++;
        }
        for (unsigned int id = 0; id < 8; id++) {
          if (p.GetHandleFromID(id) != nullptr) found++;
        }
        reads.fetch_add(1, std::memory_order_relaxed);
      }
      (void)found;
    });

    waitForProgress(reads);

    // Churn the object set through every path that inserts into or erases from
    // it: single create/delete, Clear, and a ParseJSON build.
    std::thread editor([&] {
      std::vector<YSE::pHandle*> live;
      for (int i = 0; i < 1500; ++i) {
        switch (i % 5) {
        case 0:
        case 1:
          live.push_back(p.CreateObject(YSE::OBJ::G_GATE, "2"));
          break;
        case 2:
          if (!live.empty()) {
            p.DeleteObject(live.back());
            live.pop_back();
          }
          break;
        case 3:
          if (i % 50 == 3) {
            p.Clear();
            live.clear();
            p.ParseJSON(savedGraph);
          }
          break;
        default:
          live.push_back(p.CreateObject(YSE::OBJ::G_RECEIVE, "a"));
          break;
        }
      }
    });

    editor.join();
    stop.store(true, std::memory_order_relaxed);
    reader.join();

    CHECK(reads.load() > 0);

    // The enumeration still answers correctly once the churn is over: every
    // listed object is found again by its own ID, and nothing past the end is.
    const unsigned int count = p.Objects();
    CHECK(count > 0u);
    for (unsigned int i = 0; i < count; i++) {
      YSE::pHandle* h = p.GetHandleFromList(i);
      REQUIRE(h != nullptr);
      CHECK(p.GetHandleFromID(h->GetID()) == h);
    }
    CHECK(p.GetHandleFromList(count) == nullptr);
  }

  // Issue #940: DumpState took each stateful object's store guard as a
  // try-lock and returned without writing when it lost, so a save that reached
  // a `.coll` while a message was inside it left the object's "state" key out
  // of the file — silently. A second thread keeps a message in the store almost
  // all the time; every one of the saves must still carry the contents.
  TEST_CASE("concurrency: saving a patch while a message is using a stateful object") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* coll = p.CreateObject(YSE::OBJ::G_COLL, "");
    REQUIRE(coll != nullptr);
    coll->SetListData(0, "1 60 100");

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> writes{0};

    // Rewrites the same entry over and over, so the contents stay one known
    // entry while the store guard is held for most of the thread's time.
    std::thread writer([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        coll->SetListData(0, "1 60 100");
        writes.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(writes);

    int missing = 0;
    for (int i = 0; i < 400; i++) {
      const std::string dump = p.DumpJSON();
      if (dump.find("\"state\"") == std::string::npos) missing++;
    }

    stop.store(true, std::memory_order_relaxed);
    writer.join();

    CHECK(writes.load() > 0);
    CHECK(missing == 0);
  }

  // Issue #1350: one object's state read (pHandle::GetState) is held to the
  // #940 contract the whole-patch save is — a message inside the store is
  // waited out, never reported as "nothing saved".
  TEST_CASE("concurrency: reading one object's state while a message is using it (#1350)") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* coll = p.CreateObject(YSE::OBJ::G_COLL, "");
    REQUIRE(coll != nullptr);
    coll->SetListData(0, "1 60 100");

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> writes{0};
    std::thread writer([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        coll->SetListData(0, "1 60 100");
        writes.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(writes);

    int missing = 0;
    for (int i = 0; i < 400; i++) {
      std::string state;
      if (!coll->GetState(state) || state.find("60 100") == std::string::npos) missing++;
    }

    stop.store(true, std::memory_order_relaxed);
    writer.join();

    CHECK(writes.load() > 0);
    CHECK(missing == 0);
  }

  // Issue #1350: a store that stays busy through every retry is reported as
  // unreadable — false and empty — and reads again once it is free.
  TEST_CASE("concurrency: an object whose store never frees reports its state unreadable (#1350)") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* coll = p.CreateObject(YSE::OBJ::G_COLL, "held1350");
    REQUIRE(coll != nullptr);
    coll->SetListData(0, "1 60 100");

    // The store the .coll bound to, reached the way a second .coll of the
    // name would; holding its guard is a message that never finishes.
    bool created = true;
    std::shared_ptr<YSE::PATCHER::collStore> store =
        YSE::PATCHER::AcquireNamedStore<YSE::PATCHER::collStore>(p.ScopedAddress("held1350"),
                                                                 created);
    REQUIRE_FALSE(created);
    REQUIRE_FALSE(store->busy.exchange(true));

    std::string state = "stale";
    CHECK_FALSE(coll->GetState(state));
    CHECK(state.empty());

    store->busy.store(false);
    CHECK(coll->GetState(state));
    CHECK(state.find("60 100") != std::string::npos);
  }

  // Issue #1350: SetState on an object the audio thread is rendering and a
  // control thread is sending through. It never restores into the live
  // object; it rebuilds it and swaps the rebuild in like a structural
  // SetParams, so no RestoreState write can race the render or the send.
  TEST_CASE("concurrency: SetState on an object the patch is using (#1350)") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* source = p.CreateObject(YSE::OBJ::G_COLL, "");
    YSE::pHandle* target = p.CreateObject(YSE::OBJ::G_COLL, "");
    YSE::pHandle* sink = p.CreateObject(YSE::OBJ::G_INT, "");
    REQUIRE(source != nullptr);
    REQUIRE(target != nullptr);
    REQUIRE(sink != nullptr);
    p.Connect(target, 0, sink, 0);
    source->SetListData(0, "1 25");
    source->SetListData(0, "2 75");
    std::string saved;
    REQUIRE(source->GetState(saved));
    REQUIRE_FALSE(saved.empty());

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> sends{0};
    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread sender([&] {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        target->SetIntData(0, 1 + (i++ % 2));
        sends.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(blocks, sends);

    int failed = 0;
    for (int i = 0; i < 300; i++) {
      if (!target->SetState(saved)) failed++;
    }

    stop.store(true, std::memory_order_relaxed);
    sender.join();
    render.join();

    CHECK(failed == 0);
    std::string state;
    CHECK(target->GetState(state));
    CHECK(state == saved);
    // Still wired to the sink, and answering from the restored contents.
    target->SetIntData(0, 2);
    CHECK(std::stof(sink->GetGuiValue()) == doctest::Approx(75.f));
  }

  // Issue #962: a control-thread send made while a block was rendering read
  // the renderer's pinned snapshot (the pin was one per-patcher atomic, visible
  // to every thread), and could still be walking its fan-out when the
  // reclaimer freed it — the grace period counts the renderer's blocks, not
  // the sender's. TSan reports the reclaimer's `delete` racing the sender's
  // read in `outlet::resolveTargets` / `inlet::WaitingForDSP`. Here one thread
  // renders, one sends into a wired slider pair, and the test thread retires a
  // snapshot per edit on an unrelated pair, so graphs are freed all the time.
  // The edits never touch the pair being sent through: this is about the
  // snapshot's lifetime, not about the live wiring changing under a send
  // (that is #963).
  TEST_CASE("concurrency: control-thread sends during a render never read a retired snapshot") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* from = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* to = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* keep = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* other = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(from != nullptr);
    REQUIRE(to != nullptr);
    REQUIRE(keep != nullptr);
    REQUIRE(other != nullptr);
    p.Connect(from, 0, to, 0);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> sends{0};

    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread sender([&] {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        from->SetFloatData(0, static_cast<float>(i++ % 100) * 0.01f);
        sends.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(blocks, sends);

    for (int i = 0; i < 2000; i++) {
      p.Connect(keep, 0, other, 0);
      p.Disconnect(keep, 0, other, 0);
    }

    stop.store(true, std::memory_order_relaxed);
    sender.join();
    render.join();

    CHECK(blocks.load() > 0);
    CHECK(sends.load() > 0);
    // The pair still carries a value once the storm is over.
    from->SetFloatData(0, 0.5f);
    CHECK(to->GetGuiValue() == from->GetGuiValue());
  }

  // Issue #963: a control-thread send walked the live wiring (`outlet::
  // connections`, `inlet::dspConnections`) while a structural edit on another
  // control thread rewrote it under mtx — DeleteObject's UnwireFromPeers swaps
  // the vectors out and frees them, Connect's push_back reallocates them. The
  // send takes no lock, so TSan reports the edit's write racing the send's read
  // in `outlet::SendFloat` / `inlet::WaitingForDSP`, and a send that loaded
  // the old buffer can index freed memory. No render thread: both sides are
  // control threads, so this is about the wiring, not a snapshot's lifetime
  // (#962). Here one thread fans a value out of `from` into six churned sliders
  // and a fixed one, while the test thread deletes, re-creates and re-wires
  // the six.
  TEST_CASE("concurrency: a control-thread send races no structural edit on another thread") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* from = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* fixed = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(from != nullptr);
    REQUIRE(fixed != nullptr);
    p.Connect(from, 0, fixed, 0);

    constexpr int kChurned = 6;
    std::vector<YSE::pHandle*> churned;
    churned.reserve(kChurned);
    auto wireNew = [&] {
      YSE::pHandle* h = p.CreateObject(YSE::OBJ::G_SLIDER, "");
      p.Connect(from, 0, h, 0);
      p.Connect(h, 0, fixed, 0);
      return h;
    };
    for (int i = 0; i < kChurned; i++)
      churned.push_back(wireNew());

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> sends{0};
    std::thread sender([&] {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        from->SetFloatData(0, static_cast<float>(i++ % 100) * 0.01f);
        sends.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(sends);

    for (int round = 0; round < 300; round++) {
      for (int i = 0; i < kChurned; i++) {
        p.DeleteObject(churned[i]);
        churned[i] = wireNew();
      }
    }

    stop.store(true, std::memory_order_relaxed);
    sender.join();

    CHECK(sends.load() > 0);
    // Every cord still carries the value once the storm is over.
    from->SetFloatData(0, 0.5f);
    CHECK(fixed->GetGuiValue() == from->GetGuiValue());
    for (YSE::pHandle* h : churned)
      CHECK(h->GetGuiValue() == from->GetGuiValue());
  }

  // Issue #963, the reported shape: a `.preset` recall on one thread pushes
  // into sliders the test thread keeps deleting and re-creating. The recall's
  // objectPin (#961) keeps the objects allocated; what raced was the wiring
  // each recalled slider sends through, which DeleteObject unwires under mtx
  // while the slider's outlet is being walked.
  TEST_CASE("concurrency: a .preset recall races no delete of the sliders it recalls") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* preset = p.CreateObject(YSE::OBJ::G_PRESET, "4");
    YSE::pHandle* kept = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(preset != nullptr);
    REQUIRE(kept != nullptr);

    constexpr int kChurned = 6;
    std::vector<YSE::pHandle*> churned;
    churned.reserve(kChurned);
    auto wireNew = [&] {
      YSE::pHandle* h = p.CreateObject(YSE::OBJ::G_SLIDER, "");
      p.Connect(h, 0, kept, 0);
      return h;
    };
    for (int i = 0; i < kChurned; i++) {
      churned.push_back(wireNew());
      churned.back()->SetFloatData(0, 0.25f);
    }
    preset->SetListData(0, "store 0");

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> recalls{0};
    std::thread recaller([&] {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        if (++i % 8 == 0) {
          preset->SetListData(0, "store 1");
        } else {
          preset->SetIntData(0, 0);
        }
        recalls.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(recalls);

    for (int round = 0; round < 300; round++) {
      for (int i = 0; i < kChurned; i++) {
        p.DeleteObject(churned[i]);
        churned[i] = wireNew();
      }
    }

    stop.store(true, std::memory_order_relaxed);
    recaller.join();

    CHECK(recalls.load() > 0);
    // The patch is still whole: a slider pushes into the kept one.
    churned[0]->SetFloatData(0, 0.75f);
    CHECK(kept->GetGuiValue() == churned[0]->GetGuiValue());
  }

  // Issue #966: the host wiring queries — GetConnections, GetConnectionTarget,
  // GetConnectionTargetInlet — read the outlet's live `connections` with no
  // lock, while DeleteObject's UnwireFromPeers swaps the vector out and frees
  // it and Connect's push_back reallocates it under mtx. An editor redrawing
  // cords on one thread while another edits the patch is exactly that: TSan
  // reports the edit's write racing the read in `outlet::GetConnections` /
  // `GetTarget`, ASan a read of the freed buffer. The target's own ID is read
  // through the inlet the vector names, so a stale entry is a use-after-free
  // too. Here a reader walks every cord out of `from` while the test thread
  // deletes, re-creates and re-wires six of its targets.
  TEST_CASE("concurrency: reading an object's cords races no structural edit on another thread") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* from = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    YSE::pHandle* fixed = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(from != nullptr);
    REQUIRE(fixed != nullptr);
    p.Connect(from, 0, fixed, 0);

    constexpr int kChurned = 6;
    std::vector<YSE::pHandle*> churned;
    churned.reserve(kChurned);
    auto wireNew = [&] {
      YSE::pHandle* h = p.CreateObject(YSE::OBJ::G_SLIDER, "");
      p.Connect(from, 0, h, 0);
      return h;
    };
    for (int i = 0; i < kChurned; i++)
      churned.push_back(wireNew());

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> badInlet{0};
    std::thread reader([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        const unsigned int count = from->GetConnections(0);
        // One past the count as well: an edge that vanished between the two
        // calls has to answer the sentinels, not index past the vector.
        for (unsigned int i = 0; i <= count; i++) {
          const unsigned int target = from->GetConnectionTarget(0, i);
          const unsigned int inlet = from->GetConnectionTargetInlet(0, i);
          if (target != YSE::PATCHER::pObject::kNoObjectID && inlet != 0 &&
              inlet != YSE::PATCHER::pObject::kNoInletIndex) {
            badInlet.fetch_add(1, std::memory_order_relaxed);
          }
        }
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(reads);

    for (int round = 0; round < 300; round++) {
      for (int i = 0; i < kChurned; i++) {
        p.DeleteObject(churned[i]);
        churned[i] = wireNew();
      }
    }

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    CHECK(reads.load() > 0);
    // Every cord out of `from` lands on inlet 0.
    CHECK(badInlet.load() == 0);
    // Once the storm is over the queries name exactly the cords that exist.
    REQUIRE(from->GetConnections(0) == static_cast<unsigned int>(kChurned + 1));
    CHECK(from->GetConnectionTarget(0, 0) == fixed->GetID());
    for (unsigned int i = 0; i < static_cast<unsigned int>(kChurned + 1); i++)
      CHECK(from->GetConnectionTargetInlet(0, i) == 0u);
    CHECK(from->GetConnectionTarget(0, kChurned + 1) == YSE::PATCHER::pObject::kNoObjectID);
  }

  // Issue #968: every pHandle getter read the handle's object pointer with no
  // lock and no pin, while a SetParams that changes the object's pin count
  // (a `.gate`'s outlet count here) builds a replacement on another thread,
  // writes it into the handle under mtx and retires the old object. TSan
  // reports the write racing the getter's read of `pHandle::object`; with a
  // render thread advancing the block counter the reclaimer frees the old
  // object, and ASan reports a getter that loaded it reading freed memory.
  // The reader touches every getter the host has; the test thread alternates
  // the gate between 2 and 5 outlets.
  TEST_CASE("concurrency: pHandle getters race no structural SetParams on another thread") {
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "2");
    YSE::pHandle* sink = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(gate != nullptr);
    REQUIRE(sink != nullptr);
    p.Connect(gate, 0, sink, 0);
    gate->SetGuiProperty("x", "10");
    const unsigned int gateID = gate->GetID();

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });

    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> wrong{0};
    std::thread reader([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        const int outs = gate->GetOutputs();
        if (outs != 2 && outs != 5) wrong.fetch_add(1, std::memory_order_relaxed);
        if (gate->GetInputs() != 2) wrong.fetch_add(1, std::memory_order_relaxed);
        if (gate->GetName() != YSE::OBJ::G_GATE) wrong.fetch_add(1, std::memory_order_relaxed);
        if (std::string(gate->Type()) != YSE::OBJ::G_GATE)
          wrong.fetch_add(1, std::memory_order_relaxed);
        if (gate->GetID() != gateID) wrong.fetch_add(1, std::memory_order_relaxed);
        const std::string params = gate->GetParams();
        if (params != "2" && params != "5") wrong.fetch_add(1, std::memory_order_relaxed);
        if (gate->GetGuiProperty("x") != "10") wrong.fetch_add(1, std::memory_order_relaxed);
        gate->SetGuiProperty("x", "10");
        (void)gate->GetGuiValue();
        (void)gate->GetGuiValueCount();
        (void)gate->GetGuiValueAt(0);
        (void)gate->GuiValueIsSettable();
        (void)gate->IsDSPInput(0);
        (void)gate->OutputDataType(0);
        // Outlet 0 survives every re-parse and is rewired onto the
        // replacement, so its one cord is always there.
        if (gate->GetConnections(0) != 1u) wrong.fetch_add(1, std::memory_order_relaxed);
        gate->SetIntData(0, 1);
        reads.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(reads, blocks);

    for (int round = 0; round < 400; round++)
      gate->SetParams(round % 2 == 0 ? "5" : "2");

    stop.store(true, std::memory_order_relaxed);
    reader.join();
    render.join();

    CHECK(reads.load() > 0);
    CHECK(blocks.load() > 0);
    CHECK(wrong.load() == 0);
    // The last re-parse asked for 2 outlets.
    CHECK(gate->GetOutputs() == 2);
    CHECK(gate->GetParams() == "2");
    CHECK(gate->GetGuiProperty("x") == "10");
    CHECK(gate->GetConnectionTarget(0, 0) == sink->GetID());
  }

  // Issue #1427: SetName re-anchored the shared stores of a patcher by
  // assigning each object's shared_ptr while messages on the audio thread and
  // on other control threads read through it, and freed the old table under
  // them. Here the render thread delivers messages to one set of objects, a
  // control thread sends to a second set on the same names, and the test thread
  // renames. The two sets are separate because an object's own send buffers
  // take one sender at a time; the stores behind them are shared.
  TEST_CASE("concurrency: a rename races no message using a shared store (#1427)") {
    LogSilencer silence;

    TestHelpers::RenderedPatcher p(1);
    p.SetName("race1427a");

    struct Reader {
      const char* type;
      const char* args;
    };
    // Everything here reads or writes its stores on a bang.
    const Reader readers[] = {
        {YSE::OBJ::G_COLL, "notes"},
        {YSE::OBJ::G_VALUE, "level 3"},
        {YSE::OBJ::G_DICT_COMPARE, "conf other"},
        {YSE::OBJ::G_DICT_GROUP, "conf grouped a"},
        {YSE::OBJ::G_DICT_ITER, "conf"},
        {YSE::OBJ::G_DICT_JOIN, "conf other joined"},
        {YSE::OBJ::G_DICT_PACK, "conf b"},
        {YSE::OBJ::G_DICT_PRINT, "conf"},
        {YSE::OBJ::G_DICT_ROUTE, "conf a"},
        {YSE::OBJ::G_DICT_SERIALIZE, "conf"},
        {YSE::OBJ::G_DICT_SLICE, "conf cut rest a"},
        {YSE::OBJ::G_DICT_STRIP, "conf zz"},
        {YSE::OBJ::G_DICT_UNPACK, "conf a"},
        {YSE::OBJ::G_ARRAY_AT, "seq 0"},
        {YSE::OBJ::G_ARRAY_LENGTH, "seq"},
        {YSE::OBJ::G_ARRAY_POP, "seq"},
        {YSE::OBJ::G_ARRAY_CHANGE, "seq"},
        {YSE::OBJ::G_ARRAY_COMPARE, "seq more"},
        {YSE::OBJ::G_ARRAY_UNION, "seq more"},
        {YSE::OBJ::G_ARRAY_CONCAT, "seq more"},
        {YSE::OBJ::G_ARRAY_FLATTEN, "seq more"},
        {YSE::OBJ::G_ARRAY_SORT, "seq"},
    };
    YSE::pHandle* bang = p.CreateObject(YSE::OBJ::G_RECEIVE, "bang");
    REQUIRE(bang != nullptr);
    std::vector<YSE::pHandle*> direct;
    for (const Reader& reader : readers) {
      YSE::pHandle* rendered = p.CreateObject(reader.type, reader.args);
      YSE::pHandle* sent = p.CreateObject(reader.type, reader.args);
      REQUIRE(rendered != nullptr);
      REQUIRE(sent != nullptr);
      REQUIRE(p.Connect(bang, 0, rendered, 0) == YSE::CR_OK);
      direct.push_back(sent);
    }
    // The stores' writers, each behind its own .r.
    const auto writer = [&](const char* receiver, const char* type, const char* args) {
      YSE::pHandle* in = p.CreateObject(YSE::OBJ::G_RECEIVE, receiver);
      YSE::pHandle* object = p.CreateObject(type, args);
      REQUIRE(in != nullptr);
      REQUIRE(object != nullptr);
      REQUIRE(p.Connect(in, 0, object, 0) == YSE::CR_OK);
    };
    writer("coll", YSE::OBJ::G_COLL, "notes");
    writer("value", YSE::OBJ::G_VALUE, "level");
    writer("dict", YSE::OBJ::G_DICT, "conf");
    writer("array", YSE::OBJ::G_ARRAY_PUSH, "seq");
    writer("json", YSE::OBJ::G_DICT_DESERIALIZE, "other");

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> feeds{0};
    std::atomic<std::uint64_t> sends{0};
    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread feeder([&] {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        i++;
        p.PassData(std::to_string(i % 8) + " 60 100 with a tail past any small string", "coll",
                   YSE::T_GUI);
        p.PassData(std::string("dump"), "coll", YSE::T_GUI);
        p.PassData(i, "value", YSE::T_GUI);
        p.PassData("set a " + std::to_string(i), "dict", YSE::T_GUI);
        p.PassData(std::to_string(i % 8), "array", YSE::T_GUI);
        p.PassData(std::string("{\"a\": 1}"), "json", YSE::T_GUI);
        p.PassBang("bang", YSE::T_GUI);
        feeds.fetch_add(1, std::memory_order_relaxed);
        // A full queue drops, so a feeder that never rests is only noise.
        std::this_thread::yield();
      }
    });
    std::thread sender([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        for (YSE::pHandle* object : direct)
          object->SetBang(0);
        sends.fetch_add(1, std::memory_order_relaxed);
      }
    });

    waitForProgress(blocks, feeds, sends);

    for (int i = 0; i < 300; i++) {
      p.SetName(i % 2 == 0 ? "race1427b" : "race1427a");
    }

    stop.store(true, std::memory_order_relaxed);
    sender.join();
    feeder.join();
    render.join();

    // Every rename let go of every store, and none of them waits for the
    // patcher's end.
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    // The objects agree on the stores of the last name.
    YSE::pHandle* level = p.CreateObject(YSE::OBJ::G_VALUE, "level");
    REQUIRE(level != nullptr);
    level->SetIntData(0, 1427);
    for (YSE::pHandle* object : direct) {
      if (std::string(object->Type()) != YSE::OBJ::G_VALUE) continue;
      YSE::pHandle* out = p.CreateObject(YSE::OBJ::G_INT, "");
      REQUIRE(p.Connect(object, 0, out, 0) == YSE::CR_OK);
      object->SetBang(0);
      CHECK(out->GetGuiValue() == "1427");
    }
  }

  // Issue #1663: a send holds its pin while it waits for the patcher's mtx, so
  // against a thread that renames in a row one pin can stay held through all of
  // it. Nothing can be freed then. Every block still asked for a reclaim pass,
  // and each pass walked everything retired so far with the lock a rename needs
  // to retire more, so renames got slower with each one: the case above took up
  // to 16 minutes. Here the pin is held from the start. The time limit only ends
  // a run that is that slow; without the fault this takes a fraction of a second.
  TEST_CASE("concurrency: renames stay quick while a send holds its pin (#1663)") {
    LogSilencer silence;

    TestHelpers::RenderedPatcher p(1);
    p.SetName("race1663a");
    for (int i = 0; i < 60; i++) {
      REQUIRE(p.CreateObject(YSE::OBJ::G_VALUE, "level" + std::to_string(i)) != nullptr);
    }

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    waitForProgress(blocks);

    constexpr int kRenames = 300;
    int renames = 0;
    {
      const patcherImplementation::objectPin pin(p);
      const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(30);
      while (renames < kRenames && std::chrono::steady_clock::now() < limit) {
        p.SetName(renames % 2 == 0 ? "race1663b" : "race1663a");
        renames++;
      }
      // The pin kept every store that was let go.
      CHECK(p.PendingRetired() >= static_cast<std::size_t>(renames) * 60);
    }
    CHECK(renames == kRenames);
    // And the last pin to go has them freed.
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));

    stop.store(true, std::memory_order_relaxed);
    render.join();
  }

  // Issue #1435: the objects that cache their address as text had it rewritten
  // in place by the same rename, under the messages reading it. Two sets of
  // objects again, for #1427's reason. The engine is up because .s and .forward
  // read the address only to publish it on the bus.
  TEST_CASE("concurrency: a rename races no message reading a cached address (#1435)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    // One name in the string's own buffer once prefixed, one that needs the heap.
    const std::string shortName = "r1435";
    const std::string longName = "r1435" + std::string(50, 'x');
    TestHelpers::RenderedPatcher p(1);
    p.SetName(shortName);

    YSE::pHandle* go = p.CreateObject(YSE::OBJ::G_RECEIVE, "go");
    YSE::pHandle* command = p.CreateObject(YSE::OBJ::G_RECEIVE, "command");
    YSE::pHandle* aim = p.CreateObject(YSE::OBJ::G_RECEIVE, "aim");
    REQUIRE(go != nullptr);
    REQUIRE(command != nullptr);
    REQUIRE(aim != nullptr);

    struct Senders {
      YSE::pHandle* send;
      YSE::pHandle* forward;
      YSE::pHandle* bag;
      YSE::pHandle* table;
      YSE::pHandle* stretch;
    };
    // `out` keeps the two sets' addresses apart.
    const auto make = [&](const std::string& out) {
      Senders set{p.CreateObject(YSE::OBJ::G_SEND, out + "send"),
                  p.CreateObject(YSE::OBJ::G_FORWARD, out + "forward"),
                  p.CreateObject(YSE::OBJ::G_BAG, ""), p.CreateObject(YSE::OBJ::G_TABLE, "8"),
                  p.CreateObject(YSE::OBJ::D_STRETCH, "none_1435 dictionary marks")};
      REQUIRE(set.send != nullptr);
      REQUIRE(set.forward != nullptr);
      REQUIRE(set.bag != nullptr);
      REQUIRE(set.table != nullptr);
      REQUIRE(set.stretch != nullptr);
      set.bag->SetIntData(1, 1);
      set.bag->SetIntData(0, 5);
      set.table->SetListData(0, "0 5");
      return set;
    };
    const Senders rendered = make("a");
    const Senders direct = make("b");
    REQUIRE(p.Connect(go, 0, rendered.send, 0) == YSE::CR_OK);
    REQUIRE(p.Connect(go, 0, rendered.forward, 0) == YSE::CR_OK);
    REQUIRE(p.Connect(aim, 0, rendered.forward, 1) == YSE::CR_OK);
    REQUIRE(p.Connect(command, 0, rendered.bag, 0) == YSE::CR_OK);
    REQUIRE(p.Connect(command, 0, rendered.table, 0) == YSE::CR_OK);
    YSE::pHandle* bang = p.CreateObject(YSE::OBJ::G_RECEIVE, "bang");
    REQUIRE(bang != nullptr);
    REQUIRE(p.Connect(bang, 0, rendered.stretch, 0) == YSE::CR_OK);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> feeds{0};
    std::atomic<std::uint64_t> sends{0};
    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread feeder([&] {
      int i = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        i++;
        p.PassData(i, "go", YSE::T_GUI);
        p.PassData(std::string("aforward"), "aim", YSE::T_GUI);
        p.PassData(std::string("send acommand 0"), "command", YSE::T_GUI);
        p.PassBang("bang", YSE::T_GUI);
        feeds.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
      }
    });
    std::thread sender([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        direct.send->SetIntData(0, 1);
        direct.forward->SetIntData(0, 1);
        direct.bag->SetListData(0, "send bcommand");
        direct.table->SetListData(0, "send bcommand 0");
        direct.stretch->SetBang(0);
        sends.fetch_add(1, std::memory_order_relaxed);
        // Each publish is parked for the drain below.
        std::this_thread::yield();
      }
    });

    waitForProgress(blocks, feeds, sends);

    for (int i = 0; i < 300; i++) {
      p.SetName(i % 2 == 0 ? longName : shortName);
      YSE::INTERNAL::Bus().drainPending();
    }

    stop.store(true, std::memory_order_relaxed);
    sender.join();
    feeder.join();
    render.join();
    YSE::INTERNAL::Bus().drainPending();

    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));

    // Every object publishes under the last name.
    int received = 0;
    std::vector<YSE::INTERNAL::SubHandle> subs;
    for (const char* slot : {"bsend", "bforward", "bcommand"}) {
      subs.push_back(YSE::INTERNAL::Bus().subscribe(
          p.ScopedAddress(slot), [&received](const YSE::INTERNAL::BusValue&) { received++; }));
    }
    direct.send->SetIntData(0, 1);
    CHECK(received == 1);
    direct.forward->SetIntData(0, 1);
    CHECK(received == 2);
    direct.bag->SetListData(0, "send bcommand");
    CHECK(received == 3);
    direct.table->SetListData(0, "send bcommand 0");
    CHECK(received == 4);
    for (const YSE::INTERNAL::SubHandle sub : subs)
      YSE::INTERNAL::Bus().unsubscribe(sub);
  }

  // Issue #1441: .table keeps the name and address of a `send` in members, so a
  // send on a control thread and one in the render wrote the same two strings.
  // The loser drops now; what does arrive has to be under its own name.
  TEST_CASE("concurrency: two threads sending through one .table never cross names (#1441)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    TestHelpers::RenderedPatcher p(1);
    p.SetName("t1441");
    YSE::pHandle* command = p.CreateObject(YSE::OBJ::G_RECEIVE, "command");
    YSE::pHandle* table = p.CreateObject(YSE::OBJ::G_TABLE, "8");
    REQUIRE(command != nullptr);
    REQUIRE(table != nullptr);
    REQUIRE(p.Connect(command, 0, table, 0) == YSE::CR_OK);
    table->SetListData(0, "set 0 10 20");

    int rendered = 0;
    int direct = 0;
    int crossed = 0;
    const auto expectOnly = [&](const char* slot, int expected, int& count) {
      return YSE::INTERNAL::Bus().subscribe(
          p.ScopedAddress(slot), [&count, &crossed, expected](const YSE::INTERNAL::BusValue& v) {
            const int* i = std::get_if<int>(&v);
            if (i != nullptr && *i == expected)
              count++;
            else
              crossed++;
          });
    };
    const YSE::INTERNAL::SubHandle subs[] = {expectOnly("rendered", 10, rendered),
                                             expectOnly("direct", 20, direct)};

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> sends{0};
    std::thread render([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        p.PassData(std::string("send rendered 0"), "command", YSE::T_GUI);
        p.Calculate(YSE::T_DSP);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread sender([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        table->SetListData(0, "send direct 1");
        sends.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
      }
    });

    waitForProgress(blocks, sends);
    for (int i = 0; i < 2000; i++) {
      YSE::INTERNAL::Bus().drainPending();
      std::this_thread::yield();
    }

    stop.store(true, std::memory_order_relaxed);
    sender.join();
    render.join();
    YSE::INTERNAL::Bus().drainPending();
    CHECK(crossed == 0);

    // The guard is free again for both.
    rendered = 0;
    direct = 0;
    table->SetListData(0, "send direct 1");
    CHECK(direct == 1);
    REQUIRE(p.PassData(std::string("send rendered 0"), "command", YSE::T_GUI));
    p.Calculate(YSE::T_DSP);
    YSE::INTERNAL::Bus().drainPending();
    CHECK(rendered == 1);
    CHECK(crossed == 0);
    for (const YSE::INTERNAL::SubHandle sub : subs)
      YSE::INTERNAL::Bus().unsubscribe(sub);
  }

  // Issue #1491: a .r left the named bus only in its destructor, which for a
  // deleted one runs in the reclaim pass on the background pool. The update
  // thread copied the callback out of the bus and then called it, so the pool
  // could free the object under a running delivery. Here the test thread is the
  // one control thread, which edits and publishes in turn; the race is with the
  // pool alone.
  TEST_CASE("concurrency: the bus delivers to no .r the reclaimer frees (#1491)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    p.SetName("t1491");
    const std::string address = p.ScopedAddress("x");
    for (int i = 0; i < 3000; i++) {
      YSE::pHandle* r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      REQUIRE(r != nullptr);
      // Every other round the .r is replaced first, which retires it as well.
      if (i % 2 == 0) p.SetObjectParams(r, "x 1");
      p.DeleteObject(r);
      for (int b = 0; b < 4; b++) {
        p.Calculate(YSE::T_DSP);
        for (int k = 0; k < 6; k++)
          YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI);
      }
    }

    CHECK(YSE::INTERNAL::Bus().subscriberCount(address) == 0);
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
  }

  // The same exposure from the other side of the reclaimer: another control
  // thread deletes the .r while a delivery to it is about to start or running,
  // so the object is on its way to the pool with the update thread inside it.
  TEST_CASE("concurrency: a .r deleted on another thread outlives the delivery it is in (#1491)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    p.SetName("t1491.edit");
    const std::string address = p.ScopedAddress("x");
    std::atomic<YSE::pHandle*> victim{nullptr};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> deleted{0};
    std::thread editor([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        YSE::pHandle* r = victim.exchange(nullptr, std::memory_order_acq_rel);
        if (r == nullptr) {
          std::this_thread::yield();
          continue;
        }
        p.DeleteObject(r);
        deleted.fetch_add(1, std::memory_order_release);
      }
    });

    for (std::uint64_t i = 0; i < 2000; i++) {
      YSE::pHandle* r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      REQUIRE(r != nullptr);
      victim.store(r, std::memory_order_release);
      while (deleted.load(std::memory_order_acquire) <= i)
        YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI);
    }
    stop.store(true, std::memory_order_relaxed);
    editor.join();

    CHECK(YSE::INTERNAL::Bus().subscriberCount(address) == 0);
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
  }

  // A patcher whose last owner is a sound is deleted on the background pool, with
  // every .r it still holds.
  TEST_CASE("concurrency: a patcher the pool frees outlives the delivery it is in (#1491)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    SoundRelease job;
    const std::size_t live = patcherImplementation::LiveCount();
    std::string address;
    for (int i = 0; i < 500; i++) {
      auto* graph = new patcherImplementation(1, nullptr);
      graph->SetName("t1491.owned");
      address = graph->ScopedAddress("x");
      REQUIRE(graph->CreateObject(YSE::OBJ::G_RECEIVE, "x") != nullptr);
      REQUIRE(graph->Mount());
      REQUIRE_FALSE(graph->ReleaseFromHost());
      job.graph = graph;
      YSE::INTERNAL::Global().addSlowJob(&job);
      while (job.isQueued())
        YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI);
    }

    CHECK(YSE::INTERNAL::Bus().subscriberCount(address) == 0);
    // At most: a patcher an earlier case left to the pool may go meanwhile. And
    // not at once: one a delivery was in when the job ran goes in a later job
    // (issue #1513).
    CHECK(
        TestHelpers::pacedUntil(2000, [&] { return patcherImplementation::LiveCount() <= live; }));
  }

  // Issue #1513: the pool waited for that delivery inside the delete, and the
  // delivery can be waiting for the pool: here its callback destroys another
  // patcher, which joins a job on the one worker. The callback first waits, for
  // a bounded time, for the pool to get past the delete, so without the fix this
  // fails instead of hanging.
  TEST_CASE("concurrency: the pool does not wait for a send of the patcher it frees (#1513)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    struct probeJob : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> ran{false};
      void run() override {
        ran.store(true, std::memory_order_release);
      }
    } probe;
    SoundRelease job;

    // Let the pool finish what earlier cases left it, so the counts are exact.
    {
      TestHelpers::PoolBlocker drain;
      REQUIRE(drain.Park());
    }
    const std::size_t live = patcherImplementation::LiveCount();
    auto other = std::make_unique<patcherImplementation>(1, nullptr);
    auto* graph = new patcherImplementation(1, nullptr);
    graph->SetName("t1513");
    const std::string in = graph->ScopedAddress("x");
    const std::string out = graph->ScopedAddress("out");
    YSE::pHandle* r = graph->CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* send = graph->CreateObject(YSE::OBJ::G_SEND, "out");
    // After the .s in the fan-out: the send goes on through the patcher once the
    // callback is back, with the patcher released meanwhile.
    YSE::pHandle* after = graph->CreateObject(YSE::OBJ::G_SEND, "after");
    REQUIRE(r != nullptr);
    REQUIRE(send != nullptr);
    REQUIRE(after != nullptr);
    REQUIRE(graph->Connect(r, 0, send, 0) == YSE::CR_OK);
    REQUIRE(graph->Connect(r, 0, after, 0) == YSE::CR_OK);
    REQUIRE(graph->Mount());
    REQUIRE_FALSE(graph->ReleaseFromHost());
    job.graph = graph;

    bool poolFree = false;
    std::size_t subscribed = 1;
    std::size_t liveDuring = 0;
    int afterwards = 0;
    const YSE::INTERNAL::SubHandle subs[] = {
        YSE::INTERNAL::Bus().subscribe(out,
                                       [&](const YSE::INTERNAL::BusValue&) {
                                         YSE::INTERNAL::Global().addSlowJob(&job);
                                         YSE::INTERNAL::Global().addSlowJob(&probe);
                                         poolFree = TestHelpers::pacedUntil(5000, [&] {
                                           return probe.ran.load(std::memory_order_acquire);
                                         });
                                         if (!poolFree) return;
                                         subscribed = YSE::INTERNAL::Bus().subscriberCount(in);
                                         other.reset();
                                         liveDuring = patcherImplementation::LiveCount();
                                       }),
        YSE::INTERNAL::Bus().subscribe(
            graph->ScopedAddress("after"),
            [&afterwards](const YSE::INTERNAL::BusValue&) { afterwards++; })};
    YSE::INTERNAL::Bus().publish(in, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI);

    CHECK(poolFree);
    CHECK(subscribed == 0); // released: it takes no new values
    CHECK(liveDuring == live + 1); // but is still there for the send it is in
    CHECK(afterwards == 1);
    other.reset();
    for (const YSE::INTERNAL::SubHandle sub : subs)
      YSE::INTERNAL::Bus().unsubscribe(sub);
    CHECK(
        TestHelpers::pacedUntil(2000, [&] { return patcherImplementation::LiveCount() == live; }));
  }

  // The rule under it: whoever drops the last pin hands the patcher to the pool,
  // and only the first time the count gets there.
  TEST_CASE("concurrency: the last pin of a released patcher has it freed, once (#1513)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    auto* graph = new patcherImplementation(1, nullptr);
    REQUIRE(graph->CreateObject(YSE::OBJ::G_RECEIVE, "x") != nullptr);
    REQUIRE(graph->Mount());
    REQUIRE_FALSE(graph->ReleaseFromHost());

    TestHelpers::PoolBlocker blocker;
    REQUIRE(blocker.Park());
    // Exact while the pool is parked: it has done all it was given before.
    const std::size_t live = patcherImplementation::LiveCount();
    std::optional<patcherImplementation::objectPin> first;
    std::optional<patcherImplementation::objectPin> second;
    first.emplace(*graph);
    second.emplace(*graph);
    CHECK_FALSE(graph->ReleaseFromSound());
    first.reset();
    second.reset();
    // Once: a pin that comes and goes before the pool gets there queues nothing.
    second.emplace(*graph);
    second.reset();
    CHECK(patcherImplementation::LiveCount() == live);
    blocker.Unpark();
    CHECK(TestHelpers::pacedUntil(2000,
                                  [&] { return patcherImplementation::LiveCount() == live - 1; }));
  }

  // Issue #1525: the pool applies what a .metro was told while rendering, and it
  // waited there for the tick that was running. That tick's callback can be
  // waiting for the pool: here it destroys another patcher, which joins a job on
  // the one worker. The probe is a bounded wait for the pool before that, so
  // without the fix this fails instead of hanging.
  TEST_CASE("concurrency: the pool does not wait for a .metro tick when it stops it (#1525)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    int message = 0;
    SUBCASE("stop") {
      message = 0;
    }
    SUBCASE("restart") {
      message = 1;
    }

    PoolProbe probe;
    TickHolder holder;
    auto other = std::make_unique<patcherImplementation>(1, nullptr);
    bool poolFree = false;
    holder.then = [&] {
      poolFree = probe.Reached();
      if (poolFree) other.reset();
    };

    const std::size_t timers = YSE::PATCHER::TimerThread().size();
    TestHelpers::RenderedPatcher p(1);
    p.SetHandler(&holder);
    YSE::pHandle* go = p.CreateObject(YSE::OBJ::G_RECEIVE, "go");
    YSE::pHandle* metro = p.CreateObject(YSE::OBJ::G_METRO, "1");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, "out");
    REQUIRE(go != nullptr);
    REQUIRE(metro != nullptr);
    REQUIRE(send != nullptr);
    REQUIRE(p.Connect(go, 0, metro, 0) == YSE::CR_OK);
    REQUIRE(p.Connect(metro, 0, send, 0) == YSE::CR_OK);
    metro->SetIntData(0, 1);
    REQUIRE(holder.WaitInside());

    p.PassData(message, "go", YSE::T_GUI);
    p.Calculate(YSE::T_DSP);
    holder.release = true;
    REQUIRE(TestHelpers::pacedUntil(10000, [&] { return holder.left.load(); }));

    CHECK(poolFree);
    CHECK(other == nullptr);
    if (message == 0) {
      // Stopped for good, the held tick being the last.
      CHECK(TestHelpers::pacedUntil(2000,
                                    [&] { return YSE::PATCHER::TimerThread().size() == timers; }));
      CHECK(holder.after.load() == 0);
    } else {
      CHECK(TestHelpers::pacedUntil(2000, [&] { return holder.after.load() > 1; }));
    }
    p.SetHandler(nullptr);
  }

  // The guarantee that has to survive #1525: a host thread that stops or deletes
  // a .metro comes back only once no tick of it is running, also when the pool
  // has already stopped that .metro and left the tick to finish. And while the
  // host thread waits, the pool can still work on the same timer.
  TEST_CASE("concurrency: a host thread that stops a .metro still waits for its tick (#1525)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    PoolProbe probe;
    TickHolder holder;
    const std::size_t timers = YSE::PATCHER::TimerThread().size();
    TestHelpers::RenderedPatcher p(1);
    p.SetHandler(&holder);
    YSE::pHandle* go = p.CreateObject(YSE::OBJ::G_RECEIVE, "go");
    YSE::pHandle* metro = p.CreateObject(YSE::OBJ::G_METRO, "1");
    YSE::pHandle* send = p.CreateObject(YSE::OBJ::G_SEND, "out");
    REQUIRE(p.Connect(go, 0, metro, 0) == YSE::CR_OK);
    REQUIRE(p.Connect(metro, 0, send, 0) == YSE::CR_OK);

    const auto renderStop = [&] {
      p.PassData(0, "go", YSE::T_GUI);
      p.Calculate(YSE::T_DSP);
      return probe.Reached();
    };
    std::atomic<bool> returned{false};
    bool tickWasOver = false;
    std::function<void()> stop;
    bool poolFirst = false;
    SUBCASE("the pool stopped it first, the host stops it again") {
      poolFirst = true;
      stop = [&] { metro->SetIntData(0, 0); };
    }
    SUBCASE("the pool stopped it first, the host deletes it") {
      poolFirst = true;
      stop = [&] { p.DeleteObject(metro); };
    }
    SUBCASE("the host stops it first") {
      stop = [&] { metro->SetIntData(0, 0); };
    }

    metro->SetIntData(0, 1);
    REQUIRE(holder.WaitInside());
    if (poolFirst) CHECK(renderStop());
    std::thread stopper([&] {
      stop();
      tickWasOver = holder.left.load();
      returned = true;
    });
    TestHelpers::paceWindow(20);
    CHECK(renderStop()); // the waiting thread is not in the pool's way
    CHECK_FALSE(returned.load());

    holder.release = true;
    stopper.join();
    CHECK(tickWasOver);
    CHECK(YSE::PATCHER::TimerThread().size() == timers);
    CHECK(holder.after.load() == 0);
    p.SetHandler(nullptr);
  }

  // The same wait in the sound manager's delete: the pool stops the timers of a
  // patcher whose last owner was a sound. The host's handler is still there when
  // it does not take it off (YSE::patcher does not). Now the tick that is running
  // keeps the patcher until it is done.
  TEST_CASE("concurrency: the pool does not wait for a tick of the patcher it frees (#1525)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    PoolProbe probe;
    TickHolder holder;
    SoundRelease job;
    {
      TestHelpers::PoolBlocker drain; // the counts below are exact
      REQUIRE(drain.Park());
    }
    const std::size_t live = patcherImplementation::LiveCount();
    const std::size_t timers = YSE::PATCHER::TimerThread().size();
    auto other = std::make_unique<patcherImplementation>(1, nullptr);
    std::size_t liveDuring = 0;
    bool poolFree = false;
    holder.then = [&] {
      if (!poolFree) return;
      other.reset(); // joins a job on the pool
      liveDuring = patcherImplementation::LiveCount();
    };

    auto* graph = new TestHelpers::RenderedPatcher(1);
    graph->SetHandler(&holder);
    YSE::pHandle* send = graph->CreateObject(YSE::OBJ::G_SEND, "out");
    REQUIRE(send != nullptr);
    SUBCASE(".metro") {
      YSE::pHandle* metro = graph->CreateObject(YSE::OBJ::G_METRO, "1");
      REQUIRE(graph->Connect(metro, 0, send, 0) == YSE::CR_OK);
      metro->SetIntData(0, 1);
    }
    SUBCASE(".clocker") {
      YSE::pHandle* clocker = graph->CreateObject(YSE::OBJ::G_CLOCKER, "1");
      REQUIRE(graph->Connect(clocker, 0, send, 0) == YSE::CR_OK);
      clocker->SetIntData(0, 1);
    }
    SUBCASE(".preset") {
      // A recall sent while rendering runs on the timer thread.
      YSE::pHandle* recall = graph->CreateObject(YSE::OBJ::G_RECEIVE, "recall");
      YSE::pHandle* preset = graph->CreateObject(YSE::OBJ::G_PRESET, "4");
      YSE::pHandle* slider = graph->CreateObject(YSE::OBJ::G_SLIDER, "");
      REQUIRE(graph->Connect(recall, 0, preset, 0) == YSE::CR_OK);
      REQUIRE(graph->Connect(slider, 0, send, 0) == YSE::CR_OK);
      slider->SetFloatData(0, 0.5f);
      preset->SetListData(0, "store 0");
      graph->PassData(0, "recall", YSE::T_GUI);
      graph->Calculate(YSE::T_DSP);
    }
    REQUIRE(holder.WaitInside());

    REQUIRE_FALSE(graph->ReleaseFromHost());
    job.graph = graph;
    YSE::INTERNAL::Global().addSlowJob(&job);
    poolFree = probe.Reached();
    CHECK(poolFree);
    CHECK(patcherImplementation::LiveCount() == live + 2);
    holder.release = true;
    REQUIRE(TestHelpers::pacedUntil(10000, [&] { return holder.left.load(); }));
    CHECK(other == nullptr);
    CHECK(liveDuring == live + 1); // still there for the tick
    other.reset();
    REQUIRE(
        TestHelpers::pacedUntil(5000, [&] { return patcherImplementation::LiveCount() <= live; }));

    CHECK(patcherImplementation::LiveCount() == live);
    CHECK(holder.after.load() == 0);
    CHECK(TestHelpers::pacedUntil(2000,
                                  [&] { return YSE::PATCHER::TimerThread().size() == timers; }));
  }

  // What that tick goes on to do: it is still in the old graph, so it can reach a
  // .metro the pool has stopped. That one stays stopped (issue #1526).
  TEST_CASE("concurrency: the last tick of a patcher starts no other .metro (#1525, #1526)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    PoolProbe probe;
    TickHolder holder;
    SoundRelease job;
    {
      TestHelpers::PoolBlocker drain;
      REQUIRE(drain.Park());
    }
    const std::size_t live = patcherImplementation::LiveCount();
    const std::size_t timers = YSE::PATCHER::TimerThread().size();

    auto* graph = new patcherImplementation(1, nullptr);
    graph->SetHandler(&holder);
    YSE::pHandle* first = graph->CreateObject(YSE::OBJ::G_METRO, "1");
    YSE::pHandle* send = graph->CreateObject(YSE::OBJ::G_SEND, "out");
    YSE::pHandle* second = graph->CreateObject(YSE::OBJ::G_METRO, "1");
    REQUIRE(graph->Connect(first, 0, send, 0) == YSE::CR_OK);
    REQUIRE(graph->Connect(first, 0, second, 0) == YSE::CR_OK); // after the .s
    YSE::pHandle* bang = graph->CreateObject(YSE::OBJ::G_SEND, "bang");
    REQUIRE(graph->Connect(second, 0, bang, 0) == YSE::CR_OK);
    first->SetIntData(0, 1);
    REQUIRE(holder.WaitInside());

    REQUIRE(graph->Mount());
    REQUIRE_FALSE(graph->ReleaseFromHost());
    job.graph = graph;
    YSE::INTERNAL::Global().addSlowJob(&job);
    CHECK(probe.Reached());

    // With the pool parked the patcher is still there after its last tick.
    TestHelpers::PoolBlocker blocker;
    REQUIRE(blocker.Park());
    holder.release = true;
    // The tick did reach the second .metro, which bangs when it is told to start.
    CHECK(TestHelpers::pacedUntil(2000, [&] { return holder.after.load() == 1; }));
    CHECK(TestHelpers::pacedUntil(2000,
                                  [&] { return YSE::PATCHER::TimerThread().size() == timers; }));
    CHECK(patcherImplementation::LiveCount() == live + 1);
    blocker.Unpark();
    REQUIRE(
        TestHelpers::pacedUntil(5000, [&] { return patcherImplementation::LiveCount() <= live; }));
    CHECK(YSE::PATCHER::TimerThread().size() == timers);
    CHECK(holder.after.load() == 1);
  }

  // Issue #1526: a send that is running when its patcher is destroyed goes on
  // through the old snapshot. It could reach a .metro there that the teardown had
  // stopped and start it again, and that .metro then ticked while the destructor
  // freed the graph. The destructor cannot free anything while the test looks: the
  // send holds a pin, and the patcher's reclaim pass waits behind a parked pool.
  TEST_CASE("concurrency: a send cannot start a .metro of a patcher that is going (#1526)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    TestHelpers::PoolBlocker blocker;
    REQUIRE(blocker.Park());
    const std::size_t timers = YSE::PATCHER::TimerThread().size();
    auto* graph = new patcherImplementation(1, nullptr);
    graph->SetName("t1526");
    const std::string in = graph->ScopedAddress("x");
    YSE::pHandle* r = graph->CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* first = graph->CreateObject(YSE::OBJ::G_SEND, "first");
    YSE::pHandle* metro = graph->CreateObject(YSE::OBJ::G_METRO, "1");
    YSE::pHandle* last = graph->CreateObject(YSE::OBJ::G_SEND, "last");
    YSE::pHandle* bang = graph->CreateObject(YSE::OBJ::G_SEND, "bang");
    REQUIRE(graph->Connect(r, 0, first, 0) == YSE::CR_OK);
    REQUIRE(graph->Connect(r, 0, metro, 0) == YSE::CR_OK);
    REQUIRE(graph->Connect(r, 0, last, 0) == YSE::CR_OK);
    REQUIRE(graph->Connect(metro, 0, bang, 0) == YSE::CR_OK);

    std::thread host;
    bool tornDown = false;
    bool stopped = false;
    std::atomic<int> bangs{0};
    const YSE::INTERNAL::SubHandle subs[] = {
        YSE::INTERNAL::Bus().subscribe(graph->ScopedAddress("first"),
                                       [&](const YSE::INTERNAL::BusValue&) {
                                         host = std::thread([graph] { delete graph; });
                                         // Off the bus: every Teardown has run.
                                         tornDown = TestHelpers::pacedUntil(5000, [&] {
                                           return YSE::INTERNAL::Bus().subscriberCount(in) == 0;
                                         });
                                       }),
        YSE::INTERNAL::Bus().subscribe(graph->ScopedAddress("bang"),
                                       [&](const YSE::INTERNAL::BusValue&) { bangs++; }),
        YSE::INTERNAL::Bus().subscribe(graph->ScopedAddress("last"),
                                       [&](const YSE::INTERNAL::BusValue&) {
                                         stopped = TestHelpers::pacedUntil(5000, [&] {
                                           return YSE::PATCHER::TimerThread().size() == timers;
                                         });
                                       })};
    YSE::INTERNAL::Bus().publish(in, YSE::INTERNAL::BusValue{1}, YSE::T_GUI);

    CHECK(tornDown);
    CHECK(bangs.load() >= 1); // the send did reach the .metro
    CHECK(stopped);
    blocker.Unpark();
    if (host.joinable()) host.join();
    for (const YSE::INTERNAL::SubHandle sub : subs)
      YSE::INTERNAL::Bus().unsubscribe(sub);
  }

  // Issue #1531: nothing stopped a running .clocker before its own destructor, and
  // that comes after the graph is freed, so a tick in between read a freed graph.
  // The parked pool, with the patcher's reclaim pass behind it, again keeps the
  // destructor from freeing anything while the test looks.
  TEST_CASE("concurrency: a patcher stops its .clockers before it frees its graph (#1531)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    TestHelpers::PoolBlocker blocker;
    REQUIRE(blocker.Park());
    const std::size_t timers = YSE::PATCHER::TimerThread().size();
    auto* graph = new patcherImplementation(1, nullptr);
    graph->SetName("t1531");
    YSE::pHandle* clocker = graph->CreateObject(YSE::OBJ::G_CLOCKER, "1");
    YSE::pHandle* send = graph->CreateObject(YSE::OBJ::G_SEND, "tick");
    REQUIRE(graph->Connect(clocker, 0, send, 0) == YSE::CR_OK);
    std::size_t running = 1;
    SUBCASE("one in the patch") {
      clocker->SetIntData(0, 1);
    }
    SUBCASE("one deleted, and not freed yet") {
      clocker->SetIntData(0, 1);
      graph->DeleteObject(clocker);
    }
    SUBCASE("one in each voice of a ~poly") {
      YSE::pHandle* poly = graph->CreateObject(YSE::OBJ::D_POLY, "v 2");
      YSE::pHandle* r = graph->CreateObject(YSE::OBJ::G_RECEIVE, "go");
      REQUIRE(poly != nullptr);
      graph->SetObjectContainer(r, poly);
      graph->SetObjectContainer(clocker, poly);
      graph->SetObjectContainer(send, poly);
      REQUIRE(graph->Connect(r, 0, clocker, 0) == YSE::CR_OK);
      YSE::INTERNAL::Bus().publish(graph->ScopedAddress("go"), YSE::INTERNAL::BusValue{1},
                                   YSE::T_GUI);
      running = 2;
    }
    REQUIRE(YSE::PATCHER::TimerThread().size() >= timers + running);

    std::atomic<bool> gone{false};
    std::thread host([&] {
      delete graph;
      gone = true;
    });
    CHECK(TestHelpers::pacedUntil(5000,
                                  [&] { return YSE::PATCHER::TimerThread().size() == timers; }));
    CHECK_FALSE(gone.load());
    blocker.Unpark();
    host.join();
  }

  // Stopping a timer there does not wait for its tick, but the destructor still
  // has to, before it frees. And a tick whose callback destroys another patcher
  // must not wait in turn for a timer of that one: both are on the timer thread.
  TEST_CASE("concurrency: a host thread that destroys a patcher waits for its tick (#1531)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    const std::size_t timers = YSE::PATCHER::TimerThread().size();
    TickHolder holder;
    auto other = std::make_unique<patcherImplementation>(1, nullptr);
    YSE::pHandle* neighbour = other->CreateObject(YSE::OBJ::G_CLOCKER, "1");
    REQUIRE(neighbour != nullptr);
    holder.then = [&] { other.reset(); };

    auto* graph = new patcherImplementation(1, nullptr);
    graph->SetHandler(&holder);
    YSE::pHandle* clocker = graph->CreateObject(YSE::OBJ::G_CLOCKER, "1");
    YSE::pHandle* send = graph->CreateObject(YSE::OBJ::G_SEND, "out");
    REQUIRE(graph->Connect(clocker, 0, send, 0) == YSE::CR_OK);
    neighbour->SetIntData(0, 1);
    clocker->SetIntData(0, 1);
    REQUIRE(holder.WaitInside());

    std::atomic<bool> gone{false};
    bool tickWasOver = false;
    std::thread host([&] {
      delete graph;
      tickWasOver = holder.left.load();
      gone = true;
    });
    TestHelpers::paceWindow(20);
    CHECK_FALSE(gone.load());
    holder.release = true;
    host.join();
    CHECK(tickWasOver);
    CHECK(other == nullptr);
    CHECK(holder.after.load() == 0);
    CHECK(YSE::PATCHER::TimerThread().size() == timers);
  }

  // Issue #1512: a .r joined the named bus as it learned its parent, before the
  // edit that makes it had wired and published it. A value then ran it while it
  // was still being built. One control thread is enough: a ~poly's `voices`
  // message makes the voices, with a copy of the .r in each, on the background
  // pool.
  TEST_CASE("concurrency: the bus delivers to no .r of a ~poly voice still being made (#1512)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    patcherImplementation p(1, nullptr);
    p.SetName("t1512.voices");
    const std::string address = p.ScopedAddress("x");
    YSE::pHandle* poly = p.CreateObject(YSE::OBJ::D_POLY, "v 2");
    YSE::pHandle* r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "");
    REQUIRE(poly != nullptr);
    REQUIRE(r != nullptr);
    REQUIRE(f != nullptr);
    p.SetObjectContainer(r, poly);
    p.SetObjectContainer(f, poly);
    REQUIRE(p.Connect(r, 0, f, 0) == YSE::CR_OK);

    for (int i = 0; i < 400; i++) {
      poly->SetListData(0, i % 2 != 0 ? "voices 8" : "voices 1");
      for (int k = 0; k < 40; k++)
        YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI);
    }
    p.SettleSignalBus();

    CHECK(YSE::INTERNAL::Bus().subscriberCount(address) == 9); // 8 voices and what they copy
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
  }

  // The same with a second control thread, which makes a .r in every other way
  // there is (created, re-parsed, loaded) and rewires and removes it, while the
  // first thread publishes to it.
  TEST_CASE("concurrency: the bus delivers to no .r another thread is still wiring (#1512)") {
    REQUIRE(TestHelpers::engineInit());
    LogSilencer silence;

    std::string saved;
    {
      patcherImplementation seed(1, nullptr);
      YSE::pHandle* r = seed.CreateObject(YSE::OBJ::G_RECEIVE, "x");
      YSE::pHandle* f = seed.CreateObject(YSE::OBJ::G_FLOAT, "");
      REQUIRE(seed.Connect(r, 0, f, 0) == YSE::CR_OK);
      saved = seed.DumpJSON();
    }

    patcherImplementation p(1, nullptr);
    p.SetName("t1512.edit");
    patcherImplementation loads(1, nullptr);
    loads.SetName("t1512.edit");
    const std::string address = p.ScopedAddress("x");
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "");
    YSE::pHandle* g = p.CreateObject(YSE::OBJ::G_FLOAT, "");
    REQUIRE(f != nullptr);
    REQUIRE(g != nullptr);

    std::atomic<bool> done{false};
    std::thread editor([&] {
      for (int i = 0; i < 1500; i++) {
        YSE::pHandle* r = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
        p.Connect(r, 0, f, 0);
        p.Connect(r, 0, g, 0);
        p.SetObjectParams(r, "x 1");
        p.Disconnect(r, 0, f, 0);
        p.DeleteObject(r);
        loads.ParseJSON(saved);
        loads.Clear();
      }
      done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire))
      YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{1.f}, YSE::T_GUI);
    editor.join();

    CHECK(YSE::INTERNAL::Bus().subscriberCount(address) == 0);
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    CHECK(TestHelpers::pacedUntil(2000, [&] { return loads.PendingRetired() == 0; }));
  }

} // TEST_SUITE("patcher")
