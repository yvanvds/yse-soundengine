// Tests for domain clocks (issue #249): per-domain beat accumulators with
// rampable, playable tempo.
//
// Domain clocks advance on the audio callback via CLOCK::Manager().update(delta)
// (wired into deviceManager::doOnCallback). These tests drive that tick
// directly on the test thread with explicit block durations, which makes beat
// integration and tempo ramps fully deterministic without needing an audio
// device. This suite is registered as its own CTest process (yse_tests_clock)
// and excluded from the crowded monolithic run, so no other suite's audio
// thread can also call CLOCK::Manager().update() and race these direct ticks.
//
// Each case uses a unique clock name: the CLOCK manager is a process-global
// singleton that persists across cases, and update() advances every live clock,
// so distinct names keep the cases independent (a case only ever reads the
// clock it created, and only its own update() calls move that clock).

#include <doctest/doctest.h>
#include "yse.hpp"
#include "clock/clockManager.h"
#include "internal/renderScheduler.h"
#include "yse_c/yse_system.h"
#include "support/inflight_delete.hpp"
#include "support/timer_pacing.hpp"

#include <array>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

namespace {
  // One audio-block tick of `seconds` at the current tempo of every live clock.
  void tick(float seconds) {
    YSE::CLOCK::Manager().update(seconds);
  }
} // namespace

