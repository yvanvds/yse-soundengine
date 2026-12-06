// Tests for the channel insert DSP chain (issue #159, part of epic #146).
//
// Covers:
//   - CHANNEL::ATTACH_DSP message id is distinct from the other channel IDs.
//   - The pre-fader insert chain audibly processes the summed channel signal
//     (a gain-inverting / gain-scaling test module applied to `out`).
//   - Chained modules (dspObject::link) both run, in order.
//   - A bypassed module passes the signal through unchanged.
//   - Attach/replace/detach follow the sound-path `calledfrom` swap discipline
//     (#298): replacing clears the old plugin's back-reference, detaching with
//     nullptr severs it, and a plugin destroyed before the channel nulls the
//     impl's insert_dsp instead of leaving it dangling.
//   - dspObject::unlink() (#391) detaches the forward edge: clears `next` and
//     the detached neighbour's `previous`, leaves `calledfrom` alone, enables
//     in-place chain reorder without stale-edge cycles, and the C ABI's
//     yse_dsp_object_link(head, NULL) dispatches to it instead of no-oping.
//   - Interface-level setDSP()/getDSP() round-trip on a live channel.
//
// The behavioural cases drive CHANNEL::implementationObject directly (the same
// pattern the motif/player tests use): setup() sizes `out`, we write a known
// signal into GetBuffers(), attach a module via parseMessage(ATTACH_DSP), then
// call processInsertDSP() — exactly what dsp() invokes pre-fader — and assert
// on the resulting buffers. Engine-dependent cases guard on engineInit().

