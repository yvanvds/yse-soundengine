// Concurrency stress tests for MIDI::Manager (issue #190).
//
// Before the fix, `MIDI::managerObject` kept a single `forward_list` that the
// main thread mutated (emplace_front from the `MIDI::file` constructor) while
// the audio thread walked and erase_after'd it in update(), and `fileImpl::head`
// was a plain pointer nulled by the main thread while the audio thread read it.
// Creating/destroying `MIDI::file` objects while the engine ticked update() was
// therefore a data race / use-after-free.
//
// The fix mirrors the reverb/channel managers:
//   - canonical `implementations` list guarded by a mutex (main vs slow-pool),
//   - a lock-free SPSC inbox handing new impls to the audio thread,
//   - an audio-thread-owned `inUse` working list,
//   - a slow-pool deleteJob that reaps OBJECT_DELETE impls (never freed on the
//     audio thread),
//   - `head` promoted to std::atomic.
//
// These tests churn create/destroy from one and then two threads while the test
// thread stands in for the audio thread by driving update(). Run under TSan/ASan
// (the yse_tests_tsan / _asan targets) they assert the race is gone.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "yse.hpp"
#include "midi/midifile.hpp"
#include "midi/midifileImplementation.h"
#include "midi/midifileManager.h"
#include "synth/synthManager.h"
#include "synth/synthInterface.hpp"
#include "support/inflight_delete.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // Stand in for the audio callback: drive MIDI::Manager().update() a handful of
  // times so the inbox drains, orphans are retired, and the slow-pool deleteJob
  // gets enqueued and reaps freed impls. The fixed-count drains inside the
  // cases are deliberate stress pacing, not waits a CHECK depends on.
  void drainMidi(int iterations = 8, int sleepMs = 2) {
    for (int i = 0; i < iterations; ++i) {
      YSE::MIDI::Manager().update();
      if (sleepMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }
  }

  // The completion-signal form of drainMidi(), for the *final* settles: a
  // fixed iteration count is a bounded window a loaded slow pool can miss
  // entirely (issue #835). These settles had to stay fixed-count until #842
  // gave MIDI::Manager a synchronized reclamation signal — polling the
  // mutex-guarded implementationCount() between update() ticks is race-free.
  // The budget is denominated in reference-timer ticks (issue #753); returns
  // ready(), so a timed-out wait fails the caller's own assertion.
  template <typename P> bool drainUntil(P ready, int ticks = 5000) {
    return TestHelpers::pacedPump(ticks, ready, [] { YSE::MIDI::Manager().update(); }, 2);
  }

  // True once the canonical implementation list is back at (or below) the
  // count sampled at the head of a case — the reclamation-complete signal the
  // final settles wait on. `<=` rather than `==`: an impl retired by an
  // earlier case may still be reaped during the settle, legitimately lowering
  // the baseline.
  bool reclaimedTo(std::size_t before) {
    return YSE::MIDI::Manager().implementationCount() <= before;
  }

} // namespace

