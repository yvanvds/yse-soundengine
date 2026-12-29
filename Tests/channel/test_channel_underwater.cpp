// Driver / attach-path tests for the stock underwater effect (issue #327).
//
// The DSP itself is an ordinary insert module (DSP::MODULES::underWater,
// covered in Tests/dsp/test_module_underwater.cpp). These cases verify the
// engine-side default binding:
//   - System().underWaterFX(channel) places the engine's module instance at
//     the head of the channel's insert chain through the ordinary
//     channel::setDSP path — the hard-wired slot and bespoke attach path are
//     gone from the channel implementation.
//   - System().setUnderWaterDepth() drives the module's depth parameter as a
//     control-rate write (the "listener depth below the water plane" default
//     driver).
//   - Attaching to a different channel takes it out of the previous one, so
//     one module instance is never processed by two channels concurrently.
//
// Engine-dependent cases guard on engineInit() like the rest of the channel
// suite (skipped on CI hosts without an audio device).

#include <doctest/doctest.h>
#include <chrono>
#include <thread>
#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "channel/channelManager.h"
#include "dsp/dspObject.hpp"
#include "internal/underWaterEffect.h"
#include "sound/soundManager.h"
#include "internal/time.h"
#include "support/insert_state.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // Pump the (paused) engine until `ready()` holds, so queued channel messages
  // have actually been applied on the manager update path. A fixed iteration
  // count is a bounded window that a loaded slow pool can miss entirely
  // (issue #834); the budget is denominated in reference-timer ticks rather
  // than milliseconds (issue #753), so it stretches with machine load exactly
  // as the background pool does. Returns ready(), so a timed-out wait fails
  // the caller's own assertion.
  //
  // IMPORTANT: `ready()` runs on the test thread between update() calls and may
  // poll only state published on this (the update) thread. An insert that is
  // active is such state: it starts in sync(), which the manager runs only for
  // impls it has already promoted to OBJECT_READY on this thread, so this also
  // proves that the channel finished its slow-pool setup().
  // Do NOT poll channel::getNumOutputs() here — that reads the impl's `out`
  // vector, which setup() resizes concurrently on the pool (a TSan-confirmed
  // data race on the first #834 attempt).
  template <typename P> bool drainChannelsUntil(P ready, int ticks = 5000) {
    return TestHelpers::pacedPump(
        ticks, ready,
        [] {
          YSE::INTERNAL::Time().update();
          YSE::SOUND::Manager().update();
          YSE::CHANNEL::Manager().update();
        },
        2);
  }

} // namespace

TEST_SUITE("channel") {

  TEST_CASE("channel underwater: underWaterFX attaches the module via the ordinary insert path") {
    if (!TestHelpers::engineInit()) return;

    YSE::channel ch;
    ch.create("underwater_attach", YSE::ChannelMaster());
    // No drain needed: getDSP() is an interface-side mirror, and the insert
    // below waits in the impl until sync() runs post-READY.
    CHECK(ch.getDSP() == nullptr);

    YSE::System().underWaterFX(ch);
    // The interface mirror reflects the ordinary setDSP path immediately...
    CHECK(ch.getDSP() == &YSE::INTERNAL::UnderWaterEffect().module());

    // ...and the impl runs it once its setup() is done (#834).
    const YSE::DSP::dspObject& module = YSE::INTERNAL::UnderWaterEffect().module();
    CHECK(drainChannelsUntil([&] { return TestHelpers::insertActive(module); }));

    // Detach so the shared singleton doesn't outlive this test's channel.
    ch.setDSP(nullptr);
    CHECK(YSE::INTERNAL::insertSlot::of(module) == nullptr);
  }

  TEST_CASE("channel underwater: setUnderWaterDepth drives the module's depth control") {
    if (!TestHelpers::engineInit()) return;

    YSE::System().setUnderWaterDepth(3.5f);
    CHECK(YSE::INTERNAL::UnderWaterEffect().module().depth() == doctest::Approx(3.5f));

    // Above the surface clamps to zero (effect fully released).
    YSE::System().setUnderWaterDepth(-2.0f);
    CHECK(YSE::INTERNAL::UnderWaterEffect().module().depth() == doctest::Approx(0.0f));

    YSE::System().setUnderWaterDepth(0.0f);
  }

  TEST_CASE("channel underwater: moving the effect severs the previous channel's insert") {
    if (!TestHelpers::engineInit()) return;

    YSE::channel a;
    YSE::channel b;
    a.create("underwater_move_a", YSE::ChannelMaster());
    b.create("underwater_move_b", YSE::ChannelMaster());
    const YSE::DSP::dspObject& module = YSE::INTERNAL::UnderWaterEffect().module();
    using YSE::INTERNAL::insertSlot;
    YSE::System().underWaterFX(a);
    REQUIRE(drainChannelsUntil([&] { return TestHelpers::insertActive(module); }));
    const insertSlot* slotA = insertSlot::of(module);

    YSE::System().underWaterFX(b);
    // Out of a at once: the module is never in two channels.
    const insertSlot* slotB = insertSlot::of(module);
    CHECK(slotB != nullptr);
    CHECK(slotB != slotA);
    CHECK(drainChannelsUntil([&] { return TestHelpers::insertActive(module); }));
    CHECK_FALSE(slotA->active());

    // And back. a's interface still has it as the insert that was set last.
    YSE::System().underWaterFX(a);
    CHECK(insertSlot::of(module) == slotA);

    a.setDSP(nullptr);
    CHECK(insertSlot::of(module) == nullptr);
    b.setDSP(nullptr);
  }

} // TEST_SUITE("channel")
