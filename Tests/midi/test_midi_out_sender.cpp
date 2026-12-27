// Tests for the clip-transport external MIDI-out sender (issue #350).
//
// The sender is the audio-thread -> sender-thread hand-off: the audio thread
// stamps encoded MIDI messages with an absolute steady_clock deadline and
// try_pushes them onto a bounded lock-free SPSC queue; a dedicated worker
// drains the queue and performs the RtMidi send when each message comes due.
//
// Everything here runs against the test send-hook seam, so no RtMidi port is
// ever opened (or dereferenced) — the suite runs headless in CI. Timing
// assertions are one-sided ("never sent before its deadline") so scheduler
// jitter on a loaded CI machine cannot flake them.

#include <doctest/doctest.h>

#if YSE_ENABLE_MIDI_DEVICE

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "midi/midiOutSender.h"
#include "support/timer_pacing.hpp"

namespace {

  using YSE::MIDI::outEvent;

  // Thread-safe recorder for the send hook (fires on the sender thread).
  struct HookRecorder {
    struct Entry {
      outEvent event;
      std::int64_t arrivedNs;
    };
    std::mutex m;
    std::vector<Entry> entries;

    static void hook(const outEvent& e, void* user) {
      auto* self = static_cast<HookRecorder*>(user);
      std::scoped_lock lk(self->m);
      self->entries.push_back({e, YSE::MIDI::nowNs()});
    }

    std::size_t count() {
      std::scoped_lock lk(m);
      return entries.size();
    }
    Entry at(std::size_t i) {
      std::scoped_lock lk(m);
      return entries.at(i);
    }
  };

  // Poll until `recorder` holds at least `n` entries. The budget is counted in
  // deliveries of the suite's reference timer rather than in milliseconds, so it
  // stretches with machine load while a wedged sender thread still fails
  // (issue #753).
  bool awaitCount(HookRecorder& recorder, std::size_t n, int ticks = 5000) {
    return TestHelpers::pacedUntil(ticks, [&] { return recorder.count() >= n; });
  }

} // namespace

