// Tests for the channel insert DSP chain (issue #159, part of epic #146).
//
// Covers:
//   - The pre-fader insert chain audibly processes the summed channel signal
//     (a gain-inverting / gain-scaling test module applied to `out`).
//   - Chained modules (dspObject::link) both run, in order.
//   - A bypassed module passes the signal through unchanged.
//   - Attach/replace/detach: a plugin that is replaced, detached with nullptr
//     or destroyed before the channel is out of its insert slot (#298). When the
//     audio thread lets go of it is in Tests/sound/test_insert_detach.cpp.
//   - dspObject::unlink() (#391) detaches the forward edge: clears `next` and
//     the detached neighbour's `previous`, leaves the chain attached, enables
//     in-place chain reorder without stale-edge cycles, and the C ABI's
//     yse_dsp_object_link(head, NULL) dispatches to it instead of no-oping.
//   - Interface-level setDSP()/getDSP() round-trip on a live channel.
//
// The behavioural cases drive CHANNEL::implementationObject directly (the same
// pattern the motif/player tests use): setup() sizes `out`, we write a known
// signal into GetBuffers(), attach a module to its insert slot, then
// call processInsertDSP() — exactly what dsp() invokes pre-fader — and assert
// on the resulting buffers. Engine-dependent cases guard on engineInit().

#include <doctest/doctest.h>
#include <vector>
#include "channel/channelInterface.hpp"
#include "channel/channelImplementation.h"
#include "channel/channelManager.h"
#include "channel/channelMessage.h"
#include "dsp/dspObject.hpp"
#include "sound/soundManager.h"
#include "internal/time.h"
#include "support/insert_state.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"
#include "yse_c/yse_dsp_modules.h"

using YSE::INTERNAL::insertSlot;

namespace {
  // A minimal N-channel-aware insert module: multiplies every sample of every
  // channel by `gain`. Honours the dspObject N-channel contract (processes all
  // of buffer[0..size-1], no per-channel history so nothing to fan out).
  struct GainDsp : YSE::DSP::dspObject {
    explicit GainDsp(float g) : gain(g) {}
    void create() override {}
    void process(std::vector<YSE::DSP::buffer>& buffer) override {
      for (auto& ch : buffer) {
        float* p = ch.getPtr();
        const UInt n = ch.getLength();
        for (UInt i = 0; i < n; ++i)
          p[i] *= gain;
      }
    }
    float gain;
  };

  // Build a channel impl whose `out` is sized to the device layout. Requires a
  // live engine (setup() reads CHANNEL::Manager().getNumberOfOutputs()).
  void primeImpl(YSE::CHANNEL::implementationObject& impl) {
    impl.setStatus(YSE::OBJECT_CREATED);
    impl.setup();
  }

  // Fill every channel of `out` with a constant value.
  void fill(std::vector<YSE::DSP::buffer>& bufs, float value) {
    for (auto& b : bufs) {
      float* p = b.getPtr();
      const UInt n = b.getLength();
      for (UInt i = 0; i < n; ++i)
        p[i] = value;
    }
  }

  // True if every sample of every channel equals `value`.
  bool allEqual(std::vector<YSE::DSP::buffer>& bufs, float value) {
    for (auto& b : bufs) {
      float* p = b.getPtr();
      const UInt n = b.getLength();
      for (UInt i = 0; i < n; ++i)
        if (p[i] != doctest::Approx(value)) return false;
    }
    return true;
  }

  void attach(YSE::CHANNEL::implementationObject& impl, YSE::DSP::dspObject* dsp) {
    impl.insert.attach(dsp);
    impl.insert.sync();
  }

  // Channel setup is async: create() queues setup() onto the slow-pool, and an
  // insert starts in sync(), which the manager runs only for impls it has
  // already promoted to OBJECT_READY on the update thread. A fixed number of pump iterations is a
  // bounded window that a loaded slow pool can miss entirely (issues #834/#835), so pump the
  // managers until `ready()` — the completion signal — holds. The budget is
  // denominated in reference-timer ticks rather than milliseconds (issue
  // #753). Returns ready(), so a timed-out wait fails the caller's own
  // assertion.
  //
  // IMPORTANT: `ready()` runs on the test thread *between* update() calls and
  // may therefore poll only state that is published on this (the update)
  // thread or otherwise synchronized. TestHelpers::insertActive() qualifies:
  // the insert starts in sync(), on this thread.
  // channel::getNumOutputs() does NOT (issue #834's TSan lesson: it reads the
  // `out` vector the slow-pool setup() may still be resizing).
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

  // ─── Message id ───────────────────────────────────────────────────────────

  // ─── Pre-fader processing behaviour ────────────────────────────────────────

  TEST_CASE("channel dsp: insert module scales the summed channel signal") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();
    REQUIRE(bufs.size() > 0);

