// Tests for the YSE reverb subsystem (YseEngine/internal/reverbDSP + YseEngine/reverb/).
//
// Coverage:
//   - reverbMessage construction and field accessors
//   - reverb interface default state (no engine required)
//   - reverb preset assignment via setPreset() (engine required)
//   - reverbDSP behavioral tests: bypass, impulse decay, dry/wet, stereo decorrelation
//   - reverb zone creation/destruction lifecycle (engine required)
//
// Engine-dependent tests guard on TestHelpers::engineInit().  If System().init()
// fails (e.g. no PortAudio host APIs in CI), those cases return without asserting.
//
// reverbDSP tests drive the Freeverb DSP object directly (no engine init needed).
// Since issue #326 the DSP object keeps all working state in the instance
// (the inner-loop globals are gone), so independent instances are genuinely
// independent — see the instance-independence case below.

#include <doctest/doctest.h>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring> // std::memset — dirties storage for the issue #263 regression test
#include <memory>
#include <new> // placement new — construct reverb over pre-dirtied memory
#include <thread>
#include <type_traits>
// Channel headers must precede reverbManager.h because the manager references
// CHANNEL::implementationObject without a forward declaration.
// types.hpp defines Bool/Flt/UInt etc. needed by channelMessage.h.
// channelMessage.h must come before channelImplementation.h so that lfQueue<messageObject>
// can be fully instantiated (messageObject is only forward-declared in channel.hpp).
#include "headers/types.hpp"
#include "channel/channelMessage.h"
#include "channel/channelImplementation.h"
#include "reverb/reverbInterface.hpp"
#include "reverb/reverbMessage.h"
#include "reverb/reverbManager.h"
#include "internal/reverbDSP.h"
#include "internal/time.h"
#include "listener.hpp"
#include "implementations/listenerImplementation.h"
#include "channel/channelInterface.hpp"
#include "channel/channelManager.h"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"
#include "support/audio_helpers.hpp"
#include "headers/defines.hpp" // MULTICHANNELBUFFER macro

