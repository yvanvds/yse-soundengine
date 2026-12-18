// Device / audio-IO layer tests (issue #418, part of the SonarCloud
// quality-gate epic #420): YseEngine/device/deviceInterface.cpp,
// YseEngine/device/deviceSetup.cpp, the headless-reachable half of
// YseEngine/device/portaudioDeviceManager.cpp, and YseEngine/internal/AudioTest.cpp.
//
// WHAT CI CAN AND CANNOT REACH
//
// .github/workflows/build.yml documents at length why a real audio stream
// cannot be opened on a GitHub Actions runner (no snd-aloop/snd-dummy in
// linux-modules-extra, a PulseAudio null sink stays invisible to PortAudio's
// ALSA backend, jackd2's dummy backend aborts on mlockall without CAP_IPC_LOCK).
// That constraint is about *opening a stream*. It is not about the code that
// runs before, around, and instead of one, which is what this file covers:
//
//   * deviceInterface.cpp / deviceSetup.cpp are pure descriptor plumbing with
//     no PortAudio call in them at all — fully testable with no hardware.
//   * portaudioDeviceManager.cpp's error and enumeration paths are reachable
//     precisely *because* the runner is headless: with PortAudio never
//     initialised (the offline engine skips Pa_Initialize on purpose, see
//     managerObject::init), Pa_GetDeviceCount returns paNotInitialized and
//     Pa_GetDefaultOutputDevice returns paNoDevice. Those are the branches the
//     tests below drive, deterministically, on a developer desktop *and* on CI.
//   * paCallback's mix-copy body needs no device either: it is a static
//     function taking the output buffer as an argument, so the test hands it
//     plain memory and drives it synchronously. Only Pa_OpenStream /
//     Pa_StartStream are genuinely out of reach, and everything gated behind
//     them (`open` / `started` true, the negotiated-latency cache, the ASIO
//     latency query) stays uncovered by design rather than by omission.
//
// No `sonar.coverage.exclusions` entry is added: nothing here turned out to be
// device-bound enough to need one.
//
// ISOLATION
//
// The suite runs in its own ctest process (Tests/CMakeLists.txt) for the same
// family of reasons as buscapi / channelcapi / sendstress: it drives
// System::initOffline() (process-global engine state), it mutates the
// process-global DEVICE::Manager() singleton (updateDeviceList clears the
// device list, close() resets the live-state atomics), and it calls paCallback
// on the test thread — which runs the manager update() functions that are
// single-threaded by contract (see Tests/support/null_device.hpp).
//
// That isolation is a *requirement*, not a convenience, and it is the one
// property here that no test can establish for itself (issue #717). The
// no-device branches below exist only while PortAudio has never been
// initialised, which is a property of the process: Pa_Initialize runs once, on
// the first init() that opens a device, and the only call that undoes it —
// managerObject::terminate() — is private and runs from the singleton's
// destructor at process exit. ensureOffline() can take the *stream* away, which
// is all initOffline() promises; it cannot take PortAudio away. So this suite
// and any suite that opens a device are mutually exclusive by construction, in
// both directions — see the mirror note in Tests/system/test_system_active_state.cpp.
// noDeviceReachable() below states that contract, one case asserts it, and the
// cases that depend on it skip with a message instead of failing on the symptom.
//
// DSP lifetime note: as in test_device.cpp, DSP source objects handed to
// sound::create() must outlive the test binary, so they are file-scope statics.

#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "support/log_sink_mutex.hpp"
#include "support/thread_names.hpp"
#include "support/timer_pacing.hpp"

#include "yse.hpp"

#include "channel/channelImplementation.h"
#include "channel/channelInterface.hpp"
// channelImplementation.h instantiates lfQueue<CHANNEL::messageObject>, which
// needs the message type complete by the end of the TU.
#include "channel/channelMessage.h"
#include "channel/channelManager.h"
#include "device/deviceInterface.hpp"
#include "device/deviceSetup.hpp"
#include "headers/constants.hpp"
#include "internal/threadName.h"
#include "log.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcher.hpp"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"

// DEVICE::Manager() returns a managerObject&, so every use of it below — even
// the backend-agnostic getMaster() inherited from deviceManager — needs the
// concrete manager complete. That class is declared per backend, so mirror
// YseEngine/internalHeaders.h and include whichever one this build selects
// rather than relying on the desktop include chain to drag it in (issue #622).
// PORTAUDIO_BACKEND is set for this TU by Tests/CMakeLists.txt on desktop;
// YSE_ANDROID comes from headers/defines.hpp via yse.hpp above.
#ifdef PORTAUDIO_BACKEND
#include "device/portaudioDeviceManager.h"
#endif

#if YSE_ANDROID
#include "device/androidDeviceManager.h"
#endif

namespace {

  // Init the offline engine once for the whole devicelayer process. Mirrors the
  // sendstress / capisurface suites' ensureOffline(); no audio hardware needed,
  // and initOffline() deliberately skips Pa_Initialize.
  bool ensureOffline() {
    static bool done = false;
    static bool ok = false;
    if (!done) {
      YSE::System().close(); // normalize regardless of starting state
      ok = YSE::System().initOffline();
      done = true;
    }
    return ok;
  }

  // Drive the engine to quiescence: update() flags the control-plane work,
  // renderOffline() runs the audio callback body, and the window between blocks
  // lets the single-threaded slow pool execute the queued setup() jobs. Offline
  // analogue of the channel suite's drainChannels(); copied from the sendstress
  // suite. The block count is what the pump is for, so it stays fixed; the
  // window is paced off the suite's reference timer rather than off the clock,
  // so a box that schedules the pool late gets a proportionally wider one
  // (issue #753).
  void pump(int iterations = 20) {
    for (int i = 0; i < iterations; ++i) {
      YSE::System().update();
      YSE::System().renderOffline(2);
      TestHelpers::paceWindow(2);
    }
  }

  // A fully populated descriptor. The engine's PortAudio enumerator is the only
  // other producer and it needs real hardware, so the tests build one by hand.
  // Every scalar field is set explicitly, so these cases assert on values they
  // wrote rather than on the constructor's defaults — those are the #565/#569
  // contract, covered by the placement-new case below and by the capisurface
  // suite through the C ABI.
  YSE::device makeDevice() {
    YSE::device d;
    d.setName("Test Output Device")
        .setTypeName("TestHost")
        .addOutputChannelName("out 1")
        .addOutputChannelName("out 2")
        .addOutputChannelName("out 3")
        .addInputChannelName("in 1")
        .addAvailableSampleRate(44100.0)
        .addAvailableSampleRate(48000.0)
        .addAvailableBufferSize(256)
        .addAvailableBufferSize(512)
        .setDefaultBufferSize(512)
        .setOutputLatency(128)
        .setInputLatency(64)
        .setID(7);
    return d;
  }

  // Constant, deliberately out-of-range source. Its only job is to keep
  // SOUND::Manager() non-empty so paCallback's doOnCallback() gate opens and
  // the mix-copy body below actually runs. File scope: the create() contract
  // requires the source to outlive every sound built from it.
  struct SteadySource : YSE::DSP::dspSourceObject {
    // The hand-rolled virtual destructor this used to carry is no longer
    // needed: DSP::dspSourceObject declares one itself as of #573.
    ~SteadySource() override = default;

    void process(YSE::SOUND_STATUS& intent) override {
      for (UInt c = 0; c < samples.size(); ++c) {
        float* p = samples[c].getPtr();
        const UInt len = samples[c].getLength();
        for (UInt i = 0; i < len; ++i)
          p[i] = 0.5f;
      }
      // Honour a stop request, the same way AudioTest.cpp's shepard does. This
      // used to force SS_PLAYING unconditionally, which made the `s.stop()` in
      // the paCallback case a no-op: the source kept mixing 0.5 into the master
      // for the whole process and masked the tone case at the end of the file
      // (issue #570).
      if (intent == YSE::SS_WANTSTOSTOP)
        intent = YSE::SS_STOPPED;
      else
        intent = YSE::SS_PLAYING;
    }
    void frequency(float) override {}
  };

  SteadySource g_steady;