    fill(bufs, 0.5f);
    GainDsp doubler(2.0f);
    attach(impl, &doubler);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 1.0f));
  }

  TEST_CASE("channel dsp: gain-inverting insert flips the summed signal (acceptance)") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();
    REQUIRE(bufs.size() > 0);

    fill(bufs, 0.25f);
    GainDsp inverter(-1.0f);
    attach(impl, &inverter);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, -0.25f));
  }

  TEST_CASE("channel dsp: no attached chain leaves the signal untouched") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();
    REQUIRE(bufs.size() > 0);

    fill(bufs, 0.3f);
    impl.processInsertDSP(); // no insert -> no-op
    CHECK(allEqual(bufs, 0.3f));
  }

  TEST_CASE("channel dsp: linked modules both process, in order") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();
    REQUIRE(bufs.size() > 0);

    fill(bufs, 0.1f);
    GainDsp a(2.0f);
    GainDsp b(3.0f);
    a.link(b); // chain: a -> b
    attach(impl, &a);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 0.6f)); // 0.1 * 2 * 3
  }

  TEST_CASE("channel dsp: bypassed module passes the signal through unchanged") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();
    REQUIRE(bufs.size() > 0);

    fill(bufs, 0.4f);
    GainDsp doubler(2.0f);
    doubler.bypass(true);
    attach(impl, &doubler);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 0.4f));
  }

  // ─── Attach / replace / detach ─────────────────────────────────────────────

  TEST_CASE("channel dsp: a plugin that is replaced is out of the channel") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);

    GainDsp first(2.0f);
    GainDsp second(3.0f);
    attach(impl, &first);
    CHECK(insertSlot::of(first) == &impl.insert);

    attach(impl, &second);
    CHECK(insertSlot::of(first) == nullptr);
    CHECK(insertSlot::of(second) == &impl.insert);

    // Only the second module is now in the chain.
    auto& bufs = impl.GetBuffers();
    fill(bufs, 0.5f);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 1.5f)); // 0.5 * 3, not * 2 or * 6
  }

  TEST_CASE("channel dsp: detaching with nullptr severs the chain") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);

    GainDsp doubler(2.0f);
    attach(impl, &doubler);
    CHECK(insertSlot::of(doubler) == &impl.insert);

    attach(impl, nullptr); // detach
    CHECK(insertSlot::of(doubler) == nullptr);

    auto& bufs = impl.GetBuffers();
    fill(bufs, 0.5f);
    impl.processInsertDSP(); // chain empty -> no-op
    CHECK(allEqual(bufs, 0.5f));
  }

  TEST_CASE("channel dsp: a plugin that is destroyed is out of the channel (no UAF)") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();

    {
      GainDsp scoped(2.0f);
      attach(impl, &scoped);
      CHECK(insertSlot::of(scoped) == &impl.insert);
    } // ~dspObject empties the slot

    // The now-empty chain must be a safe no-op, not a use-after-free.
    fill(bufs, 0.5f);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 0.5f));
  }

  TEST_CASE("channel dsp: a plugin that moved stays with its new owner (#1344)") {
    // Channel A had the plugin before B got it. Whatever happens to A's insert
    // after that, B has to keep it, and to let go of it when it is destroyed.
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject implA(nullptr);
    YSE::CHANNEL::implementationObject implB(nullptr);
    primeImpl(implA);
    primeImpl(implB);
    auto& bufsB = implB.GetBuffers();

    GainDsp other(3.0f);
    {
      GainDsp moved(2.0f);
      attach(implA, &moved);
      attach(implB, &moved);
      CHECK(insertSlot::of(moved) == &implB.insert);

      // The replace path, then the detach path, on A.
      attach(implA, &other);
      CHECK(insertSlot::of(moved) == &implB.insert);
      CHECK(insertSlot::of(other) == &implA.insert);
      attach(implA, &moved);
      CHECK(insertSlot::of(moved) == &implA.insert);
      attach(implB, &moved);
      attach(implA, nullptr);
      CHECK(insertSlot::of(moved) == &implB.insert);
      CHECK(insertSlot::of(other) == nullptr);

      fill(bufsB, 0.5f);
      implB.processInsertDSP();
      CHECK(allEqual(bufsB, 1.0f)); // B still runs it
    } // ~dspObject empties B's slot

    fill(bufsB, 0.5f);
    implB.processInsertDSP();
    CHECK(allEqual(bufsB, 0.5f));
  }

  // ─── Forward-edge detach: dspObject::unlink (#391) ─────────────────────────

  TEST_CASE("channel dsp: unlink detaches the forward edge and is a no-op when unlinked") {
    if (!TestHelpers::engineInit()) return;
    GainDsp a(2.0f);
    GainDsp b(3.0f);
    a.link(b);
    REQUIRE(a.link() == &b);

    a.unlink();
    CHECK(a.link() == nullptr);

    a.unlink(); // nothing linked -> safe no-op
    CHECK(a.link() == nullptr);
  }

  TEST_CASE("channel dsp: unlink clears the detached neighbour's previous back-pointer") {
    if (!TestHelpers::engineInit()) return;
    GainDsp a(2.0f);
    GainDsp c(4.0f);
    {
      GainDsp b(3.0f);
      a.link(b);
      a.unlink(); // must clear b.previous, not just a.next
      a.link(c); // a -> c
    } // ~b with a stale previous would run previous->next = b.next, severing a -> c
    CHECK(a.link() == &c);
  }

  TEST_CASE("channel dsp: unlink leaves the chain in its channel") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    GainDsp a(2.0f);
    GainDsp b(3.0f);
    a.link(b);
    attach(impl, &a);

    a.unlink();
    CHECK(insertSlot::of(a) == &impl.insert);
  }

  TEST_CASE("channel dsp: unlink enables in-place reorder without a stale-edge cycle") {
    if (!TestHelpers::engineInit()) return;
    GainDsp a(2.0f);
    GainDsp b(3.0f);
    GainDsp c(4.0f);
    a.link(b);
    b.link(c); // a -> b -> c
    REQUIRE(a.link() == &b);
    REQUIRE(b.link() == &c);

    // A naive a.link(c) here would splice to a -> c -> b but leave b.next
    // aimed at c, closing the walk cycle a -> c -> b -> c -> ... (#391).
    // Clear the stale forward edges first, then rebuild the new order.
    a.unlink();
    b.unlink();
    a.link(c);
    c.link(b); // a -> c -> b
    CHECK(a.link() == &c);
    CHECK(c.link() == &b);
    CHECK(b.link() == nullptr); // the tail terminates -> no cycle
  }

  TEST_CASE("channel dsp: unlink shortens an attached insert chain") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();
    REQUIRE(bufs.size() > 0);

    GainDsp a(2.0f);
    GainDsp b(3.0f);
    a.link(b); // chain: a -> b
    attach(impl, &a);
    fill(bufs, 0.1f);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 0.6f)); // 0.1 * 2 * 3: both ran

    a.unlink(); // drop b; a stays attached to the channel
    fill(bufs, 0.1f);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 0.2f)); // 0.1 * 2: only a runs now
  }

  TEST_CASE("channel dsp: C ABI yse_dsp_object_link(head, NULL) detaches, not no-ops") {
    if (!TestHelpers::engineInit()) return;
    // The flat C ABI has no chain getter, so observe through the engine
    // object — the same reinterpret_cast the C API implementation uses.
    YseDspObject* a = yse_dsp_lowpass_create();
    YseDspObject* b = yse_dsp_highpass_create();
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    auto* aCpp = reinterpret_cast<YSE::DSP::dspObject*>(a);
    auto* bCpp = reinterpret_cast<YSE::DSP::dspObject*>(b);

    yse_dsp_object_link(a, b);
    REQUIRE(aCpp->link() == bCpp);

    yse_dsp_object_link(a, nullptr); // detach the forward edge (#391)
    CHECK(aCpp->link() == nullptr);

    // A NULL head stays a null-safe no-op, with or without a next.
    yse_dsp_object_link(nullptr, b);
    yse_dsp_object_link(nullptr, nullptr);
    CHECK(aCpp->link() == nullptr);

    yse_dsp_object_destroy(b);
    yse_dsp_object_destroy(a);
  }

  // ─── Interface-level API round-trip ────────────────────────────────────────

  TEST_CASE("channel dsp: setDSP / getDSP round-trip on a live channel") {
    if (!TestHelpers::engineInit()) return;
    YSE::channel c;
    c.create("dsp_iface_channel", YSE::ChannelMaster());
    CHECK(c.getDSP() == nullptr); // synchronous mirror — nothing attached yet

    // Static so that on the (loud, kTimerStall-guarded) timeout path of the
    // waits below a still-attached module points at live memory instead of a
    // dead stack frame — the same shape as test_channel_metering's FenceDsp.
    static GainDsp gain(2.0f);
    c.setDSP(&gain);
    CHECK(c.getDSP() == &gain); // the interface mirror updates synchronously
    // The insert starts in the impl's sync() on this (the update) thread once
    // it reaches OBJECT_READY, not after a fixed drain window (#835).
    CHECK(drainChannelsUntil([] { return TestHelpers::insertActive(gain); }));

    c.setDSP(nullptr);
    CHECK(c.getDSP() == nullptr);
    CHECK(insertSlot::of(gain) == nullptr); // at once (#1636)
  }

  // Issue #1179: the plugin of a channel that dies is free when ~channel()
  // returns, and not when the slow-pool destructor has run: that raced the user
  // destroying the plugin on another thread (TSan in channelcapi).
  TEST_CASE("channel dsp: ~channel lets go of its plugin at once (#1179)") {
    if (!TestHelpers::engineInit()) return;
    static GainDsp gain(2.0f); // static: see the round-trip case above
    {
      YSE::channel c;
      c.create("dsp_release_channel", YSE::ChannelMaster());
      c.setDSP(&gain);
      REQUIRE(drainChannelsUntil([] { return TestHelpers::insertActive(gain); }));
    }
    CHECK(insertSlot::of(gain) == nullptr);
  }

} // TEST_SUITE("channel")