TEST_SUITE("midi") {

  // ─── message encoders ──────────────────────────────────────────────────────

  TEST_CASE("midiout: note-on encoding maps channel/pitch/velocity to wire bytes") {
    // clipEvent channels are 1..16 -> status low nibble 0..15.
    outEvent e = YSE::MIDI::makeNoteOn(nullptr, 42, 1, 60, 0.8f);
    CHECK(e.dueNs == 42);
    CHECK(e.len == 3);
    CHECK(e.bytes[0] == 0x90);
    CHECK(e.bytes[1] == 60);
    CHECK(e.bytes[2] == 102); // round(0.8 * 127)

    e = YSE::MIDI::makeNoteOn(nullptr, 0, 16, 127, 1.f);
    CHECK(e.bytes[0] == 0x9F);
    CHECK(e.bytes[2] == 127);
  }

  TEST_CASE("midiout: note-on encoding clamps out-of-range fields") {
    outEvent e = YSE::MIDI::makeNoteOn(nullptr, 0, 0, -3, -1.f); // channel below 1
    CHECK(e.bytes[0] == 0x90);
    CHECK(e.bytes[1] == 0);
    CHECK(e.bytes[2] == 0);

    e = YSE::MIDI::makeNoteOn(nullptr, 0, 99, 200, 2.f); // channel above 16
    CHECK(e.bytes[0] == 0x9F);
    CHECK(e.bytes[1] == 127);
    CHECK(e.bytes[2] == 127);
  }

  TEST_CASE("midiout: note-off encoding uses the 0x80 status") {
    outEvent e = YSE::MIDI::makeNoteOff(nullptr, 0, 2, 64, 0.f);
    CHECK(e.bytes[0] == 0x81);
    CHECK(e.bytes[1] == 64);
    CHECK(e.bytes[2] == 0);
  }

  TEST_CASE("midiout: pitch-wheel encoding maps [-1, 1] onto the 14-bit range") {
    outEvent e = YSE::MIDI::makePitchWheel(nullptr, 0, 1, 0.f); // center
    CHECK(e.bytes[0] == 0xE0);
    CHECK(e.bytes[1] == 0x00); // 8192 & 0x7F
    CHECK(e.bytes[2] == 0x40); // 8192 >> 7

    e = YSE::MIDI::makePitchWheel(nullptr, 0, 1, 1.f); // max, clamped to 16383
    CHECK(e.bytes[1] == 0x7F);
    CHECK(e.bytes[2] == 0x7F);

    e = YSE::MIDI::makePitchWheel(nullptr, 0, 1, -1.f); // min
    CHECK(e.bytes[1] == 0x00);
    CHECK(e.bytes[2] == 0x00);
  }

  // ─── sender thread ─────────────────────────────────────────────────────────

  TEST_CASE("midiout: due messages are delivered to the sink in FIFO order") {
    HookRecorder rec;
    YSE::MIDI::outSender sender;
    sender.setSendHookForTest(&HookRecorder::hook, &rec);
    sender.start();

    const std::int64_t now = YSE::MIDI::nowNs();
    CHECK(sender.tryEnqueue(YSE::MIDI::makeNoteOn(nullptr, now, 1, 60, 0.5f)));
    CHECK(sender.tryEnqueue(YSE::MIDI::makeNoteOn(nullptr, now, 1, 62, 0.5f)));
    CHECK(sender.tryEnqueue(YSE::MIDI::makeNoteOff(nullptr, now, 1, 60, 0.f)));

    REQUIRE(awaitCount(rec, 3));
    CHECK(rec.at(0).event.bytes[1] == 60);
    CHECK(rec.at(0).event.bytes[0] == 0x90);
    CHECK(rec.at(1).event.bytes[1] == 62);
    CHECK(rec.at(2).event.bytes[0] == 0x80);

    sender.stop();
  }

  TEST_CASE("midiout: a message is never sent before its deadline") {
    HookRecorder rec;
    YSE::MIDI::outSender sender;
    sender.setSendHookForTest(&HookRecorder::hook, &rec);
    sender.start();

    const std::int64_t due = YSE::MIDI::nowNs() + 100'000'000; // now + 100 ms
    CHECK(sender.tryEnqueue(YSE::MIDI::makeNoteOn(nullptr, due, 1, 60, 0.5f)));

    REQUIRE(awaitCount(rec, 1));
    // One-sided: the worker only sends once now >= due, so arrival can never
    // precede the deadline (lateness is scheduler-dependent and not asserted).
    CHECK(rec.at(0).arrivedNs >= due);

    sender.stop();
  }

  TEST_CASE("midiout: stop() flushes messages that were not yet due") {
    HookRecorder rec;
    YSE::MIDI::outSender sender;
    sender.setSendHookForTest(&HookRecorder::hook, &rec);
    sender.start();

    // Far-future deadlines: the worker will not send these on its own.
    const std::int64_t due = YSE::MIDI::nowNs() + 3600LL * 1000000000LL;
    CHECK(sender.tryEnqueue(YSE::MIDI::makeNoteOff(nullptr, due, 1, 60, 0.f)));
    CHECK(sender.tryEnqueue(YSE::MIDI::makeNoteOff(nullptr, due, 1, 64, 0.f)));

    sender.stop(); // join + immediate flush — shutdown must not strand note-offs
    CHECK(rec.count() == 2);
    CHECK(rec.at(0).event.bytes[1] == 60);
    CHECK(rec.at(1).event.bytes[1] == 64);
  }

  TEST_CASE("midiout: the hand-off queue is bounded — overflow drops, never grows") {
    YSE::MIDI::outSender sender; // never started: nothing drains the queue
    const std::int64_t now = YSE::MIDI::nowNs();
    bool sawFull = false;
    for (int i = 0; i < 100000 && !sawFull; ++i) {
      sawFull = !sender.tryEnqueue(YSE::MIDI::makeNoteOn(nullptr, now, 1, 60, 0.5f));
    }
    // try_push must refuse (rather than allocate) once the fixed capacity is
    // reached — the audio thread relies on this being wait-free.
    CHECK(sawFull);
  }

  TEST_CASE("midiout: finish() flushes, and no worker starts after it (#1580)") {
    HookRecorder recorder;
    YSE::MIDI::outSender sender;
    sender.setSendHookForTest(&HookRecorder::hook, &recorder);
    sender.start();
    const std::int64_t due = YSE::MIDI::nowNs() + 3600LL * 1000000000LL;
    REQUIRE(sender.tryEnqueue(YSE::MIDI::makeNoteOff(nullptr, due, 1, 60, 0.f)));

    sender.finish();
    CHECK(recorder.count() == 1u);
    CHECK_FALSE(sender.isRunning());
    sender.start();
    CHECK_FALSE(sender.isRunning());
  }

  TEST_CASE("midiout: restart after stop spawns a working sender again") {
    HookRecorder rec;
    YSE::MIDI::outSender sender;
    sender.setSendHookForTest(&HookRecorder::hook, &rec);
    sender.start();
    sender.stop();
    CHECK_FALSE(sender.isRunning());

    sender.start();
    CHECK(sender.isRunning());
    CHECK(sender.tryEnqueue(YSE::MIDI::makeNoteOn(nullptr, YSE::MIDI::nowNs(), 1, 72, 1.f)));
    REQUIRE(awaitCount(rec, 1));
    CHECK(rec.at(0).event.bytes[1] == 72);
    sender.stop();
  }

} // TEST_SUITE("midi")