TEST_SUITE("reverb") {

  // ─── reverbMessage: construction and field accessors ─────────────────────────

  TEST_CASE("reverbMessage: POSITION stores vec3 values") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::POSITION;
    m.vecValue[0] = 1.0f;
    m.vecValue[1] = 2.0f;
    m.vecValue[2] = 3.0f;
    CHECK(m.ID == YSE::REVERB::POSITION);
    CHECK(m.vecValue[0] == doctest::Approx(1.0f));
    CHECK(m.vecValue[1] == doctest::Approx(2.0f));
    CHECK(m.vecValue[2] == doctest::Approx(3.0f));
  }

  TEST_CASE("reverbMessage: SIZE stores float value") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::SIZE;
    m.floatValue = 5.0f;
    CHECK(m.ID == YSE::REVERB::SIZE);
    CHECK(m.floatValue == doctest::Approx(5.0f));
  }

  TEST_CASE("reverbMessage: ROLLOFF stores float value") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::ROLLOFF;
    m.floatValue = 0.8f;
    CHECK(m.ID == YSE::REVERB::ROLLOFF);
    CHECK(m.floatValue == doctest::Approx(0.8f));
  }

  TEST_CASE("reverbMessage: ACTIVE stores bool value") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::ACTIVE;
    m.boolValue = true;
    CHECK(m.ID == YSE::REVERB::ACTIVE);
    CHECK(m.boolValue == true);
  }

  TEST_CASE("reverbMessage: ROOMSIZE stores float value") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::ROOMSIZE;
    m.floatValue = 0.7f;
    CHECK(m.ID == YSE::REVERB::ROOMSIZE);
    CHECK(m.floatValue == doctest::Approx(0.7f));
  }

  TEST_CASE("reverbMessage: DAMP stores float value") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::DAMP;
    m.floatValue = 0.4f;
    CHECK(m.ID == YSE::REVERB::DAMP);
    CHECK(m.floatValue == doctest::Approx(0.4f));
  }

  TEST_CASE("reverbMessage: DRY_WET stores dry and wet in vec pair") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::DRY_WET;
    m.vecValue[0] = 0.6f; // dry
    m.vecValue[1] = 0.4f; // wet
    CHECK(m.ID == YSE::REVERB::DRY_WET);
    CHECK(m.vecValue[0] == doctest::Approx(0.6f));
    CHECK(m.vecValue[1] == doctest::Approx(0.4f));
  }

  TEST_CASE("reverbMessage: MODULATION stores frequency and width") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::MODULATION;
    m.vecValue[0] = 3.5f; // frequency
    m.vecValue[1] = 20.0f; // width
    CHECK(m.ID == YSE::REVERB::MODULATION);
    CHECK(m.vecValue[0] == doctest::Approx(3.5f));
    CHECK(m.vecValue[1] == doctest::Approx(20.0f));
  }

  TEST_CASE("reverbMessage: REFLECTION stores index, time, and gain") {
    YSE::REVERB::messageObject m;
    m.ID = YSE::REVERB::REFLECTION;
    m.vecValue[0] = 2.0f; // reflection index
    m.vecValue[1] = 150.0f; // time
    m.vecValue[2] = 0.5f; // gain
    CHECK(m.ID == YSE::REVERB::REFLECTION);
    CHECK(m.vecValue[0] == doctest::Approx(2.0f));
    CHECK(m.vecValue[1] == doctest::Approx(150.0f));
    CHECK(m.vecValue[2] == doctest::Approx(0.5f));
  }

  TEST_CASE("reverbMessage: MESSAGE IDs are all distinct") {
    CHECK(YSE::REVERB::POSITION != YSE::REVERB::SIZE);
    CHECK(YSE::REVERB::SIZE != YSE::REVERB::ROLLOFF);
    CHECK(YSE::REVERB::ROLLOFF != YSE::REVERB::ACTIVE);
    CHECK(YSE::REVERB::ACTIVE != YSE::REVERB::ROOMSIZE);
    CHECK(YSE::REVERB::ROOMSIZE != YSE::REVERB::DAMP);
    CHECK(YSE::REVERB::DAMP != YSE::REVERB::DRY_WET);
    CHECK(YSE::REVERB::DRY_WET != YSE::REVERB::MODULATION);
    CHECK(YSE::REVERB::MODULATION != YSE::REVERB::REFLECTION);
  }

  // ─── reverb copy semantics (issue #192) ──────────────────────────────────────

  TEST_CASE("reverb: copy-assignment is deleted (issue #192)") {
    // A reverb owns a raw pimpl the engine tracks by interface identity.
    // Copy-assigning default-copies pimpl, aliasing two interfaces onto one
    // implementation — which the manager used to do on the audio thread
    // (`calculatedValues = globalReverb`), turning the impl's SPSC message
    // queue into a dual-producer queue. Copy-assignment must stay deleted so
    // this cannot recur. (This is also enforced at compile time: reinstating
    // the assignment would fail the static_assert below.)
    static_assert(!std::is_copy_assignable<YSE::reverb>::value,
                  "reverb must not be copy-assignable (issue #192)");
    CHECK_FALSE(std::is_copy_assignable<YSE::reverb>::value);
  }

  // ─── reverb interface default state (no engine required) ─────────────────────

  TEST_CASE("reverb: default-constructed reverb is not valid") {
    YSE::reverb r;
    CHECK_FALSE(r.isValid());
  }

  TEST_CASE("reverb: default is active") {
    YSE::reverb r;
    CHECK(r.getActive() == true);
  }

  TEST_CASE("reverb: default roomsize is 0.5") {
    YSE::reverb r;
    CHECK(r.getRoomSize() == doctest::Approx(0.5f));
  }

  TEST_CASE("reverb: default damping is 0.5") {
    YSE::reverb r;
    CHECK(r.getDamping() == doctest::Approx(0.5f));
  }

  TEST_CASE("reverb: default wet is 0.5") {
    YSE::reverb r;
    CHECK(r.getWet() == doctest::Approx(0.5f));
  }

  TEST_CASE("reverb: default dry is 0.5") {
    YSE::reverb r;
    CHECK(r.getDry() == doctest::Approx(0.5f));
  }

  TEST_CASE("reverb: constructor initialises size and rolloff to zero (issue #263)") {
    // The constructor must initialise `size` and `rolloff`; before the fix
    // they were left out of the initialiser list, so getSize()/getRollOff()
    // (and the setSize()/setRollOff() `if (size != value)` guards) read
    // indeterminate memory.
    //
    // A plain stack-local reverb is an unreliable regression test: the stack
    // slot is often already zero, so the uninitialised read masquerades as a
    // pass. Instead we placement-new the object over a buffer pre-filled with
    // non-zero bytes (0xFF, which reads back as a NaN when interpreted as a
    // float). If the constructor leaves size/rolloff untouched, the getters
    // return that NaN and the checks fail; the fix zero-initialises both.
    alignas(YSE::reverb) unsigned char storage[sizeof(YSE::reverb)];
    std::memset(storage, 0xFF, sizeof(storage));
    YSE::reverb* r = new (storage) YSE::reverb();
    CHECK(r->getSize() == doctest::Approx(0.0f));
    CHECK(r->getRollOff() == doctest::Approx(0.0f));
    // No create() was called, so pimpl is null and ~reverb() is trivial-safe.
    r->~reverb();
  }

  TEST_CASE("reverb: default modulation frequency and width are zero") {
    YSE::reverb r;
    CHECK(r.getModulationFrequency() == doctest::Approx(0.0f));
    CHECK(r.getModulationWidth() == doctest::Approx(0.0f));
  }

  TEST_CASE("reverb: default position is origin") {
    YSE::reverb r;
    YSE::Pos p = r.getPosition();
    CHECK(p.x == doctest::Approx(0.0f));
    CHECK(p.y == doctest::Approx(0.0f));
    CHECK(p.z == doctest::Approx(0.0f));
  }

  // ─── reverb interface preset assignment (engine required) ─────────────────────
  // setPreset() calls setRoomSize()/setDamping() etc., which dereference pimpl.
  // All preset tests therefore require create() to be called first.

  TEST_CASE("reverb: creation and destruction does not crash") {
    if (!TestHelpers::engineInit()) return;
    {
      YSE::reverb r;
      r.create();
      CHECK(r.isValid());
    } // ~reverb() fires here
  }

  TEST_CASE("reverb: isValid is true after create") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb r;
    r.create();
    CHECK(r.isValid());
  }

  TEST_CASE("reverb: REVERB_OFF sets dry=1, wet=0, roomsize=0, damp=0") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb r;
    r.create();
    r.setPreset(YSE::REVERB_OFF);
    CHECK(r.getRoomSize() == doctest::Approx(0.0f));
    CHECK(r.getDamping() == doctest::Approx(0.0f));
    CHECK(r.getWet() == doctest::Approx(0.0f));
    CHECK(r.getDry() == doctest::Approx(1.0f));
  }

  TEST_CASE("reverb: REVERB_GENERIC sets mid-range parameters") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb r;
    r.create();
    r.setPreset(YSE::REVERB_GENERIC);
    CHECK(r.getRoomSize() == doctest::Approx(0.5f));
    CHECK(r.getDamping() == doctest::Approx(0.5f));
    CHECK(r.getWet() == doctest::Approx(0.4f));
    CHECK(r.getDry() == doctest::Approx(0.6f));
  }

  TEST_CASE("reverb: REVERB_ROOM sets expected parameters") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb r;
    r.create();
    r.setPreset(YSE::REVERB_ROOM);
    CHECK(r.getRoomSize() == doctest::Approx(0.3f));
    CHECK(r.getDamping() == doctest::Approx(0.8f));
    CHECK(r.getWet() == doctest::Approx(0.3f));
    CHECK(r.getDry() == doctest::Approx(0.7f));
  }

  TEST_CASE("reverb: REVERB_HALL sets expected parameters") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb r;
    r.create();
    r.setPreset(YSE::REVERB_HALL);
    CHECK(r.getRoomSize() == doctest::Approx(0.7f));
    CHECK(r.getDamping() == doctest::Approx(0.4f));
    CHECK(r.getWet() == doctest::Approx(0.5f));
    CHECK(r.getDry() == doctest::Approx(0.5f));
  }

  TEST_CASE("reverb: REVERB_CAVE sets roomsize to 1.0 and high wet") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb r;
    r.create();
    r.setPreset(YSE::REVERB_CAVE);
    CHECK(r.getRoomSize() == doctest::Approx(1.0f));
    CHECK(r.getWet() == doctest::Approx(0.7f));
    CHECK(r.getDry() == doctest::Approx(0.3f));
  }

  TEST_CASE("reverb: REVERB_SEWERPIPE sets modulation frequency and width") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb r;
    r.create();
    r.setPreset(YSE::REVERB_SEWERPIPE);
    CHECK(r.getModulationFrequency() == doctest::Approx(3.5f));
    CHECK(r.getModulationWidth() == doctest::Approx(20.0f));
  }

  TEST_CASE("reverb: Manager global reverb is active after engine init") {
    if (!TestHelpers::engineInit()) return;
    YSE::reverb& gr = YSE::REVERB::Manager().getGlobalReverb();
    CHECK(gr.getActive() == true);
  }

  // Regression for issue #1341. channel::attachReverb() left the reverb
  // holding a raw pointer to the channel, and destroying the channel never
  // cleared it: a channel created later at the same address inherited the
  // reverb. Address reuse is heap-layout luck, so the oracle reads the pointer:
  // once the channel's impl is freed, the reverb sits on no channel.
  // Verified fail-without-fix: the pointer still held the freed channel.
  TEST_CASE("reverb: destroying the channel it is attached to detaches it (#1341)") {
    if (!TestHelpers::engineInit()) return;
    const auto tick = [] {
      YSE::INTERNAL::Time().update();
      YSE::CHANNEL::Manager().update();
    };
    const auto& mgr = YSE::REVERB::Manager();
    const YSE::CHANNEL::implementationObject* before = mgr.attachedChannel();

    auto ch = std::make_unique<YSE::channel>();
    ch->create("reverb1341", YSE::ChannelMaster());
    ch->attachReverb();
    TestHelpers::pacedPump(
        5000, [&] { return mgr.attachedChannel() != nullptr && mgr.attachedChannel() != before; },
        tick, 2);
    REQUIRE(mgr.attachedChannel() != nullptr);
    REQUIRE(mgr.attachedChannel() != before);

    const std::size_t count = YSE::CHANNEL::Manager().implementationCount();
    ch.reset();
    TestHelpers::pacedPump(
        5000, [&] { return YSE::CHANNEL::Manager().implementationCount() < count; }, tick, 2);
    CHECK(YSE::CHANNEL::Manager().implementationCount() < count);
    CHECK(mgr.attachedChannel() == nullptr);
  }

  // Regression for issue #1647. In the rolloff of a zone the manager mixes the
  // zone with the global reverb, but it added the gain of the global reflections
  // to the reflection times. The times then went towards 0 on the way out.
  TEST_CASE("reverb: the rolloff of a zone mixes in the global reflection times (#1647)") {
    if (!TestHelpers::engineInit()) return;
    auto& mgr = YSE::REVERB::Manager();
    YSE::reverb& global = mgr.getGlobalReverb();

    const auto listenAt = [&](float x) {
      YSE::Listener().pos(YSE::Pos(x, 0.f, 0.f));
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      YSE::INTERNAL::Time().update();
      YSE::INTERNAL::ListenerImpl().update();
      mgr.update();
    };

    const int globalTime[4] = {400, 800, 1200, 2000};
    const int zoneTime[4] = {200, 1000, 1200, 0};
    global.setActive(true);
    for (int i = 0; i < 4; ++i)
      global.setReflection(i, globalTime[i], 0.8f);

    {
      YSE::reverb zone;
      zone.create();
      zone.setPosition(YSE::Pos(100.f, 0.f, 0.f)).setSize(10.f).setRollOff(20.f);
      for (int i = 0; i < 4; ++i)
        zone.setReflection(i, zoneTime[i], 0.4f);

      // The part of the zone goes from 1 at 10 from its centre to 0 at 30.
      for (const float part : {1.f, 0.75f, 0.5f, 0.25f, 0.f}) {
        CAPTURE(part);
        listenAt(100.f + 10.f + 20.f * (1.f - part));
        for (int i = 0; i < 4; ++i) {
          CAPTURE(i);
          const float time = zoneTime[i] * part + globalTime[i] * (1.f - part);
          // Whole samples, cut off once for each reverb in the mix.
          CHECK(std::abs(mgr.effectiveReverb().getReflectionTime(i) - time) <= 2.f);
          CHECK(mgr.effectiveReverb().getReflectionGain(i) ==
                doctest::Approx(0.4f * part + 0.8f * (1.f - part)));
        }
      }
    }

    // The global reverb and the listener outlive this case.
    for (int i = 0; i < 4; ++i)
      global.setReflection(i, 0, 0.f);
    listenAt(0.f);
  }

  // Regression for issue #1650. The global reverb is in the manager's list at the
  // origin with size 0, so it counted as a zone for a listener exactly there.
  TEST_CASE("reverb: the global reverb is no zone for a listener at the origin (#1650)") {
    if (!TestHelpers::engineInit()) return;
    auto& mgr = YSE::REVERB::Manager();
    YSE::reverb& global = mgr.getGlobalReverb();

    const auto timeAt = [&](float x) {
      YSE::Listener().pos(YSE::Pos(x, 0.f, 0.f));
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      YSE::INTERNAL::Time().update();
      YSE::INTERNAL::ListenerImpl().update();
      mgr.update();
      return mgr.effectiveReverb().getReflectionTime(0);
    };

    global.setActive(true);
    global.setReflection(0, 400, 0.8f);

    {
      YSE::reverb zone;
      zone.create();
      zone.setPosition(YSE::Pos(20.f, 0.f, 0.f)).setRollOff(20.f);
      zone.setReflection(0, 200, 0.4f);

      for (const float x : {0.f, 0.01f}) {
        CAPTURE(x);
        // In the zone: the zone only.
        zone.setSize(30.f);
        CHECK(timeAt(x) == 200);
        CHECK(mgr.effectiveReverb().getReflectionGain(0) == doctest::Approx(0.4f));

        // Halfway the rolloff: half of each.
        zone.setSize(10.f);
        CHECK(std::abs(timeAt(x) - 300) <= 2);
        CHECK(mgr.effectiveReverb().getReflectionGain(0) == doctest::Approx(0.6f).epsilon(0.01));
      }
    }

    // Without a zone the global reverb is still all there is.
    CHECK(timeAt(0.f) == 400);

    // The global reverb outlives this case.
    global.setReflection(0, 0, 0.f);
    timeAt(0.f);
  }

  // ─── reverbDSP behavioral tests (no engine required) ─────────────────────────
  //
  // These tests instantiate reverbDSP directly and call process() with a
  // MULTICHANNELBUFFER (= std::vector<DSP::buffer>).  Faders inside reverbDSP
  // interpolate from 0 to their target over ~344 update() calls.  To avoid
  // long settling loops, we use lint::set(target(), 0) — which is immediate —
  // to snap faders to their constructor-set targets before testing.

  namespace {

    // Snap all five faders to their current targets with zero interpolation steps.
    void settleFaders(YSE::INTERNAL::reverbDSP& verb) {
      verb._wetFader.set(verb._wetFader.target(), 0);
      verb._dryFader.set(verb._dryFader.target(), 0);
      verb._widthFader.set(verb._widthFader.target(), 0);
      verb._roomsizeFader.set(verb._roomsizeFader.target(), 0);
      verb._dampFader.set(verb._dampFader.target(), 0);
    }

    // Mean energy (mean of squared samples) across channel 0 of a MULTICHANNELBUFFER.
    float chanEnergy(MULTICHANNELBUFFER& buf) {
      float rms = TestHelpers::measureRms(buf[0]);
      return rms * rms;
    }

    // Mean energy across channel 1.
    float chanEnergy1(MULTICHANNELBUFFER& buf) {
      float rms = TestHelpers::measureRms(buf[1]);
      return rms * rms;
    }

    // Process n zero blocks through verb (1-channel), discarding output.
    // silence[0] is zeroed on every iteration because process() overwrites it with
    // the reverb output; reusing the modified buffer would create positive feedback.
    void drainBlocks(YSE::INTERNAL::reverbDSP& verb, int n) {
      MULTICHANNELBUFFER silence(1);
      for (int i = 0; i < n; ++i) {
        silence[0] = 0.0f;
        verb.process(silence);
      }
    }

  } // namespace

  TEST_CASE("reverbDSP: bypass leaves buffer unchanged") {
    YSE::INTERNAL::reverbDSP verb;
    verb.channels(1);
    verb.bypass(true);

    MULTICHANNELBUFFER buf(1);
    buf[0] = 0.5f;
    verb.process(buf);

    float* ptr = buf[0].getPtr();
    for (unsigned i = 0; i < buf[0].getLength(); ++i)
      CHECK(ptr[i] == doctest::Approx(0.5f));
  }

  TEST_CASE("reverbDSP: empty channel list leaves buffer unchanged") {
    YSE::INTERNAL::reverbDSP verb;
    // channels() not called — verb.channel.empty() == true
    verb.bypass(false);

    MULTICHANNELBUFFER buf(1);
    buf[0] = 0.3f;
    verb.process(buf);

    float* ptr = buf[0].getPtr();
    for (unsigned i = 0; i < buf[0].getLength(); ++i)
      CHECK(ptr[i] == doctest::Approx(0.3f));
  }

  TEST_CASE("reverbDSP: bypass getter/setter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    CHECK(verb.bypass() == false);
    verb.bypass(true);
    CHECK(verb.bypass() == true);
    verb.bypass(false);
    CHECK(verb.bypass() == false);
  }

  TEST_CASE("reverbDSP: freeze getter/setter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    CHECK(verb.freeze() == false);
    verb.freeze(true);
    CHECK(verb.freeze() == true);
    verb.freeze(false);
    CHECK(verb.freeze() == false);
  }

  TEST_CASE("reverbDSP: combFeedback getter/setter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    verb.combFeedback(0.8f);
    CHECK(verb.combFeedback() == doctest::Approx(0.8f));
  }

  TEST_CASE("reverbDSP: instances hold independent state (issue #326)") {
    // The comb/allpass feedback and damping coefficients used to be file-scope
    // globals, shared by every reverbDSP in the process. With the morphing
    // reverb module (issue #326) several instances can exist — the manager's
    // global one plus channel inserts — so this state must be per-instance.
    // Pre-fix, the second instance's setters overwrote the first's values.
    YSE::INTERNAL::reverbDSP verbA;
    YSE::INTERNAL::reverbDSP verbB;

    verbA.combFeedback(0.9f);
    verbB.combFeedback(0.1f);
    CHECK(verbA.combFeedback() == doctest::Approx(0.9f));
    CHECK(verbB.combFeedback() == doctest::Approx(0.1f));

    verbA.allpassFeedback(0.7f);
    verbB.allpassFeedback(0.2f);
    CHECK(verbA.allpassFeedback() == doctest::Approx(0.7f));
    CHECK(verbB.allpassFeedback() == doctest::Approx(0.2f));
  }

  TEST_CASE("reverbDSP: allpassFeedback getter/setter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    verb.allpassFeedback(0.6f);
    CHECK(verb.allpassFeedback() == doctest::Approx(0.6f));
  }

  TEST_CASE("reverbDSP: roomSize setter/getter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    verb.roomSize(0.7f);
    // Snap fader to its new target so the getter reads the settled value.
    verb._roomsizeFader.set(verb._roomsizeFader.target(), 0);
    CHECK(verb.roomSize() == doctest::Approx(0.7f).epsilon(0.01f));
  }

  TEST_CASE("reverbDSP: damp setter/getter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    verb.damp(0.3f);
    verb._dampFader.set(verb._dampFader.target(), 0);
    CHECK(verb.damp() == doctest::Approx(0.3f).epsilon(0.01f));
  }

  TEST_CASE("reverbDSP: wet setter/getter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    verb.wet(0.8f);
    verb._wetFader.set(verb._wetFader.target(), 0);
    CHECK(verb.wet() == doctest::Approx(0.8f).epsilon(0.01f));
  }

  TEST_CASE("reverbDSP: dry setter/getter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    verb.dry(0.4f);
    verb._dryFader.set(verb._dryFader.target(), 0);
    CHECK(verb.dry() == doctest::Approx(0.4f).epsilon(0.01f));
  }

  // Each fader stopped up to one step past its value (issue #1548).
  TEST_CASE("reverbDSP: the faders end exactly at their values") {
    YSE::INTERNAL::reverbDSP verb;
    verb.channels(1);
    settleFaders(verb);
    verb.roomSize(0.7f).damp(0.3f).wet(0.8f).dry(0.4f).width(0.5f);
    // They take one second.
    drainBlocks(verb, static_cast<int>(YSE::SAMPLERATE / YSE::STANDARD_BUFFERSIZE) + 10);
    CHECK(verb._roomsizeFader() == verb._roomsizeFader.target());
    CHECK(verb._dampFader() == verb._dampFader.target());
    CHECK(verb._wetFader() == verb._wetFader.target());
    CHECK(verb._dryFader() == verb._dryFader.target());
    CHECK(verb._widthFader() == verb._widthFader.target());
  }

  TEST_CASE("reverbDSP: width setter/getter round-trip") {
    YSE::INTERNAL::reverbDSP verb;
    verb.width(0.5f);
    verb._widthFader.set(verb._widthFader.target(), 0);
    CHECK(verb.width() == doctest::Approx(0.5f).epsilon(0.01f));
  }

  TEST_CASE("reverbDSP: 100% dry passes input through unchanged") {
    // With _dryFader=1.0 (raw unity gain) and _wetFader=0.0 the wet path
    // contributes nothing (_wet1 = 0) and the buffer is multiplied by 1.0.
    YSE::INTERNAL::reverbDSP verb;
    verb.channels(1);
    verb.bypass(false);
    verb._dryFader.set(1.0f, 0); // raw=1.0 → buffer * 1.0 (no attenuation)
    verb._wetFader.set(0.0f, 0); // raw=0.0 → _wet1=0, no reverb tail added

    MULTICHANNELBUFFER buf(1);
    buf[0] = 0.5f;
    verb.process(buf);

    float* ptr = buf[0].getPtr();
    for (unsigned i = 0; i < buf[0].getLength(); ++i)
      CHECK(ptr[i] == doctest::Approx(0.5f).epsilon(1e-4f));
  }

  TEST_CASE("reverbDSP: impulse response produces non-zero reverb tail") {
    // Default constructor: wet target=1.0 (raw), dry target=0.0, width=1.0.
    // After settling, _wet1=1.0 so output is reverb tail only; input is zeroed.
    YSE::INTERNAL::reverbDSP verb;
    verb.channels(1);
    verb.bypass(false);
    settleFaders(verb);

    // Feed an impulse into the reverb.
    MULTICHANNELBUFFER impulse(1);
    impulse[0] = 0.0f;
    impulse[0].getPtr()[0] = 1.0f;
    verb.process(impulse);

    // Collect energy over blocks once the comb filters have started responding.
    // The shortest comb delay is ~1116 samples ≈ 9 blocks at STANDARD_BUFFERSIZE=128;
    // we start measuring from block 10 to avoid the silent pre-delay window.
    float tailEnergy = 0.0f;
    MULTICHANNELBUFFER silence(1);
    for (int i = 0; i < 60; ++i) {
      silence[0] = 0.0f; // reset each iteration — process() overwrites this buffer
      verb.process(silence);
      if (i >= 10) tailEnergy += chanEnergy(silence);
    }

    CHECK(tailEnergy > 0.0f);
  }

  TEST_CASE("reverbDSP: impulse response energy decays over time") {
    // Same setup as above — with settled faders (wet=1, dry=0) the output is
    // the reverb tail.  Its energy must decrease from early to late blocks.
    YSE::INTERNAL::reverbDSP verb;
    verb.channels(1);
    verb.bypass(false);
    settleFaders(verb);

    MULTICHANNELBUFFER impulse(1);
    impulse[0] = 0.0f;
    impulse[0].getPtr()[0] = 1.0f;
    verb.process(impulse);

    // Let the reverb build up past the pre-delay window.
    drainBlocks(verb, 15);

    // Measure energy over 40 blocks while the reverb is active.
    // silence[0] must be zeroed on every iteration: process() overwrites it with
    // the reverb output, and reusing that as input would create positive feedback.
    float earlyEnergy = 0.0f;
    MULTICHANNELBUFFER silence(1);
    for (int i = 0; i < 40; ++i) {
      silence[0] = 0.0f;
      verb.process(silence);
      earlyEnergy += chanEnergy(silence);
    }

    // Let the reverb decay substantially (combFeedback=0.84 → ~360 comb cycles
    // for 60 dB of decay; each cycle is ~1116 samples ≈ 9 blocks → ~3240 blocks).
    // We only wait 280 more blocks: enough to demonstrate clear decay without
    // making the test too slow.
    drainBlocks(verb, 280);

    // Measure energy over another 40 blocks — must be less than earlyEnergy.
    float lateEnergy = 0.0f;
    for (int i = 0; i < 40; ++i) {
      silence[0] = 0.0f;
      verb.process(silence);
      lateEnergy += chanEnergy(silence);
    }

    CHECK(lateEnergy < earlyEnergy);
  }

  TEST_CASE("reverbDSP: stereo channels produce decorrelated output") {
    // Each channel has its own comb-filter tunings, so after an impulse the L/R
    // outputs differ.
    YSE::INTERNAL::reverbDSP verb;
    verb.channels(2);
    verb.bypass(false);

    // Settle faders for the 2-channel case: the faders are shared, not per-channel.
    verb._wetFader.set(verb._wetFader.target(), 0);
    verb._dryFader.set(verb._dryFader.target(), 0);
    verb._widthFader.set(verb._widthFader.target(), 0);
    verb._roomsizeFader.set(verb._roomsizeFader.target(), 0);
    verb._dampFader.set(verb._dampFader.target(), 0);

    // Feed the same impulse to both channels.
    MULTICHANNELBUFFER impulse(2);
    impulse[0] = 0.0f;
    impulse[1] = 0.0f;
    impulse[0].getPtr()[0] = 1.0f;
    impulse[1].getPtr()[0] = 1.0f;
    verb.process(impulse);

    // Let comb filters build up past the pre-delay.
    for (int i = 0; i < 15; ++i) {
      MULTICHANNELBUFFER s(2);
      s[0] = 0.0f;
      s[1] = 0.0f;
      verb.process(s);
    }

    // Accumulate difference energy between L and R across 40 blocks.
    float diffEnergy = 0.0f;
    float leftEnergy = 0.0f;
    float rightEnergy = 0.0f;
    for (int i = 0; i < 40; ++i) {
      MULTICHANNELBUFFER s(2);
      s[0] = 0.0f;
      s[1] = 0.0f;
      verb.process(s);

      leftEnergy += chanEnergy(s);
      rightEnergy += chanEnergy1(s);

      float* l = s[0].getPtr();
      float* r = s[1].getPtr();
      unsigned len = s[0].getLength();
      for (unsigned k = 0; k < len; ++k) {
        float d = l[k] - r[k];
        diffEnergy += d * d;
      }
    }

    // Both channels must carry reverb energy.
    CHECK(leftEnergy > 0.0f);
    CHECK(rightEnergy > 0.0f);
    CHECK(diffEnergy > 0.0f);
  }

  // The offsets were drawn for each output on its own, so of the reverbs with 8
  // outputs almost half had two that played the same signal (issue #1679).
  TEST_CASE("reverbDSP: no two outputs share a tuning (#1679)") {
    using YSE::INTERNAL::reverbDSP;

    auto shared = [](reverbDSP& verb) {
      int count = 0;
      for (std::size_t a = 0; a < verb.channel.size(); ++a) {
        for (std::size_t b = a + 1; b < verb.channel.size(); ++b) {
          bool same = false;
          for (int i = 0; i < COMBS; ++i)
            same |= verb.channel[a].combTuning[i] == verb.channel[b].combTuning[i];
          for (int i = 0; i < APASS; ++i)
            same |= verb.channel[a].allTuning[i] == verb.channel[b].allTuning[i];
          count += same ? 1 : 0;
        }
      }
      return count;
    };

    int tunings = 0;
    int reflections = 0;
    // Each reverb starts at a random offset, so this meets all of them.
    for (int n = 0; n < 300; ++n) {
      reverbDSP verb;
      // The outputs can also come in parts, when the layout changes.
      verb.channels(n % 2 == 0 ? 8 : 2);
      verb.reserve(6);
      verb.channels(8);
      tunings += shared(verb);
      for (int a = 0; a < 8; ++a)
        for (int b = a + 1; b < 8; ++b)
          reflections += verb.channel[a].earlyOffset == verb.channel[b].earlyOffset ? 1 : 0;
    }
    CHECK(tunings == 0);
    CHECK(reflections == 0);

    // More outputs than there are offsets in the range.
    reverbDSP wide;
    wide.channels(64);
    CHECK(shared(wide) == 0);

    // At a low rate the tunings are closer together. The offset of an output
    // stays what it was.
    const int offset = wide.channel[1].tuningOffset;
    TestHelpers::ScopedSampleRate at16(16000);
    reverbDSP low;
    low.channels(8);
    CHECK(shared(low) == 0);
    wide.prepareSampleRate();
    CHECK(wide.channel[1].tuningOffset == offset);
    CHECK(wide.channel[1].combTuning[0] == static_cast<int>((1116 + offset) * (16000 / 44100.f)));
  }

} // TEST_SUITE("reverb")