  // Collects everything the engine logs while it is installed. The refusal
  // paths under test are only observable as a log line plus an absence of
  // state change, so the line is part of the contract, not decoration — a
  // silently ignored openDevice() call is what made issue #661's null
  // dereference look like "nothing happened" to begin with.
  //
  // Locked (#948): the engine serialises AddMessage() calls against each
  // other, not against this test reading the vector, and engine threads may
  // log while the sink is installed.
  class CapturingLog : public YSE::logHandler {
  public:
    void AddMessage(const std::string& message) override {
      const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
      messages.push_back(message);
    }
    bool contains(const std::string& fragment) const {
      return count(fragment) > 0;
    }
    int count(const std::string& fragment) const {
      const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
      int found = 0;
      for (const std::string& m : messages)
        if (m.find(fragment) != std::string::npos) found++;
      return found;
    }

  private:
    mutable TestHelpers::LogSinkMutex mutex; // not std::mutex: see log_sink_mutex.hpp (#1308)
    std::vector<std::string> messages;
  };

  // Installs a sink (and a level that lets warnings through) for one case, and
  // puts both back even if an assertion unwinds. Same shape as the logsafety
  // suite's ScopedSink; safe here because the devicelayer suite owns its
  // process (see the ISOLATION note at the top of this file).
  class ScopedSink {
  public:
    // The level is a parameter because not every refusal under test is a
    // warning: the offline-session gate on resume() logs at E_DEBUG, which
    // EL_WARNING drops (issue #719).
    explicit ScopedSink(YSE::logHandler* handler, YSE::ERROR_LEVEL level = YSE::EL_WARNING)
      : previousLevel(YSE::Log().getLevel()) {
      YSE::Log().setLevel(level);
      YSE::Log().setHandler(handler);
    }
    ~ScopedSink() {
      YSE::Log().setHandler(nullptr);
      YSE::Log().setLevel(previousLevel);
    }
    ScopedSink(const ScopedSink&) = delete;
    ScopedSink& operator=(const ScopedSink&) = delete;

  private:
    YSE::ERROR_LEVEL previousLevel;
  };

  // The suite's *process-level* precondition, asked rather than assumed
  // (issue #717).
  //
  // Several cases below drive branches that only exist while the engine can
  // reach no audio device at all: enumeration failing closed, openDevice()
  // refusing ahead of Pa_GetDeviceInfo, resume() finding no default output.
  // In a process of its own — which is how ctest runs this suite — that state
  // is free, because the offline engine skips Pa_Initialize and
  // Pa_GetDeviceCount() then answers paNotInitialized.
  //
  // It is not free in a shared process, and no test can make it so. PortAudio
  // is initialised once per process by the first init() that opens a device,
  // and the only call that undoes it — managerObject::terminate() — is private
  // and runs from the singleton's destructor, i.e. at process exit. So
  // ensureOffline()'s close() + initOffline() hands back an engine with no
  // *stream*, which is all initOffline() promises, over a PortAudio that is
  // still up: the device list enumerates real hardware and resume() opens a
  // real stream. The precondition is a property of the process, not of the
  // engine session, and Tests/CMakeLists.txt's isolated yse_tests_devicelayer
  // entry is what establishes it.
  //
  // Latched: one enumeration for the suite, and the answer cannot swing back —
  // nothing un-initialises PortAudio once some suite has.
  bool noDeviceReachable() {
    static const bool result = []() {
      YSE::DEVICE::Manager().updateDeviceList();
      return YSE::DEVICE::Manager().getDeviceList().empty();
    }();
    return result;
  }

#ifdef PORTAUDIO_BACKEND
  // Guard for those cases: report "not measurable here" instead of failing on
  // the symptom. The contract case below is what keeps this from quietly
  // emptying the suite — it fails wherever the guard closes.
  //
  // Gated on the backend macro for the same reason as clampToUnit() below: its
  // only callers live in this file's PORTAUDIO_BACKEND region, so the
  // Android/Oboe build would otherwise carry an unused function (issue #631).
  // The contract case itself is not gated — it needs no backend.
  bool ownProcess() {
    if (noDeviceReachable()) return true;
    MESSAGE("skipped: an audio device is reachable in this process, so the no-device branch "
            "under test cannot be driven. devicelayer and any suite that opens a device are "
            "mutually exclusive — run this one through the yse_tests_devicelayer ctest entry "
            "(issue #717).");
    return false;
  }
#endif

#ifdef PORTAUDIO_BACKEND
  // Mirrors the clamp paCallback applies on the way out. Its only caller is the
  // mix-copy case below, which lives in this file's PORTAUDIO_BACKEND region —
  // paCallback is declared in portaudioDeviceManager.h and has no Oboe
  // counterpart. Gated on the same macro so the Android/Oboe build, where that
  // region compiles out, does not carry an unused function (issue #631).
  float clampToUnit(float v) {
    return v < -1.f ? -1.f : (v > 1.f ? 1.f : v);
  }
#endif

} // namespace

