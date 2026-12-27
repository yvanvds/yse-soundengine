// Tests for the YSE MIDI device backend (YseEngine/midi/midiDeviceManager.cpp
// and YseEngine/midi/device.cpp).
//
// Coverage:
//   - MIDI::DeviceManager() singleton identity
//   - getNumMidiInDevices / getNumMidiOutDevices return non-negative counts
//     (0 on CI without MIDI hardware, ≥1 on a workstation with devices)
//   - Per-device name lookups walk the full enumerated range, and an ID the
//     manager did not count has no name at all — empty on a live backend and
//     on one that failed to initialise alike (issue #585; the latter used to
//     hand back the literal string "Invalid Call")
//   - acquireMidiOutPort(ID) — cache hit on repeat call, nullptr on invalid port
//   - GenerateMidiError(RtMidiError) drives every RtMidiError::Type switch arm
//   - midiOut default state and isPrepared() early-return on every send method
//   - midiOut::create(port) attempt; downstream message sends are no-ops when
//     no device is attached
//   - Raw(string) and Raw(pointer, length) handle 0/1/2/3+ byte inputs without
//     out-of-bounds reads (issue #748 made both length-honest)
//   - Concurrent calls from several threads (issue #757). Every entry point
//     takes the manager's mutex now, because it was already reachable from more
//     than one thread — system.cpp on the control thread, inHub while opening a
//     port, `.midiout` from its list handler, and `.midiinfo`'s rescan on the
//     background pool. `isPrepared` lazily constructs the RtMidi backends and
//     `acquireMidiOutPort` mutates a std::map, so the unsynchronised version was a
//     plain data race. The case below is written for the sanitizer job: on an
//     ordinary run it only proves the calls return and the host-independent
//     answers hold, but under TSan it is what fails if the lock is dropped. It
//     does not compare port counts or names across calls, since another
//     process can add or remove a port at any moment (issue #1358).
//
// The whole TU is guarded by the same YSE_ENABLE_MIDI_DEVICE option that
// gates midiDeviceManager.cpp and device.cpp — when the option is OFF those
// files are not compiled and the deviceManager / midiOut symbols don't exist.
//
// No engine initialisation is required.  The MIDI singleton stands on its own
// and does not depend on PortAudio.

#include <doctest/doctest.h>
#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE

#include "midi/midiDeviceManager.h"
#include "midi/device.hpp"
#include "midi/midiOutSender.h"
#include "support/timer_pacing.hpp"
#include "RtMidi.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if YSE_LINUX
#include <dlfcn.h>
#include <unistd.h>
#endif