#include <doctest/doctest.h>
#include <vector>
#include "channel/channelInterface.hpp"
#include "channel/channelImplementation.h"
#include "channel/channelManager.h"
#include "channel/channelMessage.h"
#include "dsp/dspObject.hpp"
#include "patcher/pool_blocker.hpp"
#include "sound/soundManager.h"
#include "internal/time.h"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"
#include "yse_c/yse_dsp_modules.h"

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
    YSE::CHANNEL::messageObject m;
    m.ID = YSE::CHANNEL::ATTACH_DSP;
    m.ptrValue = dsp;
    impl.parseMessage(m);
  }

  // Channel setup and message application are async: create() queues setup()
  // onto the slow-pool, and ATTACH_DSP messages are applied in sync(), which
  // the manager runs only for impls it has already promoted to OBJECT_READY on
  // the update thread. A fixed number of pump iterations is a bounded window
  // that a loaded slow pool can miss entirely (issues #834/#835), so pump the
  // managers until `ready()` — the completion signal — holds. The budget is
  // denominated in reference-timer ticks rather than milliseconds (issue
  // #753). Returns ready(), so a timed-out wait fails the caller's own
  // assertion.
  //
  // IMPORTANT: `ready()` runs on the test thread *between* update() calls and
  // may therefore poll only state that is published on this (the update)
  // thread or otherwise synchronized. dspObject::calledfrom qualifies — the
  // impl writes it while applying ATTACH_DSP in sync(), on this thread.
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

  TEST_CASE("channel dsp: ATTACH_DSP id is distinct from the other channel IDs") {
    YSE::CHANNEL::messageObject m;
    m.ID = YSE::CHANNEL::ATTACH_DSP;
    CHECK(m.ID == YSE::CHANNEL::ATTACH_DSP);
    CHECK(m.ID != YSE::CHANNEL::VOLUME);
    CHECK(m.ID != YSE::CHANNEL::MOVE);
    CHECK(m.ID != YSE::CHANNEL::VIRTUAL);
    CHECK(m.ID != YSE::CHANNEL::ATTACH_REVERB);
  }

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
    impl.processInsertDSP(); // insert_dsp == nullptr -> no-op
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

  // ─── Attach / replace / detach discipline (calledfrom) ─────────────────────

  TEST_CASE("channel dsp: replacing a plugin clears the old plugin's calledfrom") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);

    GainDsp first(2.0f);
    GainDsp second(3.0f);
    attach(impl, &first);
    CHECK(first.calledfrom != nullptr);

    attach(impl, &second);
    CHECK(first.calledfrom == nullptr); // old back-reference severed
    CHECK(second.calledfrom != nullptr); // new one points into the impl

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
    CHECK(doubler.calledfrom != nullptr);

    attach(impl, nullptr); // detach
    CHECK(doubler.calledfrom == nullptr);

    auto& bufs = impl.GetBuffers();
    fill(bufs, 0.5f);
    impl.processInsertDSP(); // chain empty -> no-op
    CHECK(allEqual(bufs, 0.5f));
  }

  TEST_CASE("channel dsp: plugin destroyed before the channel nulls insert_dsp (no UAF)") {
    if (!TestHelpers::engineInit()) return;
    YSE::CHANNEL::implementationObject impl(nullptr);
    primeImpl(impl);
    auto& bufs = impl.GetBuffers();

    {
      GainDsp scoped(2.0f);
      attach(impl, &scoped);
      CHECK(scoped.calledfrom != nullptr);
    } // ~GainDsp writes *calledfrom = nullptr -> impl.insert_dsp becomes nullptr

    // The now-empty chain must be a safe no-op, not a use-after-free.
    fill(bufs, 0.5f);
    impl.processInsertDSP();
    CHECK(allEqual(bufs, 0.5f));
  }

  TEST_CASE("channel dsp: replacing a moved plugin keeps the new owner's calledfrom (#1344)") {
    // Regression for #1344: addDSP() cleared the old plugin's back-reference
    // without an ownership test. A plugin attached to channel A and then to
    // channel B has `calledfrom` pointing at B's slot, while A's insert_dsp
    // still holds it. Replacing or detaching it on A then nulled B's
    // back-reference, so destroying the plugin left B's insert_dsp dangling.
    //
    // Verified fail-without-fix: the CHECKs on `slotB` failed (calledfrom was
    // null).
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
      YSE::DSP::dspObject** slotA = moved.calledfrom;
      REQUIRE(slotA != nullptr);
      attach(implB, &moved); // the same plugin, now on B as well: B owns calledfrom
      YSE::DSP::dspObject** slotB = moved.calledfrom;
      REQUIRE(slotB != nullptr);
      REQUIRE(slotB != slotA);

      // The replace path, then the detach path, on A.
      attach(implA, &other);
      CHECK(moved.calledfrom == slotB);
      CHECK(other.calledfrom == slotA);
      attach(implA, &moved);
      attach(implB, &moved);
      REQUIRE(moved.calledfrom == slotB);
      attach(implA, nullptr);
      CHECK(moved.calledfrom == slotB);
      CHECK(other.calledfrom == nullptr);

      fill(bufsB, 0.5f);
      implB.processInsertDSP();
      CHECK(allEqual(bufsB, 1.0f)); // B still runs it
      if (moved.calledfrom != slotB) {
        // The bug: the plugin's destructor would no longer null B's slot. Detach
        // it by hand so the failing run does not render or tear down through a
        // dead plugin.
        attach(implB, nullptr);
      }
    } // ~GainDsp writes *calledfrom = nullptr -> implB's insert_dsp becomes nullptr

    // B's chain is empty now, not a dangling plugin.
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

  TEST_CASE("channel dsp: unlink leaves calledfrom untouched") {
    if (!TestHelpers::engineInit()) return;
    GainDsp a(2.0f);
    GainDsp b(3.0f);
    YSE::DSP::dspObject* slot = &a; // stand-in for an owner's insert_dsp slot
    a.calledfrom = &slot;
    a.link(b);

    a.unlink();
    CHECK(a.calledfrom == &slot); // attachment back-reference is not unlink's job
    CHECK(slot == &a);

    a.calledfrom = nullptr; // detach before ~a so the stack slot isn't written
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
    // The attach is applied by the impl's sync() on this (the update) thread
    // once it reaches OBJECT_READY; `calledfrom` appearing is the completion
    // signal, not a fixed drain window (#835).
    CHECK(drainChannelsUntil([] { return gain.calledfrom != nullptr; }));

    c.setDSP(nullptr); // detach so the module doesn't outlive the impl
    CHECK(c.getDSP() == nullptr);
    // The wait the fixed window used to approximate is a lifetime guard:
    // `calledfrom` clearing is the impl's signal that it has applied the
    // detach and holds no pointer into the module any more (#835).
    CHECK(drainChannelsUntil([] { return gain.calledfrom == nullptr; }));
  }

  // Issue #1179: a detach queued right before the channel dies is dropped by
  // sync() (head gone → OBJECT_RELEASE, inbox not drained), so the dying impl
  // still holds the plugin. Its back-reference must be severed on the update
  // thread at the release transition, not left to the slow-pool destructor —
  // that clear raced the user destroying the plugin on another thread (TSan in
  // channelcapi). The pool is parked, so only the update ticks can clear it.
  TEST_CASE("channel dsp: released channel severs calledfrom on the update thread (#1179)") {
    if (!TestHelpers::engineInit()) return;
    static GainDsp gain(2.0f); // static: see the round-trip case above
    {
      YSE::channel c;
      c.create("dsp_release_channel", YSE::ChannelMaster());
      c.setDSP(&gain);
      REQUIRE(drainChannelsUntil([] { return gain.calledfrom != nullptr; }));
      c.setDSP(nullptr); // queued — the impl never applies it
    } // ~channel: head nulled with the detach still in the inbox

    // The delete job is only queued by an update tick, so parking now
    // guarantees it cannot be what clears the back-reference.
    TestHelpers::PoolBlocker blocker;
    REQUIRE(blocker.Park());
    CHECK(drainChannelsUntil([] { return gain.calledfrom == nullptr; }, 50));
    blocker.Unpark();
  }

} // TEST_SUITE("channel")
