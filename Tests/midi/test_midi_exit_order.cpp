// A midiOut that the host keeps in a static, made before MIDI::DeviceManager()
// and so destroyed after it (issue #1580). A `.midiout` in a patcher that lives in
// a static gets there too.
//
// The one case only sets that up. What it tests happens after main(), where
// `lateHost` checks it and a crash or a failed check fails the ctest entry
// (yse_tests_midiexitorder). It has a process of its own because the order in
// which the singletons are made is the point.

#include <doctest/doctest.h>
#include "headers/defines.hpp"

#if YSE_ENABLE_MIDI_DEVICE

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "yse.hpp"
#include "midi/device.hpp"
#include "midi/midiDeviceManager.h"
#include "midi/midiOutSender.h"

namespace {

  // Trivially destroyed, so still there at the very end.
  std::atomic<std::size_t> flushed{0};
  std::atomic<std::size_t> openAtFlush{0};

  void countFlushed(const YSE::MIDI::outEvent&, void*) {
    flushed.fetch_add(1);
    openAtFlush.store(YSE::MIDI::DeviceManager().openMidiOutPortCount());
  }

  void requireAtExit(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "after main(): %s\n", what);
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
  }

  // The host's own object: silences its instrument when it goes.
  struct lateHost {
    YSE::midiOut out;
    bool opened = false;

    ~lateHost() {
      if (!opened) return;
      requireAtExit(flushed.load() == 1, "the queued message was not sent");
      requireAtExit(openAtFlush.load() == 1, "its port closed before it was sent");
      requireAtExit(YSE::MIDI::DeviceManager().openMidiOutPortCount() == 0,
                    "the port is still open");
      out.AllNotesOff();
    }
  };

} // namespace

TEST_SUITE("midiexitorder") {

  TEST_CASE("midiexitorder: a midiOut that goes after main() leaves its port alone (#1580)") {
    // Before anything that makes the device manager, so destroyed after it.
    static lateHost host;
    YSE::System().close();
    REQUIRE(YSE::System().initOffline());

    // Windows has no virtual ports, but does have a synth on port 0.
    if (host.out.createVirtual("yse-late") != YSE::MIDI::VP_OPENED) host.out.create(0);
    YSE::System().close();
    if (host.out.rawPort() == nullptr) {
      MESSAGE("no MIDI output port on this host: nothing to close at exit");
      return;
    }
    host.opened = true;

    // Still due when the process ends, as the note-offs of a host that does not
    // call close() are.
    YSE::MIDI::outSender& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&countFlushed, nullptr);
    sender.start();
    constexpr std::int64_t hour = 3600'000'000'000;
    CHECK(sender.tryEnqueue(
        YSE::MIDI::makeNoteOff(host.out.rawPort(), YSE::MIDI::nowNs() + hour, 1, 60, 0.f)));
  }

} // TEST_SUITE("midiexitorder")

#endif // YSE_ENABLE_MIDI_DEVICE