// ─── closing a released port (issue #1407) ───────────────────────────────────
//
// The device manager hands a released port to the sender rather than closing
// it, because messages for it may still be queued. These pin the sender's half:
// the close comes after every message queued before the request, from either
// queue, and right away when nothing is owed. The close hook stands in for the
// device manager, so no port is opened and the fake one is never dereferenced.

namespace {

  // One timeline for sends and closes, so a test can assert their order.
  struct CloseLog {
    std::mutex m;
    std::vector<std::string> events;
    std::vector<std::int64_t> closedAtNs;

    void add(const std::string& what) {
      std::scoped_lock lk(m);
      events.push_back(what);
    }
    static void sendHook(const outEvent& e, void* user) {
      static_cast<CloseLog*>(user)->add("send " + std::to_string(e.bytes[1]));
    }
    static void rawHook(const YSE::MIDI::rawEvent& e, void* user) {
      static_cast<CloseLog*>(user)->add("raw " + std::to_string(e.bytes[1]));
    }
    static void closeHook(RtMidiOut*, std::uint64_t generation, void* user) {
      auto* self = static_cast<CloseLog*>(user);
      std::scoped_lock lk(self->m);
      self->events.push_back("close " + std::to_string(generation));
      self->closedAtNs.push_back(YSE::MIDI::nowNs());
    }
    std::vector<std::string> snapshot() {
      std::scoped_lock lk(m);
      return events;
    }
    bool awaitEvents(std::size_t n) {
      return TestHelpers::pacedUntil(5000, [&] { return snapshot().size() >= n; });
    }
  };

  alignas(16) unsigned char fakeCloseStorage[16];
  RtMidiOut* const kClosePort = reinterpret_cast<RtMidiOut*>(fakeCloseStorage);

  void hookAll(YSE::MIDI::outSender& sender, CloseLog& log) {
    sender.setSendHookForTest(&CloseLog::sendHook, &log);
    sender.setRawSendHookForTest(&CloseLog::rawHook, &log);
    sender.setCloseHookForTest(&CloseLog::closeHook, &log);
  }

} // namespace