TEST_SUITE("midi") {

  // ─── The RtMidi this build compiles against and links (#1418) ───────────────
  //
  // RtMidi.h's inline members call through the backend classes' vtables, so a
  // TU compiled against one release's header and linked to another's library
  // calls whatever sits in those slots now. Windows did that until #1418: the
  // vendored RtMidi.h 4.0.0 with MSYS2's librtmidi 6.0.0. RTMIDI_VERSION is the
  // header this TU sees, through yse::rtmidi as the engine's own TUs do;
  // getVersion() is compiled into the library.

  TEST_CASE("midi rtmidi: every TU sees the RtMidi.h of the RtMidi it links (#1418)") {
    CHECK(RtMidi::getVersion() == std::string(RTMIDI_VERSION));
  }

  // A static RtMidi built without its backend macro falls back to the dummy
  // API without a word: every port count is 0 and nothing fails.
  TEST_CASE("midi rtmidi: the platform's native MIDI backend is compiled in (#1418)") {
    std::vector<RtMidi::Api> apis;
    RtMidi::getCompiledApi(apis);
#if YSE_WINDOWS
    const RtMidi::Api native = RtMidi::WINDOWS_MM;
#else
    const RtMidi::Api native = RtMidi::LINUX_ALSA;
#endif
    CHECK(std::find(apis.begin(), apis.end(), native) != apis.end());
    CHECK(std::find(apis.begin(), apis.end(), RtMidi::RTMIDI_DUMMY) == apis.end());
  }

  // ─── DeviceManager singleton ─────────────────────────────────────────────────

  TEST_CASE("midi deviceManager: DeviceManager() returns the same instance") {
    YSE::MIDI::deviceManager& a = YSE::MIDI::DeviceManager();
    YSE::MIDI::deviceManager& b = YSE::MIDI::DeviceManager();
    CHECK(&a == &b);
  }

  // ─── Device enumeration ──────────────────────────────────────────────────────
  //
  // On CI (no MIDI hardware) the in/out counts are typically 0.  On a developer
  // workstation with virtual or hardware ports they may be ≥1.  The counts are
  // `unsigned int`, so the only failure mode here is a hang / crash inside RtMidi —
  // the call itself should always succeed.

  TEST_CASE("midi deviceManager: getNumMidiInDevices is callable without crash") {
    unsigned int n = YSE::MIDI::DeviceManager().getNumMidiInDevices();
    (void)n;
    CHECK(true);
  }

  TEST_CASE("midi deviceManager: getNumMidiOutDevices is callable without crash") {
    unsigned int n = YSE::MIDI::DeviceManager().getNumMidiOutDevices();
    (void)n;
    CHECK(true);
  }

  TEST_CASE("midi deviceManager: getMidiInDeviceName walks the in-device range") {
    unsigned int n = YSE::MIDI::DeviceManager().getNumMidiInDevices();
    for (unsigned int i = 0; i < n; i++) {
      // Name strings come from RtMidi; a port the manager counted must have a
      // name, since the count and the names come from the same live backend.
      CHECK_FALSE(YSE::MIDI::DeviceManager().getMidiInDeviceName(i).empty());
    }
    CHECK(true);
  }

  TEST_CASE("midi deviceManager: getMidiOutDeviceName walks the out-device range") {
    unsigned int n = YSE::MIDI::DeviceManager().getNumMidiOutDevices();
    for (unsigned int i = 0; i < n; i++) {
      CHECK_FALSE(YSE::MIDI::DeviceManager().getMidiOutDeviceName(i).empty());
    }
    CHECK(true);
  }

  // ─── no device, no name (issue #585) ────────────────────────────────────────
  //
  // The count is the contract: a name only ever comes back for an ID the
  // manager counted. Both branches of the getter must agree on that. With a
  // live backend RtMidi's getPortName warns and returns "" past the end; on the
  // not-prepared path — a host where RtMidiIn/RtMidiOut construction failed,
  // which is every headless Linux box, since there is no ALSA sequencer to talk
  // to — the manager used to return the literal string "Invalid Call" instead,
  // for *any* ID. That is a twelve-character device name as far as a caller can
  // tell, and it contradicted getNumMidi*Devices(), which answers 0 on exactly
  // the same path.
  //
  // The assertions below are host-independent in form but only the backend-less
  // host exercises the fixed branch: on Windows WinMM always initialises, so
  // this is the empty out-of-range answer RtMidi already gave. The branch this
  // pins is what the Linux CI leg runs.

  TEST_CASE("midi deviceManager: an uncounted MIDI in device has no name (#585)") {
    const unsigned int n = YSE::MIDI::DeviceManager().getNumMidiInDevices();
    CHECK(YSE::MIDI::DeviceManager().getMidiInDeviceName(n).empty());
    CHECK(YSE::MIDI::DeviceManager().getMidiInDeviceName(n + 9999).empty());
    // Index 0 on a manager that reports no devices at all: the enumeration a
    // binding does before it has looked at the count, and the case the bug
    // report is written from.
    if (n == 0) {
      CHECK(YSE::MIDI::DeviceManager().getMidiInDeviceName(0).empty());
    }
  }

  TEST_CASE("midi deviceManager: an uncounted MIDI out device has no name (#585)") {
    const unsigned int n = YSE::MIDI::DeviceManager().getNumMidiOutDevices();
    CHECK(YSE::MIDI::DeviceManager().getMidiOutDeviceName(n).empty());
    CHECK(YSE::MIDI::DeviceManager().getMidiOutDeviceName(n + 9999).empty());
    if (n == 0) {
      CHECK(YSE::MIDI::DeviceManager().getMidiOutDeviceName(0).empty());
    }
  }

  // ─── acquireMidiOutPort: cache + invalid-port path ───────────────────────────────

  TEST_CASE("midi deviceManager: acquireMidiOutPort(invalid) returns nullptr") {
    // Port id 9999 is virtually guaranteed to be out of range on any host;
    // RtMidiOut::openPort throws INVALID_PARAMETER, which deviceManager
    // catches and converts to nullptr via the catch arm.
    RtMidiOut* port = YSE::MIDI::DeviceManager().acquireMidiOutPort(9999);
    CHECK(port == nullptr);
  }

  TEST_CASE("midi deviceManager: acquireMidiOutPort(invalid) does not cache on failure") {
    // Regression test for issue #32.  Prior to the fix the impl emplaced the
    // new RtMidiOut into midiOutPorts *before* calling openPort, so when
    // openPort threw the catch returned nullptr but left a partially
    // initialised entry behind — a subsequent call with the same ID hit the
    // cache-hit branch and returned a non-null but useless pointer.  After
    // the fix the cache is only populated on success, so every retry of an
    // invalid ID must return nullptr.
    RtMidiOut* first = YSE::MIDI::DeviceManager().acquireMidiOutPort(9998);
    RtMidiOut* second = YSE::MIDI::DeviceManager().acquireMidiOutPort(9998);
    CHECK(first == nullptr);
    CHECK(second == nullptr);
  }

  // ─── reference-counted output ports (issue #1407) ───────────────────────────
  //
  // Before #1407 an output port, once opened, stayed open until process exit:
  // destroying the `midiOut` (Dart: MidiOut.dispose()) or closing the patch
  // holding a `.midiout` left an exclusive Windows driver taken and an ALSA
  // client in every other process's device list.

  namespace {

    // Whether the manager holds no open output port, waiting for the sender to
    // finish a close if it is running. Paced like the rest of the suite.
    bool outPortsClosed() {
      return TestHelpers::pacedUntil(
          5000, [] { return YSE::MIDI::DeviceManager().openMidiOutPortCount() == 0; });
    }

    // Port 0 opened by the test, or nullptr (with a message) on a host where it
    // cannot open. Requires that nothing else in this process holds a port, so
    // the counts below are the test's own.
    RtMidiOut* acquirePortZero() {
      REQUIRE(outPortsClosed());
      RtMidiOut* port = YSE::MIDI::DeviceManager().acquireMidiOutPort(0);
      if (port == nullptr) MESSAGE("port 0 cannot open on this host: nothing to close");
      return port;
    }

  } // namespace

  TEST_CASE("midi deviceManager: holders of one index share a port, the last release closes it "
            "(#1407)") {
    RtMidiOut* first = acquirePortZero();
    if (first == nullptr) return;
    RtMidiOut* second = YSE::MIDI::DeviceManager().acquireMidiOutPort(0);
    CHECK(second == first);
    CHECK(YSE::MIDI::DeviceManager().midiOutPortReferences(first) == 2u);
    CHECK(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 1u);

    YSE::MIDI::DeviceManager().releaseMidiOutPort(second);
    // One holder left: the port stays open.
    CHECK(YSE::MIDI::DeviceManager().midiOutPortReferences(first) == 1u);
    CHECK(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 1u);

    YSE::MIDI::DeviceManager().releaseMidiOutPort(first);
    CHECK(outPortsClosed());
  }

  TEST_CASE("midiOut: destroying the last midiOut on a port closes it (#1407)") {
    // The issue's repro: MidiOut.open(0) then dispose(). The port used to stay.
    REQUIRE(outPortsClosed());
    {
      YSE::midiOut a;
      a.create(0);
      if (a.rawPort() == nullptr) {
        MESSAGE("port 0 cannot open on this host: nothing to close");
        return;
      }
      {
        YSE::midiOut b;
        b.create(0);
        CHECK(b.rawPort() == a.rawPort());
      }
      // `b` is gone, `a` still holds the port.
      CHECK(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 1u);
      CHECK(YSE::MIDI::DeviceManager().midiOutPortReferences(a.rawPort()) == 1u);
    }
    CHECK(outPortsClosed());
  }

  TEST_CASE("midiOut: create() on another index gives the previous port back (#1407)") {
    REQUIRE(outPortsClosed());
    YSE::midiOut out;
    out.create(0);
    if (out.rawPort() == nullptr) {
      MESSAGE("port 0 cannot open on this host: nothing to close");
      return;
    }
    // Reopening the same index keeps the one port and the one reference.
    RtMidiOut* const opened = out.rawPort();
    out.create(0);
    CHECK(out.rawPort() == opened);
    CHECK(YSE::MIDI::DeviceManager().midiOutPortReferences(opened) == 1u);

    out.create(9999); // no such port: the object ends up closed
    CHECK(out.rawPort() == nullptr);
    CHECK(outPortsClosed());
  }

  TEST_CASE("midi deviceManager: a port acquired again before its close is kept (#1407)") {
    // The release hands the close to the sender; a holder that comes back
    // first takes the still-open port, and the stale request is ignored.
    RtMidiOut* first = acquirePortZero();
    if (first == nullptr) return;

    // Hold the close: with the worker stopped and a message queued for the
    // port, the sender owes it that message and cannot close it yet. The raw
    // hook keeps the message off the wire.
    YSE::MIDI::outSender& sender = YSE::MIDI::OutSender();
    const bool wasRunning = sender.isRunning();
    sender.stop();
    struct Sink {
      static void hook(const YSE::MIDI::rawEvent&, void*) {}
    };
    sender.setRawSendHookForTest(&Sink::hook, nullptr);
    const unsigned char note[3] = {0x90, 60, 100};
    REQUIRE(sender.tryEnqueueNow(first, note, 3));

    YSE::MIDI::DeviceManager().releaseMidiOutPort(first);
    CHECK(sender.pendingCloses() == 1u);
    CHECK(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 1u);

    RtMidiOut* again = YSE::MIDI::DeviceManager().acquireMidiOutPort(0);
    CHECK(again == first);

    sender.stop(); // sends the message, then runs the stale close: a no-op
    CHECK(sender.pendingCloses() == 0u);
    CHECK(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 1u);
    CHECK(YSE::MIDI::DeviceManager().midiOutPortReferences(again) == 1u);

    YSE::MIDI::DeviceManager().releaseMidiOutPort(again);
    CHECK(outPortsClosed());
    sender.setRawSendHookForTest(nullptr, nullptr);
    if (wasRunning) sender.start();
  }

#if YSE_LINUX
  TEST_CASE("midi deviceManager: the ALSA address is read off a port's listed name (#1429)") {
    const YSE::MIDI::alsaAddress through =
        YSE::MIDI::ParseAlsaAddress("Midi Through:Midi Through Port-0 14:0");
    CHECK(through.client == 14);
    CHECK(through.port == 0);
    const YSE::MIDI::alsaAddress second = YSE::MIDI::ParseAlsaAddress("a 1:2 b:c 129:13");
    CHECK(second.client == 129);
    CHECK(second.port == 13);
    for (const char* const none : {"", "system:midi_playback_1", "name 14", "name 14:", "name :0",
                                   "name 14:0x", "name x:0"}) {
      CAPTURE(none);
      const YSE::MIDI::alsaAddress address = YSE::MIDI::ParseAlsaAddress(none);
      CHECK((address.client < 0 || address.port < 0));
    }
  }

  // ─── one backend for the list and the ports (issue #1445) ──────────────────
  //
  // RtMidi without an API takes the first backend that lists a port at that
  // moment. The list was fixed at its first look and every port opened from it
  // chose again, so once ALSA gained a port the list's JACK indices opened ALSA
  // ports, and a list that came up empty on JACK never showed the ALSA device.
  // Only run_midi_on_jack.sh can hide ALSA's ports and bring them back, through
  // the switch its preloaded library exports; elsewhere this has nothing to do.

  namespace {
    struct heardMessages {
      std::mutex lock;
      std::vector<std::vector<unsigned char>> messages;
      void add(const unsigned char* bytes, std::size_t len) {
        const std::scoped_lock hold(lock);
        messages.emplace_back(bytes, bytes + len);
      }
      std::size_t count() {
        const std::scoped_lock hold(lock);
        return messages.size();
      }
      std::vector<unsigned char> first() {
        const std::scoped_lock hold(lock);
        return messages.at(0);
      }
    };

    // The index of the first listed port whose name contains `part`, or -1.
    int listedPort(const std::string& part, bool outputs) {
      auto& devices = YSE::MIDI::DeviceManager();
      const unsigned int n =
          outputs ? devices.getNumMidiOutDevices() : devices.getNumMidiInDevices();
      for (unsigned int i = 0; i < n; ++i) {
        const std::string name =
            outputs ? devices.getMidiOutDeviceName(i) : devices.getMidiInDeviceName(i);
        if (name.find(part) != std::string::npos) return static_cast<int>(i);
      }
      return -1;
    }

    int awaitListedPort(const std::string& part, bool outputs) {
      TestHelpers::pacedUntil(5000, [&] { return listedPort(part, outputs) >= 0; });
      return listedPort(part, outputs);
    }
  } // namespace

  TEST_CASE("midi deviceManager: ports opened by index are on the backend the list comes from "
            "(#1445)") {
    using listSwitch = void (*)(int);
    const auto listAlsaClients =
        reinterpret_cast<listSwitch>(dlsym(RTLD_DEFAULT, "yse_alsa_list_clients"));
    if (listAlsaClients == nullptr) {
      MESSAGE("not under run_midi_on_jack.sh: ALSA's ports cannot be hidden here");
      return;
    }
    std::vector<RtMidi::Api> apis;
    RtMidi::getCompiledApi(apis);
    if (std::find(apis.begin(), apis.end(), RtMidi::UNIX_JACK) == apis.end()) {
      MESSAGE("not under run_midi_on_jack.sh: no JACK backend compiled in");
      return;
    }
    listAlsaClients(0);
    auto& devices = YSE::MIDI::DeviceManager();
    REQUIRE(outPortsClosed());

    // Another application's JACK ports, one each way, there before the list
    // is first looked at: with ALSA listing nothing, the list is on JACK.
    const std::string tag = "yse-1445-" + std::to_string(getpid());
    heardMessages fromYse;
    auto jackSender = std::make_unique<RtMidiOut>(RtMidi::UNIX_JACK, tag + "-sender");
    auto jackReceiver = std::make_unique<RtMidiIn>(RtMidi::UNIX_JACK, tag + "-receiver");
    jackReceiver->setCallback(
        [](double, std::vector<unsigned char>* message, void* user) {
          static_cast<heardMessages*>(user)->add(message->data(), message->size());
        },
        &fromYse);
    jackSender->openVirtualPort("out");
    jackReceiver->openVirtualPort("in");
    const int source = awaitListedPort(tag + "-sender", /*outputs=*/false);
    const int sink = awaitListedPort(tag + "-receiver", /*outputs=*/true);
    REQUIRE(source >= 0);
    REQUIRE(sink >= 0);

    // ALSA lists ports from now on, its own Midi Through and this one at least.
    listAlsaClients(1);
    RtMidiOut alsaSender(RtMidi::LINUX_ALSA, tag + "-alsa");
    alsaSender.openVirtualPort("out");

    {
      // The list's index opens the JACK port it names, not ALSA's port there.
      YSE::midiIn in;
      heardMessages toYse;
      in.setRawCallback([](double, const unsigned char* bytes, std::size_t len,
                           void* user) { static_cast<heardMessages*>(user)->add(bytes, len); },
                        &toYse);
      in.create(static_cast<unsigned int>(source));
      REQUIRE(in.isOpen());
      const std::vector<unsigned char> noteOn{0x90, 60, 100};
      // Until it arrives: the connection may take a JACK cycle to carry it.
      CHECK(TestHelpers::pacedUntil(5000, [&] {
        jackSender->sendMessage(&noteOn);
        return toYse.count() != 0;
      }));
      if (toYse.count() != 0) CHECK(toYse.first() == noteOn);
      in.close();

      YSE::midiOut out;
      out.create(static_cast<unsigned int>(sink));
      CHECK(TestHelpers::pacedUntil(5000, [&] {
        out.ControlChange(YSE::MIDI::CH_01, 7, 100);
        return fromYse.count() != 0;
      }));
      if (fromYse.count() != 0) CHECK(fromYse.first() == std::vector<unsigned char>{0xB0, 7, 100});
    }

    // With every JACK port gone the list is empty, so it moves to ALSA, where
    // a device turned up meanwhile.
    REQUIRE(outPortsClosed());
    jackSender.reset();
    jackReceiver.reset();
    CHECK(awaitListedPort(tag + "-alsa", /*outputs=*/false) >= 0);
    listAlsaClients(0);
  }
#endif

  // ─── virtual output ports (issue #1411) ─────────────────────────────────────

  TEST_CASE("midiOut: a virtual port is its own, held and closed like a device port (#1411)") {
    REQUIRE(outPortsClosed());
    {
      YSE::midiOut a;
      const YSE::MIDI::M_VIRTUAL_PORT result = a.createVirtual("yse-test-virtual-a");
      if (result != YSE::MIDI::VP_OPENED) {
        CHECK(a.rawPort() == nullptr);
        CHECK(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 0u);
        MESSAGE("no virtual MIDI ports on this host");
        return;
      }
      REQUIRE(a.rawPort() != nullptr);
      CHECK(YSE::MIDI::DeviceManager().midiOutPortReferences(a.rawPort()) == 1u);

      // The same name is still a port of its own: virtual ports are not shared.
      YSE::midiOut b;
      CHECK(b.createVirtual("yse-test-virtual-a") == YSE::MIDI::VP_OPENED);
      CHECK(b.rawPort() != a.rawPort());
      CHECK(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 2u);

      // A clip connected to it holds a reference, as on a device port.
      YSE::MIDI::DeviceManager().retainMidiOutPort(a.rawPort());
      CHECK(YSE::MIDI::DeviceManager().midiOutPortReferences(a.rawPort()) == 2u);
      YSE::MIDI::DeviceManager().releaseMidiOutPort(a.rawPort());

      // Moving to a port that does not exist gives the virtual one back.
      b.create(9999);
      CHECK(b.rawPort() == nullptr);
      CHECK(TestHelpers::pacedUntil(
          5000, [] { return YSE::MIDI::DeviceManager().openMidiOutPortCount() == 1u; }));
    }
    CHECK(outPortsClosed());
  }

  // ─── after the ports are closed at exit (issue #1580) ───────────────────────

  TEST_CASE("midi deviceManager: a shut down manager holds and opens nothing (#1580)") {
    // One of its own: the process's manager has to go on after this.
    YSE::MIDI::deviceManager devices;
    YSE::MIDI::M_VIRTUAL_PORT result = YSE::MIDI::VP_FAILED;
    RtMidiOut* const held = devices.acquireVirtualMidiOutPort("yse-test-shutdown", result);
    if (held == nullptr) MESSAGE("no virtual MIDI ports on this host");

    CHECK_FALSE(devices.isShutDown());
    devices.shutdown();
    CHECK(devices.isShutDown());
    CHECK(devices.openMidiOutPortCount() == 0u);

    // The port is gone, so its holder's release must only find that out.
    devices.releaseMidiOutPort(held);
    CHECK(devices.midiOutPortReferences(held) == 0u);

    CHECK(devices.acquireMidiOutPort(0) == nullptr);
    CHECK(devices.acquireVirtualMidiOutPort("yse-test-shutdown", result) == nullptr);
    CHECK(result == YSE::MIDI::VP_FAILED);
    CHECK(devices.openMidiOutPortCount() == 0u);
    CHECK(devices.getNumMidiOutDevices() == 0u);
    CHECK(devices.getMidiInDeviceName(0).empty());
    CHECK(devices.backend() == RtMidi::UNSPECIFIED);
  }

  // ─── concurrent access (issue #757) ─────────────────────────────────────────

  TEST_CASE("midi deviceManager: concurrent callers are safe (#757)") {
    // Four threads hammering all five entry points at once, including the two
    // that mutate state: `isPrepared` (which lazily constructs RtMidiIn /
    // RtMidiOut and flips `initialized`) and `acquireMidiOutPort` (which inserts
    // into a std::map). The out-of-range port ids keep the map's failure path
    // busy without opening real hardware.
    //
    // The check that matters runs under TSan in CI, where an unsynchronised
    // deviceManager reports a race here. What an ordinary run can assert is
    // limited to answers that do not depend on the host (issue #1358): the
    // port count and names are read live from the system MIDI backend (the ALSA
    // sequencer on Linux), so any other process opening or closing a port
    // mid-test — a second test run on the same machine creating virtual ports,
    // a synth starting — changes them. Comparing against a pre-storm snapshot
    // asserted that the host's MIDI topology holds still, which a shared
    // machine does not promise. The live getters are still called every round
    // so they contend for the lock; only their answers go unchecked.
    constexpr int kThreads = 4;
    constexpr int kRounds = 64;
    // No host has this many ports, so these ids are out of range whatever
    // happens to the port list while the test runs.
    constexpr unsigned int kNoSuchPort = 1u << 20;

    std::atomic<int> mismatches{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; t++) {
      workers.emplace_back([&, t] {
        // Host-independent answer: no port this far out has a name. Probed
        // once per thread rather than every round, because on a live backend
        // each out-of-range lookup prints an RtMidi warning.
        if (!YSE::MIDI::DeviceManager().getMidiInDeviceName(kNoSuchPort).empty())
          mismatches.fetch_add(1, std::memory_order_relaxed);
        if (!YSE::MIDI::DeviceManager().getMidiOutDeviceName(kNoSuchPort).empty())
          mismatches.fetch_add(1, std::memory_order_relaxed);

        for (int round = 0; round < kRounds; round++) {
          // At least index 0, so the name getters contend for the lock on a
          // host without ports or without a backend too.
          const unsigned int numIn = std::max(YSE::MIDI::DeviceManager().getNumMidiInDevices(), 1u);
          const unsigned int numOut =
              std::max(YSE::MIDI::DeviceManager().getNumMidiOutDevices(), 1u);
          for (unsigned int i = 0; i < numIn; i++)
            (void)YSE::MIDI::DeviceManager().getMidiInDeviceName(i);
          for (unsigned int i = 0; i < numOut; i++)
            (void)YSE::MIDI::DeviceManager().getMidiOutDeviceName(i);

          // Opening a port that does not exist fails, whatever the host has. A
          // distinct id per thread, so the map is written from four threads
          // rather than four times from one.
          if (YSE::MIDI::DeviceManager().acquireMidiOutPort(kNoSuchPort +
                                                            static_cast<unsigned>(t)) != nullptr) {
            mismatches.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
    }

    for (auto& worker : workers)
      worker.join();

    CHECK(mismatches.load() == 0);
    // Still answering after the storm, and no thread's failed open left a
    // cached entry behind (the #32 failure mode, here under contention).
    for (int t = 0; t < kThreads; t++) {
      CHECK(YSE::MIDI::DeviceManager().acquireMidiOutPort(kNoSuchPort + static_cast<unsigned>(t)) ==
            nullptr);
    }
  }

  // ─── GenerateMidiError: every Type enum arm ─────────────────────────────────
  //
  // GenerateMidiError dispatches on RtMidiError::Type.  Constructing a synthetic
  // error per arm exercises the full switch without needing a real MIDI failure.
  // The function emits to the YSE log; we only require it does not crash.

  TEST_CASE("midi GenerateMidiError: WARNING arm") {
    RtMidiError e("warn", RtMidiError::Type::WARNING);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: DEBUG_WARNING arm") {
    RtMidiError e("dwarn", RtMidiError::Type::DEBUG_WARNING);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: UNSPECIFIED arm") {
    RtMidiError e("unspec", RtMidiError::Type::UNSPECIFIED);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: NO_DEVICES_FOUND arm") {
    RtMidiError e("no devs", RtMidiError::Type::NO_DEVICES_FOUND);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: INVALID_DEVICE arm") {
    RtMidiError e("invdev", RtMidiError::Type::INVALID_DEVICE);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: MEMORY_ERROR arm") {
    RtMidiError e("mem", RtMidiError::Type::MEMORY_ERROR);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: INVALID_PARAMETER arm") {
    RtMidiError e("invparam", RtMidiError::Type::INVALID_PARAMETER);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: INVALID_USE arm") {
    RtMidiError e("invuse", RtMidiError::Type::INVALID_USE);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: DRIVER_ERROR arm") {
    RtMidiError e("drv", RtMidiError::Type::DRIVER_ERROR);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: SYSTEM_ERROR arm") {
    RtMidiError e("sys", RtMidiError::Type::SYSTEM_ERROR);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  TEST_CASE("midi GenerateMidiError: THREAD_ERROR arm") {
    RtMidiError e("thr", RtMidiError::Type::THREAD_ERROR);
    YSE::MIDI::GenerateMidiError(e);
    CHECK(true);
  }

  // ─── midiOut: default state + isPrepared() early-return on every method ─────
  //
  // midiOut() leaves the internal device pointer null; isPrepared() therefore
  // returns false and every send method early-returns.  Calling each entry point
  // in this state covers the "false" branch of the guard without touching real
  // hardware.

  TEST_CASE("midiOut: default construction leaves device pointer null") {
    YSE::midiOut out;
    // No public accessor for `device`; the observable effect is that send
    // methods are no-ops.  Driving them must not crash.
    out.NoteOn(YSE::MIDI::CH_01, 60, 100);
    CHECK(true);
  }

  TEST_CASE("midiOut: NoteOn / NoteOff overloads are safe with no device") {
    YSE::midiOut out;
    out.NoteOn(YSE::MIDI::CH_01, YSE::MIDI::C4, (unsigned char)100);
    out.NoteOn(YSE::MIDI::CH_01, (unsigned char)60, (unsigned char)100);
    out.NoteOff(YSE::MIDI::CH_01, YSE::MIDI::C4, (unsigned char)0);
    out.NoteOff(YSE::MIDI::CH_01, (unsigned char)60, (unsigned char)0);
    CHECK(true);
  }

  TEST_CASE("midiOut: PolyPressure overloads are safe with no device") {
    YSE::midiOut out;
    out.PolyPressure(YSE::MIDI::CH_01, YSE::MIDI::C4, (unsigned char)50);
    out.PolyPressure(YSE::MIDI::CH_01, (unsigned char)60, (unsigned char)50);
    CHECK(true);
  }

  TEST_CASE("midiOut: ChannelPressure / ProgramChange / ControlChange are safe with no device") {
    YSE::midiOut out;
    out.ChannelPressure(YSE::MIDI::CH_01, 100);
    out.ProgramChange(YSE::MIDI::CH_01, 5);
    out.ControlChange(YSE::MIDI::CH_01, 7, 100);
    CHECK(true);
  }

  TEST_CASE("midiOut: AllNotesOff (per-channel + all-channels) are safe with no device") {
    YSE::midiOut out;
    out.AllNotesOff(YSE::MIDI::CH_01);
    out.AllNotesOff();
    CHECK(true);
  }

  TEST_CASE("midiOut: Reset (per-channel + all-channels) is safe with no device") {
    YSE::midiOut out;
    out.Reset(YSE::MIDI::CH_01);
    out.Reset();
    CHECK(true);
  }

  TEST_CASE("midiOut: LocalControl / Omni / Poly toggles are safe with no device") {
    YSE::midiOut out;
    out.LocalControl(true);
    out.LocalControl(false);
    out.Omni(true);
    out.Omni(false);
    out.Poly(true);
    out.Poly(false);
    CHECK(true);
  }

  TEST_CASE("midiOut: Raw byte triple is safe with no device") {
    YSE::midiOut out;
    out.Raw((unsigned char)0x90, (unsigned char)60, (unsigned char)100);
    CHECK(true);
  }

  TEST_CASE("midiOut: Raw(string) handles empty / partial / full inputs") {
    // Since issue #748 Raw(string) sends the whole string rather than exactly
    // three bytes of it, so none of these lengths is a special case any more —
    // what is being driven is that each still returns without reading past the
    // end. Length 0 is the one input Raw refuses outright.
    YSE::midiOut out;
    out.Raw(std::string()); // length 0 — sends nothing
    out.Raw(std::string("\xB0")); // length 1
    out.Raw(std::string("\xB0\x07")); // length 2 — no longer zero-padded to 3
    out.Raw(std::string("\xB0\x07\x64")); // length 3
    out.Raw(std::string("\xB0\x07\x64\xFF\xFF")); // length > 3 — no longer truncated
    CHECK(true);
  }

  TEST_CASE("midiOut: Raw(pointer, length) is safe with no device (#748)") {
    // The length-honest entry point `.midiout` uses for a numeric byte list.
    // A null buffer and a zero length are refused before the port is looked at,
    // so both are safe whether or not one is open.
    YSE::midiOut out;
    const unsigned char message[3] = {0x90, 60, 100};
    out.Raw(message, 3);
    out.Raw(message, 2); // a two-byte message stays two bytes
    out.Raw(message, 0); // nothing to send
    out.Raw(nullptr, 3); // nothing to send it from
    CHECK(true);
  }

  // ─── midiOut::create — invalid-port path ────────────────────────────────────

  TEST_CASE("midiOut::create on an out-of-range port leaves device null") {
    YSE::midiOut out;
    out.create(9999); // DeviceManager returns nullptr → device stays null
    // isPrepared() still false; sends remain no-ops.
    out.NoteOn(YSE::MIDI::CH_01, 60, 100);
    CHECK(true);
  }

} // TEST_SUITE("midi")

#endif // YSE_ENABLE_MIDI_DEVICE
