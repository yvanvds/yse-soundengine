// Regression test for issue #132: a second engine lifecycle in the same
// process must not trip assert(pimpl == nullptr) on re-init.
//
// System::init() re-creates two sets of *persistent* interface objects every
// cycle, each guarded by assert(pimpl == nullptr):
//   - the reverb manager's global / calculated reverbs (reverb::create), and
//   - the channel manager's master + named channels (channel::create /
//     createGlobal).
// Before the fix, close() tore down the thread pools and the bus but never
// cleared those handles, so the second init() re-entered create() with a stale
// pimpl and aborted (release builds would double-register / leak instead).
// close() now calls REVERB::Manager().destroy() and CHANNEL::Manager().destroy(),
// which drop the handles so the next init() re-creates them cleanly.
//
// SCOPE: the first case here verifies the *assert* is gone — the documented
// init/close/init repro no longer aborts and the persistent objects re-validate.
// The functional gap it used to defer (a re-init'd engine could not load sounds
// or run jobs because global::close() shut the thread pools down for good) is
// closed by #140 and covered by the second case below, which drives a real
// sound to OBJECT_READY after an init/close/init cycle.
//
// ISOLATION: this lives in its own "lifecycle" TEST_SUITE, run as a dedicated
// ctest process and excluded from the combined `yse_unit_tests` run. Calling
// System::close() permanently stops the global thread pools, so a lifecycle
// test sharing a process with the other suites would break every later test
// that relies on a live engine (the harness keeps one engine up for the whole
// process — see Tests/support/null_device.hpp). A separate process sidesteps
// that entirely.
//
// initOffline() needs no audio hardware, so this runs in CI. If it ever returns
// false (no offline device on some host), the case bails out and doctest counts
// it as a pass.

#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <sndfile.hh>
#include <string>
#include <thread>
#include <vector>

#include "support/pool_blocker.hpp"
#include "support/reverb_block.hpp"
#include "support/sample_fixtures.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "channel/channelManager.h"
#include "implementations/listenerImplementation.h"
#include "internal/global.h"
#include "internal/namedBus.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcher.hpp"
#include "reverb/reverbInterface.hpp"
#include "reverb/reverbManager.h"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "synth/patcherVoice.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synth.hpp"
#include "synth/synthManager.h"
#include "internal/AudioTest.h"
#include "internal/time.h"
#include "internal/underWaterEffect.h"
#include "dsp/ADSRenvelope.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "headers/constants.hpp"
#include "yse_c/yse_channel.h"
#include "yse_c/yse_clip.h"
#include "yse_c/yse_common.h"
#include "yse_c/yse_dsp.h"
#include "yse_c/yse_patcher.h"
#include "yse_c/yse_sound.h"
#include "yse_c/yse_synth.h"
#include "yse_c/yse_system.h"

// Absolute path to the WAV fixture injected by CMake; falls back to a relative
// path that works when the test binary runs from build-X/bin/ (mirrors the
// definition in Tests/sound/test_sound_state.cpp).
#ifndef YSE_TEST_FIXTURES_DIR
#define YSE_TEST_FIXTURES_DIR "../../Tests/support/fixtures"
#endif
static const char* const WAV_FIXTURE = YSE_TEST_FIXTURES_DIR "/test_mono_44100.wav";

