// Engine-close / offline-render lifecycle tests for YSE::synth (issue #153,
// §8 / §9 of docs/design/synth_core.md).
//
// ISOLATION: these live in their own "synthlifecycle" TEST_SUITE and run as a
// dedicated ctest process, excluded from the combined `yse_unit_tests` run —
// exactly like the "lifecycle" suite. They call System::close(), which
// permanently stops the global thread pools and would break every later suite
// sharing the process. They are ALSO kept out of the "lifecycle" process on
// purpose: that process leaves a lingering file-backed sound impl (the #140
// case), and merely constructing the SYNTH::Manager singleton here reorders
// static teardown enough to expose a pre-existing SOUND/CHANNEL teardown-order
// fragility in that lingering impl. Running the synth close tests in their own
// fresh process sidesteps that entirely. (Tracked as a follow-up issue.)
//
// initOffline() needs no audio hardware, so these run in CI; if it returns
// false on some host the case bails out and doctest counts it as a pass.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <thread>
#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "internalHeaders.h"
#include "sound/soundInterface.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"
#include "synth/synthManager.h"
#include "internal/time.h"
#include "support/pool_blocker.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // Close the engine while the background worker is parked, so that every job
  // queued so far is dropped without a run (issue #1572). The marker is queued
  // last and the ring is drained in order: once it is out, so are the others,
  // and close() can have its worker back.
  void closeDroppingJobs(TestHelpers::PoolBlocker& parked) {
    struct : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> ran{false};
      void run() override {
        ran = true;
      }
    } marker;
    YSE::INTERNAL::Global().addSlowJob(&marker);
    std::thread unpark([&] {
      while (marker.isQueued())
        std::this_thread::yield();
      parked.release.store(true, std::memory_order_release);
    });
    YSE::System().close();
    unpark.join();
    CHECK_FALSE(marker.ran);
  }

} // namespace