TEST_SUITE("devicelayer") {

  // ─── device descriptor (deviceInterface.cpp) ────────────────────────────────
  //
  // Pure data plumbing: no PortAudio symbol is reachable from this translation
  // unit, so these need neither hardware nor an initialised engine.

  TEST_CASE("device: a default-constructed descriptor is empty") {
    YSE::device d;
    CHECK(d.getName().empty());
    CHECK(d.getTypeName().empty());
    CHECK(d.getNumOutputChannelNames() == 0);
    CHECK(d.getNumInputChannelNames() == 0);
    CHECK(d.getNumAvailableSampleRates() == 0);
    CHECK(d.getNumAvailableBufferSizes() == 0);
    CHECK(d.getOutputChannelNames().empty());
    CHECK(d.getInputChannelNames().empty());
    CHECK(d.getAvailableSampleRates().empty());
    CHECK(d.getAvailableBufferSizes().empty());
  }

  // The scalar half of the same descriptor, on the public C++ surface a linked
  // application calls directly (issue #569). The capisurface suite asserts the
  // same contract through the C ABI; this case owns it at the layer the fix
  // lives in, so removing the default member initialisers from
  // deviceInterface.hpp fails the suite that covers that file.
  //
  // A plain stack-local device would be an unreliable regression test — the
  // slot is usually already zero. Placement-new over pre-dirtied storage makes
  // an uninitialised read deterministic, the same trick the capisurface suite
  // uses for #565 and test_reverb_dsp.cpp for #263. The fill is 0xAA rather
  // than the 0xFF those use, because 0xFF reads back as -1 for an int and -1 is
  // now the ID's *expected* value (issue #666) — a byte pattern that is neither
  // 0 nor -1 keeps the case able to fail for either field.
  TEST_CASE("device: a default-constructed descriptor's scalars are defined (issues #569, #666)") {
    alignas(YSE::device) unsigned char storage[sizeof(YSE::device)];
    std::memset(storage, 0xAA, sizeof(storage));
    YSE::device* d = new (storage) YSE::device();

    // 0 means "the host advertised nothing", and openDevice() reads it as
    // paFramesPerBufferUnspecified — see the getter's doc comment.
    CHECK(d->getDefaultBufferSize() == 0);
    CHECK(d->getInputLatency() == 0);
    CHECK(d->getOutputLatency() == 0);
    // paNoDevice (-1), not 0: 0 is a valid PortAudio device index, so it could
    // not distinguish "no device chosen" from "device 0" (issue #666). Safe
    // because openDevice() refuses an index no host API resolves instead of
    // dereferencing it (issue #661) — see the member-declaration note in
    // deviceInterface.hpp.
    CHECK(d->getID() == -1);

    d->~device();
  }

  TEST_CASE("device: every setter round-trips through its getter") {
    YSE::device d = makeDevice();
    CHECK(d.getName() == "Test Output Device");
    CHECK(d.getTypeName() == "TestHost");
    CHECK(d.getDefaultBufferSize() == 512);
    CHECK(d.getOutputLatency() == 128);
    CHECK(d.getInputLatency() == 64);
    CHECK(d.getID() == 7);
  }

  // The vector accessors are the DLL-unsafe half of the descriptor API (see the
  // doc comments in deviceInterface.hpp); the indexed pair is what the C API
  // and any dynamically linked host uses. They must agree, or a host reading
  // one and a test asserting on the other would diverge silently.
  TEST_CASE("device: the vector accessors agree with the indexed accessors") {
    YSE::device d = makeDevice();

    const std::vector<std::string>& outs = d.getOutputChannelNames();
    REQUIRE(outs.size() == d.getNumOutputChannelNames());
    REQUIRE(outs.size() == 3);
    for (unsigned int i = 0; i < d.getNumOutputChannelNames(); ++i)
      CHECK(outs[i] == d.getOutputChannelName(i));

    const std::vector<std::string>& ins = d.getInputChannelNames();
    REQUIRE(ins.size() == d.getNumInputChannelNames());
    REQUIRE(ins.size() == 1);
    for (unsigned int i = 0; i < d.getNumInputChannelNames(); ++i)
      CHECK(ins[i] == d.getInputChannelName(i));

    const std::vector<double>& rates = d.getAvailableSampleRates();
    REQUIRE(rates.size() == d.getNumAvailableSampleRates());
    REQUIRE(rates.size() == 2);
    for (unsigned int i = 0; i < d.getNumAvailableSampleRates(); ++i)
      CHECK(rates[i] == doctest::Approx(d.getAvailableSampleRate(i)));

    const std::vector<int>& sizes = d.getAvailableBufferSizes();
    REQUIRE(sizes.size() == d.getNumAvailableBufferSizes());
    REQUIRE(sizes.size() == 2);
    for (unsigned int i = 0; i < d.getNumAvailableBufferSizes(); ++i)
      CHECK(sizes[i] == d.getAvailableBufferSize(i));
  }

  // ─── device setup (deviceSetup.cpp) ─────────────────────────────────────────

  TEST_CASE("device setup: a fresh setup reports no output channels") {
    YSE::deviceSetup setup;
    // The out == nullptr guard. A host that builds a setup and queries it
    // before choosing a device must get 0, not a null dereference — and
    // system::openDevice() feeds this straight into
    // CHANNEL::Manager().setChannelConf().
    CHECK(setup.getOutputChannels() == 0);
  }

  TEST_CASE("device setup: the output channel count follows the attached device") {
    YSE::device out = makeDevice();
    YSE::deviceSetup setup;
    setup.setOutput(out);
    CHECK(setup.getOutputChannels() == 3);

    // Re-pointing at a different device re-reads the count rather than caching it.
    YSE::device mono;
    mono.addOutputChannelName("out 1");
    setup.setOutput(mono);
    CHECK(setup.getOutputChannels() == 1);
  }

  TEST_CASE("device setup: every setter returns the same setup for chaining") {
    YSE::device in = makeDevice();
    YSE::device out = makeDevice();
    YSE::deviceSetup setup;

    // The fluent chain is the documented way to build a setup; each link must
    // hand back the same object or later links would configure a temporary.
    YSE::deviceSetup& chained =
        setup.setInput(in).setOutput(out).setSampleRate(48000.0).setBufferSize(256);
    CHECK(&chained == &setup);
    CHECK(setup.getOutputChannels() == 3);
  }

  // ─── the suite's own contract (issue #717) ──────────────────────────────────

  // The precondition every no-device case below inherits, stated as a case of
  // its own so that a run which does not satisfy it says so once, by name,
  // instead of producing a spray of unexplained value mismatches.
  //
  // It is deliberately a failure and not a skip. The guards below are the only
  // thing standing between this suite and silently measuring nothing, so if the
  // isolation in Tests/CMakeLists.txt is ever loosened — devicelayer folded
  // back into yse_unit_tests, say — this case has to be what fails, rather than
  // five cases quietly passing without asserting anything.
  //
  // Placed ahead of the PORTAUDIO_BACKEND region because it needs no backend:
  // on Android the base updateDeviceList() enumerates nothing, so the contract
  // holds there by construction.
  TEST_CASE("devicelayer: the suite has a process with no reachable audio device (issue #717)") {
    if (!ensureOffline()) return;
    INFO("devicelayer drives the engine's no-device branches, so it needs a process in which "
         "nothing has initialised PortAudio. Nothing can re-establish that from inside the "
         "process, so it comes from the yse_tests_devicelayer ctest entry running the suite "
         "alone. This failing means some other suite shares the process; the cases that "
         "depend on it are skipped with a message.");
    CHECK(noDeviceReachable());
  }

#ifdef PORTAUDIO_BACKEND

  // ─── PortAudio manager: headless-reachable paths ────────────────────────────

  TEST_CASE("device manager: the backend singleton is stable") {
    CHECK(&YSE::DEVICE::Manager() == &YSE::DEVICE::Manager());
  }

  // close() on a manager that never opened a stream must be a clean no-op: both
  // the `started` and the `open` guards stay false, and the live-state atomics
  // are reset. Every getter then reports the documented "no device" zero.
  TEST_CASE("device manager: closing an unopened device leaves the live getters at zero") {
    if (!ensureOffline()) return;

    YSE::System().closeCurrentDevice();
    YSE::System().closeCurrentDevice(); // idempotent

    CHECK(YSE::System().getActiveSampleRate() == 0.0);
    CHECK(YSE::System().getActiveBufferSize() == 0);
    CHECK(YSE::System().getActiveOutputLatency() == 0);
    CHECK(YSE::System().cpuLoad() == 0.f);
  }

  // Pa_GetDeviceCount() returns paNotInitialized (a negative PaError) while
  // PortAudio has not been initialised — which is exactly the offline engine's
  // state, and also a bare CI runner's. That drives updateDeviceList()'s
  // count < 0 error branch: the list must come back empty rather than being
  // walked with a negative bound.
  // Issue #1215. updateDeviceList() stored PaDeviceInfo's defaultLow*Latency
  // (seconds) with a bare (Int) cast, so every real latency read 0 and ALSA's
  // -1 "no channels in this direction" sentinel came through as a latency,
  // although the descriptor's documented unit is samples with 0 meaning
  // "unspecified". The conversion is a static helper so it can be driven here
  // without the hardware the enumeration needs.
  TEST_CASE(
      "device manager: enumerated latency is converted from seconds to samples (issue #1215)") {
    using YSE::DEVICE::managerObject;
    // A typical ALSA low latency: 0.0087 s at 48 kHz is 417.6 samples, not 0.
    CHECK(managerObject::latencyToSamples(2, 0.0087, 48000.0) == 418);
    CHECK(managerObject::latencyToSamples(2, 0.01, 44100.0) == 441);
    // The -1 sentinel for a direction without channels is "unspecified".
    CHECK(managerObject::latencyToSamples(2, -1.0, 48000.0) == 0);
    CHECK(managerObject::latencyToSamples(2, 0.0, 48000.0) == 0);
    // No usable rate to convert with.
    CHECK(managerObject::latencyToSamples(2, 0.01, 0.0) == 0);
    CHECK(managerObject::latencyToSamples(2, 0.01, -1.0) == 0);
    CHECK(managerObject::latencyToSamples(2, std::nan(""), 48000.0) == 0);
    CHECK(managerObject::latencyToSamples(2, 0.01, std::nan("")) == 0);
    CHECK(managerObject::latencyToSamples(2, 1e300, 48000.0) == 0);
  }

  // Issue #1397. The #1215 conversion mapped only a negative latency to 0, which
  // covers ALSA's -1 for a direction the device has no channels in. MME and
  // DirectSound report a positive default there instead (0.09 s, 0.01 s), so an
  // output-only device on Windows reported an input latency of 3969 samples.
  // A direction without channels has no latency on any host API.
  TEST_CASE("device manager: a direction without channels reports latency 0 (issue #1397)") {
    using YSE::DEVICE::managerObject;
    // Windows host APIs' defaults for a channel-less direction, at 44.1 kHz.
    CHECK(managerObject::latencyToSamples(0, 0.09, 44100.0) == 0);
    CHECK(managerObject::latencyToSamples(0, 0.01, 44100.0) == 0);
    // ALSA's sentinel, still 0.
    CHECK(managerObject::latencyToSamples(0, -1.0, 48000.0) == 0);
    CHECK(managerObject::latencyToSamples(-1, 0.01, 44100.0) == 0);
    // One channel is enough for the host's figure to be a latency.
    CHECK(managerObject::latencyToSamples(1, 0.01, 44100.0) == 441);
  }

  TEST_CASE("device manager: enumeration fails closed when PortAudio is not initialised") {
    if (!ensureOffline()) return;
    if (!ownProcess()) return;

    YSE::DEVICE::Manager().updateDeviceList();

    CHECK(YSE::System().getNumDevices() == 0);
    CHECK(YSE::DEVICE::Manager().getDeviceList().empty());
    // The error path must not have invented a default either.
    CHECK(YSE::System().getDefaultDevice().empty());
  }

  // getDevice() indexed the device vector with operator[], which never throws:
  // an out-of-range index read past the end of the list, and the try/catch in
  // yse_system_get_device() that looks like it handles the case was dead code.
  // The empty list above is the common shape of the bug — every index, index 0
  // included, is out of range — so a binding that asks for the first device
  // before checking the count got undefined behaviour rather than an error.
  TEST_CASE("device manager: getDevice() bound-checks its index (issue #581)") {
    if (!ensureOffline()) return;

    YSE::DEVICE::Manager().updateDeviceList();

    const unsigned int n = YSE::System().getNumDevices();
    CHECK_THROWS_AS((void)YSE::System().getDevice(n), std::out_of_range);
    CHECK_THROWS_AS((void)YSE::System().getDevice(n + 9999), std::out_of_range);

    // With no device enumerated at all, index 0 is itself out of range. On a
    // desktop with hardware the offline engine still enumerates nothing (it
    // skips Pa_Initialize), so this holds on CI and on a developer machine.
    if (n == 0) CHECK_THROWS_AS((void)YSE::System().getDevice(0), std::out_of_range);

    // Anything inside the range keeps resolving to a real descriptor.
    for (unsigned int i = 0; i < n; ++i)
      CHECK_NOTHROW((void)YSE::System().getDevice(i));
  }

  // openDevice() is gated on initDone: with PortAudio uninitialised it must
  // refuse before touching Pa_GetDeviceInfo, which would otherwise be called
  // with a device index no host API can resolve.
  TEST_CASE("device manager: opening a device before PortAudio init is refused") {
    if (!ensureOffline()) return;

    YSE::device out = makeDevice();
    YSE::deviceSetup setup;
    setup.setOutput(out).setSampleRate(44100.0).setBufferSize(256);

    // And it says so: the backend reports whether a stream is running
    // afterwards, which is what system::openDevice() gates the mixer layout on
    // (issue #665).
    CapturingLog log;
    bool opened = true;
    {
      ScopedSink sink(&log);
      opened = YSE::DEVICE::Manager().openDevice(setup, setup.getOutputChannels());
    }
    CHECK(opened == false);

    CHECK(YSE::System().getActiveSampleRate() == 0.0);
    CHECK(YSE::System().getActiveBufferSize() == 0);
    CHECK(YSE::System().getActiveOutputLatency() == 0);

    // The refusal is logged rather than silent (issue #972): a host that tried
    // to promote an offline session in a process that never ran init() gets
    // told why nothing opened. Only this suite's own process is guaranteed to
    // have PortAudio down — in a shared one the ID check refuses first.
    if (ownProcess()) CHECK(log.contains("the audio backend is not running"));
  }

  // Two refusals stacked on top of each other, one per layer.
  //
  // At the session layer, System().resume() on an engine brought up with
  // initOffline() no longer reaches the backend at all: a session that was
  // never given a device does not acquire one (issue #719). That gate holds in
  // any process, this one included.
  //
  // At the backend layer, DEVICE::Manager().resume() → addCallback() →
  // Pa_GetDefaultOutputDevice() returns paNoDevice on a host with no default
  // output *and* whenever PortAudio was never initialised, and the manager must
  // log and return rather than dereference the null PaDeviceInfo that
  // Pa_GetDeviceInfo(paNoDevice) hands back. That branch is what this suite's
  // own-process contract makes reachable, so it is still driven directly —
  // gating the session layer must not quietly retire the backend guard beneath
  // it.
  TEST_CASE("device manager: resume without a default output device does not open a stream") {
    if (!ensureOffline()) return;
    // The backend call below is the reason for the guard: with PortAudio up it
    // opens a real stream, and the live callback thread then races the cases
    // further down that drive paCallback by hand. System().resume() above is
    // safe anywhere since #719.
    if (!ownProcess()) return;

    CapturingLog captured;
    ScopedSink sink(&captured, YSE::EL_DEBUG);

    YSE::System().pause();
    YSE::System().resume();
    CHECK(captured.contains("no audio device to resume"));

    CHECK(YSE::System().getActiveSampleRate() == 0.0);
    CHECK(YSE::System().getActiveBufferSize() == 0);
    CHECK(YSE::System().getActiveOutputLatency() == 0);

    // Straight at the backend, past the session gate.
    YSE::DEVICE::Manager().resume();
    CHECK(captured.contains("No default audio output device"));

    CHECK(YSE::System().getActiveSampleRate() == 0.0);
    CHECK(YSE::System().getActiveBufferSize() == 0);
    CHECK(YSE::System().getActiveOutputLatency() == 0);
  }

#ifdef PORTAUDIO_BACKEND
  // autoReconnect's `delay` is milliseconds, as its documentation and the C
  // API's `delay_ms` parameter have always said; it used to be compared against
  // a count of update() calls, which made the actual wait a property of the
  // host's polling rate rather than of the value passed (issue #681).
  //
  // Measurable headless, and deterministically so: the offline engine never
  // opens a stream, so every tick is a zero-callback tick and every watchdog
  // fire is a pause() + resume() pair. Counting the resume() refusals counts
  // reconnection attempts.
  //
  // The line counted here changed with issue #719 and the attempt count did
  // not. Before, the watchdog's resume() ran into the backend and stopped at
  // Pa_GetDefaultOutputDevice() == paNoDevice, one "No default audio output
  // device" warning per fire; now it stops one layer earlier, at the session
  // gate that keeps an offline engine from acquiring a device, one debug line
  // per fire. Both are emitted exactly once per watchdog fire, which is what
  // this case measures — the gate deliberately sits inside System().resume()
  // rather than in the watchdog, so the watchdog's cadence stays observable
  // from an offline session at all.
  //
  // A 300 ms interval over a ~750 ms window is 2 attempts. The old tick
  // comparison gives a number that has nothing to do with the interval: too few
  // when the loop turns fewer than 300 times, then one attempt per tick — some
  // 75 of them — as soon as it turns more.
  TEST_CASE("system: autoReconnect retries on a millisecond interval [issue #681]") {
    if (!ensureOffline()) return;
    // The refusal counted below is the offline-session gate, so this only
    // measures anything on a session that has no device — which in this process
    // is guaranteed, and in a shared one is not (the watchdog would be nursing
    // a real stream instead).
    if (!ownProcess()) return;

    CapturingLog captured;
    ScopedSink sink(&captured, YSE::EL_DEBUG);

    YSE::System().autoReconnect(true, 300);
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(750)) {
      YSE::System().update();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    YSE::System().autoReconnect(false, 0);

    const int attempts = captured.count("no audio device to resume");
    INFO("reconnection attempts in 750 ms at a 300 ms interval: " << attempts);
    CHECK(attempts >= 1);
    CHECK(attempts <= 4);
  }

  // Issue #1027: the reopen behind resume() and the watchdog goes back to the
  // device the session opened, and only to the default device when asked to.
  // It used to go straight to addCallback(), which opens
  // Pa_GetDefaultOutputDevice() whatever the host had chosen.
  //
  // Headless, the remembered device stands in for one openDevice() would have
  // recorded: with PortAudio down nothing resolves, so the opened device
  // "cannot be reopened" — the dropout case — and what is under test is where
  // the manager goes next. The default-device attempt is visible by its own
  // log line, which is the unpatched engine's only path.
  TEST_CASE("device manager: a reopen goes back to the opened device, not the default "
            "[issue #1027]") {
    if (!ensureOffline()) return;
    if (!ownProcess()) return;

    CapturingLog captured;
    ScopedSink sink(&captured, YSE::EL_DEBUG);
    auto& mgr = YSE::DEVICE::Manager();
    using outcome = YSE::DEVICE::deviceManager::reopenOutcome;

    mgr.rememberOpenedDevice("External Interface", "TestHost", 3, 8, 256);
    const outcome stayed = mgr.reopenDevice(false);
    CHECK(stayed == outcome::failed);
    CHECK(captured.contains("Could not reopen audio device \"External Interface\" (TestHost); "
                            "not falling back"));
    CHECK_FALSE(captured.contains("No default audio output device"));
    CHECK(YSE::System().getActiveSampleRate() == 0.0);
    CHECK(YSE::System().getActiveDevice().empty());

    // resume() is the same reopen without a fallback.
    mgr.resume();
    CHECK_FALSE(captured.contains("No default audio output device"));

    // Opting in reaches the default device, which is not there either.
    const outcome fellBack = mgr.reopenDevice(true);
    CHECK(fellBack == outcome::failed);
    CHECK(captured.contains("falling back to the default output device"));
    CHECK(captured.contains("No default audio output device"));

    // Forgotten again, a reopen is the default-device session's reopen.
    mgr.forgetOpenedDevice();
    const int defaultTries = captured.count("No default audio output device");
    CHECK(mgr.reopenDevice(false) == outcome::failed);
    CHECK(captured.count("No default audio output device") == defaultTries + 1);
    CHECK(YSE::System().getActiveDevice().empty());
    CHECK(YSE::System().getActiveHost().empty());
  }

  // Issue #1027, the watchdog's side: an attempt limit, and an outcome a host
  // can read. On this offline session every attempt opens nothing (resume()'s
  // session gate refuses), so a limit of 2 must stop the watchdog after exactly
  // two attempts and leave it reading RS_FAILED. Without the limit the watchdog
  // fires on every tick of the loop at a zero delay.
  TEST_CASE("system: autoReconnect gives up after its attempt limit [issue #1027]") {
    if (!ensureOffline()) return;
    if (!ownProcess()) return;

    CapturingLog captured;
    ScopedSink sink(&captured, YSE::EL_DEBUG);

    const unsigned int before = YSE::System().reconnectCount();
    YSE::System().autoReconnect(true, 0, false, 2);
    CHECK(YSE::System().reconnectState() == YSE::RS_NONE);

    YSE::System().update();
    CHECK(YSE::System().reconnectState() == YSE::RS_RECONNECTING);
    for (int i = 0; i < 20; ++i)
      YSE::System().update();

    CHECK(YSE::System().reconnectState() == YSE::RS_FAILED);
    CHECK(YSE::System().reconnectCount() - before == 2u);
    CHECK(captured.count("no audio device to resume") == 2);
    CHECK(captured.contains("giving up"));

    // Configuring the watchdog again re-arms it.
    YSE::System().autoReconnect(false, 0);
    CHECK(YSE::System().reconnectState() == YSE::RS_NONE);
  }
#endif

  // A setup that never got a device. deviceSetup's constructor leaves `out`
  // null and nothing forces setOutput(), so this is exactly the shape a host
  // builds with yse_device_setup_create() + set_sample_rate() +
  // set_buffer_size(); openDevice() then read `object.out->getID()` — one line
  // before the getOutputChannels() call that *does* guard the same pointer
  // (issue #661).
  //
  // Reachable headless, unlike the second dereference the same issue covers:
  // the guard sits ahead of the initDone gate, because a setup with no device
  // in it is a malformed request whatever state the backend is in. The
  // real-device half lives in the integration suite (Tests/integration/
  // test_device.cpp), which is where PortAudio is actually initialised.
  TEST_CASE("device manager: a setup with no output device is refused (issue #661)") {
    if (!ensureOffline()) return;
    // The refusal itself holds anywhere; the "no stream opened" half of the
    // contract can only be read on a manager that has no stream to begin with.
    if (!ownProcess()) return;

    CapturingLog captured;
    ScopedSink sink(&captured);

    YSE::deviceSetup setup;
    setup.setSampleRate(44100.0).setBufferSize(256);
    REQUIRE(setup.getOutputChannels() == 0);

    // Driven through the public entry point a host calls, not the backend
    // method: the mixer half of the contract below lives in system::openDevice.
    YSE::System().openDevice(setup, YSE::CT_STEREO);

    // Refused with a diagnostic rather than in silence.
    CHECK(captured.contains("no output device"));

    // No stream opened: the live getters keep reporting the documented zeros.
    CHECK(YSE::System().getActiveSampleRate() == 0.0);
    CHECK(YSE::System().getActiveBufferSize() == 0);
    CHECK(YSE::System().getActiveOutputLatency() == 0);

    // And the mixer layout is untouched. getOutputChannels() is 0 for this
    // setup, so applying it would have configured the engine for zero output
    // channels — deviceManager::doOnCallback() resizes the master to
    // getNumberOfOutputs() on the next callback, and everything rendered after
    // that goes nowhere.
    CHECK(YSE::CHANNEL::Manager().getNumberOfOutputs() == 2u);
  }

  // The general case of the same contract (issue #665): the mixer layout must
  // follow the device that is *actually* open, not the one that was asked for.
  // #661 only covered the setup with nothing in it, because getOutputChannels()
  // is 0 there and a zero-output layout was the visible symptom; a setup with a
  // perfectly well-formed device in it that simply does not open — every
  // PortAudio error path, and the offline engine driven here — still applied
  // its channel count to CHANNEL::Manager().
  //
  // Reachable headless through the initDone gate: with PortAudio never
  // initialised there is no stream to switch to, so this is a failed open by
  // any definition. The real-device half (a device ID no host API resolves,
  // with a stream running) lives in the integration suite.
  TEST_CASE("device manager: a failed open leaves the mixer layout alone (issue #665)") {
    if (!ensureOffline()) return;

    const UInt outputsBefore = YSE::CHANNEL::Manager().getNumberOfOutputs();
    REQUIRE(outputsBefore == 2u);

    // Three output channel names, so the requested layout differs from the
    // running one and applying it is unmistakable.
    YSE::device out = makeDevice();
    REQUIRE(out.getNumOutputChannelNames() == 3u);
    YSE::deviceSetup setup;
    setup.setOutput(out).setSampleRate(44100.0).setBufferSize(256);
    REQUIRE(setup.getOutputChannels() == 3);

    // Through the public entry point: the backend refusing is only half of it,
    // system::openDevice() has to act on the refusal.
    YSE::System().openDevice(setup, YSE::CT_AUTO);

    // Nothing opened, so nothing about the audio path changed — including the
    // channel count deviceManager::doOnCallback() resizes the master to.
    CHECK(YSE::System().getActiveSampleRate() == 0.0);
    CHECK(YSE::CHANNEL::Manager().getNumberOfOutputs() == outputsBefore);
  }

  // GetCallbacksSinceLastUpdate() is a read-and-reset exchange (issue #198), so
  // a second read with no callback in between must be 0. system::update()
  // depends on that to decide whether the device stalled.
  TEST_CASE("device manager: the callback counter reads and resets") {
    if (!ensureOffline()) return;

    (void)YSE::DEVICE::Manager().GetCallbacksSinceLastUpdate();
    CHECK(YSE::DEVICE::Manager().GetCallbacksSinceLastUpdate() == 0);
  }

  // The audio callback body, driven synchronously with plain memory as the
  // "device" buffer. Two things are asserted, and neither needs a stream:
  //
  //   1. The early-out. With no sound alive, doOnCallback() returns false and
  //      paCallback must return 0 having rendered nothing and written only
  //      silence to the output (issue #1029) — the negotiated framesPerBuffer
  //      is still captured (the stream is opened with
  //      paFramesPerBufferUnspecified, so the first callback is the only place
  //      that value can come from).
  //   2. The mix copy. PortAudio is opened non-interleaved, and the copy
  //      clamps to [-1, 1] through an 8-way unrolled loop plus a scalar
  //      remainder, striping a 128-sample engine block across callbacks of an
  //      unrelated size. A 100-frame callback leaves 28 samples of the rendered
  //      block unconsumed; the next 28-frame callback must copy exactly those,
  //      clamped, *without* re-rendering. 28 = 3×8 + 4 exercises both loops.
  TEST_CASE("device manager: the audio callback clamps the mix and stitches partial blocks") {
    if (!ensureOffline()) return;

    auto& mgr = YSE::DEVICE::Manager();
    auto& master = mgr.getMaster();
    const size_t channels = master.GetBuffers().size();
    REQUIRE(channels > 0);
    // The planes below are as wide as the mix (issue #1028).
    mgr.setStreamChannels((int)channels);

    const unsigned long kFirst = 100;
    const unsigned long kRest = YSE::STANDARD_BUFFERSIZE - kFirst;

    std::vector<std::vector<float>> storage(channels, std::vector<float>(YSE::STANDARD_BUFFERSIZE));
    std::vector<float*> planes;
    planes.reserve(channels);
    for (size_t c = 0; c < channels; ++c)
      planes.push_back(storage[c].data());

    // PortAudio hands the callback its non-interleaved output as a void* that
    // the callback casts back to Flt**; mirror that explicitly here.
    void* const output = static_cast<void*>(planes.data());

    // (1) No sound alive yet — doOnCallback() gates the render off.
    for (auto& plane : storage)
      std::fill(plane.begin(), plane.end(), 12345.f);
    CHECK(YSE::DEVICE::managerObject::paCallback(nullptr, output, kFirst, nullptr, 0, &mgr) == 0);
    CHECK(mgr.getActiveBufferSize() == (int)kFirst);
    // The callback still owns the whole output buffer: PortAudio does not hand
    // it in silent, so the idle path writes silence over exactly the frames it
    // was given on every stream channel, and nothing past them (issue #1029).
    for (size_t c = 0; c < channels; ++c) {
      INFO("channel " << c);
      CHECK(storage[c][0] == 0.f);
      CHECK(storage[c][kFirst - 1] == 0.f);
      CHECK(storage[c][kFirst] == 12345.f);
    }

    // (2) Attach a live source so the render/copy path opens.
    YSE::sound s;
    s.create(g_steady);
    s.relative(true);
    s.play();
    pump();

    CHECK(YSE::DEVICE::managerObject::paCallback(nullptr, output, kFirst, nullptr, 0, &mgr) == 0);

    // The tail of the block just rendered is still unconsumed. Overwrite it
    // with a known pattern that straddles the clamp limits in both directions;
    // the next callback must hand those exact samples through, clamped, with no
    // second render in between.
    std::vector<float> pattern(kRest);
    for (unsigned long i = 0; i < kRest; ++i)
      pattern[i] = ((i % 2) == 0 ? 1.f : -1.f) * 0.25f * (float)i;
    for (size_t c = 0; c < channels; ++c) {
      float* block = master.GetBuffers()[c].getPtr();
      for (unsigned long i = 0; i < kRest; ++i)
        block[kFirst + i] = pattern[i];
    }

    for (auto& plane : storage)
      std::fill(plane.begin(), plane.end(), 0.f);
    CHECK(YSE::DEVICE::managerObject::paCallback(nullptr, output, kRest, nullptr, 0, &mgr) == 0);

    for (size_t c = 0; c < channels; ++c) {
      for (unsigned long i = 0; i < kRest; ++i) {
        INFO("channel " << c << " sample " << i);
        CHECK(storage[c][i] == doctest::Approx(clampToUnit(pattern[i])));
      }
    }

    s.stop();
    pump();

    // Leave the singleton as the other cases expect to find it.
    YSE::System().closeCurrentDevice();
    CHECK(YSE::System().getActiveBufferSize() == 0);
  }

  // Issue #1259: the audio callback runs on a thread PortAudio creates, which
  // carries no name of its own (on Linux it shows as the process, on Windows
  // as a bare thread id), so a host attributing CPU per thread cannot find it.
  // paCallback names the thread it runs on "YSE audio" — on its first entry
  // only, so the steady-state callback makes no system call. Driven here on a
  // thread of the test's own, standing in for PortAudio's, and read back the
  // way a host does (Tests/support/thread_names.hpp).
  TEST_CASE("device manager: the audio callback names its thread YSE audio, once (#1259)") {
    if (!TestHelpers::threadNamesSupported()) {
      MESSAGE("no thread-name API on this platform; skipped");
      return;
    }
    if (!ensureOffline()) return;

    auto& mgr = YSE::DEVICE::Manager();
    const size_t channels = mgr.getMaster().GetBuffers().size();
    REQUIRE(channels > 0);
    mgr.setStreamChannels((int)channels);
    std::vector<std::vector<float>> storage(channels, std::vector<float>(YSE::STANDARD_BUFFERSIZE));
    std::vector<float*> planes;
    planes.reserve(channels);
    for (auto& plane : storage)
      planes.push_back(plane.data());
    void* const output = static_cast<void*>(planes.data());
    const unsigned long kFrames = YSE::STANDARD_BUFFERSIZE;

    std::string before, afterFirst, afterRename;
    std::size_t listedWhileAlive = 0;
    bool listed = false;
    std::thread callbackThread([&] {
      // A Linux thread starts with its creator's name, and earlier cases ran
      // paCallback on the test runner's thread: start from a known one.
      YSE::INTERNAL::setCurrentThreadName("callback test");
      before = TestHelpers::currentThreadName();
      (void)YSE::DEVICE::managerObject::paCallback(nullptr, output, kFrames, nullptr, 0, &mgr);
      afterFirst = TestHelpers::currentThreadName();
      listedWhileAlive = TestHelpers::countThreadsNamed(TestHelpers::processThreadNames(listed),
                                                        YSE::INTERNAL::AUDIO_THREAD_NAME);
      // A later callback leaves the name alone: rename the thread as a host
      // might, and the next callback must not put "YSE audio" back.
      YSE::INTERNAL::setCurrentThreadName("host renamed");
      (void)YSE::DEVICE::managerObject::paCallback(nullptr, output, kFrames, nullptr, 0, &mgr);
      afterRename = TestHelpers::currentThreadName();
    });
    callbackThread.join();

    CHECK(before == "callback test");
    CHECK(afterFirst == "YSE audio");
    if (listed) CHECK(listedWhileAlive >= 1);
    CHECK(afterRename == "host renamed");

    YSE::System().closeCurrentDevice();
  }

  // The other half of that stitching contract: closing the device has to drop
  // the partial block rather than carry it into the next stream (issue #717).
  //
  // paCallback consumes each rendered STANDARD_BUFFERSIZE block in slices and
  // remembers where it stopped in managerObject::bufferPos. A stream is stopped
  // between callbacks, not on a block boundary, so at close() that position is
  // almost always part-way through a block — and it is plain manager state that
  // outlives the stream. close() resets the live-state atomics right next to it
  // (active buffer size, output latency, CPU load) but left this one alone, so
  // the first callback of the *next* stream resumed from it and handed the
  // device the tail of a block rendered before the close: up to
  // STANDARD_BUFFERSIZE-1 samples of pre-close audio after every
  // pause()/resume() and every device switch. The Oboe backend already resets
  // it on each open (oboeImplementation.cpp), so this was the desktop path
  // diverging from the Android one rather than a deliberate design.
  //
  // Found through the unfiltered run: it is what made the stitching case above
  // read a freshly rendered block where it had written its own pattern, because
  // real callbacks from an earlier suite had left bufferPos mid-block.
  //
  // Needs no device, like the case above: paCallback is a static function
  // taking the output buffer as an argument, so the position can be left
  // mid-block by hand and the close driven underneath it.
  TEST_CASE("device manager: closing the device drops the partial rendered block (issue #717)") {
    if (!ensureOffline()) return;

    auto& mgr = YSE::DEVICE::Manager();
    auto& master = mgr.getMaster();
    const size_t channels = master.GetBuffers().size();
    REQUIRE(channels > 0);
    // The planes below are as wide as the mix (issue #1028).
    mgr.setStreamChannels((int)channels);

    const unsigned long kFirst = 100;
    const unsigned long kRest = YSE::STANDARD_BUFFERSIZE - kFirst;

    std::vector<std::vector<float>> storage(channels, std::vector<float>(YSE::STANDARD_BUFFERSIZE));
    std::vector<float*> planes;
    planes.reserve(channels);
    for (size_t c = 0; c < channels; ++c)
      planes.push_back(storage[c].data());
    void* const output = static_cast<void*>(planes.data());

    YSE::sound s;
    s.create(g_steady);
    s.relative(true);
    s.play();
    pump();

    // One partial callback: renders a block and consumes the first kFirst
    // samples of it, leaving kRest of that block unconsumed.
    REQUIRE(YSE::DEVICE::managerObject::paCallback(nullptr, output, kFirst, nullptr, 0, &mgr) == 0);

    // What a freshly rendered block of this source looks like, read from the
    // block that was just rendered — the value the callback after the close
    // must produce.
    const float rendered = master.GetBuffers()[0].getPtr()[0];

    // Mark the unconsumed tail with a value the source never produces, so the
    // next callback's output says unambiguously which block it came from.
    const float staleMarker = 0.75f;
    REQUIRE(rendered != doctest::Approx(staleMarker));
    for (size_t c = 0; c < channels; ++c) {
      float* block = master.GetBuffers()[c].getPtr();
      for (unsigned long i = 0; i < kRest; ++i)
        block[kFirst + i] = staleMarker;
    }

    // The device goes away here, mid-block.
    YSE::System().closeCurrentDevice();

    // The next stream's first callback has to start a new block. Before the fix
    // every sample below is staleMarker — the tail of the pre-close block.
    for (auto& plane : storage)
      std::fill(plane.begin(), plane.end(), 0.f);
    REQUIRE(YSE::DEVICE::managerObject::paCallback(nullptr, output, kRest, nullptr, 0, &mgr) == 0);
    for (size_t c = 0; c < channels; ++c) {
      for (unsigned long i = 0; i < kRest; ++i) {
        INFO("channel " << c << " sample " << i);
        CHECK(storage[c][i] == doctest::Approx(rendered));
      }
    }

    s.stop();
    pump();

    // Leave the singleton as the other cases expect to find it.
    YSE::System().closeCurrentDevice();
  }

  // Issue #1028: paCallback() wrote one plane per mixer output into an output
  // array that has one plane per *stream* channel. The two disagree whenever
  // the layout is wider than the stream — openDevice() onto a device with fewer
  // outputs (the layout follows only after the stream started), or init() on a
  // mono default device under its stereo layout — and the callback then wrote
  // through pointers past the end of PortAudio's array, on the audio thread.
  //
  // Driven as the cases above, with plain memory standing in for the stream.
  // (1) A one-channel stream under the stereo mix, with a second plane parked
  //     past the stream's array: before the fix it is overwritten, which fails
  //     deterministically. (2) The same stream with an array of exactly one
  //     plane, which an ASan build reports as a heap overflow before the fix.
  //     (3) The other direction: a stream wider than the mix gets silence on
  //     the outputs the mix does not have, not whatever the host left there.
  TEST_CASE("device manager: the audio callback writes no more channels than the stream has "
            "(issue #1028)") {
    if (!ensureOffline()) return;

    auto& mgr = YSE::DEVICE::Manager();
    auto& master = mgr.getMaster();
    constexpr unsigned long kFrames = YSE::STANDARD_BUFFERSIZE;
    constexpr float kUntouched = 12345.f;

    YSE::sound s;
    s.create(g_steady);
    s.relative(true);
    s.play();
    pump();
    REQUIRE(master.GetBuffers().size() == 2u);
    YSE::System().closeCurrentDevice(); // start on a block boundary

    // (1)
    std::vector<float> left(kFrames, 0.f);
    std::vector<float> beyond(kFrames, kUntouched);
    float* planes[2] = {left.data(), beyond.data()};
    mgr.setStreamChannels(1);
    REQUIRE(YSE::DEVICE::managerObject::paCallback(nullptr, static_cast<void*>(planes), kFrames,
                                                   nullptr, 0, &mgr) == 0);
    const float rendered = master.GetBuffers()[0].getPtr()[0];
    REQUIRE(rendered != 0.f);
    CHECK(left[0] == doctest::Approx(clampToUnit(rendered)));
    REQUIRE(beyond[0] == kUntouched);
    REQUIRE(beyond[kFrames - 1] == kUntouched);

    // (2)
    {
      std::vector<float*> exact(1, left.data());
      std::fill(left.begin(), left.end(), 0.f);
      CHECK(YSE::DEVICE::managerObject::paCallback(nullptr, static_cast<void*>(exact.data()),
                                                   kFrames, nullptr, 0, &mgr) == 0);
      CHECK(left[0] == doctest::Approx(clampToUnit(master.GetBuffers()[0].getPtr()[0])));
    }

    // (3)
    std::vector<std::vector<float>> wide(4, std::vector<float>(kFrames, kUntouched));
    std::vector<float*> widePlanes;
    widePlanes.reserve(wide.size());
    for (auto& plane : wide)
      widePlanes.push_back(plane.data());
    mgr.setStreamChannels(4);
    CHECK(YSE::DEVICE::managerObject::paCallback(nullptr, static_cast<void*>(widePlanes.data()),
                                                 kFrames, nullptr, 0, &mgr) == 0);
    CHECK(wide[0][0] != kUntouched);
    CHECK(wide[1][0] != kUntouched);
    for (size_t c = 2; c < wide.size(); ++c) {
      INFO("channel " << c);
      CHECK(wide[c][0] == 0.f);
      CHECK(wide[c][kFrames - 1] == 0.f);
    }

    s.stop();
    pump();
    YSE::System().closeCurrentDevice();
  }

  // Domain clocks advance per rendered block, not per device callback
  // (issue #944).
  //
  // A device callback larger than one block renders several blocks back to
  // back. The clocks used to tick once per callback, by the whole callback,
  // before the first of those blocks rendered — so every beat deadline in the
  // callback came due in its first block, up to one device buffer early. The
  // patcher checks beat deadlines at the top of each block, so the user-visible
  // symptom is audio: an event on the beat lands in the wrong block of the
  // rendered output. renderOffline() ticks once per block and never showed it,
  // which is why this case drives paCallback with a 512-frame buffer instead.
  //
  // The patch turns a beat crossing into a step in the audio: `.timepoint`
  // bangs `.f 1`, which sets a `~line` (0 ms) into `~dac`. The first non-silent
  // output sample says which block the patcher delivered the bang in.
  TEST_CASE("device manager: a patcher beat wait fires in its own block of a large callback "
            "(issue #944)") {
    if (!ensureOffline()) return;

    auto& mgr = YSE::DEVICE::Manager();
    const size_t channels = mgr.getMaster().GetBuffers().size();
    REQUIRE(channels > 0);
    // The planes below are as wide as the mix (issue #1028).
    mgr.setStreamChannels((int)channels);

    constexpr unsigned long kCallback = 512; // four engine blocks per callback
    constexpr float kTempo = 120.f;
    const std::string clockName = "dl944";
    const double beatsPerSample = kTempo / 60.0 / (double)YSE::SAMPLERATE;
    const double beatsPerBlock = beatsPerSample * YSE::STANDARD_BUFFERSIZE;

    std::vector<std::vector<float>> storage(channels, std::vector<float>(kCallback));
    std::vector<float*> planes;
    planes.reserve(channels);
    for (size_t c = 0; c < channels; ++c)
      planes.push_back(storage[c].data());
    void* const output = static_cast<void*>(planes.data());

    // Flush any sound an earlier case released, so the first half below
    // really runs the no-render path.
    pump();
    REQUIRE(YSE::System().createClock(clockName, 0.f));

    // (1) Nothing renders while no sound is alive, so renderOneBlock() never
    // runs — the clocks still have to advance, by the whole callback.
    REQUIRE(YSE::SOUND::Manager().empty());
    YSE::System().setTempo(clockName, kTempo, 0.f);
    const double before = YSE::System().beatPosition(clockName);
    REQUIRE(YSE::DEVICE::managerObject::paCallback(nullptr, output, kCallback, nullptr, 0, &mgr) ==
            0);
    CHECK(YSE::System().beatPosition(clockName) - before ==
          doctest::Approx(beatsPerSample * kCallback));
    // Stop the clock again. The request is consumed by the next tick, which at
    // tempo 0 moves nothing.
    YSE::System().setTempo(clockName, 0.f, 0.f);
    REQUIRE(YSE::DEVICE::managerObject::paCallback(nullptr, output, kCallback, nullptr, 0, &mgr) ==
            0);
    const double base = YSE::System().beatPosition(clockName);

    // (2) The patch. The target sits half-way through the sixth block after the
    // clock starts, so it is reached by the clock tick in front of block 5
    // (0-based) and by no earlier one.
    const double target = base + 5.5 * beatsPerBlock;
    YSE::patcher patch;
    patch.create(2);
    YSE::pHandle* point = patch.CreateObject(YSE::OBJ::G_TIMEPOINT, clockName);
    YSE::pHandle* one = patch.CreateObject(YSE::OBJ::G_FLOAT, "1");
    YSE::pHandle* line = patch.CreateObject(YSE::OBJ::D_LINE);
    YSE::pHandle* dac = patch.CreateObject(YSE::OBJ::D_DAC);
    REQUIRE(point != nullptr);
    REQUIRE(one != nullptr);
    REQUIRE(line != nullptr);
    REQUIRE(dac != nullptr);
    point->SetFloatData(0, (float)target);
    patch.Connect(point, 0, one, 0);
    patch.Connect(one, 0, line, 0);
    patch.Connect(line, 0, dac, 0);
    patch.Connect(line, 0, dac, 1);

    YSE::sound s;
    s.create(patch);
    s.relative(true);
    s.play();
    // Attaches the sound and lets the patcher resolve its clock binding. The
    // clock is stopped, so none of these blocks moves it.
    pump();
    REQUIRE(YSE::System().beatPosition(clockName) == doctest::Approx(base));

    // Start the next callback on a block boundary (close() drops the partial
    // block, issue #717), then start the clock.
    YSE::System().closeCurrentDevice();
    YSE::System().setTempo(clockName, kTempo, 0.f);

    std::vector<float> rendered;
    for (int cb = 0; cb < 4; ++cb) {
      for (auto& plane : storage)
        std::fill(plane.begin(), plane.end(), 0.f);
      REQUIRE(YSE::DEVICE::managerObject::paCallback(nullptr, output, kCallback, nullptr, 0,
                                                     &mgr) == 0);
      rendered.insert(rendered.end(), storage[0].begin(), storage[0].end());
    }

    long firstSound = -1;
    for (size_t i = 0; i < rendered.size(); ++i) {
      if (std::fabs(rendered[i]) > 1e-6f) {
        firstSound = (long)i;
        break;
      }
    }
    REQUIRE(firstSound >= 0);
    // Block 5 is the second block of the second callback. Before the fix the
    // second callback's tick moved the clock past the target before its first
    // block, block 4, rendered — one block early here, up to three at worst.
    CHECK(firstSound / (long)YSE::STANDARD_BUFFERSIZE == 5);

    s.stop();
    pump();
    YSE::System().destroyClock(clockName);
    YSE::System().closeCurrentDevice();
  }

#endif // PORTAUDIO_BACKEND

  // ─── speaker layout without a device (issue #668) ───────────────────────────
  //
  // The offline engine used to pick its layout up as a side effect of
  // openDevice(): the backend opened nothing, but the setChannelConf() on the
  // next line ran regardless. #665 made the layout follow the device that
  // actually opened — right for a device session, and it left an offline one
  // (this suite, renderOffline() benchmarks, headless CI) pinned to the
  // CT_STEREO that initShared() installs, with no public way out.
  // system::setChannelConfiguration() is that way out, and this is the
  // user-visible claim it has to make good on: an engine brought up with
  // initOffline(), no device and no deviceSetup anywhere in sight, renders in
  // 5.1.
  //
  // Asserted on what the engine actually mixes into, not just on what the
  // manager was told: getNumberOfOutputs() alone would pass on a manager that
  // stored the request and never applied it. The master resize happens in
  // deviceManager::doOnCallback(), which returns early while no sound is
  // alive — hence the live source below.
  //
  // Placed after the PORTAUDIO_BACKEND region because it needs no backend at
  // all, and before the AudioTest case, which has to stay last (see its note).
  TEST_CASE("system: an offline engine renders in a non-stereo layout (issue #668)") {
    if (!ensureOffline()) return;

    auto& master = YSE::DEVICE::Manager().getMaster();
    REQUIRE(YSE::CHANNEL::Manager().getNumberOfOutputs() == 2u);

    YSE::sound s;
    s.create(g_steady);
    s.relative(true);
    s.play();
    pump();
    REQUIRE(master.GetBuffers().size() == 2u);

    YSE::System().setChannelConfiguration(YSE::CT_51, 6);
    pump();

    CHECK(YSE::CHANNEL::Manager().getNumberOfOutputs() == 6u);
    CHECK(master.GetBuffers().size() == 6u);
    // The layout, not merely the channel count: 5.1 puts the LFE at index 3,
    // and it is the one output excluded from azimuth panning (issue #203).
    CHECK(YSE::CHANNEL::Manager().getOutputIsLFE(3));
    CHECK_FALSE(YSE::CHANNEL::Manager().getOutputIsLFE(0));

    // A zero-output layout is refused with a diagnostic rather than accepted:
    // doOnCallback() would resize the master to nothing on the next block and
    // everything rendered after that would go nowhere — the same failure mode
    // the openDevice() guards in #661 / #665 exist to prevent.
    {
      CapturingLog captured;
      ScopedSink sink(&captured);
      YSE::System().setChannelConfiguration(YSE::CT_STEREO, 0);
      CHECK(captured.contains("no output channels"));
    }
    CHECK(YSE::CHANNEL::Manager().getNumberOfOutputs() == 6u);

    // Chaining, like the other system setters.
    CHECK(&YSE::System().setChannelConfiguration(YSE::CT_STEREO, 2) == &YSE::System());
    pump();
    CHECK(YSE::CHANNEL::Manager().getNumberOfOutputs() == 2u);
    CHECK(master.GetBuffers().size() == 2u);

    s.stop();
    pump();
  }

  // ─── built-in diagnostic tone (internal/AudioTest.cpp) ──────────────────────
  //
  // Decision for issue #418's "test it / gate it / remove it" question: TEST IT.
  //
  // AudioTest is not a scratch path — it is the engine's built-in output
  // diagnostic, reachable from the documented public API
  // (YSE::System().AudioTest(bool)), from the C API (yse_system_audio_test),
  // and from Demo12. Neither the shepard tone nor its low-pass touches any
  // platform or device API: it is a dspSourceObject like any other, so it
  // renders through the offline engine and needs no exclusion.
  //
  // Driven through the *public* entry point, YSE::System().AudioTest(bool),
  // not INTERNAL::Test().On() (issue #570). That distinction is the whole test:
  // AudioTest() used to wrap its one call in `#ifdef __WINDOWS__`, so the tone
  // rendered fine when poked internally while the documented API — and the C
  // API forwarding to it — did nothing at all off Windows. Asserting at the
  // internal level would keep passing through exactly that bug, so this case
  // must stay on the public call for every platform the suite builds on
  // (desktop and Android alike; nothing below needs a backend).
  //
  // Kept last in the file on purpose. YSE::INTERNAL::Test() constructs a
  // function-local static whose destructor deletes the DSP source that its own
  // sound member still refers to, so the tone is stopped and drained here
  // rather than left running into static teardown.
  TEST_CASE("audio test: the built-in diagnostic tone renders through the offline engine") {
    if (!ensureOffline()) return;

    auto& master = YSE::DEVICE::Manager().getMaster();
    REQUIRE(master.GetBuffers().size() > 0);

    // Zero the master mix before every probed block. Two facts make this
    // mandatory rather than tidy: the paCallback case above writes a hand-made
    // non-zero pattern straight into these buffers, and with no sound alive
    // doOnCallback() gates the render off entirely — so nothing ever overwrites
    // that pattern. Probing the buffer as-found therefore reports "signal"
    // whatever AudioTest() did, which is precisely how the #570 no-op stayed
    // invisible: the case passed in a full-suite run while failing when run
    // alone. Clearing first makes every non-zero sample below attributable to
    // the block that was just rendered.
    auto silenceMaster = [&master]() {
      for (size_t c = 0; c < master.GetBuffers().size(); ++c) {
        float* p = master.GetBuffers()[c].getPtr();
        const UInt len = master.GetBuffers()[c].getLength();
        for (UInt i = 0; i < len; ++i)
          p[i] = 0.f;
      }
    };
    auto renderedSignal = [&master]() {
      bool sawSignal = false;
      const float* p = master.GetBuffers()[0].getPtr();
      const UInt len = master.GetBuffers()[0].getLength();
      for (UInt i = 0; i < len; ++i) {
        CHECK(std::isfinite(p[i]));
        if (std::fabs(p[i]) > 1e-6f) sawSignal = true;
      }
      return sawSignal;
    };

    // Baseline: with the tone off, a cleared master stays silent across a
    // render. This is what gives the positive assertion below its meaning — if
    // some earlier case left a source running, this fails and says so instead
    // of quietly standing in for the tone.
    silenceMaster();
    YSE::System().renderOffline(1);
    REQUIRE_FALSE(renderedSignal());

    YSE::System().AudioTest(true);
    pump();

    // The shepard tone is 11 parallel sine octaves through a low-pass; a few
    // rendered blocks in, the master mix must carry signal. Anything finite and
    // non-silent proves the source ran — asserting a level would be asserting
    // the mixer's gain staging, which belongs to the channel suite.
    bool sawSignal = false;
    for (int block = 0; block < 32 && !sawSignal; ++block) {
      silenceMaster();
      YSE::System().renderOffline(1);
      sawSignal = renderedSignal();
    }
    CHECK(sawSignal);

    YSE::System().AudioTest(false);
    pump();
  }

} // TEST_SUITE("devicelayer")