TEST_SUITE("lifecycle") {

  TEST_CASE("lifecycle: repeated init/close re-creates global reverb + channels (issue #132)") {
    // Normalize to a closed engine regardless of starting state (close() is a
    // no-op when the engine is inactive).
    YSE::System().close();

    // First lifecycle: brings the global reverb and master channel up.
    if (!YSE::System().initOffline()) return; // no offline device on this host
    CHECK(YSE::REVERB::Manager().getGlobalReverb().isValid());
    CHECK(YSE::ChannelMaster().isValid());

    YSE::System().close();
    // After close() the persistent handles are cleared, so a re-init can run
    // create()/createGlobal() again without tripping their asserts.
    CHECK_FALSE(YSE::REVERB::Manager().getGlobalReverb().isValid());
    CHECK_FALSE(YSE::ChannelMaster().isValid());

    // Second lifecycle in the same process — this is where init aborted before
    // the fix (reverb::create first, then channel::createGlobal once reverb was
    // patched).
    REQUIRE(YSE::System().initOffline());
    CHECK(YSE::REVERB::Manager().getGlobalReverb().isValid());
    CHECK(YSE::ChannelMaster().isValid());

    // A third cycle for good measure, then leave the engine closed.
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());
    CHECK(YSE::REVERB::Manager().getGlobalReverb().isValid());
    CHECK(YSE::ChannelMaster().isValid());
    YSE::System().close();
  }

  // Regression test for issue #140: after a full init/close cycle, global::init()
  // must revive the slow/fast thread pools so a re-initialized engine is actually
  // *functional* — not just non-aborting. The clearest observable proof is a WAV
  // file reaching OBJECT_READY, which requires the slow pool's file-load worker to
  // be alive again. Before the fix, close() joined the pools for good and init()
  // had no restart path, so the second session's sound stayed at LOADING forever
  // and this CHECK failed.
  //
  // Runs in the isolated "lifecycle" process for the same reason as the case
  // above: it drives System::close(), which the shared unit-test process cannot
  // tolerate mid-run.
  TEST_CASE("lifecycle: re-init'd engine loads a sound to OBJECT_READY (issue #140)") {
    YSE::System().close(); // normalize to a closed engine

    // Burn one full lifecycle, then re-init — this is the cycle that left the
    // pools dead before the fix.
    if (!YSE::System().initOffline()) return; // no offline device on this host
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());

    {
      YSE::sound s;
      s.create(WAV_FIXTURE);
      if (s.isValid()) { // skip only if the fixture is missing on this host
        // Pump the manager directly (test thread drives update; audio is
        // paused). Budget 2000 ticks of the suite's reference timer rather than
        // 2 s of wall clock (issue #753): the 244-byte WAV loads through the
        // single revived slow-pool worker within a few update ticks, and a box
        // that produces those ticks more slowly gets proportionally longer.
        TestHelpers::pacedPump(
            2000, [&s] { return s.isReady(); },
            [] {
              YSE::INTERNAL::Time().update();
              YSE::SOUND::Manager().update();
            },
            5);
        CHECK(s.isReady());
      }
    } // ~sound fires here, while the engine is still up

    YSE::System().close();
  }

  // Regression test for issue #298: a SOUND::implementationObject that is still
  // alive at engine teardown (never drained to OBJECT_DELETE before close())
  // must not use-after-free its parent channel impl.
  //
  // The ordering that triggers the bug: a file-backed sound is driven to
  // OBJECT_READY — at which point doThisWhenReady() has run, so the impl is
  // linked into its parent channel's `sounds` list and connectedToParent is
  // set. The sound interface is then destroyed while the engine is still up,
  // but close() is called BEFORE the manager pumps the impl through
  // OBJECT_RELEASE→OBJECT_DELETE, so it lingers in SOUND::Manager's
  // `implementations` list still pointing at its parent channel impl. Pre-fix,
  // close() freed the channel impls (CHANNEL::Manager().destroy()) while that
  // sound impl was still referencing one, leaving `parent` dangling — then
  // dereferenced either at the next init() (the audio thread reprocesses the
  // lingering impl and calls parent->disconnect on freed storage) or during
  // static destruction of the manager singletons at process exit. A flaky
  // SIGSEGV in normal builds (heap-layout dependent), a deterministic
  // heap-use-after-free under AddressSanitizer. The fix drains the sound
  // manager in close() (SOUND::Manager().destroy()) BEFORE the channels are
  // freed, plus gates the impl destructor's parent disconnect on
  // Global().isActive() as defence in depth.
  //
  // This case sets up exactly that lingering-impl-past-close state and then
  // re-inits and closes again. Post-fix nothing dangles: the drain tears the
  // impl down while its parent is still alive, so the re-init is clean and
  // there is nothing left for static teardown to touch. The CHECKs below assert
  // the cycle completes; the real regression gate is the AddressSanitizer CI
  // leg, which runs this suite (build.yml: Sanitizers/asan) and would report
  // the freed-parent read deterministically if the drain regressed.
  TEST_CASE("lifecycle: a sound impl lingering past close() is torn down cleanly (issue #298)") {
    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host

    {
      YSE::sound s;
      s.create(WAV_FIXTURE);
      if (s.isValid()) { // skip only if the fixture is missing on this host
        // Drive the sound all the way to OBJECT_READY so doThisWhenReady() has
        // run: this is what links it into the parent channel and sets
        // connectedToParent — the precondition for the dangling-parent bug.
        // Audio is paused, so the test thread pumps the manager itself. The
        // budget is 2000 reference ticks rather than 2 s of wall clock, so a
        // loaded box cannot fail the CHECK on the scheduler's behalf (#753).
        TestHelpers::pacedPump(
            2000, [&s] { return s.isReady(); },
            [] {
              YSE::INTERNAL::Time().update();
              YSE::SOUND::Manager().update();
            },
            5);
        CHECK(s.isReady());
      }
      // ~sound fires here (engine still up), nulling the impl's head. Crucially
      // we do NOT pump SOUND::Manager().update() afterwards, so the impl never
      // reaches OBJECT_DELETE and lingers into close() below with its parent
      // link still live.
    }

    // close() must drain the still-connected sound impl (SOUND::Manager().
    // destroy()) before freeing its parent channel — the fix for #298.
    YSE::System().close();

    // A second lifecycle: with the drain in place nothing from session 1
    // survives, so re-init/close is clean. Pre-fix the lingering impl's stale
    // parent pointer was reprocessed here (or blew up at static exit).
    REQUIRE(YSE::System().initOffline());
    YSE::System().close();

    CHECK(true); // completing the cycle without a crash is the observable win
  }

  // Regression test for issue #815: a sound whose create() was *refused* must
  // still detach itself from the implementation that create() registered.
  //
  // sound::create() allocates the impl through SOUND::Manager().addImplementation
  // (which stores a `head` back-pointer to the interface) BEFORE it knows whether
  // the source is acceptable. On refusal it marks the impl OBJECT_RELEASE and
  // nulls its own `pimpl`, so the sound reports isValid() == false. Pre-fix that
  // left the impl in the manager's `implementations` list with `head` still
  // pointing at the interface — and because `pimpl` was already null, ~sound()
  // had nothing to detach. Deleting the (heap-allocated) sound therefore left a
  // dangling back-pointer that ~implementationObject dereferenced at
  // system::close(), writing `h->pimpl = nullptr` into freed memory: a
  // heap-use-after-free that AddressSanitizer reports deterministically and that
  // normal builds silently get away with.
  //
  // The one-patcher-per-sound refusal (#287) is the reachable trigger: unlike the
  // file/buffer overloads — whose impl-side create() nulls `head` itself on the
  // failure branch — the patcher overload rejects before it touches any state.
  // The sound under test is heap-allocated on purpose, so the freed storage is a
  // heap block ASan can poison and attribute.
  //
  // Like the #298 case above, the CHECKs only assert the cycle completes; the
  // real gate is the AddressSanitizer run of this suite (build.yml runs
  // yse_tests_lifecycle under ASan).
  TEST_CASE("lifecycle: a refused sound::create() detaches from its impl (issue #815)") {
    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host

    {
      YSE::patcher patch;
      patch.create(2);

      YSE::sound first;
      first.create(patch);
      CHECK(first.isValid());

      // Second create is refused: the patcher already has an owner (#287).
      YSE::sound* second = new YSE::sound();
      second->create(patch);
      CHECK_FALSE(second->isValid());

      // Pre-fix this freed the interface while the refused impl still pointed
      // at it.
      delete second;

      // ... and this is where that pointer was written through:
      // SOUND::Manager().destroy() clears `implementations`, running
      // ~implementationObject for the refused impl.
      YSE::System().close();
    }

    CHECK(true); // reaching here clean is the observable win
  }

  // A sound whose source was refused while it loaded keeps its implementation
  // until the host lets go of it (issue #1565). A host that has not called the
  // sound since still holds it at close(), which frees it and must leave the
  // sound without one: under ASan, a pointer left behind is a use-after-free in
  // the calls below or in ~sound().
  TEST_CASE("lifecycle: close() takes a refused sound's implementation away (issue #1565)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host

    YSE::DSP::buffer empty(0);
    YSE::sound held;
    held.create(empty);
    const auto tick = [] {
      YSE::System().update();
      YSE::System().renderOffline(1);
    };
    tick();
    CHECK(TestHelpers::pacedPump(3000, [] { return YSE::SOUND::Manager().empty(); }, tick, 1));
    CHECK(YSE::SOUND::Manager().implementationCount() == 1);

    YSE::System().close();
    CHECK(YSE::SOUND::Manager().implementationCount() == 0);
    CHECK_FALSE(held.isValid());
    held.play();

    // The sound can be created again in the next session.
    REQUIRE(YSE::System().initOffline());
    YSE::DSP::buffer audio(512);
    held.create(audio);
    CHECK(TestHelpers::pacedPump(3000, [&held] { return held.isReady(); }, tick, 1));
    YSE::System().close();
  }

  // Requested-rate lifecycle (issue #646), doubling as the #637 session-
  // contract scenario: the sample rate is an application setting, fixed per
  // session — changing it means close() + init(). Offline sessions have no
  // device to negotiate with, so the requested rate is authoritative and the
  // assertions below are deterministic on headless CI.
  //
  // The derived-state observable: a 0.1 s ADSR attack ramp generated *inside*
  // a session bakes SAMPLERATE into its breakpoint positions, so the number of
  // 128-sample blocks needed to exhaust it is ceil(0.1 * rate / 128) — 38 at
  // 48000, 35 at 44100 (same arithmetic as Tests/dsp/test_envelope.cpp).
  static int adsrAttackBlocks() {
    YSE::DSP::ADSRenvelope adsr;
    adsr.addPoint({0.0f, 0.0f, 1.0f});
    adsr.addPoint({0.1f, 1.0f, 1.0f});
    adsr.generate();
    int blocks = 1;
    adsr(YSE::DSP::ADSRenvelope::ATTACK);
    while (!adsr.isAtEnd() && blocks < 1000) {
      adsr(YSE::DSP::ADSRenvelope::RESUME);
      ++blocks;
    }
    return blocks;
  }

  TEST_CASE("lifecycle: requested sample rate applies per session across init/close (issue #646)") {
    YSE::System().close(); // normalize to a closed engine
    const UInt startRate = YSE::SAMPLERATE;
    const unsigned int startRequest = YSE::System().requestSampleRate();

    // Session 1: request 48000 before init.
    YSE::System().requestSampleRate(48000);
    CHECK(YSE::System().requestSampleRate() == 48000u);
    if (!YSE::System().initOffline()) { // no offline device on this host
      YSE::System().requestSampleRate(startRequest);
      return;
    }
    CHECK(YSE::SAMPLERATE == 48000u);
    CHECK(YSE::System().getSampleRate() == doctest::Approx(48000.0));
    CHECK(adsrAttackBlocks() == 38);

    // The rate is a per-session setting: close() releases the lock so the
    // next init() can renegotiate.
    YSE::System().close();
    CHECK(YSE::System().getSampleRate() == 0.0);

    // Session 2: reopen at a different requested rate.
    YSE::System().requestSampleRate(44100);
    REQUIRE(YSE::System().initOffline());
    CHECK(YSE::SAMPLERATE == 44100u);
    CHECK(YSE::System().getSampleRate() == doctest::Approx(44100.0));
    CHECK(adsrAttackBlocks() == 35);
    YSE::System().close();

    // The same parameter through the C ABI (issue #646 "the C API exposes the
    // same").
    YseSystem* sys = yse_system_get();
    yse_system_request_sample_rate(sys, 48000);
    CHECK(yse_system_get_requested_sample_rate(sys) == 48000u);
    REQUIRE(yse_system_init_offline(sys) == YSE_OK);
    CHECK(yse_system_get_sample_rate(sys) == doctest::Approx(48000.0));
    yse_system_close(sys);

    // NULL handles follow the header's null-safe no-op convention.
    yse_system_request_sample_rate(nullptr, 48000);
    CHECK(yse_system_get_requested_sample_rate(nullptr) == 0u);

    // Leave the process as we found it for later cases in this isolated
    // binary: clear the request (it deliberately survives close()) and put
    // the pre-test rate back (permitted — the session lock is released).
    YSE::System().requestSampleRate(startRequest);
    YSE::SAMPLERATE = startRate;
  }

  // Issue #1033: a cleared request used to leave SAMPLERATE at whatever the
  // previous session ran at, because initShared() only wrote it when a
  // request was set. An offline session with no request then depended on the
  // process's history (96000 here) instead of running at the documented
  // 48000 default.
  TEST_CASE("lifecycle: an offline session with no requested rate runs at 48000, whatever the "
            "previous session ran at (issue #1033)") {
    YSE::System().close(); // normalize to a closed engine
    const UInt startRate = YSE::SAMPLERATE;
    const unsigned int startRequest = YSE::System().requestSampleRate();

    YseSystem* sys = yse_system_get();
    yse_system_request_sample_rate(sys, 96000);
    if (yse_system_init_offline(sys) != YSE_OK) { // no offline device on this host
      YSE::System().requestSampleRate(startRequest);
      return;
    }
    CHECK(yse_system_get_sample_rate(sys) == doctest::Approx(96000.0));
    yse_system_close(sys);

    // Cleared request: the next offline session falls back to 48000.
    yse_system_request_sample_rate(sys, 0);
    REQUIRE(yse_system_init_offline(sys) == YSE_OK);
    CHECK(YSE::SAMPLERATE == 48000u);
    CHECK(yse_system_get_sample_rate(sys) == doctest::Approx(48000.0));
    yse_system_close(sys);

    // Same through the C++ API, after a 44100 session.
    YSE::System().requestSampleRate(44100);
    REQUIRE(YSE::System().initOffline());
    CHECK(YSE::System().getSampleRate() == doctest::Approx(44100.0));
    YSE::System().close();
    YSE::System().requestSampleRate(0);
    REQUIRE(YSE::System().initOffline());
    CHECK(YSE::System().getSampleRate() == doctest::Approx(48000.0));
    YSE::System().close();

    YSE::System().requestSampleRate(startRequest);
    YSE::SAMPLERATE = startRate;
  }

  // The #637 acceptance scenario proper: host-owned DSP state created in one
  // session must re-derive its SAMPLERATE-dependent internals after a real
  // close() -> init() cycle at a different rate. The observable is the same
  // rendered-envelope arithmetic as adsrAttackBlocks() above, but with ONE
  // envelope kept alive across the sessions — before the fix its table kept
  // the first session's sample counts forever.
  TEST_CASE("lifecycle: host-owned envelope re-derives after a rate change (issue #637)") {
    YSE::System().close(); // normalize to a closed engine
    const UInt startRate = YSE::SAMPLERATE;
    const unsigned int startRequest = YSE::System().requestSampleRate();

    YSE::System().requestSampleRate(48000);
    if (!YSE::System().initOffline()) { // no offline device on this host
      YSE::System().requestSampleRate(startRequest);
      return;
    }

    // Session 1 (48 kHz): generate and play out a 0.1 s attack ramp.
    YSE::DSP::ADSRenvelope adsr;
    adsr.addPoint({0.0f, 0.0f, 1.0f});
    adsr.addPoint({0.1f, 1.0f, 1.0f});
    adsr.generate();

    auto attackBlocks = [&adsr]() {
      int blocks = 1;
      adsr(YSE::DSP::ADSRenvelope::ATTACK);
      while (!adsr.isAtEnd() && blocks < 1000) {
        adsr(YSE::DSP::ADSRenvelope::RESUME);
        ++blocks;
      }
      return blocks;
    };
    CHECK(attackBlocks() == 38); // ceil(0.1 * 48000 / 128)

    // Reopen at 44.1 kHz. The envelope object survives the cycle; its next
    // note must last 0.1 s of the NEW session's clock.
    YSE::System().close();
    YSE::System().requestSampleRate(44100);
    REQUIRE(YSE::System().initOffline());
    CHECK(attackBlocks() == 35); // ceil(0.1 * 44100 / 128), not the stale 38
    YSE::System().close();

    YSE::System().requestSampleRate(startRequest);
    YSE::SAMPLERATE = startRate;
  }

  // Regression test for issue #715: the stock underwater effect must survive a
  // close() -> init() cycle.
  //
  // INTERNAL::UnderWaterEffect() is a process-global driver that owns a
  // persistent YSE::reverb for the REVERB_UNDERWATER zone. That interface is
  // long-lived, but its *implementation* is session state:
  // REVERB::Manager().destroy() clears every implementation at close(), and
  // each implementation's destructor nulls its interface's pimpl. The manager
  // re-creates its own two persistent reverbs (globalReverb, calculatedValues)
  // in create(); nothing re-created this third one, because it was only ever
  // built in the driver's constructor — which runs once per process.
  //
  // So every session after the first messaged a null implementation the moment
  // a host touched the effect: System().setUnderWaterDepth() ->
  // reverb::setActive() -> REVERB::implementationObject::sendMessage(this=0).
  // That is the access violation the unfiltered yse_tests run died on (the
  // fault landed in Tests/system/test_c_api_lowcov.cpp's
  // yse_system_set_underwater_depth call, reached with the engine closed).
  //
  // Pre-fix this case faults on the marked line. Post-fix the driver rebuilds
  // the zone for the new session, and no-ops while no session is up.
  TEST_CASE("lifecycle: underwater FX is rebuilt across a close/init cycle (issue #715)") {
    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host

    // Session 1: first touch constructs the driver and its zone.
    YSE::System().setUnderWaterDepth(0.5f);
    REQUIRE(YSE::INTERNAL::UnderWaterEffect().zone() != nullptr);
    CHECK(YSE::INTERNAL::UnderWaterEffect().zone()->isValid());
    CHECK(YSE::INTERNAL::UnderWaterEffect().module().depth() == doctest::Approx(0.5f));
    YSE::System().setUnderWaterDepth(0.0f);

    YSE::System().close();
    // close() freed the zone's implementation and nulled the handle.
    CHECK_FALSE(YSE::INTERNAL::UnderWaterEffect().zone()->isValid());

    // Engine down: the driver must no-op on the zone rather than message a
    // freed implementation. The module parameter still takes the value — it is
    // a plain atomic and carries no session state.
    YSE::System().setUnderWaterDepth(0.25f);
    CHECK(YSE::INTERNAL::UnderWaterEffect().module().depth() == doctest::Approx(0.25f));
    CHECK_FALSE(YSE::INTERNAL::UnderWaterEffect().zone()->isValid());

    // Session 2: the zone has to come back, exactly like the reverb manager's
    // own persistent pair.
    REQUIRE(YSE::System().initOffline());
    YSE::System().setUnderWaterDepth(0.5f); // <- faulted here before the fix
    CHECK(YSE::INTERNAL::UnderWaterEffect().zone()->isValid());
    CHECK(YSE::INTERNAL::UnderWaterEffect().zone()->getActive());
    // The rebuilt zone carries the underwater preset, not a fresh
    // implementation's defaults — the reason it is rebuilt rather than
    // re-created behind the old interface.
    CHECK(YSE::INTERNAL::UnderWaterEffect().zone()->getSize() == doctest::Approx(10.0f));

    YSE::System().setUnderWaterDepth(0.0f);
    CHECK_FALSE(YSE::INTERNAL::UnderWaterEffect().zone()->getActive());
    // The attach path is callable in the new session too. Detach again so the
    // process-global module does not go into close() still occupying the
    // master's insert slot.
    YSE::System().underWaterFX(YSE::ChannelMaster());
    CHECK(YSE::ChannelMaster().getDSP() == &YSE::INTERNAL::UnderWaterEffect().module());
    YSE::ChannelMaster().setDSP(nullptr);

    YSE::System().close();
  }

  // Regression test for issue #1650: the manager's calculated reverb is in its list of
  // reverbs too, at the origin. Its new implementation is active in the first update of
  // a session, so it counted as a zone for a listener at the origin.
  TEST_CASE("lifecycle: the first reverb update has only the zone (issue #1650)") {
    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host

    {
      YSE::reverb zone;
      zone.create();
      zone.setSize(10.f).setDryWetBalance(0.f, 1.f).setReflection(0, 200, 0.4f);

      YSE::REVERB::Manager().update();
      YSE::reverb& effective = YSE::REVERB::Manager().effectiveReverb();
      CHECK(effective.getWet() == doctest::Approx(1.f));
      CHECK(effective.getDry() == doctest::Approx(0.f));
      CHECK(effective.getReflectionTime(0) == 200);
    }

    YSE::System().close();
  }

  // The global reverb keeps its channels from one session to the next. It gave them the
  // delay lines for another sample rate in the first block that it played.
  TEST_CASE("lifecycle: the global reverb allocates nothing on the audio thread for a new "
            "sample rate (issue #1648)") {
    YSE::System().close(); // normalize to a closed engine
    const UInt startRate = YSE::SAMPLERATE;
    const unsigned int startRequest = YSE::System().requestSampleRate();
    const int startThreads = YSE::System().renderThreads();

    // The last one is higher than in any other case of this process: a delay line that
    // has been that long does not allocate.
    for (const unsigned int rate : {48000u, 44100u, 192000u}) {
      CAPTURE(rate);
      YSE::System().requestSampleRate(rate);
      YSE::System().renderThreads(0);
      if (!YSE::System().initOffline()) break; // no offline device on this host
      REQUIRE(YSE::SAMPLERATE == rate);
      CHECK(TestHelpers::allocationsOfFirstReverbBlock() == 0);
      YSE::System().close();
    }

    YSE::System().renderThreads(startThreads);
    YSE::System().requestSampleRate(startRequest);
    YSE::SAMPLERATE = startRate;
  }

  // Regression test for issue #717: the built-in diagnostic tone must survive a
  // close() -> init() cycle. Same defect family as the underwater zone above,
  // in the sibling process-global singleton.
  //
  // INTERNAL::Test() is a function-local static owning a YSE::sound built once
  // per process, in its constructor. SOUND::Manager().destroy() clears every
  // sound implementation at System::close() and each implementation's
  // destructor nulls its interface's pimpl, so from the second session on the
  // driver was messaging a dead interface. Unlike the reverb case this does not
  // fault — every sound method is documented to no-op while isValid() is false
  // — so the symptom is silence: System().AudioTest(true), and the C API's
  // yse_system_audio_test() with it, did nothing at all. For the engine's
  // built-in *output diagnostic* that is the worst possible failure mode, and
  // it is what the "audio test" case in the devicelayer suite was failing on in
  // a shared process: capilowcov drives yse_system_audio_test() from
  // Tests/system/test_c_api_lowcov.cpp, which sorts before
  // test_device_layer.cpp, so the singleton was built in that earlier session
  // and the close() in between emptied it.
  //
  // Reproduced with two *offline* suites and no PortAudio anywhere:
  //   yse_tests --test-suite=capilowcov,capilowcovlife,devicelayer
  //
  // Pre-fix the second session's CHECK(isPlaying()) fails. Post-fix the driver
  // re-creates the sound for the new session, and no-ops while none is up.
  TEST_CASE("lifecycle: the built-in audio test tone is rebuilt across a close/init cycle "
            "(issue #717)") {
    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host

    // isPlaying() reads the implementation's head status, which the audio tick
    // writes — so the SI_PLAY message has to be delivered before it is read.
    // update() flags the control-plane work, renderOffline() runs the audio
    // callback body, and the window between blocks lets the single-threaded
    // slow pool execute the queued setup() job create() posted. The block count
    // is what the pump is for, so it stays fixed; the window it leaves the pool
    // is paced off the reference timer instead of the clock (issue #753).
    auto pump = []() {
      for (int i = 0; i < 20; ++i) {
        YSE::System().update();
        YSE::System().renderOffline(2);
        TestHelpers::paceWindow(2);
      }
    };

    // Session 1: first touch constructs the driver and its sound.
    // isValid() is the handle, isReady() is the implementation having finished
    // the setup job create() posts to the slow pool — together they are "there
    // is a live diagnostic sound in this session". Deliberately not isPlaying():
    // that reads the DSP-side status the shepard source leaves alone, and what
    // this case owns is the *rebuild*. That the tone actually reaches the master
    // mix is asserted at the render level by the devicelayer suite's "audio
    // test" case, in the process that can measure it.
    YSE::System().AudioTest(true);
    pump();
    CHECK(YSE::INTERNAL::Test().source().isValid());
    CHECK(YSE::INTERNAL::Test().source().isReady());
    YSE::System().AudioTest(false);
    pump();

    YSE::System().close();
    // close() freed the sound's implementation and nulled the handle.
    CHECK_FALSE(YSE::INTERNAL::Test().source().isValid());

    // Engine down: the driver must no-op rather than message a freed
    // implementation, and must not leave a half-built sound behind.
    YSE::System().AudioTest(true);
    CHECK_FALSE(YSE::INTERNAL::Test().source().isValid());

    // Session 2: the sound has to come back, or the diagnostic is silent for
    // the rest of the process.
    REQUIRE(YSE::System().initOffline());
    YSE::System().AudioTest(true); // <- silently did nothing before the fix
    pump();
    CHECK(YSE::INTERNAL::Test().source().isValid());
    CHECK(YSE::INTERNAL::Test().source().isReady());

    YSE::System().AudioTest(false);
    pump();
    YSE::System().close();
  }

  // Regression test for issue #716: NamedBus subscription handles were numbered
  // per bus instance, restarting at 1 every session, while the subscribers that
  // hold them are not destroyed with the bus.
  //
  // global::close() drops the NamedBus, but a named channel / sound / synth, or
  // a patcher .receive, is host- or patcher-owned and survives. Each of those
  // unsubscribes behind a bare Global().isActive() guard — true again in the
  // next session — so a handle minted by the dead bus was handed to the live
  // one, which had reissued the same low numbers. The unsubscribe then dropped
  // an unrelated, live subscription: the victim silently stopped receiving,
  // with nothing logged.
  //
  // Handles are now drawn from a process-global counter, the way tap handles
  // already were (issue #389), so a stale handle is permanently unknown to any
  // later bus and unsubscribe() on it is a guaranteed no-op.
  //
  // The victim below is a real call site, not a hand-rolled subscription:
  // YSE::channel::name() registers "channel.<name>.volume" on the bus and
  // ~channel() is the guarded teardown. Pre-fix the final CHECK fails (one
  // publish reaches one subscriber fewer than were registered) and so does the
  // handle-ordering CHECK; post-fix both hold.
  TEST_CASE(
      "lifecycle: a bus handle from a closed session cannot unsubscribe a live one (issue #716)") {
    using YSE::INTERNAL::BusValue;
    using YSE::INTERNAL::SubHandle;

    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host

    // Session 1. The channel's handle is private, so bracket the registration
    // with two probes: the handle it took is the one issued between them, and
    // the REQUIRE pins the "name() takes exactly one subscription" assumption
    // the arithmetic rests on. No create() — naming is independent of the
    // implementation, and leaving pimpl null keeps the cross-session destructor
    // about the bus and nothing else.
    auto stale = std::make_unique<YSE::channel>();
    const SubHandle before = YSE::INTERNAL::Bus().subscribe("bus.probe", [](const BusValue&) {});
    stale->name("staleSessionChannel");
    const SubHandle after = YSE::INTERNAL::Bus().subscribe("bus.probe", [](const BusValue&) {});
    REQUIRE(after == before + 2);
    const SubHandle staleHandle = before + 1;
    YSE::INTERNAL::Bus().unsubscribe(before);
    YSE::INTERNAL::Bus().unsubscribe(after);

    // The channel survives this boundary still holding staleHandle and still
    // flagged as a bus owner: nothing in close() reaches a host-owned object.
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());

    // Session 2 runs on a brand-new NamedBus. Walk its handle counter up to the
    // stale value, keeping every subscription issued on the way: with per-bus
    // numbering the counter restarts at 1, so one of these *is* numbered
    // staleHandle. With process-global numbering the session's first handle
    // already exceeds it and the loop subscribes exactly once.
    const std::string victimName = "bus.session2.victim";
    int hits = 0;
    std::vector<SubHandle> live;
    while (live.size() < 1024) {
      const SubHandle h =
          YSE::INTERNAL::Bus().subscribe(victimName, [&hits](const BusValue&) { ++hits; });
      live.push_back(h);
      if (h >= staleHandle) break;
    }
    REQUIRE(live.back() >= staleHandle);
    // The guarantee, stated directly: no handle of this session can collide
    // with one the previous session issued.
    CHECK(live.front() > staleHandle);

    YSE::INTERNAL::Bus().publish(victimName, BusValue{1}, YSE::T_GUI);
    REQUIRE(hits == static_cast<int>(live.size()));

    // Now drive the boundary: the session-1 channel is destroyed *during*
    // session 2, so its destructor sees an active engine and unsubscribes the
    // stale handle on this bus.
    stale.reset();

    hits = 0;
    YSE::INTERNAL::Bus().publish(victimName, BusValue{2}, YSE::T_GUI);
    CHECK(hits == static_cast<int>(live.size()));

    for (const SubHandle h : live)
      YSE::INTERNAL::Bus().unsubscribe(h);
    YSE::System().close();
  }

  // Regression test for issue #974: a clip that outlives System().close().
  // global::close() ran CLIP::Manager().clear(), which freed every clip
  // transport — including those whose YSE::clip (or YseClip*) was still alive —
  // so the handle's destructor and any later call wrote into freed memory. A
  // heap-use-after-free that AddressSanitizer reports deterministically on the
  // deletes below; the real gate is the asan run of this suite, as for #298 and
  // #815. The deterministic count check lives in the clip suite.
  TEST_CASE("lifecycle: a clip outliving System().close() stays safe to use and destroy "
            "(issue #974)") {
    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(YSE::System().createClock("lifecycle.clip", 120.f));

    auto* c = new YSE::clip;
    REQUIRE(c->create("lifecycle.clip"));
    YseClip* capi = yse_clip_create();
    REQUIRE(capi != nullptr);
    CHECK(yse_clip_bind(capi, "lifecycle.clip") == YSE_OK);
    c->play();
    yse_clip_play(capi);
    YSE::System().renderOffline(4);

    YSE::System().close();

    // With no session up: calls reach live transports, not freed ones.
    c->setEvents({});
    c->stop();
    CHECK_FALSE(c->isPlaying());
    yse_clip_stop(capi);
    yse_clip_destroy(capi); // use-after-free before the fix

    // Next session: the surviving clip rebinds and plays, then is destroyed
    // while the engine is up and reaped normally.
    REQUIRE(YSE::System().initOffline());
    REQUIRE(YSE::System().createClock("lifecycle.clip", 120.f));
    CHECK(c->create("lifecycle.clip"));
    c->play();
    YSE::System().renderOffline(4);
    CHECK(c->isPlaying());
    YSE::System().close();

    delete c; // use-after-free before the fix
    REQUIRE(YSE::System().initOffline());
    YSE::System().renderOffline(4);
    YSE::System().close();
  }

  // Regression test for issue #1352: the pre-built channels (ChannelMaster() and
  // the named ones) are members of the channel-manager singleton and outlive a
  // session, but their pimpl only exists between init*() and close(). setVolume,
  // moveTo, setVirtual, attachReverb and setDSP dereferenced it unguarded, so
  // any of them outside a session — here after close(), the same null-pimpl
  // state as before the first init — segfaulted. Each is now a no-op that
  // leaves the interface mirror alone, like send() and the sound writers.
  TEST_CASE("lifecycle: channel writers are no-ops outside a session (issue #1352)") {
    struct NopDsp : YSE::DSP::dspObject {
      void create() override {}
      void process(std::vector<YSE::DSP::buffer>&) override {}
    };
    NopDsp dsp;

    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host
    // A user channel that will outlive this session.
    auto survivor = std::make_unique<YSE::channel>();
    survivor->create("lifecycle.survivor", YSE::ChannelMaster());
    YSE::System().close();

    YSE::channel& master = YSE::ChannelMaster();
    REQUIRE_FALSE(master.isValid());
    REQUIRE_FALSE(survivor->isValid());

    // C++ surface: each call crashed before the fix.
    for (YSE::channel* ch : {&master, &YSE::ChannelFX(), survivor.get()}) {
      const float vol = ch->getVolume();
      const bool virt = ch->getVirtual();
      ch->setVolume(vol * 0.5f);
      ch->moveTo(YSE::ChannelMusic());
      ch->setVirtual(!virt);
      ch->attachReverb();
      ch->setDSP(&dsp);
      CHECK(ch->getVolume() == doctest::Approx(vol));
      CHECK(ch->getVirtual() == virt);
      CHECK(ch->getDSP() == nullptr);
    }

    // C surface: the shim only null-checks the handle, so the same calls reach
    // the engine writers. yse_channel_set_volume on master is the reported repro.
    YseChannel* cmaster = yse_channel_master();
    REQUIRE(cmaster != nullptr);
    CHECK(yse_channel_is_valid(cmaster) == 0);
    const float cvol = yse_channel_get_volume(cmaster);
    yse_channel_set_volume(cmaster, cvol * 0.5f);
    yse_channel_move_to(cmaster, yse_channel_fx());
    yse_channel_set_virtual(cmaster, 0);
    yse_channel_attach_reverb(cmaster);
    yse_channel_set_dsp(cmaster, reinterpret_cast<YseDspObject*>(&dsp));
    CHECK(yse_channel_get_volume(cmaster) == doctest::Approx(cvol));
    CHECK(yse_channel_get_virtual(cmaster) == 1);
    CHECK(yse_channel_get_dsp(cmaster) == nullptr);

    // Next session: the writers work again on the re-created master.
    REQUIRE(YSE::System().initOffline());
    REQUIRE(master.isValid());
    master.setVolume(0.25f);
    CHECK(master.getVolume() == doctest::Approx(0.25f));
    master.setVolume(1.f);
    survivor.reset(); // destroyed during a live session, impl-less
    YSE::System().update();
    YSE::System().renderOffline(4);
    YSE::System().close();
  }

  // Second half of #1352: moveTo() posts the parent to the audio thread, whose
  // MOVE handler ran ptr->pimpl->connect(this). Moving a live channel under a
  // channel left over from an earlier session (pimpl null) crashed the audio
  // tick. moveTo() now refuses an impl-less parent, so the live channel stays
  // where it is and the session keeps rendering.
  TEST_CASE("lifecycle: moveTo under a channel from an earlier session is refused (issue #1352)") {
    YSE::System().close(); // normalize to a closed engine

    if (!YSE::System().initOffline()) return; // no offline device on this host
    auto stale = std::make_unique<YSE::channel>();
    stale->create("lifecycle.stale", YSE::ChannelMaster());
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());
    REQUIRE_FALSE(stale->isValid());

    auto pump = []() {
      for (int i = 0; i < 20; ++i) {
        YSE::System().update();
        YSE::System().renderOffline(2);
        TestHelpers::paceWindow(2);
      }
    };

    {
      YSE::channel live;
      live.create("lifecycle.live", YSE::ChannelMaster());
      pump(); // let the slow pool set it up and the audio tick adopt it
      REQUIRE(live.isValid());

      live.moveTo(*stale);
      pump(); // the audio thread dereferenced the stale parent's null pimpl here

      CHECK(live.isValid());
      // A valid move still goes through after the refused one.
      live.moveTo(YSE::ChannelFX());
      pump();
      CHECK(live.isValid());
    }
    stale.reset();
    pump();
    YSE::System().close();
  }

  // Regression test for issue #1633: the interface of a pre-built channel outlives
  // the session, and so did the insert, the volume and the virtual flag it had
  // been given. The implementation of the next session has none of them, but the
  // getters still returned them, and setDSP() did nothing when it got the insert
  // of the last session again.
  TEST_CASE("lifecycle: a pre-built channel starts each session afresh (issue #1633)") {
    struct CountingInsert : YSE::DSP::dspObject {
      int blocks = 0;
      void create() override {}
      void process(MULTICHANNELBUFFER&) override {
        ++blocks;
      }
    };
    struct ConstantSource : YSE::DSP::dspSourceObject {
      ConstantSource() : dspSourceObject(1) {}
      void process(YSE::SOUND_STATUS& intent) override {
        if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
          intent = YSE::SS_PLAYING;
        if (intent == YSE::SS_WANTSTOSTOP) intent = YSE::SS_STOPPED;
        samples[0] = 0.5f;
      }
      void frequency(Flt) override {}
    };

    YSE::System().close(); // normalize to a closed engine

    CountingInsert insert;
    for (int session = 1; session <= 2; ++session) {
      CAPTURE(session);
      const bool up = YSE::System().initOffline();
      if (session == 1 && !up) return; // no offline device on this host
      REQUIRE(up);

      for (YSE::channel* ch : {&YSE::ChannelMaster(), &YSE::ChannelMusic()}) {
        CHECK(ch->getVolume() == doctest::Approx(1.f));
        CHECK(ch->getVirtual());
        CHECK(ch->getDSP() == nullptr);
      }

      {
        ConstantSource source;
        YSE::sound sound;
        sound.create(source, &YSE::ChannelMusic());
        sound.relative(true);
        sound.play();
        auto pump = []() {
          for (int i = 0; i < 20; ++i) {
            YSE::System().update();
            YSE::System().renderOffline(2);
            TestHelpers::paceWindow(2);
          }
        };
        pump();

        // The volume the getter reports is the one the channel plays at.
        YSE::channel& music = YSE::ChannelMusic();
        REQUIRE(music.getPeakLinearPre() > 0.f);
        CHECK(music.getPeakLinearPost() == doctest::Approx(music.getPeakLinearPre()));

        // The same insert in each session.
        insert.blocks = 0;
        music.setDSP(&insert);
        CHECK(music.getDSP() == &insert);
        pump();
        CHECK(insert.blocks > 0);

        sound.stop();
        pump();
      }

      // Left as they are when the session closes.
      for (YSE::channel* ch : {&YSE::ChannelMaster(), &YSE::ChannelMusic()}) {
        ch->setVolume(0.25f);
        ch->setVirtual(false);
      }
      YSE::System().close();
    }
  }

  // The same for a channel of the caller that is created again (issue #1633).
  TEST_CASE("lifecycle: a channel created again in a new session starts afresh (issue #1633)") {
    struct NopDsp : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER&) override {}
    };

    YSE::System().close(); // normalize to a closed engine

    NopDsp insert;
    if (!YSE::System().initOffline()) return; // no offline device on this host
    {
      YSE::channel ch;
      ch.makeReturn("lifecycle.again");
      ch.setVolume(0.25f).setVirtual(false).setDSP(&insert);
      REQUIRE(ch.isReturn());
      YSE::System().close();

      REQUIRE(YSE::System().initOffline());
      ch.create("lifecycle.again", YSE::ChannelMaster());
      CHECK_FALSE(ch.isReturn());
      CHECK(ch.getVolume() == doctest::Approx(1.f));
      CHECK(ch.getVirtual());
      CHECK(ch.getDSP() == nullptr);
    }
    YSE::System().close();
  }

  // Regression test for issue #1641: close() destroys the bus, but the objects
  // kept their name, and name() did nothing when it got that name again.
  TEST_CASE("lifecycle: the same name() is on the bus in each session (issue #1641)") {
    struct SilentSource : YSE::DSP::dspSourceObject {
      void process(YSE::SOUND_STATUS&) override {}
      void frequency(float) override {}
    };
    auto publish = [](const std::string& address, float v) {
      YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{v}, YSE::T_GUI);
    };

    YSE::System().close(); // normalize to a closed engine

    SilentSource source;
    YSE::channel own;
    YSE::sound sound;
    // Kept, but not on a bus: there is none yet.
    own.name("own1641");
    for (int session = 1; session <= 2; ++session) {
      CAPTURE(session);
      const bool up = YSE::System().initOffline();
      if (session == 1 && !up) return; // no offline device on this host
      REQUIRE(up);

      YSE::ChannelMusic().name("music1641");
      // Before create() in the one, after it in the other.
      own.name("own1641").create("own", YSE::ChannelMaster());
      sound.create(source);
      sound.name("sound1641");

      publish("channel.music1641.volume", 0.3f);
      CHECK(YSE::ChannelMusic().getVolume() == doctest::Approx(0.3f));
      publish("channel.own1641.volume", 0.4f);
      CHECK(own.getVolume() == doctest::Approx(0.4f));
      publish("sound.sound1641.volume", 0.5f);
      CHECK(sound.volume() == doctest::Approx(0.5f));

      // Again in the same session: still one subscription.
      YSE::ChannelMusic().name("music1641");
      sound.name("sound1641");
      CHECK(YSE::INTERNAL::Bus().subscriberCount("channel.music1641.volume") == 1);
      CHECK(YSE::INTERNAL::Bus().subscriberCount("sound.sound1641.volume") == 1);
      YSE::System().close();
    }
    YSE::ChannelMusic().name("");
  }

  // A name is free again in a new session, and an object that had it in the last
  // one does not take it from the new owner (issue #1641).
  TEST_CASE("lifecycle: a name of the last session is free in the next (issue #1641)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    {
      auto old = std::make_unique<YSE::channel>();
      old->create("old", YSE::ChannelMaster()).name("shared1641");
      YSE::System().close();

      REQUIRE(YSE::System().initOffline());
      YSE::channel fresh;
      fresh.create("fresh", YSE::ChannelMaster()).name("shared1641");
      CHECK(YSE::INTERNAL::Bus().subscriberCount("channel.shared1641.volume") == 1);
      old->name("shared1641"); // refused: `fresh` has it
      CHECK(YSE::INTERNAL::Bus().subscriberCount("channel.shared1641.volume") == 1);
      old.reset();

      YSE::channel third;
      third.create("third", YSE::ChannelMaster()).name("shared1641"); // refused too
      YSE::INTERNAL::Bus().publish("channel.shared1641.volume", YSE::INTERNAL::BusValue{0.3f},
                                   YSE::T_GUI);
      CHECK(fresh.getVolume() == doctest::Approx(0.3f));
      CHECK(third.getVolume() == doctest::Approx(1.f));
    }
    YSE::System().close();
  }

  // A sound that is created again has no insert, and getDSP() says so (issue #1641).
  TEST_CASE("lifecycle: a sound created again has no insert (issue #1641)") {
    struct SilentSource : YSE::DSP::dspSourceObject {
      void process(YSE::SOUND_STATUS&) override {}
      void frequency(float) override {}
    };
    struct NopDsp : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER&) override {}
    };

    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    {
      SilentSource source;
      NopDsp insert;
      YSE::sound sound;
      sound.create(source);
      sound.setDSP(&insert);
      REQUIRE(sound.getDSP() == &insert);
      YSE::System().close();

      REQUIRE(YSE::System().initOffline());
      sound.create(source);
      CHECK(sound.getDSP() == nullptr);
      sound.setDSP(&insert);
      CHECK(sound.getDSP() == &insert);
    }
    YSE::System().close();
  }

  // What the getters of a sound report before anything is set (issue #1644).
  static void checkFreshSound(YSE::sound & sound) {
    CHECK(sound.pos() == YSE::Pos(0.f));
    CHECK(sound.spread() == 0.f);
    CHECK(sound.speed() == 1.f);
    CHECK(sound.size() == 1.f);
    CHECK_FALSE(sound.relative());
    CHECK(sound.doppler());
    CHECK_FALSE(sound.pan2D());
    CHECK_FALSE(sound.occlusion());
    CHECK(sound.getDSP() == nullptr);
  }

  static int occlusionCalls1644 = 0;
  static float halfOccluded1644(const YSE::Pos&, const YSE::Pos&) {
    ++occlusionCalls1644;
    return 0.5f;
  }

  // Regression test for issue #1644: a sound that is created again kept the values
  // of the last session. The getters reported them, and the setters skipped them
  // as unchanged, so the same calls played differently in the second session.
  TEST_CASE("lifecycle: a sound created again plays the same in each session (issue #1644)") {
    YSE::System().close(); // normalize to a closed engine

    YSE::DSP::buffer audio(1 << 18);
    audio = 0.5f;
    YSE::sound sound;
    float peaks[2] = {0.f, 0.f};
    float advances[2] = {0.f, 0.f};
    for (int session = 0; session < 2; ++session) {
      CAPTURE(session);
      const bool up = YSE::System().initOffline();
      if (session == 0 && !up) return; // no offline device on this host
      REQUIRE(up);
      occlusionCalls1644 = 0;
      YSE::System().occlusionCallback(halfOccluded1644);
      // Far away, so a sound that is not relative is a lot softer.
      YSE::Listener().pos(YSE::Pos(100.f, 0.f, 0.f));

      sound.create(audio, &YSE::ChannelFX(), true);
      checkFreshSound(sound);
      CHECK(sound.looping());
      YSE::System().update();
      CHECK(occlusionCalls1644 == 0);

      sound.pos(YSE::Pos(8.f, 0.f, 0.f));
      sound.size(4.f);
      sound.speed(2.f);
      sound.relative(true);
      sound.doppler(false);
      sound.occlusion(true);
      sound.moveTo(YSE::ChannelMusic());
      sound.play();
      const auto tick = [] {
        YSE::System().update();
        YSE::System().renderOffline(1);
      };
      REQUIRE(TestHelpers::pacedPump(3000, [&sound] { return sound.isPlaying(); }, tick, 1));
      for (int i = 0; i < 40; ++i)
        tick();
      const float before = sound.time();
      for (int i = 0; i < 40; ++i)
        tick();
      advances[session] = sound.time() - before;
      peaks[session] = YSE::ChannelMusic().getPeakLinearPre();
      CHECK(occlusionCalls1644 > 0);

      // Left like this when the session closes.
      sound.spread(0.5f);
      sound.pan2D(true);
      YSE::System().close();
    }
    CHECK(advances[0] == doctest::Approx(2.f * 40 * YSE::STANDARD_BUFFERSIZE));
    CHECK(advances[1] == doctest::Approx(advances[0]));
    CHECK(peaks[0] > 0.f);
    CHECK(peaks[1] == doctest::Approx(peaks[0]));

    // Without a `loop` argument the sound does not loop.
    struct SilentSource : YSE::DSP::dspSourceObject {
      void process(YSE::SOUND_STATUS&) override {}
      void frequency(float) override {}
    };
    REQUIRE(YSE::System().initOffline());
    {
      SilentSource source;
      YSE::sound generated;
      generated.create(source);
      generated.looping(true);
      YSE::System().close();
      REQUIRE(YSE::System().initOffline());
      generated.create(source);
      CHECK_FALSE(generated.looping());
    }
    YSE::System().occlusionCallback(nullptr);
    YSE::Listener().pos(YSE::Pos(0.f));
    YSE::System().close();
  }

  // The same for a sound whose source was refused while it loaded, in one session
  // (issue #1644).
  TEST_CASE("lifecycle: a sound created again after a refused source starts afresh (issue #1644)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    YSE::System().occlusionCallback(halfOccluded1644);
    {
      YSE::DSP::buffer empty(0);
      YSE::DSP::buffer audio(512);
      YSE::sound sound;
      sound.create(empty);
      sound.pos(YSE::Pos(1.f, 2.f, 3.f));
      sound.speed(2.f);
      sound.size(4.f);
      sound.spread(0.5f);
      sound.pan2D(true);
      sound.occlusion(true);
      REQUIRE(sound.occlusion());
      const auto tick = [] {
        YSE::System().update();
        YSE::System().renderOffline(1);
      };
      REQUIRE(TestHelpers::pacedPump(3000, [&sound] { return !sound.isValid(); }, tick, 1));

      sound.create(audio);
      checkFreshSound(sound);
      occlusionCalls1644 = 0;
      YSE::System().update();
      CHECK(occlusionCalls1644 == 0);
      sound.occlusion(true);
      YSE::System().update();
      CHECK(occlusionCalls1644 == 1);
    }
    YSE::System().occlusionCallback(nullptr);
    YSE::System().close();
  }

  // Regression test for issue #1645: close() destroys the bus, and nothing put the
  // .r objects and the parameters of a patcher on the next one.
  TEST_CASE("lifecycle: a patcher is on the bus in each session (issue #1645)") {
    auto count = [](const std::string& address) {
      return YSE::INTERNAL::Bus().subscriberCount(address);
    };
    auto publish = [](const std::string& address, float v) {
      YSE::INTERNAL::Bus().publish(address, YSE::INTERNAL::BusValue{v}, YSE::T_GUI);
    };
    // A .r with a .param behind it, which keeps what the .r last sent.
    auto fill = [](YSE::patcher& patch) {
      YSE::pHandle* receive = patch.CreateObject(YSE::OBJ::G_RECEIVE, "probe");
      YSE::pHandle* heard = patch.CreateObject(YSE::OBJ::G_PARAM, "heard 0 0 10");
      REQUIRE(receive != nullptr);
      REQUIRE(heard != nullptr);
      REQUIRE(patch.CreateObject(YSE::OBJ::G_PARAM, "cutoff 0 0 10") != nullptr);
      patch.Connect(receive, 0, heard, 0);
    };
    auto valueOf = [](YSE::patcher& patch, const char* name) {
      float value = -1.f;
      CHECK(patch.GetParameter(name, value));
      return value;
    };

    YSE::System().close(); // normalize to a closed engine

    // Made before there is a bus.
    YSE::patcher early;
    early.create(1);
    early.name("early1645");
    fill(early);
    // Its .r is there once more for each voice.
    YSE::pHandle* poly = early.CreateObject(YSE::OBJ::D_POLY, "v 2");
    YSE::pHandle* inner = early.CreateObject(YSE::OBJ::G_RECEIVE, "inner");
    REQUIRE(poly != nullptr);
    REQUIRE(inner != nullptr);
    early.SetContainer(inner, poly);
    auto gone = std::make_unique<YSE::patcher>();
    gone->create(1);
    gone->name("gone1645");
    fill(*gone);

    if (!YSE::System().initOffline()) return; // no offline device on this host
    CHECK(count("patcher.gone1645.probe") == 1);
    YSE::patcher late;
    late.create(1);
    late.name("late1645");
    fill(late);
    {
      // The copies for the voices of a synth get everything through the patcher.
      YSE::SYNTH::patcherVoice voice(late);
      YSE::synth synth;
      synth.create().addVoices(voice, 2);

      for (int session = 1; session <= 3; ++session) {
        CAPTURE(session);
        const std::string lateName = session < 3 ? "late1645" : "renamed1645";
        for (const std::string& name : {std::string("early1645"), lateName}) {
          CAPTURE(name);
          YSE::patcher& patch = name == "early1645" ? early : late;
          const float value = static_cast<float>(session);
          CHECK(count("patcher." + name + ".probe") == 1);
          CHECK(count("patcher." + name + ".cutoff") == 1);
          publish("patcher." + name + ".probe", value);
          CHECK(valueOf(patch, "heard") == value);
          publish("patcher." + name + ".cutoff", value + 1.f);
          CHECK(valueOf(patch, "cutoff") == value + 1.f);
          // The name it has already: still one.
          patch.name(name);
          CHECK(count("patcher." + name + ".probe") == 1);
        }
        CHECK(count("patcher.early1645.inner") == 3); // the template and a copy per voice

        YSE::System().close();
        gone.reset();
        if (session == 2) late.name("renamed1645");
        REQUIRE(YSE::System().initOffline());
        CHECK(count("patcher.gone1645.probe") == 0);
      }
      CHECK(count("patcher.late1645.probe") == 0);
    }
    // An edit in a later session finds its subscription.
    late.Clear();
    CHECK(count("patcher.renamed1645.probe") == 0);
    CHECK(count("patcher.renamed1645.cutoff") == 0);
    YSE::System().close();
  }

  // A mono source that plays 0.5 from the start (issue #1652).
  struct ConstantSource1652 : YSE::DSP::dspSourceObject {
    ConstantSource1652() : dspSourceObject(1) {}
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
        intent = YSE::SS_PLAYING;
      if (intent == YSE::SS_WANTSTOSTOP) intent = YSE::SS_STOPPED;
      samples[0] = 0.5f;
    }
    void frequency(Flt) override {}
  };

  // One update and block, as with a device. An offline render waits for the background
  // pool when it has an update to do (issue #1680), and some of these cases hold the pool.
  // So this does the update itself, and leaves only the block to renderOffline().
  static void tick1652() {
    YSE::System().update();
    while (YSE::INTERNAL::Global().needsUpdate()) {
      YSE::INTERNAL::Time().update();
      YSE::INTERNAL::ListenerImpl().update();
      YSE::SOUND::Manager().update();
      YSE::SYNTH::Manager().update();
      YSE::CHANNEL::Manager().update();
      YSE::REVERB::Manager().update();
      YSE::INTERNAL::Global().updateDone();
    }
    YSE::System().renderOffline(1);
  }

  // Whether the only sound there is comes to play on this channel.
  static bool heardOn1652(YSE::channel & ch) {
    return TestHelpers::pacedPump(
        3000, [&ch] { return ch.getPeakLinearPost() > 0.f; }, tick1652, 1);
  }

  // Whether all channels that a case made are deleted again.
  static bool channelsBackTo1652(std::size_t count) {
    return TestHelpers::pacedPump(
        3000, [count] { return YSE::CHANNEL::Manager().implementationCount() <= count; }, tick1652,
        1);
  }

  // Regression test for issue #1652: a sound went to a channel without an
  // implementation, and the audio thread called that.
  TEST_CASE("lifecycle: a sound does not go to a channel that is not valid (issue #1652)") {
    YSE::System().close(); // normalize to a closed engine

    ConstantSource1652 source;
    YSE::DSP::buffer audio(512);
    MULTICHANNELBUFFER stereo(2, YSE::DSP::buffer(512));
    YSE::patcher patch;
    patch.create(1);
    YSE::synth synth;
    YSE::sound sound;

    // Without a session the main mix is not valid either.
    sound.create(source);
    CHECK_FALSE(sound.isValid());

    YSE::channel never;
    YSE::channel stale;
    if (!YSE::System().initOffline()) return; // no offline device on this host
    stale.create("stale1652", YSE::ChannelMaster());
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());
    for (int i = 0; i < 20; ++i)
      tick1652();

    for (YSE::channel* ch : {&never, &stale}) {
      CAPTURE(ch == &stale);
      REQUIRE_FALSE(ch->isValid());
      sound.create(WAV_FIXTURE, ch, true, 0.25f);
      CHECK_FALSE(sound.isValid());
      CHECK_FALSE(sound.looping());
      sound.create(audio, ch);
      CHECK_FALSE(sound.isValid());
      sound.create(stereo, ch);
      CHECK_FALSE(sound.isValid());
      sound.create(source, ch);
      CHECK_FALSE(sound.isValid());
      sound.create(patch, ch);
      CHECK_FALSE(sound.isValid());
      sound.create(synth, ch);
      CHECK_FALSE(sound.isValid());
      for (int i = 0; i < 20; ++i)
        tick1652();
    }

    // Nothing has taken the patcher.
    sound.create(patch, &YSE::ChannelFX());
    CHECK(sound.isValid());

    // A move is refused too: the sound stays, and still moves after that.
    {
      YSE::sound mover;
      mover.create(source, &YSE::ChannelFX());
      mover.relative(true);
      mover.play();
      REQUIRE(heardOn1652(YSE::ChannelFX()));
      mover.moveTo(never);
      mover.moveTo(stale);
      tick1652();
      CHECK(YSE::ChannelFX().getPeakLinearPost() > 0.f);
      mover.moveTo(YSE::ChannelMusic());
      tick1652();
      CHECK(YSE::ChannelFX().getPeakLinearPost() == 0.f);
      CHECK(YSE::ChannelMusic().getPeakLinearPost() > 0.f);
    }
    YSE::System().close();
  }

  // The C API says why.
  TEST_CASE("lifecycle: C API: a sound does not load on a channel that is not valid "
            "(issue #1652)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host

    YSE::channel never;
    YseChannel* ch = reinterpret_cast<YseChannel*>(&never);
    YseSound* sound = yse_sound_create();
    YsePatcher* patch = yse_patcher_create();
    YseSynth* synth = yse_synth_create();
    YseDspBuffer* buffer = yse_dsp_buffer_create(512, 0);
    YseDspBuffer* const channels[] = {buffer, buffer};
    YseDspMultiBuffer* stereo = yse_dsp_multi_buffer_create(channels, 2);
    REQUIRE(sound != nullptr);
    REQUIRE(patch != nullptr);
    REQUIRE(synth != nullptr);
    REQUIRE(buffer != nullptr);
    REQUIRE(stereo != nullptr);
    REQUIRE(yse_patcher_init(patch, 1) == YSE_OK);

    const auto refused = [&](YseStatus status) {
      CHECK(status == YSE_ERR_INVALID_ARGUMENT);
      CHECK(std::string(yse_last_error()).find("channel is not valid") != std::string::npos);
      CHECK(yse_sound_is_valid(sound) == 0);
      yse_clear_last_error();
    };
    yse_clear_last_error();
    refused(yse_sound_load_file(sound, WAV_FIXTURE, ch, 0, 1.f, 0));
    refused(yse_sound_load_buffer(sound, buffer, ch, 0, 1.f));
    refused(yse_sound_load_multi_buffer(sound, stereo, ch, 0, 1.f));
    refused(yse_sound_load_patcher(sound, patch, ch, 1.f));
    refused(yse_synth_attach_to_sound(synth, sound, ch, 1.f));
    // The refused attach did not seal the voices.
    CHECK(yse_synth_add_voices_sine(synth, 1, 0, 0, 127, 0.f, 0.f, 1.f, 0.f) == YSE_OK);

    CHECK(yse_synth_attach_to_sound(synth, sound, yse_channel_fx(), 1.f) == YSE_OK);
    yse_sound_move_to(sound, ch);
    for (int i = 0; i < 20; ++i)
      tick1652();
    CHECK(yse_sound_is_valid(sound) == 1);

    yse_sound_destroy(sound);
    // A patcher that a refused load did not keep.
    sound = yse_sound_create();
    CHECK(yse_sound_load_patcher(sound, patch, nullptr, 1.f) == YSE_OK);
    yse_sound_destroy(sound);
    yse_synth_destroy(synth);
    yse_patcher_destroy(patch);
    yse_dsp_buffer_destroy(buffer);
    yse_dsp_multi_buffer_destroy(stereo);

    // Without a session there is no main mix.
    YSE::System().close();
    sound = yse_sound_create();
    refused(yse_sound_load_file(sound, WAV_FIXTURE, nullptr, 0, 1.f, 0));
    yse_sound_destroy(sound);
  }

  // Regression test for issue #1652: the move gave the audio thread a pointer to
  // the channel of the host, who can destroy that before the next update.
  TEST_CASE("lifecycle: a sound goes on to the parent of a channel that is destroyed on its way "
            "there (issue #1652)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    // Whether the sound was live already, or still loaded when its channel went.
    for (const bool live : {true, false}) {
      // Whether it was created on that channel, or moved there.
      for (const bool created : {false, true}) {
        if (live && created) continue; // it is on the channel then
        CAPTURE(live);
        CAPTURE(created);
        ConstantSource1652 source;
        {
          auto target = std::make_unique<YSE::channel>();
          target->create("target1652", YSE::ChannelMusic());
          for (int i = 0; i < 20; ++i) {
            tick1652();
            TestHelpers::paceWindow(1);
          }

          TestHelpers::PoolBlocker worker;
          if (!live) REQUIRE(worker.Park());
          YSE::sound sound;
          sound.create(source, created ? target.get() : &YSE::ChannelFX());
          sound.relative(true);
          sound.play();
          if (live) REQUIRE(heardOn1652(YSE::ChannelFX()));

          if (!created) sound.moveTo(*target);
          target.reset();
          // Long enough for the channel to be deleted.
          for (int i = 0; i < 20; ++i)
            tick1652();
          if (!live) worker.Unpark();

          CHECK(heardOn1652(YSE::ChannelMusic()));
          CHECK(YSE::ChannelFX().getPeakLinearPost() == 0.f);
          // It is the only sound, and the channel does not wait for it any more.
          CHECK(channelsBackTo1652(6));
          sound.moveTo(YSE::ChannelFX());
          CHECK(heardOn1652(YSE::ChannelFX()));
        }
      }
    }
    YSE::System().close();
  }

  // The same for a channel that moves, and for a move in two steps (issue #1652).
  TEST_CASE("lifecycle: a channel goes on to the parent of a channel that is destroyed on its way "
            "there (issue #1652)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    for (const bool both : {false, true}) {
      CAPTURE(both);
      ConstantSource1652 source;
      auto group = std::make_unique<YSE::channel>();
      auto parent = std::make_unique<YSE::channel>();
      group->create("group1652", YSE::ChannelFX());
      parent->create("parent1652", YSE::ChannelMusic());
      YSE::sound sound;
      sound.create(source, both ? &YSE::ChannelVoice() : group.get());
      sound.relative(true);
      sound.play();
      REQUIRE(heardOn1652(both ? YSE::ChannelVoice() : YSE::ChannelFX()));

      if (both) sound.moveTo(*group);
      group->moveTo(*parent);
      parent.reset();
      if (both) group.reset();
      CHECK(heardOn1652(YSE::ChannelMusic()));
      CHECK(YSE::ChannelFX().getPeakLinearPost() == 0.f);
      group.reset();
      CHECK(channelsBackTo1652(6));
      CHECK(heardOn1652(YSE::ChannelMusic()));
    }
    YSE::System().close();
  }

  // Regression test for issue #1652: moveTo() did nothing for a channel at the
  // address of the one the sound was moved to before, which is gone.
  TEST_CASE("lifecycle: a sound moves to a new channel at the address of an old one "
            "(issue #1652)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    {
      ConstantSource1652 source;
      std::optional<YSE::channel> target;
      target.emplace();
      target->create("old1652", YSE::ChannelFX());
      YSE::sound sound;
      sound.create(source);
      sound.relative(true);
      sound.play();
      sound.moveTo(*target);
      REQUIRE(heardOn1652(*target));

      target.emplace();
      target->create("new1652", YSE::ChannelMusic());
      sound.moveTo(*target);
      CHECK(heardOn1652(*target));
      CHECK(heardOn1652(YSE::ChannelMusic()));
      CHECK(YSE::ChannelFX().getPeakLinearPost() == 0.f);
    }
    YSE::System().close();
  }

  // A channel waits for the sounds that are on their way to it, also for one that
  // never arrives (issue #1652).
  TEST_CASE("lifecycle: a channel is deleted when the sound it waits for is gone (issue #1652)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones
    {
      ConstantSource1652 source;
      YSE::DSP::buffer empty(0);
      YSE::channel target;
      target.create("target1652", YSE::ChannelMusic());
      YSE::sound refused; // while it loads
      refused.create(empty, &target);
      refused.moveTo(target);
      YSE::sound missing;
      missing.create("no such file 1652.wav", &target);
      CHECK_FALSE(missing.isValid());

      TestHelpers::PoolBlocker worker;
      REQUIRE(worker.Park());
      YSE::sound sound;
      sound.create(source, &target);
      sound.moveTo(target);
      YSE::channel child;
      child.create("child1652", YSE::ChannelFX());
      child.moveTo(target);
    } // all of them destroyed here, the channel last
    CHECK(channelsBackTo1652(6));
    YSE::System().close();
  }

  // A return is not in the tree, but what was moved to it goes on to the main mix
  // when it is destroyed (issue #1652).
  TEST_CASE("lifecycle: a sound leaves a return that is destroyed (issue #1652)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones
    {
      ConstantSource1652 source;
      auto bus = std::make_unique<YSE::channel>();
      bus->makeReturn("return1652");
      YSE::sound sound;
      sound.create(source);
      sound.relative(true);
      sound.play();
      REQUIRE(heardOn1652(YSE::ChannelMaster()));
      sound.moveTo(*bus);
      for (int i = 0; i < 20; ++i) {
        tick1652();
        TestHelpers::paceWindow(1);
      }
      bus.reset();
      CHECK(channelsBackTo1652(6));
      CHECK(heardOn1652(YSE::ChannelMaster()));
      sound.moveTo(YSE::ChannelMusic());
      CHECK(heardOn1652(YSE::ChannelMusic()));
    }
    YSE::System().close();
  }

  // Regression test for issue #1657: the audio thread connected a new channel to a
  // parent without an implementation.
  TEST_CASE("lifecycle: a channel is not created under one that is not valid (issue #1657)") {
    YSE::System().close(); // normalize to a closed engine

    YSE::channel child;
    // Without a session the main mix is not valid either.
    child.create("child1657", YSE::ChannelMaster());
    CHECK_FALSE(child.isValid());

    YSE::channel never;
    YSE::channel stale;
    if (!YSE::System().initOffline()) return; // no offline device on this host
    stale.create("stale1657", YSE::ChannelMaster());
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    for (YSE::channel* parent : {&never, &stale, &child}) {
      REQUIRE_FALSE(parent->isValid());
      child.create("child1657", *parent);
      CHECK_FALSE(child.isValid());
      CHECK(YSE::CHANNEL::Manager().implementationCount() == 6);
      for (int i = 0; i < 20; ++i)
        tick1652();
    }

    // The C API says why.
    for (const bool sends : {false, true}) {
      CAPTURE(sends);
      YseChannel* parent = reinterpret_cast<YseChannel*>(&never);
      yse_clear_last_error();
      CHECK((sends ? yse_channel_create_with_sends("child1657", parent, 2)
                   : yse_channel_create("child1657", parent)) == nullptr);
      CHECK(std::string(yse_last_error()).find("parent is not valid") != std::string::npos);
    }
    yse_clear_last_error();

    // A refused channel can still be created.
    {
      ConstantSource1652 source;
      child.create("child1657", YSE::ChannelMusic());
      CHECK(child.isValid());
      YSE::sound sound;
      sound.create(source, &child);
      sound.relative(true);
      sound.play();
      CHECK(heardOn1652(YSE::ChannelMusic()));
    }
    YSE::System().close();
  }

  // Regression test for issue #1657: a channel that was still being prepared was
  // connected to a parent that was deleted.
  TEST_CASE("lifecycle: a new channel goes on to the parent of a parent that is destroyed "
            "(issue #1657)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    // Whether the parent was live already, or still prepared as well.
    for (const bool live : {true, false}) {
      CAPTURE(live);
      ConstantSource1652 source;
      auto outer = std::make_unique<YSE::channel>();
      auto parent = std::make_unique<YSE::channel>();
      {
        TestHelpers::PoolBlocker worker;
        if (!live) REQUIRE(worker.Park());
        outer->create("outer1657", YSE::ChannelMusic());
        parent->create("parent1657", *outer);
        if (live) {
          for (int i = 0; i < 20; ++i) {
            tick1652();
            TestHelpers::paceWindow(1);
          }
          REQUIRE(worker.Park());
        }
        YSE::channel child;
        child.create("child1657", *parent);
        YSE::sound sound;
        sound.create(source, &child);
        sound.relative(true);
        sound.play();
        parent.reset();
        outer.reset();
        // Long enough for the parents to be deleted.
        for (int i = 0; i < 20; ++i)
          tick1652();
        worker.Unpark();

        CHECK(heardOn1652(YSE::ChannelMusic()));
        CHECK(child.getPeakLinearPost() > 0.f);
        CHECK(channelsBackTo1652(7)); // the child is still there
      }
      CHECK(channelsBackTo1652(6));
    }
    YSE::System().close();
  }

  // Regression test for issue #1657: the send gave the audio thread a pointer to a
  // return that was deleted before the message was read.
  TEST_CASE("lifecycle: a send to a return that is destroyed does nothing (issue #1657)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones
    {
      ConstantSource1652 source;
      YSE::channel sender;
      sender.create("sender1657", YSE::ChannelFX());
      sender.setVolume(0.f); // only a pre-fader send is heard
      YSE::sound sound;
      sound.create(source, &sender);
      sound.relative(true);
      sound.play();
      const auto silent = [] {
        // The fader of the sender, and a send that was made just before, end in a block.
        tick1652();
        tick1652();
        return YSE::ChannelMaster().getPeakLinearPost() == 0.f;
      };
      REQUIRE(TestHelpers::pacedPump(
          3000, [&sender] { return sender.getPeakLinearPre() > 0.f; }, tick1652, 1));
      REQUIRE(silent());

      // Whether the return was live already, or still prepared.
      for (const bool live : {true, false}) {
        CAPTURE(live);
        TestHelpers::PoolBlocker worker;
        if (!live) REQUIRE(worker.Park());
        auto bus = std::make_unique<YSE::channel>();
        bus->makeReturn("return1657");
        if (live) {
          sender.send(1, *bus, 1.f, true);
          REQUIRE(heardOn1652(YSE::ChannelMaster()));
          REQUIRE(worker.Park());
        }
        sender.send(0, *bus, 1.f, true);
        // Neither of these reads its message before the return is gone.
        YSE::channel late;
        late.create("late1657", YSE::ChannelFX());
        late.send(0, *bus, 1.f);
        YSE::channel onward;
        onward.makeReturn("onward1657");
        onward.send(0, *bus, 1.f);
        bus.reset();
        // It is not heard while the engine waits for those two either.
        CHECK(silent());
        for (int i = 0; i < 20; ++i)
          tick1652();
        worker.Unpark();
        // Only the sender, the late channel and the other return are left.
        CHECK(channelsBackTo1652(9));
        CHECK(silent());

        // The slot still takes another return.
        sender.send(0, onward, 1.f, true);
        CHECK(heardOn1652(YSE::ChannelMaster()));
      }
      CHECK(channelsBackTo1652(7));
    }
    CHECK(channelsBackTo1652(6));
    YSE::System().close();
  }

  // A sender that is destroyed before it reads the message (issue #1657).
  TEST_CASE("lifecycle: a return is deleted when the channel that sends to it is gone "
            "(issue #1657)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones
    {
      YSE::channel bus;
      bus.makeReturn("return1657");
      YSE::channel sender;
      sender.create("sender1657", YSE::ChannelFX());
      sender.send(0, bus, 1.f);
    } // both of them destroyed here, the return last
    CHECK(channelsBackTo1652(6));
    YSE::System().close();
  }

  // Regression test for issue #1659: a return that was made without a session had no
  // parent. What was on it kept a pointer to it after it was destroyed.
  TEST_CASE("lifecycle: a return is not made without a session (issue #1659)") {
    YSE::System().close(); // normalize to a closed engine

    YSE::channel bus;
    const auto refused = [&bus] {
      bus.makeReturn("return1659");
      REQUIRE_FALSE(bus.isValid());
      CHECK_FALSE(bus.isReturn());
      CHECK(YSE::CHANNEL::Manager().implementationCount() == 0);

      // The C API says why.
      yse_clear_last_error();
      CHECK(yse_channel_create_return("return1659", 2) == nullptr);
      CHECK(std::string(yse_last_error()).find("no session") != std::string::npos);
      yse_clear_last_error();
    };
    refused();

    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones
    {
      // It does not become valid with the session, so nothing goes there.
      CHECK_FALSE(bus.isValid());
      ConstantSource1652 source;
      YSE::sound sound;
      sound.create(source, &bus);
      CHECK_FALSE(sound.isValid());
      YSE::channel sender;
      sender.create("sender1659", YSE::ChannelFX());
      sender.send(0, bus, 1.f, true);
      CHECK(sender.getSendLevel(0) == 0.f);
      sound.create(source, &sender);
      sound.relative(true);
      sound.play();
      sound.moveTo(bus);
      sender.moveTo(bus);
      YSE::ChannelMaster().moveTo(bus);
      CHECK(heardOn1652(YSE::ChannelFX()));

      // Now it can be made.
      bus.makeReturn("return1659");
      CHECK(bus.isValid());
      CHECK(bus.isReturn());
      sender.send(0, bus, 1.f, true);
      CHECK(heardOn1652(bus));
    }
    YSE::System().close();
    // The same after a session, for a return that outlived it.
    refused();
  }

  // Counts the moves that the engine refuses, while it is here (issue #1658).
  class RefusedMoves1658 : public YSE::logHandler {
  public:
    RefusedMoves1658() {
      YSE::Log().setHandler(this);
    }
    ~RefusedMoves1658() override {
      YSE::Log().setHandler(nullptr);
    }
    RefusedMoves1658(const RefusedMoves1658&) = delete;
    RefusedMoves1658& operator=(const RefusedMoves1658&) = delete;

    void AddMessage(const std::string& message) override {
      if (message.find("channel move") != std::string::npos) ++count;
    }
    int count = 0;
  };

  // Until every channel that was just made is in the tree.
  static void settle1658() {
    for (int i = 0; i < 20; ++i) {
      tick1652();
      TestHelpers::paceWindow(1);
    }
  }

  // Whether the only sound there is comes to play on all of these.
  static bool heardOnAll1658(std::initializer_list<YSE::channel*> channels) {
    return TestHelpers::pacedPump(
        3000,
        [&channels] {
          for (YSE::channel* ch : channels)
            if (ch->getPeakLinearPost() == 0.f) return false;
          return true;
        },
        tick1652, 1);
  }

  // Regression test for issue #1658: each of these moves broke the mix, hung the
  // audio thread or left a deleted channel in the tree.
  TEST_CASE("lifecycle: a channel does not move to itself or below itself, and a return does not "
            "move (issue #1658)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones
    {
      ConstantSource1652 source;
      YSE::channel top;
      YSE::channel middle;
      YSE::channel leaf;
      YSE::channel bus;
      top.create("top1658", YSE::ChannelFX());
      middle.create("middle1658", top);
      leaf.create("leaf1658", middle);
      bus.makeReturn("return1658");
      YSE::sound sound;
      sound.create(source, &leaf);
      sound.relative(true);
      sound.play();
      REQUIRE(heardOnAll1658({&leaf, &middle, &top, &YSE::ChannelFX(), &YSE::ChannelMaster()}));

      struct Move {
        YSE::channel& ch;
        YSE::channel& parent;
      };
      const Move moves[] = {
          {top, top},
          {top, middle},
          {top, leaf},
          {leaf, leaf},
          {YSE::ChannelMaster(), YSE::ChannelMaster()},
          {YSE::ChannelMaster(), YSE::ChannelMusic()},
          {YSE::ChannelMaster(), leaf},
          {YSE::ChannelMaster(), bus},
          {bus, YSE::ChannelFX()},
          {bus, leaf},
          {bus, bus},
      };
      for (const bool c : {false, true}) {
        CAPTURE(c);
        int index = 0;
        for (const Move& move : moves) {
          CAPTURE(index++);
          RefusedMoves1658 refused;
          if (c)
            yse_channel_move_to(reinterpret_cast<YseChannel*>(&move.ch),
                                reinterpret_cast<YseChannel*>(&move.parent));
          else
            move.ch.moveTo(move.parent);
          CHECK(refused.count == 1);
          tick1652();
          tick1652();
          for (YSE::channel* ch : {&leaf, &middle, &top, &YSE::ChannelFX(), &YSE::ChannelMaster()})
            CHECK(ch->getPeakLinearPost() > 0.f);
        }
      }

      // The mix goes on: it was the last block again and again.
      sound.moveTo(YSE::ChannelMusic());
      tick1652();
      tick1652();
      CHECK(top.getPeakLinearPost() == 0.f);
      CHECK(YSE::ChannelFX().getPeakLinearPost() == 0.f);
      sound.moveTo(leaf);

      // A move that is allowed still works, and takes all that is below along.
      RefusedMoves1658 refused;
      top.moveTo(YSE::ChannelMusic());
      CHECK(refused.count == 0);
      CHECK(heardOnAll1658({&leaf, &middle, &top, &YSE::ChannelMusic()}));
      CHECK(YSE::ChannelFX().getPeakLinearPost() == 0.f);
    } // the return goes first, and top last
    CHECK(channelsBackTo1652(6));
    for (int i = 0; i < 5; ++i)
      tick1652();
    CHECK(YSE::ChannelMaster().getPeakLinearPost() == 0.f);
    YSE::System().close();
  }

  // The tree that counts is the one after every call so far, also when the audio
  // thread has read none of them (issue #1658).
  TEST_CASE("lifecycle: a move is checked against the calls before it (issue #1658)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    // The audio thread reads the calls channel by channel, the last created first.
    for (const bool swap : {false, true}) {
      CAPTURE(swap);
      ConstantSource1652 source;
      auto a = std::make_unique<YSE::channel>();
      auto b = std::make_unique<YSE::channel>();
      (swap ? b : a)->create("first1658", YSE::ChannelFX());
      settle1658();
      (swap ? a : b)->create("second1658", YSE::ChannelFX());
      settle1658();
      YSE::sound sound;
      sound.create(source, a.get());
      sound.relative(true);
      sound.play();
      REQUIRE(heardOnAll1658({a.get(), &YSE::ChannelFX()}));
      RefusedMoves1658 refused;

      // Two that would make a loop: the second one is refused.
      a->moveTo(*b);
      b->moveTo(*a);
      CHECK(refused.count == 1);
      CHECK(heardOnAll1658({a.get(), b.get(), &YSE::ChannelFX()}));

      // They change places: b leaves before a goes below it.
      a->moveTo(YSE::ChannelVoice());
      b->moveTo(*a);
      CHECK(refused.count == 1);
      sound.moveTo(*b);
      CHECK(heardOnAll1658({b.get(), a.get(), &YSE::ChannelVoice()}));
      b->moveTo(YSE::ChannelMusic());
      a->moveTo(*b);
      CHECK(refused.count == 1);
      sound.moveTo(*a);
      CHECK(heardOnAll1658({a.get(), b.get(), &YSE::ChannelMusic()}));
      CHECK(YSE::ChannelVoice().getPeakLinearPost() == 0.f);

      // The same, and both are destroyed before any of it is read. The sound goes on
      // to where they went.
      a->moveTo(YSE::ChannelGui());
      b->moveTo(*a);
      CHECK(refused.count == 1);
      sound.moveTo(*b);
      (swap ? a : b).reset();
      (swap ? b : a).reset();
      CHECK(heardOnAll1658({&YSE::ChannelGui()}));
      CHECK(channelsBackTo1652(6));
      CHECK(YSE::ChannelMusic().getPeakLinearPost() == 0.f);
    }

    // Below a channel that is destroyed, and below one that is still prepared.
    ConstantSource1652 source;
    auto top = std::make_unique<YSE::channel>();
    auto middle = std::make_unique<YSE::channel>();
    auto leaf = std::make_unique<YSE::channel>();
    top->create("top1658", YSE::ChannelFX());
    middle->create("middle1658", *top);
    leaf->create("leaf1658", *middle);
    YSE::sound sound;
    sound.create(source, top.get());
    sound.relative(true);
    sound.play();
    settle1658();
    REQUIRE(heardOnAll1658({top.get(), &YSE::ChannelFX()}));
    RefusedMoves1658 refused;
    middle.reset();
    top->moveTo(*leaf);
    CHECK(refused.count == 1);
    YSE::channel fresh;
    fresh.create("fresh1658", *leaf);
    top->moveTo(fresh);
    CHECK(refused.count == 2);
    leaf->moveTo(YSE::ChannelMusic());
    top->moveTo(fresh);
    leaf.reset();
    CHECK(refused.count == 2);
    CHECK(heardOnAll1658({top.get(), &fresh, &YSE::ChannelMusic()}));
    CHECK(YSE::ChannelFX().getPeakLinearPost() == 0.f);
    CHECK(channelsBackTo1652(8));
    YSE::System().close();
  }

  // Any mix of creates, moves and destroys that is queued before one update ends in
  // the tree that the calls describe (issue #1658).
  TEST_CASE("lifecycle: the tree follows any order of creates, moves and destroys "
            "(issue #1658)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones
    {
      constexpr int FIXED = 3; // the main mix, and two below it
      constexpr int COUNT = FIXED + 6;
      constexpr int NONE = -1;
      std::array<std::unique_ptr<YSE::channel>, COUNT> own;
      std::array<int, COUNT> parent{NONE, 0, 0, NONE, NONE, NONE, NONE, NONE, NONE};
      const auto at = [&own](int i) -> YSE::channel& {
        YSE::channel* const fixed[] = {&YSE::ChannelMaster(), &YSE::ChannelFX(),
                                       &YSE::ChannelMusic()};
        return i < FIXED ? *fixed[i] : *own[(std::size_t)i];
      };
      const auto exists = [&own](int i) { return i < FIXED || own[(std::size_t)i] != nullptr; };
      const auto isBelow = [&parent](int i, int above) {
        for (; i != NONE; i = parent[(std::size_t)i])
          if (i == above) return true;
        return false;
      };

      ConstantSource1652 source;
      YSE::sound sound;
      sound.create(source);
      sound.relative(true);
      sound.play();
      int on = 0; // the channel that the sound is on
      REQUIRE(heardOn1652(YSE::ChannelMaster()));

      // Whether exactly the channels above the sound have it.
      const auto inPlace = [&] {
        for (int i = 0; i < COUNT; ++i)
          if (exists(i) && (at(i).getPeakLinearPost() > 0.f) != isBelow(on, i)) return false;
        return true;
      };

      // The sound plays all the time, wherever it goes (issue #1661).
      int silent = 0;
      const auto tick = [&silent] {
        tick1652();
        if (YSE::ChannelMaster().getPeakLinearPost() == 0.f) ++silent;
      };

      RefusedMoves1658 refused;
      // NOLINTNEXTLINE(bugprone-random-generator-seed,cert-msc51-cpp): the same each run
      std::minstd_rand random(1658);
      const auto pick = [&random](int n) { return (int)(random() % (unsigned)n); };
      int expected = 0;
      for (int round = 0; round < 150; ++round) {
        CAPTURE(round);
        for (int calls = 1 + pick(8); calls > 0; --calls) {
          const int i = FIXED + pick(COUNT - FIXED);
          const int to = pick(COUNT);
          if (!exists(to)) continue;
          auto& ch = own[(std::size_t)i];
          int& above = parent[(std::size_t)i];
          if (ch == nullptr) {
            ch = std::make_unique<YSE::channel>();
            ch->create("random1658", at(to));
            above = to;
          } else if (pick(5) == 0) {
            ch.reset();
            for (int& p : parent)
              if (p == i) p = above;
            if (on == i) on = above;
            above = NONE;
          } else if (pick(4) == 0) {
            sound.moveTo(at(to));
            on = to;
          } else {
            ch->moveTo(at(to));
            if (isBelow(to, i))
              ++expected;
            else
              above = to;
          }
        }
        CHECK(refused.count == expected);
        REQUIRE(TestHelpers::pacedPump(3000, inPlace, tick, 1));
        // The other channels have their place too.
        for (int i = 0; i < COUNT; ++i) {
          if (!exists(i)) continue;
          CAPTURE(i);
          sound.moveTo(at(i));
          on = i;
          REQUIRE(TestHelpers::pacedPump(3000, inPlace, tick, 1));
        }
      }
      CHECK(expected > 20);
      CHECK(silent == 0);
    }
    CHECK(channelsBackTo1652(6));
    YSE::System().close();
  }

  // A sound that plays on a channel below the music channel, for the cases about a move
  // to a channel that was just created (issue #1661).
  struct MoverScene1661 {
    MoverScene1661() {
      holder = std::make_unique<YSE::channel>();
      holder->create("holder1661", YSE::ChannelMusic());
      from = std::make_unique<YSE::channel>();
      from->create("from1661", *holder);
      sound = std::make_unique<YSE::sound>();
      sound->create(source, from.get());
      sound->relative(true);
      sound->play();
      REQUIRE(heardOnAll1658({from.get(), &YSE::ChannelMusic(), &YSE::ChannelMaster()}));
      settle1658();
      level = YSE::ChannelMaster().getPeakLinearPost();
    }

    // One update and block, in which the main mix must not change.
    void tick() {
      tick1652();
      if (YSE::ChannelMaster().getPeakLinearPost() != doctest::Approx(level)) ++gaps;
    }

    void tick(int count) {
      for (; count > 0; --count)
        tick();
    }

    // Whether the sound comes to play on this channel, and on no other pre-built one.
    bool endsOn(YSE::channel& ch) {
      return TestHelpers::pacedPump(
          3000,
          [&ch] {
            for (YSE::channel* other : {&YSE::ChannelMusic(), &YSE::ChannelFX(),
                                        &YSE::ChannelVoice(), &YSE::ChannelGui()})
              if ((other->getPeakLinearPost() > 0.f) != (other == &ch)) return false;
            return true;
          },
          [this] { tick(); }, 1);
    }

    ConstantSource1652 source;
    std::unique_ptr<YSE::channel> holder;
    std::unique_ptr<YSE::channel> from;
    std::unique_ptr<YSE::sound> sound;
    float level = 0.f;
    int gaps = 0; // the blocks in which the main mix was not the same
  };

  // Regression test for issue #1661: what moved to a channel that was just created was
  // silent until that was in the mix.
  TEST_CASE("lifecycle: what plays is not interrupted by a move to a new channel "
            "(issue #1661)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    for (const bool isSound : {true, false}) {
      // How many new channels there are, each below the one before.
      for (const int depth : {1, 3}) {
        CAPTURE(isSound);
        CAPTURE(depth);
        {
          MoverScene1661 scene;
          // Until this lets go, no new channel gets ready.
          TestHelpers::PoolBlocker worker;
          REQUIRE(worker.Park());
          std::array<YSE::channel, 3> fresh;
          for (int i = 0; i < depth; ++i)
            fresh[(std::size_t)i].create("fresh1661",
                                         i == 0 ? YSE::ChannelFX() : fresh[(std::size_t)i - 1]);
          YSE::channel& target = fresh[(std::size_t)depth - 1];
          if (isSound)
            scene.sound->moveTo(target);
          else
            scene.from->moveTo(target);

          scene.tick(20);
          CHECK(scene.gaps == 0);
          CHECK(YSE::ChannelMusic().getPeakLinearPost() > 0.f);
          worker.Unpark();
          CHECK(scene.endsOn(YSE::ChannelFX()));
          CHECK(target.getPeakLinearPost() > 0.f);
          CHECK((scene.from->getPeakLinearPost() > 0.f) == !isSound);
          CHECK(scene.gaps == 0);

          // Without anything that holds the pool, as a host does it.
          YSE::channel next;
          next.create("next1661", YSE::ChannelVoice());
          if (isSound)
            scene.sound->moveTo(next);
          else
            scene.from->moveTo(next);
          CHECK(scene.endsOn(YSE::ChannelVoice()));
          CHECK(scene.gaps == 0);
        }
        CHECK(channelsBackTo1652(6));
      }
    }
    YSE::System().close();
  }

  // What else can happen while the move waits (issue #1661).
  TEST_CASE("lifecycle: a move that waits for a new channel follows the calls after it "
            "(issue #1661)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    enum Event {
      TARGET_GONE,
      TARGET_MOVES,
      TARGET_MOVES_TO_NEW,
      MOVED_AGAIN,
      MOVED_BACK,
      OLD_PARENT_GONE,
      MOVER_GONE,
      ALL_GONE,
      EVENTS
    };
    for (const bool isSound : {true, false}) {
      for (int event = 0; event < EVENTS; ++event) {
        // Whether the audio thread has read the move already.
        for (const bool waits : {false, true}) {
          CAPTURE(isSound);
          CAPTURE(event);
          CAPTURE(waits);
          {
            MoverScene1661 scene;
            YSE::channel other;
            TestHelpers::PoolBlocker worker;
            REQUIRE(worker.Park());
            auto target = std::make_unique<YSE::channel>();
            // For a channel, below itself at first: then the move waits for that too.
            target->create("target1661", isSound ? YSE::ChannelFX() : *scene.from);
            if (!isSound) target->moveTo(YSE::ChannelFX());
            const auto moveTo = [&](YSE::channel& ch) {
              if (isSound)
                scene.sound->moveTo(ch);
              else
                scene.from->moveTo(ch);
            };
            moveTo(*target);
            if (waits) scene.tick(5);

            YSE::channel* end = &YSE::ChannelFX();
            // Whether it ends there without the new channel.
            bool atOnce = false;
            switch (event) {
            case TARGET_GONE:
              target.reset();
              break;
            case TARGET_MOVES:
              target->moveTo(YSE::ChannelVoice());
              end = &YSE::ChannelVoice();
              break;
            case TARGET_MOVES_TO_NEW:
              other.create("other1661", YSE::ChannelVoice());
              target->moveTo(other);
              end = &YSE::ChannelVoice();
              break;
            case MOVED_AGAIN:
              moveTo(YSE::ChannelGui());
              end = &YSE::ChannelGui();
              atOnce = true;
              break;
            case MOVED_BACK:
              moveTo(isSound ? *scene.from : *scene.holder);
              end = &YSE::ChannelMusic();
              atOnce = true;
              break;
            case OLD_PARENT_GONE:
              if (isSound) scene.from.reset();
              scene.holder.reset();
              break;
            case MOVER_GONE:
              // A sound that is destroyed is not heard any more.
              if (!isSound) scene.from.reset();
              break;
            case ALL_GONE:
              scene.from.reset();
              scene.holder.reset();
              target.reset();
              break;
            default:
              break;
            }
            scene.tick(3);
            if (atOnce) {
              CHECK(end->getPeakLinearPost() > 0.f);
            } else {
              CHECK(YSE::ChannelMusic().getPeakLinearPost() > 0.f);
            }
            scene.tick(10);
            CHECK(scene.gaps == 0);
            worker.Unpark();
            CHECK(scene.endsOn(*end));
            settle1658();
            CHECK(end->getPeakLinearPost() > 0.f);
            CHECK(scene.gaps == 0);
          }
          // Nothing waits for a channel, or keeps one, any more.
          CHECK(channelsBackTo1652(6));
        }
      }
    }
    YSE::System().close();
  }

  // The sound goes, or the session does, while the move waits (issue #1661).
  TEST_CASE("lifecycle: a move that waits for a new channel ends with the sound or the session "
            "(issue #1661)") {
    for (const bool isSound : {true, false}) {
      for (const bool close : {false, true}) {
        CAPTURE(isSound);
        CAPTURE(close);
        YSE::System().close(); // normalize to a closed engine
        if (!YSE::System().initOffline()) return; // no offline device on this host
        REQUIRE(channelsBackTo1652(6)); // the pre-built ones
        {
          MoverScene1661 scene;
          TestHelpers::PoolBlocker worker;
          REQUIRE(worker.Park());
          YSE::channel target;
          target.create("target1661", YSE::ChannelFX());
          if (isSound)
            scene.sound->moveTo(target);
          else
            scene.from->moveTo(target);
          scene.tick(5);
          if (close) {
            TestHelpers::closeDroppingJobs(worker);
            CHECK_FALSE(target.isValid());
            CHECK_FALSE(scene.from->isValid());
          } else {
            scene.sound.reset();
            for (int i = 0; i < 20; ++i)
              tick1652();
            CHECK(YSE::ChannelMaster().getPeakLinearPost() == 0.f);
          }
        } // the target goes first
        if (!close) CHECK(channelsBackTo1652(6));
      }
    }
    YSE::System().close();
  }

  // What is silent does not wait, so what plays next is never heard where it was before
  // (issue #1661).
  TEST_CASE("lifecycle: what is silent moves to a new channel at once (issue #1661)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    REQUIRE(channelsBackTo1652(6)); // the pre-built ones

    for (const bool isSound : {true, false}) {
      CAPTURE(isSound);
      {
        MoverScene1661 scene;
        YSE::channel empty;
        empty.create("empty1661", YSE::ChannelVoice());
        settle1658();
        if (isSound) {
          scene.sound->stop();
          for (int i = 0; i < 5; ++i)
            tick1652();
          REQUIRE(YSE::ChannelMaster().getPeakLinearPost() == 0.f);
        }

        TestHelpers::PoolBlocker worker;
        REQUIRE(worker.Park());
        YSE::channel target;
        target.create("target1661", YSE::ChannelFX());
        if (isSound) {
          scene.sound->moveTo(target);
          scene.sound->play();
        } else {
          empty.moveTo(target);
          tick1652();
          scene.sound->moveTo(empty); // this one plays, so it waits for both
        }
        bool astray = false;
        const auto tick = [&] {
          tick1652();
          if ((isSound ? YSE::ChannelMusic() : YSE::ChannelVoice()).getPeakLinearPost() > 0.f)
            astray = true;
          if (!isSound && YSE::ChannelMaster().getPeakLinearPost() == 0.f) ++scene.gaps;
        };
        for (int i = 0; i < 20; ++i)
          tick();
        worker.Unpark();
        CHECK(TestHelpers::pacedPump(
            3000, [] { return YSE::ChannelFX().getPeakLinearPost() > 0.f; }, tick, 1));
        CHECK_FALSE(astray);
        CHECK(scene.gaps == 0);
      }
      CHECK(channelsBackTo1652(6));
    }
    YSE::System().close();
  }

  // Regression test for issue #1680: an offline render did not wait for the background
  // pool, so the block in which something new started depended on the speed of the machine.
  TEST_CASE("lifecycle: an offline render starts what is new in the next block (issue #1680)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host

    const std::string file = (TestHelpers::tempRoot() / "yse_new_1680.wav").string();
    REQUIRE(TestHelpers::WavWithLoops(file, 1, 48000, 48000, 60, 0, {}));
    enum Source { DSP_SOURCE, BUFFER, LOADED, STREAMED, SYNTH, SOURCES };
    for (int kind = 0; kind < SOURCES; ++kind) {
      CAPTURE(kind);
      ConstantSource1652 source;
      YSE::DSP::buffer buffer(YSE::SAMPLERATE);
      buffer = 0.5f;
      YSE::SYNTH::sineVoice voice;
      YSE::synth synth;
      YSE::channel parent;
      YSE::channel channel;
      YSE::sound sound;

      // Long enough for many blocks without the wait.
      const TestHelpers::PoolDelay delay(std::chrono::milliseconds(20));
      parent.create("parent1680", YSE::ChannelFX());
      channel.create("channel1680", parent);
      switch (kind) {
      case DSP_SOURCE:
        sound.create(source, &channel);
        break;
      case BUFFER:
        sound.create(buffer, &channel);
        break;
      case LOADED:
      case STREAMED:
        sound.create(file.c_str(), &channel, false, 1.f, kind == STREAMED);
        break;
      default:
        synth.create().addVoices(voice, 4);
        sound.create(synth, &channel);
        synth.noteOn(1, 69, 1.f);
        break;
      }
      REQUIRE(sound.isValid());
      sound.relative(true);
      sound.play();

      YSE::System().update();
      YSE::System().renderOffline(1);
      CHECK(channel.getPeakLinearPost() > 0.f);
    }
    YSE::System().close();
  }

  // The render waits for a file that cannot be read too. The sound was then set up again
  // and again, and stayed in memory (issue #1680).
  TEST_CASE("lifecycle: an offline render lets go of a sound that does not load (issue #1680)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    const std::string file = (TestHelpers::tempRoot() / "yse_no_audio_1680.wav").string();
    std::ofstream(file) << "this is not audio";
    const auto count = [] { return YSE::SOUND::Manager().implementationCount(); };
    const auto tick = [] {
      YSE::System().update();
      YSE::System().renderOffline(1);
    };
    REQUIRE(count() == 0);
    for (const bool streaming : {false, true}) {
      CAPTURE(streaming);
      {
        YSE::sound sound;
        sound.create(file.c_str(), nullptr, false, 1.f, streaming);
        sound.play();
        for (int i = 0; i < 4; ++i)
          tick();
        CHECK_FALSE(sound.isPlaying());
      }
      CHECK(TestHelpers::pacedPump(3000, [&count] { return count() == 0; }, tick, 1));
    }
    YSE::System().close();
  }

  // Regression test for issue #1683: an offline render did not wait for what a stream
  // reads. After a time() or restart() it was silent until the background pool had read
  // from there, and it dropped out when that was slower than the render.
  TEST_CASE("lifecycle: an offline render waits for a stream that starts at a position or jumps "
            "(issue #1683)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host

    // No two places of the file sound the same, and none is silent.
    constexpr int kFrames = 60000;
    const std::string file = (TestHelpers::tempRoot() / "yse_stream_1683.wav").string();
    {
      std::vector<Flt> wave(kFrames);
      for (std::uint32_t n = 0; n < kFrames; ++n)
        wave[n] = 0.25f + static_cast<Flt>((n * 2654435761u) >> 16) / 131072.f;
      SndfileHandle h(file, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                      static_cast<int>(YSE::SAMPLERATE));
      REQUIRE(h.writef(wave.data(), kFrames) == kFrames);
    }

    struct Recorder : YSE::DSP::dspObject {
      std::vector<Flt> heard;
      void create() override {}
      void process(MULTICHANNELBUFFER& buffer) override {
        const Flt* const from = buffer[0].getPtr();
        heard.insert(heard.end(), from, from + buffer[0].getLength());
      }
    };

    // Fast, so that the stream needs a new buffer every 43 blocks.
    constexpr int kLoopOff = 200;
    constexpr int kBlocks = 400;
    const auto render = [&file](int slow) {
      Recorder out;
      YSE::channel channel;
      YSE::sound sound;
      channel.create("stream1683", YSE::ChannelMaster());
      channel.setDSP(&out);
      sound.create(file.c_str(), &channel, true, 1.f, true);
      REQUIRE(sound.isValid());
      sound.relative(true);
      sound.doppler(false);
      sound.speed(8.f);
      std::optional<TestHelpers::PoolDelay> delay;
      for (int b = 0; b < kBlocks; ++b) {
        // What the stream asks for after this has to wait.
        if (slow > 0 && b % 10 == 0) delay.emplace(std::chrono::milliseconds(slow));
        if (b == 0) {
          sound.time(30000.f);
          sound.play();
        }
        if (b == 20) sound.time(50000.f);
        if (b == 40) sound.restart();
        if (b == 60) sound.time(10000.f);
        if (b == 61) sound.time(20000.f); // the first jump has only just been made
        if (b == kLoopOff) sound.looping(false);
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      CHECK(sound.isStopped());
      channel.setDSP(nullptr);
      return out.heard;
    };

    const std::vector<Flt> reference = render(0);
    REQUIRE(reference.size() == static_cast<std::size_t>(kBlocks) * YSE::STANDARD_BUFFERSIZE);
    int silent = 0;
    for (int b = 0; b < kLoopOff; ++b) {
      const auto from = reference.begin() +
                        static_cast<std::ptrdiff_t>(b) * static_cast<int>(YSE::STANDARD_BUFFERSIZE);
      if (std::all_of(from, from + YSE::STANDARD_BUFFERSIZE, [](Flt s) { return s == 0.f; }))
        ++silent;
    }
    CHECK(silent == 0);
    for (const int slow : {2, 10}) {
      CAPTURE(slow);
      const bool same = render(slow) == reference;
      CHECK(same);
    }
    YSE::System().close();
  }

  // The first tick of a session has no length, so it keeps the velocities there are.
  // That of the listener was the one it had when the session before closed.
  TEST_CASE("lifecycle: a new session starts with a listener that stands still (issue #1681)") {
    YSE::System().close(); // normalize to a closed engine
    if (!YSE::System().initOffline()) return; // no offline device on this host
    const YSE::Pos before = YSE::Listener().pos();
    for (int i = 0; i < 4; ++i) {
      YSE::Listener().pos(YSE::Pos(0.f, 0.f, static_cast<Flt>(i)));
      YSE::System().update();
      YSE::System().renderOffline(1);
    }
    REQUIRE(YSE::Listener().vel().z > 100.f);
    YSE::System().close();

    REQUIRE(YSE::System().initOffline());
    {
      YSE::DSP::buffer buffer(YSE::SAMPLERATE);
      buffer = 0.5f;
      YSE::sound sound;
      sound.create(buffer, nullptr, true);
      REQUIRE(sound.isValid());
      sound.pos(YSE::Pos(0.f, 0.f, 100.f));
      sound.play();
      for (int i = 0; i < 8; ++i) { // time() is as of the block before
        YSE::System().update();
        YSE::System().renderOffline(1);
        CHECK(sound.time() == static_cast<Flt>(i * static_cast<int>(YSE::STANDARD_BUFFERSIZE)));
      }
    }
    YSE::Listener().pos(before);
    YSE::System().close();
  }

} // TEST_SUITE("lifecycle")