TEST_SUITE("midi") {

  TEST_CASE("midiout close: nothing queued and no worker closes at once (#1407)") {
    // The `midiOut` used on its own: it sends directly and never starts the
    // worker, so a close that waited for the worker would never happen — the
    // port would stay open until process exit, which is the bug.
    CloseLog log;
    YSE::MIDI::outSender sender;
    hookAll(sender, log);

    sender.requestClose(kClosePort, 7);
    const std::vector<std::string> events = log.snapshot();
    REQUIRE(events.size() == 1u);
    CHECK(events[0] == "close 7");
    CHECK(sender.pendingCloses() == 0u);
  }

  TEST_CASE("midiout close: a stopped sender holds the close until its queue is sent (#1407)") {
    // A message queued while the worker is down still owes the port its send,
    // so the request waits — and the next start() sends first, then closes.
    CloseLog log;
    YSE::MIDI::outSender sender;
    hookAll(sender, log);

    const unsigned char note[3] = {0x90, 61, 100};
    REQUIRE(sender.tryEnqueueNow(kClosePort, note, 3));
    sender.requestClose(kClosePort, 1);
    CHECK(log.snapshot().empty());
    CHECK(sender.pendingCloses() == 1u);

    sender.start();
    REQUIRE(log.awaitEvents(2));
    const std::vector<std::string> events = log.snapshot();
    CHECK(events[0] == "raw 61");
    CHECK(events[1] == "close 1");
    sender.stop();
    CHECK(sender.pendingCloses() == 0u);
  }

  TEST_CASE("midiout close: a running sender closes after a message not yet due (#1407)") {
    // The clip-transport case: a note-off stamped a block ahead is still in the
    // scheduled queue when its port is released. The close waits for it.
    CloseLog log;
    YSE::MIDI::outSender sender;
    hookAll(sender, log);
    sender.start();

    const std::int64_t due = YSE::MIDI::nowNs() + 50'000'000; // now + 50 ms
    REQUIRE(sender.tryEnqueue(YSE::MIDI::makeNoteOff(kClosePort, due, 1, 62, 0.f)));
    sender.requestClose(kClosePort, 2);

    REQUIRE(log.awaitEvents(2));
    const std::vector<std::string> events = log.snapshot();
    CHECK(events[0] == "send 62");
    CHECK(events[1] == "close 2");
    // One-sided, like the deadline test above: the close cannot precede the
    // message it waited for.
    {
      std::scoped_lock lk(log.m);
      REQUIRE(log.closedAtNs.size() == 1u);
      CHECK(log.closedAtNs[0] >= due);
    }
    sender.stop();
  }

  TEST_CASE("midiout close: stop() flushes, then closes (#1407)") {
    // Shutdown sends what was queued (the #350 guarantee) and only then gives
    // the released port back.
    CloseLog log;
    YSE::MIDI::outSender sender;
    hookAll(sender, log);
    sender.start();

    const std::int64_t due = YSE::MIDI::nowNs() + 3600LL * 1000000000LL;
    REQUIRE(sender.tryEnqueue(YSE::MIDI::makeNoteOff(kClosePort, due, 1, 63, 0.f)));
    const unsigned char note[3] = {0x80, 64, 0};
    REQUIRE(sender.tryEnqueueNow(kClosePort, note, 3));
    sender.requestClose(kClosePort, 3);

    sender.stop();
    const std::vector<std::string> events = log.snapshot();
    REQUIRE(events.size() == 3u);
    CHECK(events[2] == "close 3");
    CHECK(sender.pendingCloses() == 0u);
  }

  TEST_CASE("midiout close: a message queued after the request does not hold it up (#1407)") {
    // The marks are taken at the request, so traffic queued later — here a
    // message not due for an hour — cannot postpone the close.
    CloseLog log;
    YSE::MIDI::outSender sender;
    hookAll(sender, log);
    sender.start();

    sender.requestClose(kClosePort, 4);
    const std::int64_t due = YSE::MIDI::nowNs() + 3600LL * 1000000000LL;
    REQUIRE(sender.tryEnqueue(YSE::MIDI::makeNoteOn(kClosePort, due, 1, 66, 0.5f)));

    REQUIRE(log.awaitEvents(1));
    CHECK(log.snapshot()[0] == "close 4");
    sender.stop();
  }

} // TEST_SUITE("midi")

#endif // YSE_ENABLE_MIDI_DEVICE