TEST_SUITE("clock") {

  // ─── Lifecycle: create / exists / destroy ───────────────────────────────────

  TEST_CASE("clock: create, query, and destroy by name") {
    auto& mgr = YSE::CLOCK::Manager();

    CHECK(mgr.createClock("clk.life", 120.f));
    CHECK(mgr.clockExists("clk.life"));

    // A second live clock cannot claim the same name — first registration wins.
    CHECK_FALSE(mgr.createClock("clk.life", 90.f));

    // Empty names are rejected.
    CHECK_FALSE(mgr.createClock("", 120.f));

    mgr.destroyClock("clk.life");
    // Destruction removes the clock from queries immediately.
    CHECK_FALSE(mgr.clockExists("clk.life"));

    // A name freed by destroy can be reused even before the reap runs.
    CHECK(mgr.createClock("clk.life", 100.f));
    mgr.destroyClock("clk.life");
    tick(0.01f); // let the audio-side retire it
  }

  TEST_CASE("clock: queries on an unknown name return zero") {
    auto& mgr = YSE::CLOCK::Manager();
    CHECK_FALSE(mgr.clockExists("clk.nope"));
    CHECK(mgr.beatPosition("clk.nope") == doctest::Approx(0.0));
    CHECK(mgr.currentTempo("clk.nope") == doctest::Approx(0.0f));
  }

  // ─── Initial state ───────────────────────────────────────────────────────────

  TEST_CASE("clock: starts at its initial tempo and beat zero") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.init", 100.f));
    // Published even before the first tick.
    CHECK(mgr.currentTempo("clk.init") == doctest::Approx(100.0f));
    CHECK(mgr.beatPosition("clk.init") == doctest::Approx(0.0));
  }

  // ─── Beat = running integral of tempo ────────────────────────────────────────

  TEST_CASE("clock: beat position is the integral of tempo over time") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.beat", 120.f)); // 120 BPM = 2 beats / second

    // Advance a total of 2 seconds in four 0.5 s blocks → 4 beats.
    for (int i = 0; i < 4; ++i)
      tick(0.5f);

    CHECK(mgr.beatPosition("clk.beat") == doctest::Approx(4.0));
    CHECK(mgr.currentTempo("clk.beat") == doctest::Approx(120.0f));
  }

  // ─── Instant tempo change (ramp = 0) ─────────────────────────────────────────

  TEST_CASE("clock: instant tempo change takes effect on the next block") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.instant", 120.f));

    mgr.setTempo("clk.instant", 60.f, 0.f);
    tick(0.1f); // consumes the request, then integrates the block at 60 BPM

    CHECK(mgr.currentTempo("clk.instant") == doctest::Approx(60.0f));
    // 60 BPM = 1 beat / second → 0.1 s = 0.1 beat.
    CHECK(mgr.beatPosition("clk.instant") == doctest::Approx(0.1));
  }

  // ─── Linear tempo ramp ───────────────────────────────────────────────────────

  TEST_CASE("clock: tempo ramps linearly toward the target and then holds") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.ramp", 100.f));

    // Ramp 100 → 200 BPM over 1 s: +100 BPM/s.
    mgr.setTempo("clk.ramp", 200.f, 1.f);

    tick(0.25f);
    CHECK(mgr.currentTempo("clk.ramp") == doctest::Approx(125.0f));
    tick(0.25f);
    CHECK(mgr.currentTempo("clk.ramp") == doctest::Approx(150.0f));
    tick(0.25f);
    CHECK(mgr.currentTempo("clk.ramp") == doctest::Approx(175.0f));
    tick(0.25f);
    CHECK(mgr.currentTempo("clk.ramp") == doctest::Approx(200.0f));
    // Held at target after the ramp completes.
    tick(0.25f);
    CHECK(mgr.currentTempo("clk.ramp") == doctest::Approx(200.0f));
  }

  TEST_CASE("clock: beat during a ramp is the midpoint integral") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.rampbeat", 0.f));

    // Ramp 0 → 120 BPM over 1 s in a single 1 s block. The exact beat integral
    // is the average tempo (60 BPM = 1 beat/s) × 1 s = 1 beat.
    mgr.setTempo("clk.rampbeat", 120.f, 1.f);
    tick(1.0f);

    CHECK(mgr.currentTempo("clk.rampbeat") == doctest::Approx(120.0f));
    CHECK(mgr.beatPosition("clk.rampbeat") == doctest::Approx(1.0));
  }

  // ─── Playable tempo: pause and reverse are not clamped ───────────────────────

  TEST_CASE("clock: zero tempo pauses and negative tempo runs backward") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.play", 120.f));

    tick(1.0f); // +2 beats
    const double afterForward = mgr.beatPosition("clk.play");
    CHECK(afterForward == doctest::Approx(2.0));

    mgr.setTempo("clk.play", 0.f, 0.f);
    tick(1.0f); // paused → no change
    CHECK(mgr.beatPosition("clk.play") == doctest::Approx(afterForward));

    mgr.setTempo("clk.play", -120.f, 0.f);
    tick(1.0f); // -2 beats → back to 0
    CHECK(mgr.beatPosition("clk.play") == doctest::Approx(0.0));
  }

  // ─── Destroyed clocks stop advancing ─────────────────────────────────────────

  TEST_CASE("clock: a destroyed clock stops advancing and reads zero") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.gone", 120.f));
    tick(1.0f);
    CHECK(mgr.beatPosition("clk.gone") == doctest::Approx(2.0));

    mgr.destroyClock("clk.gone");
    tick(1.0f); // audio thread retires it this tick
    // No longer visible to queries.
    CHECK_FALSE(mgr.clockExists("clk.gone"));
    CHECK(mgr.beatPosition("clk.gone") == doctest::Approx(0.0));
  }

  // ─── C API mirror ────────────────────────────────────────────────────────────

  TEST_CASE("clock: C API create/exists/destroy round-trip") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);

    CHECK(yse_system_create_clock(sys, "clk.capi", 90.f) == YSE_OK);
    CHECK(yse_system_clock_exists(sys, "clk.capi") == 1);
    // Duplicate + empty names rejected with a status and a reason (issue #910);
    // the duplicate leaves the live clock's tempo untouched.
    yse_clear_last_error();
    CHECK(yse_system_create_clock(sys, "clk.capi", 45.f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(std::string(yse_last_error()).find("clk.capi") != std::string::npos);
    yse_clear_last_error();
    CHECK(yse_system_create_clock(sys, "", 90.f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();

    CHECK(yse_system_current_tempo(sys, "clk.capi") == doctest::Approx(90.0f));
    CHECK(yse_system_beat_position(sys, "clk.capi") == doctest::Approx(0.0));

    yse_system_destroy_clock(sys, "clk.capi");
    CHECK(yse_system_clock_exists(sys, "clk.capi") == 0);
  }

  TEST_CASE("clock: C API tempo + beat mirror the C++ values") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);

    REQUIRE(yse_system_create_clock(sys, "clk.capi2", 120.f) == YSE_OK);
    yse_system_set_tempo(sys, "clk.capi2", 60.f, 0.f);
    tick(0.5f); // drive one block so the request is applied and beat advances

    CHECK(yse_system_current_tempo(sys, "clk.capi2") == doctest::Approx(60.0f));
    CHECK(yse_system_current_tempo(sys, "clk.capi2") ==
          doctest::Approx(YSE::CLOCK::Manager().currentTempo("clk.capi2")));
    // 60 BPM for 0.5 s → 0.5 beat.
    CHECK(yse_system_beat_position(sys, "clk.capi2") == doctest::Approx(0.5));
    CHECK(yse_system_beat_position(sys, "clk.capi2") ==
          doctest::Approx(YSE::CLOCK::Manager().beatPosition("clk.capi2")));

    yse_system_destroy_clock(sys, "clk.capi2");
    tick(0.01f);
  }

  TEST_CASE("clock: C API guards NULL system and name") {
    YseSystem* sys = yse_system_get();
    yse_clear_last_error();
    CHECK(yse_system_create_clock(nullptr, "x", 120.f) == YSE_ERR_INVALID_HANDLE);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_system_create_clock(sys, nullptr, 120.f) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_system_clock_exists(nullptr, "x") == 0);
    CHECK(yse_system_clock_exists(sys, nullptr) == 0);
    CHECK(yse_system_beat_position(nullptr, "x") == doctest::Approx(0.0));
    CHECK(yse_system_current_tempo(nullptr, "x") == doctest::Approx(0.0f));
    // Void functions must simply not crash on NULL args.
    yse_system_destroy_clock(nullptr, "x");
    yse_system_destroy_clock(sys, nullptr);
    yse_system_set_tempo(nullptr, "x", 120.f, 0.f);
    yse_system_set_tempo(sys, nullptr, 120.f, 0.f);
  }

  // ─── Host-owned clocks (issue #1254) ──────────────────────────────────────────

  TEST_CASE("clock: a host-owned clock refuses patch tempo writes, not host ones (#1254)") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.own", 120.f));
    CHECK_FALSE(mgr.isHostOwned("clk.own")); // shared by default

    // Shared: a patch write lands.
    CHECK(mgr.requestPatchTempo("clk.own", 90.f, 0.f) == YSE::CLOCK::TempoWrite::WRITTEN);
    tick(0.01f);
    CHECK(mgr.currentTempo("clk.own") == doctest::Approx(90.f));

    REQUIRE(mgr.setHostOwned("clk.own", true));
    CHECK(mgr.isHostOwned("clk.own"));

    // Host-owned: the patch write is refused, by name and through a binding's
    // handle alike, and the tempo is untouched.
    CHECK(mgr.requestPatchTempo("clk.own", 0.f, 0.f) == YSE::CLOCK::TempoWrite::HOST_OWNED);
    const std::shared_ptr<YSE::CLOCK::domainClock> bound = mgr.lookup("clk.own");
    REQUIRE(bound != nullptr);
    CHECK(bound->requestPatchTempo(0.f, 0.f) == YSE::CLOCK::TempoWrite::HOST_OWNED);
    tick(0.5f);
    CHECK(mgr.currentTempo("clk.own") == doctest::Approx(90.f));
    // Reading is unaffected: the clock kept advancing at 90 BPM.
    CHECK(mgr.beatPosition("clk.own") == doctest::Approx(90.0 * 0.51 / 60.0));

    // The host's own route still works.
    mgr.setTempo("clk.own", 60.f, 0.f);
    tick(0.01f);
    CHECK(mgr.currentTempo("clk.own") == doctest::Approx(60.f));

    // And handing the clock back makes it a shared lever again.
    REQUIRE(mgr.setHostOwned("clk.own", false));
    CHECK(mgr.requestPatchTempo("clk.own", 30.f, 0.f) == YSE::CLOCK::TempoWrite::WRITTEN);
    tick(0.01f);
    CHECK(mgr.currentTempo("clk.own") == doctest::Approx(30.f));

    mgr.destroyClock("clk.own");
    tick(0.01f);
  }

  TEST_CASE("clock: the host-owned flag belongs to the clock, not the name (#1254)") {
    auto& mgr = YSE::CLOCK::Manager();
    // Unknown names: nothing to flag, nothing to write.
    CHECK_FALSE(mgr.setHostOwned("clk.own.none", true));
    CHECK_FALSE(mgr.isHostOwned("clk.own.none"));
    CHECK(mgr.requestPatchTempo("clk.own.none", 90.f, 0.f) == YSE::CLOCK::TempoWrite::NO_CLOCK);

    REQUIRE(mgr.createClock("clk.own.re", 120.f));
    REQUIRE(mgr.setHostOwned("clk.own.re", true));
    mgr.destroyClock("clk.own.re");
    CHECK_FALSE(mgr.isHostOwned("clk.own.re"));

    // A clock created again under the name starts shared.
    REQUIRE(mgr.createClock("clk.own.re", 120.f));
    CHECK_FALSE(mgr.isHostOwned("clk.own.re"));
    CHECK(mgr.requestPatchTempo("clk.own.re", 90.f, 0.f) == YSE::CLOCK::TempoWrite::WRITTEN);

    mgr.destroyClock("clk.own.re");
    tick(0.01f);
  }

  TEST_CASE("clock: C API sets and reads the host-owned flag (#1254)") {
    YseSystem* sys = yse_system_get();
    REQUIRE(sys != nullptr);
    REQUIRE(yse_system_create_clock(sys, "clk.capi.own", 120.f) == YSE_OK);

    CHECK(yse_system_clock_host_owned(sys, "clk.capi.own") == 0);
    CHECK(yse_system_set_clock_host_owned(sys, "clk.capi.own", 1) == YSE_OK);
    CHECK(yse_system_clock_host_owned(sys, "clk.capi.own") == 1);
    CHECK(YSE::System().isClockHostOwned("clk.capi.own"));
    CHECK(YSE::CLOCK::Manager().requestPatchTempo("clk.capi.own", 0.f, 0.f) ==
          YSE::CLOCK::TempoWrite::HOST_OWNED);

    // The host's own tempo route is untouched by the flag.
    yse_system_set_tempo(sys, "clk.capi.own", 60.f, 0.f);
    tick(0.01f);
    CHECK(yse_system_current_tempo(sys, "clk.capi.own") == doctest::Approx(60.0f));

    CHECK(yse_system_set_clock_host_owned(sys, "clk.capi.own", 0) == YSE_OK);
    CHECK(yse_system_clock_host_owned(sys, "clk.capi.own") == 0);

    // Failures carry a status and a reason.
    yse_clear_last_error();
    CHECK(yse_system_set_clock_host_owned(sys, "clk.capi.own.none", 1) == YSE_ERR_INVALID_ARGUMENT);
    CHECK(std::string(yse_last_error()).find("clk.capi.own.none") != std::string::npos);
    yse_clear_last_error();
    CHECK(yse_system_set_clock_host_owned(sys, "", 1) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_system_set_clock_host_owned(sys, nullptr, 1) == YSE_ERR_INVALID_ARGUMENT);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_system_set_clock_host_owned(nullptr, "clk.capi.own", 1) == YSE_ERR_INVALID_HANDLE);
    CHECK_FALSE(std::string(yse_last_error()).empty());
    yse_clear_last_error();
    CHECK(yse_system_clock_host_owned(nullptr, "clk.capi.own") == 0);
    CHECK(yse_system_clock_host_owned(sys, nullptr) == 0);
    CHECK(yse_system_clock_host_owned(sys, "clk.capi.own.none") == 0);

    yse_system_destroy_clock(sys, "clk.capi.own");
    tick(0.01f);
  }

  // ─── Regression: a release marked while a delete job is in flight ───────────

  TEST_CASE("clock: a destroy marked during an in-flight delete job is still reaped "
            "(issue #992)") {
    // CLOCK::Manager().update() cleared its delete request even when the
    // previous delete job was still running, and that job may already have
    // walked past the clock the request was for — so the manager kept its share
    // of that clock until some other clock happened to be destroyed. Staging:
    // see support/inflight_delete.hpp. The slow pool is live from process start, so no
    // engine session is needed.
    //
    // Reaping is observed through a weak_ptr: the manager's share is the only
    // one, so the clock is freed exactly when the delete job drops it.
    constexpr int kBulk = 4000;
    constexpr int kRounds = 5;
    auto& mgr = YSE::CLOCK::Manager();
    auto clockTick = [] { tick(0.01f); };

    for (int round = 0; round < kRounds; ++round) {
      const std::string prefix = "clk.inflight." + std::to_string(round) + ".";
      for (int i = 0; i < kBulk; ++i)
        REQUIRE(mgr.createClock(prefix + std::to_string(i), 120.f));
      const std::string x = prefix + "x"; // last: heads the canonical list
      REQUIRE(mgr.createClock(x, 120.f));
      const std::weak_ptr<YSE::CLOCK::domainClock> watch = mgr.lookup(x);
      clockTick(); // drains the inbox: every clock is in the working list

      REQUIRE(TestHelpers::releaseDuringInFlightDelete(
          clockTick,
          [&] {
            for (int i = 0; i < kBulk; ++i)
              mgr.destroyClock(prefix + std::to_string(i));
          },
          [&] { mgr.destroyClock(x); }));

      const bool reaped =
          TestHelpers::pacedPump(5000, [&watch] { return watch.expired(); }, clockTick, 2);
      CHECK_MESSAGE(reaped, "round " << round << " stranded a destroyed clock");
      if (!reaped) break;
    }
  }

  // ─── Two sounds that set a tempo in one block of an offline render ──────────

  TEST_CASE("clock: offline, the last tempo in graph order counts (issue #1694)") {
    using std::chrono::milliseconds;
    using YSE::INTERNAL::renderScheduler;
    using YSE::INTERNAL::renderTask;

    // Asks for one tempo, and for another a while later.
    struct Asker : renderTask {
      YSE::CLOCK::domainClock* clock = nullptr;
      renderTask* successor = nullptr;
      milliseconds before{0};
      milliseconds between{0};
      float tempo = 0.f;
      float ramp = 0.f;
      void execute(renderScheduler& s) override {
        std::this_thread::sleep_for(before);
        clock->requestPatchTempo(tempo + 1.f, 0.f);
        std::this_thread::sleep_for(between);
        clock->requestPatchTempo(tempo, ramp);
        s.arrive(*successor);
      }
    };
    struct Root : renderTask {
      void execute(renderScheduler&) override {}
    };

    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("clk.order", 100.f));
    const auto clock = mgr.lookup("clk.order");

    for (const int workers : {0, 1, 3}) {
      INFO("workers: " << workers);
      renderScheduler s(workers);
      s.setSerialGating(false);
      s.setTurns(true);
      std::array<Asker, 3> askers;
      Root root;
      s.beginBuild();
      for (std::size_t i = 0; i < askers.size(); ++i) {
        askers[i].clock = clock.get();
        askers[i].successor = &root;
        s.addLeaf(askers[i]);
      }
      askers[0].tempo = 60.f;
      askers[1].tempo = 90.f;
      askers[2].tempo = 240.f; // its ramp comes with it
      askers[2].ramp = 1.f;
      s.setDependencies(root, static_cast<int>(askers.size()));
      s.endBuild();

      const std::array<std::array<int, 3>, 3> paces = {{{4, 2, 0}, {0, 2, 4}, {0, 0, 0}}};
      for (const auto& pace : paces) {
        for (std::size_t i = 0; i < askers.size(); ++i) {
          askers[i].before = milliseconds(pace[i]);
          askers[i].between = milliseconds(pace[(i + 1) % askers.size()]);
        }
        mgr.setTempo("clk.order", 100.f, 0.f);
        tick(0.5f);
        s.run(root);
        tick(0.5f);
        CHECK(clock->currentTempo() == doctest::Approx(170.f));
        tick(0.5f);
        CHECK(clock->currentTempo() == doctest::Approx(240.f));

        // What the host asks after the block comes later, also from a thread
        // that does not render.
        s.run(root);
        std::thread([&] { mgr.setTempo("clk.order", 30.f, 0.f); }).join();
        tick(0.5f);
        CHECK(clock->currentTempo() == 30.f);
      }
    }

    // As on a device: turns are off, and the last one to ask counts.
    renderScheduler s(0);
    Asker one;
    Root root;
    one.clock = clock.get();
    one.successor = &root;
    one.tempo = 60.f;
    s.beginBuild();
    s.addLeaf(one);
    s.setDependencies(root, 1);
    s.endBuild();
    s.run(root);
    CHECK_FALSE(renderScheduler::inOrder());
    tick(0.5f);
    CHECK(clock->currentTempo() == 60.f);

    mgr.destroyClock("clk.order");
    tick(0.01f);
  }

} // TEST_SUITE("clock")