TEST_SUITE("midi") {

  // ─── Single-thread churn ─────────────────────────────────────────────────────

  TEST_CASE("midifile concurrency: single-thread create/destroy churn does not crash") {
    if (!TestHelpers::engineInit()) return;

    const std::size_t before = YSE::MIDI::Manager().implementationCount();

    constexpr int N = 200;
    for (int i = 0; i < N; ++i) {
      YSE::MIDI::file f;
      f.create("churn.mid");
      if ((i & 0x0f) == 0) drainMidi(2);
    }

    // Final settle: crash-freedom is the assertion, and reclamation actually
    // completing — not a fixed drain count — is the completion signal (#842).
    CHECK(drainUntil([before] { return reclaimedTo(before); }));
  }

  // ─── Two-thread churn ────────────────────────────────────────────────────────

  TEST_CASE("midifile concurrency: two-thread create/destroy churn does not crash") {
    if (!TestHelpers::engineInit()) return;

    const std::size_t before = YSE::MIDI::Manager().implementationCount();

    std::atomic<bool> workerDone{false};
    constexpr int N = 100;

    // Worker plays the main-thread role: it constructs/destroys file objects,
    // which emplace_front into `implementations` and null `head`.
    std::thread worker([&]() {
      for (int i = 0; i < N; ++i) {
        YSE::MIDI::file f;
        f.create("churn.mid");
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
      workerDone.store(true, std::memory_order_release);
    });

    // Test thread plays the audio-thread role: it drains the inbox and retires
    // orphans while the worker churns.
    int safety = 5000;
    while (!workerDone.load(std::memory_order_acquire) && --safety > 0) {
      drainMidi(2, 0);
    }
    worker.join();

    // Final settle: reclamation completing is the signal, not a fixed count (#842).
    CHECK(drainUntil([before] { return reclaimedTo(before); }));
  }

  // ─── Regression: a release marked while a delete job is in flight ───────────

  TEST_CASE("midifile concurrency: a release marked during an in-flight delete job "
            "is still reclaimed (issue #992)") {
    if (!TestHelpers::engineInit()) return;

    // MIDI::Manager().update() cleared its delete request even when the previous
    // delete job was still running, and that job may already have walked past
    // the impl the request was for — which then stayed in the canonical list,
    // so the settle below could not succeed. Staging: see support/inflight_delete.hpp.
    constexpr int kBulk = 30000;
    constexpr int kRounds = 5;
    auto tick = [] { YSE::MIDI::Manager().update(); };

    for (int round = 0; round < kRounds; ++round) {
      const std::size_t before = YSE::MIDI::Manager().implementationCount();

      std::vector<std::unique_ptr<YSE::MIDI::file>> bulk;
      bulk.reserve(kBulk);
      for (int i = 0; i < kBulk; ++i)
        bulk.push_back(std::make_unique<YSE::MIDI::file>());
      auto x = std::make_unique<YSE::MIDI::file>(); // last: heads the canonical list
      tick(); // drains the inbox: every impl is in the working list

      REQUIRE(TestHelpers::releaseDuringInFlightDelete(
          tick, [&] { bulk.clear(); }, [&] { x.reset(); }));

      const bool reclaimed = drainUntil([before] { return reclaimedTo(before); });
      CHECK_MESSAGE(reclaimed, "round " << round << " stranded a released midifile impl");
      if (!reclaimed) break;
    }
  }

  // ─── Regression: disconnecting a synth the audio thread is playing into ─────

  TEST_CASE("midifile concurrency: a synth can be destroyed right after disconnect while the "
            "file plays (#1436)") {
    // disconnect() used to return while advance() could still be using the
    // synth it had loaded. ASan and TSan see the use after free here.
    YSE::MIDI::fileImpl impl(nullptr);
    REQUIRE(impl.create(std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid"));

    std::atomic<bool> stop{false};
    std::atomic<int> played{0};
    // Stands in for the audio thread: each block spans the whole fixture, so
    // every advance() delivers all its notes and rewinds.
    std::thread audio([&] {
      while (!stop.load(std::memory_order_acquire)) {
        impl.play();
        impl.advance(1 << 24);
        played.fetch_add(1, std::memory_order_relaxed);
      }
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int i = 0; std::chrono::steady_clock::now() < deadline; ++i) {
      auto syn = std::make_unique<YSE::synth>();
      impl.connect(syn.get());
      impl.disconnect(syn.get());
      syn.reset();
      if (i >= 20000 && played.load(std::memory_order_relaxed) >= 5000) break;
    }
    stop.store(true, std::memory_order_release);
    audio.join();
    CHECK(played.load() > 0);
  }

  // ─── Regression: destroying a file the audio thread is playing ──────────────

  TEST_CASE("midifile concurrency: a synth can be destroyed right after the file that plays "
            "into it (#1440)") {
    // ~file() used to return with the synths still in the impl's table, and the
    // audio thread walks the impl until its next update(). ASan and TSan see
    // the use after free here.
    if (!TestHelpers::engineInit()) return;
    const std::size_t before = YSE::MIDI::Manager().implementationCount();
    const std::string fixture = std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid";

    std::atomic<bool> stop{false};
    std::atomic<unsigned> blocks{0};
    // Stands in for the audio thread: each block spans the whole fixture, so a
    // file told to play delivers all its notes in the next one.
    std::thread audio([&] {
      while (!stop.load(std::memory_order_acquire)) {
        YSE::MIDI::Manager().update();
        YSE::MIDI::Manager().updatePlayback(1 << 24);
        blocks.fetch_add(1, std::memory_order_relaxed);
      }
    });

    bool loaded = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int i = 0; i < 5000 && loaded && std::chrono::steady_clock::now() < deadline; ++i) {
      auto syn = std::make_unique<YSE::synth>();
      auto f = std::make_unique<YSE::MIDI::file>();
      loaded = f->create(fixture);
      f->connect(*syn);
      // Keep it playing until the audio thread has taken the file into its list
      // and played it, so it is destroyed in mid-playback.
      const unsigned start = blocks.load(std::memory_order_relaxed);
      while (blocks.load(std::memory_order_relaxed) - start < 3)
        f->play();
      f.reset();
      syn.reset();
    }
    stop.store(true, std::memory_order_release);
    audio.join();
    CHECK(loaded);
    CHECK(drainUntil([before] { return reclaimedTo(before); }));
  }

  // ─── Regression: releasing the notes in a synth the file let go of ─────────

  TEST_CASE("midifile: a let-go synth's implementation outlives its interface (#1442)") {
    // disconnect() and ~file() queue the synth's implementation, and the audio
    // thread releases the file's notes in it on its next block. Here the host
    // destroys the synth first, and the synth manager's delete job runs before
    // that block: a synth that was never attached is retired and its job queued
    // in one update(). Only the queue's reference keeps the implementation
    // alive. ASan sees the use after free without it; the final count fails if
    // the reference is never dropped.
    if (!TestHelpers::engineInit()) return;
    const std::size_t files = YSE::MIDI::Manager().implementationCount();
    const std::size_t synths = YSE::SYNTH::Manager().implementationCount();

    // One block, as the audio callback runs it, with every slow-pool job the
    // synth manager queued finished before the MIDI file's turn. The pool has
    // one worker, so the blocker runs after them.
    const auto block = [] {
      YSE::SYNTH::Manager().update();
      TestHelpers::PoolBlocker flush;
      const bool ran = flush.Park(); // PoolBlocker comes with inflight_delete.hpp
      flush.Unpark();
      YSE::MIDI::Manager().update();
      YSE::MIDI::Manager().updatePlayback(static_cast<int>(YSE::SAMPLERATE / 4));
      return ran;
    };

    for (const bool destroyFile : {false, true}) {
      CAPTURE(destroyFile);
      auto syn = std::make_unique<YSE::synth>();
      syn->create();
      auto f = std::make_unique<YSE::MIDI::file>();
      REQUIRE(f->create(std::string(YSE_TEST_FIXTURES_DIR) + "/test_type0.mid"));
      f->connect(*syn);
      f->play();
      REQUIRE(block()); // the note-on: the note-off is half a second in

      if (destroyFile)
        f.reset();
      else
        f->disconnect(*syn);
      syn.reset();
      REQUIRE(block()); // the release, after the delete job
      f.reset();
    }

    const bool reclaimed = TestHelpers::pacedPump(
        5000,
        [files, synths] {
          return YSE::MIDI::Manager().implementationCount() <= files &&
                 YSE::SYNTH::Manager().implementationCount() <= synths;
        },
        [] {
          YSE::SYNTH::Manager().update();
          YSE::MIDI::Manager().update();
        },
        2);
    CHECK(reclaimed);
  }

} // TEST_SUITE("midi")