TEST_SUITE("synthlifecycle") {

  // A standalone synth (no sound) survives engine close with notes still held:
  // close() joins the pools, the interface destructs against a closed engine,
  // and the static SYNTH::Manager frees the impl (with its cloned voices) at
  // process exit — no crash. Attaching is what seals a synth's voices for
  // setup (issue #1177), so a sound attaches it long enough to clone them and
  // is then destroyed, leaving the synth standalone with its voices built.
  TEST_CASE("synthlifecycle: engine close with a standalone synth and held notes") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return;
    {
      YSE::SYNTH::sineVoice proto;
      proto.attack(0.005f).release(0.1f);
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      {
        YSE::sound snd;
        snd.create(syn);
        // Voice cloning runs async on the slow pool; wait for it. The budget is
        // counted in deliveries of the suite's reference timer rather than in
        // milliseconds (issue #753), so it stretches with machine load exactly
        // as the slow pool does while a wedged pool still fails the check below.
        TestHelpers::pacedPump(
            2000, [&syn] { return syn.getNumVoices() == 8; },
            [] {
              YSE::System().update();
              YSE::System().renderOffline(1);
            },
            5);
      } // sound destroyed first (§9 order); drain it so only the synth is left
      TestHelpers::pacedPump(
          1000, [] { return false; },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          5);
      CHECK(syn.getNumVoices() == 8);
      for (int n = 60; n < 68; ++n)
        syn.noteOn(1, n, 1.f); // notes queued / held
      YSE::System().close(); // close with the synth still live
    }
    CHECK(true); // interface destructs against the closed engine — no crash
  }

  // A synth attached to a sound, driven to actually sound notes via the offline
  // render loop, then torn down respecting the §9 lifetime contract (the sound
  // is destroyed and drained before the synth). Exercises the #153 lifecycle
  // end to end: create -> attach -> render -> release -> delete.
  TEST_CASE("synthlifecycle: synth behind a sound renders offline then tears down") {
    YSE::System().close();
    if (!YSE::System().initOffline()) return;

    YSE::SYNTH::sineVoice proto; // outlives everything below (declared first)
    proto.attack(0.005f).decay(0.01f).sustain(0.8f).release(0.05f);
    {
      YSE::synth syn;
      syn.create().addVoices(proto, 8);
      {
        YSE::sound snd;
        snd.create(syn);
        // Bring both impls to READY (voice cloning is async on the slow pool,
        // so wait), then render blocks so voices allocate and sound.
        // The wait is budgeted in reference ticks, not milliseconds (#753).
        TestHelpers::pacedPump(
            2000, [&syn] { return syn.getNumVoices() == 8; },
            [] {
              YSE::System().update();
              YSE::System().renderOffline(1);
            },
            5);
        CHECK(syn.getNumVoices() == 8);
        snd.play();
        for (int n = 60; n < 65; ++n)
          syn.noteOn(1, n, 1.f);
        YSE::System().update();
        YSE::System().renderOffline(16); // notes sounding
        snd.stop();
        YSE::System().renderOffline(8);
      } // sound destroyed (notes still held) — synth still alive (§9 order)
      // Drain so the sound impl is fully released + deleted before the synth,
      // over a window of reference ticks rather than of wall clock (#753).
      TestHelpers::pacedPump(
          1000, [] { return false; },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          5);
    } // synth destroyed after its sound
    // Drain so the synth impl is released + deleted while the engine is up.
    TestHelpers::pacedPump(
        1000, [] { return false; },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(1);
        },
        5);
    YSE::System().close();
    CHECK(true);
  }

  // The delete job of a synth can still be waiting for the background worker at
  // close(), which drops it. The synth then stayed in memory, with its voices,
  // until another one was destroyed. A player, a MIDI file, a scale and a motif
  // have the same kind of manager.
  TEST_CASE("synthlifecycle: what goes just before close is freed in the next session (#1572)") {
    const auto tick = [] {
      YSE::System().update();
      YSE::System().renderOffline(1);
    };
    const auto synths = [] { return YSE::SYNTH::Manager().implementationCount(); };
    const auto players = [] { return YSE::PLAYER::Manager().implementationCount(); };
    const auto files = [] { return YSE::MIDI::Manager().implementationCount(); };
    const auto scales = [] { return YSE::SCALE::Manager().implementationCount(); };
    const auto motifs = [] { return YSE::MOTIF::Manager().implementationCount(); };

    YSE::System().close();
    REQUIRE(YSE::System().initOffline());
    REQUIRE(TestHelpers::pacedPump(
        2000, [&] { return synths() + players() + files() + scales() + motifs() == 0; }, tick, 2));

    YSE::SYNTH::sineVoice proto;
    auto syn = std::make_unique<YSE::synth>();
    syn->create().addVoices(proto, 8);
    auto snd = std::make_unique<YSE::sound>();
    snd->create(*syn);
    REQUIRE(TestHelpers::pacedPump(2000, [&] { return syn->getNumVoices() == 8; }, tick, 2));
    auto player = std::make_unique<YSE::player>();
    player->create(*syn);
    auto file = std::make_unique<YSE::MIDI::file>();
    auto scale = std::make_unique<YSE::scale>();
    auto motif = std::make_unique<YSE::motif>();
    tick();
    snd.reset();

    {
      TestHelpers::PoolBlocker blocker;
      REQUIRE(blocker.Park());
      player.reset();
      file.reset();
      scale.reset();
      motif.reset();
      syn.reset();
      for (int i = 0; i < 20; ++i)
        tick();
      closeDroppingJobs(blocker);
    }

    // Nothing else is destroyed in this session, which would free them too.
    REQUIRE(YSE::System().initOffline());
    TestHelpers::pacedPump(
        2000, [&] { return synths() + players() + files() + scales() + motifs() == 0; }, tick, 2);
    CHECK(synths() == 0);
    CHECK(players() == 0);
    CHECK(files() == 0);
    CHECK(scales() == 0);
    CHECK(motifs() == 0);
    YSE::System().close();
  }

} // TEST_SUITE("synthlifecycle")
