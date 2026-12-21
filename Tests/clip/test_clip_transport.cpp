// Tests for the clip transport (issue #250): loop a beat-timed note-event list
// against a domain clock, dispatched from the audio thread.
//
// Two layers:
//   * The timing core — transport::evaluateWindow() / releaseAll() — is a pure
//     function of the audio-thread-owned state (event list, loop length,
//     sounding-note set). It is driven here with explicit beat windows against a
//     recording sink, with no engine, clock, or audio device, so every firing
//     rule is deterministic and isolated.
//   * A manager + clock integration smoke test drives CLOCK::Manager().update()
//     and CLIP::Manager().update() directly on the test thread (like the domain
//     clock suite), exercising bind + the create/advance handoff end-to-end.
//
// The suite runs in its own process (yse_tests_clip): it ticks the clock/clip
// managers directly, which must not share a process with a live audio thread.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "yse.hpp"
#include "clip/clip.hpp"
#include "clip/clipTransport.h"
#include "clip/clipManager.h"
#include "clock/clockManager.h"
#include "internal/global.h"
#include "internal/threadPool.h"
#include "synth/synthManager.h"
#include "support/alloc_probe.hpp"
#include "support/inflight_delete.hpp"
#include "support/timer_pacing.hpp"

#if YSE_ENABLE_MIDI_DEVICE
#include <cstdint>
#include "midi/device.hpp"
#include "midi/midiDeviceManager.h"
#include "midi/midiOutSender.h"
#include "support/timer_pacing.hpp"
#endif

namespace {

  // Records every sink call the transport makes so a test can assert the exact
  // firing. Matches the YSE::synth note-API shape the real fan-out targets.
  struct RecordingSink {
    enum Kind { NoteOn, NoteOff, PitchWheel };
    struct Call {
      Kind kind;
      int channel;
      int pitch;
      float value;
    };
    std::vector<Call> calls;

    void noteOn(int ch, int pitch, float vel) {
      calls.push_back({NoteOn, ch, pitch, vel});
    }
    void noteOff(int ch, int pitch, float vel) {
      calls.push_back({NoteOff, ch, pitch, vel});
    }
    void pitchWheel(int ch, float val) {
      calls.push_back({PitchWheel, ch, 0, val});
    }

    int count(Kind k) const {
      int n = 0;
      for (const auto& c : calls)
        if (c.kind == k) ++n;
      return n;
    }
  };

  YSE::clipEvent ev(double start, double dur, int ch, int pitch, float vel = 0.8f,
                    float bend = 0.f) {
    YSE::clipEvent e;
    e.startBeat = start;
    e.durationBeats = dur;
    e.channel = ch;
    e.pitch = pitch;
    e.velocity = vel;
    e.pitchBend = bend;
    return e;
  }

  // Wait until the clock manager's slow-pool delete job has run to completion.
  // The background pool is a single worker over a FIFO ring, so a job pushed
  // after the reap was enqueued cannot finish before the reap does. Returns
  // false if the pool was not running, so a caller that depends on the reap
  // having happened can say so rather than assert on a sequence that did not.
  struct barrierJob : YSE::INTERNAL::threadPoolJob {
    std::atomic<bool> ran{false};
    void run() override {
      ran.store(true);
    }
  };

  bool DrainSlowPool() {
    barrierJob barrier;
    YSE::INTERNAL::Global().addSlowJob(&barrier);
    barrier.join();
    return barrier.ran.load();
  }

  // destroyClock's full retirement sequence: one tick drops the clock from the
  // audio-thread working list, the next enqueues the slow-pool delete job, and
  // the barrier waits for that job to finish.
  //
  // Drain-then-tick, repeatedly, because the manager skips the enqueue while a
  // previous delete job is still queued — and the clock manager is a
  // process-global singleton, so an earlier case in this suite may well have
  // left one in flight. Draining first makes `isQueued()` false at the moment
  // the tick wants to enqueue ours.
  bool ReapClock(const std::string& name) {
    auto& clocks = YSE::CLOCK::Manager();
    clocks.destroyClock(name);
    bool pooled = true;
    for (int i = 0; i < 3; i++) {
      pooled = DrainSlowPool() && pooled;
      clocks.update(0.01f);
    }
    return DrainSlowPool() && pooled;
  }

  // Clocks created purely to reclaim the heap a reaped clock used to occupy, so
  // a dangling read lands on live data rather than on its own stale bytes.
  // Without them a use-after-free on a quiet heap still reads the old value and
  // a regression test would pass on the very bug it exists for.
  constexpr int kFillerClocks = 256;

  std::string FillerName(int i) {
    return "clip.filler" + std::to_string(i);
  }

  void MakeFillerClocks() {
    for (int i = 0; i < kFillerClocks; i++)
      YSE::CLOCK::Manager().createClock(FillerName(i), 60.f * (float)(i + 2));
  }

  void DropFillerClocks() {
    for (int i = 0; i < kFillerClocks; i++)
      YSE::CLOCK::Manager().destroyClock(FillerName(i));
    YSE::CLOCK::Manager().update(0.01f);
  }

  // A transport on its own clock, driven block by block into a recording sink
  // (issue #1428). At 60 BPM a block of 0.25 s is exactly 0.25 beats, so block
  // ends and event beats compare exactly. Every note is kept with the clock
  // beat at the end of the block it was fired in.
  struct ScheduleRig {
    struct Note {
      bool on;
      int pitch;
      double blockEnd;
      bool operator==(const Note& o) const {
        return on == o.on && pitch == o.pitch && blockEnd == o.blockEnd;
      }
    };
    std::string name;
    YSE::CLIP::transport t{nullptr};
    std::vector<Note> notes;

    explicit ScheduleRig(const std::string& clockName, double startAt = 0.0) : name(clockName) {
      REQUIRE(YSE::CLOCK::Manager().createClock(name, 60.f));
      REQUIRE(t.bind(name));
      runTo(startAt);
    }
    ~ScheduleRig() {
      YSE::CLOCK::Manager().destroyClock(name);
      YSE::CLOCK::Manager().update(0.01f);
    }
    ScheduleRig(const ScheduleRig&) = delete;
    ScheduleRig& operator=(const ScheduleRig&) = delete;
    ScheduleRig(ScheduleRig&&) = delete;
    ScheduleRig& operator=(ScheduleRig&&) = delete;

    double beat() const {
      return YSE::CLOCK::Manager().beatPosition(name);
    }
    void block(float seconds = 0.25f) {
      YSE::CLOCK::Manager().update(seconds);
      RecordingSink s;
      t.openBlock();
      t.releasePass(s);
      t.startPass(s);
      for (const auto& c : s.calls)
        notes.push_back({c.kind == RecordingSink::NoteOn, c.pitch, beat()});
    }
    void runTo(double target) {
      while (beat() < target)
        block();
    }
    std::vector<double> onsOf(int pitch) const {
      std::vector<double> at;
      for (const auto& n : notes)
        if (n.on && n.pitch == pitch) at.push_back(n.blockEnd);
      return at;
    }
  };

} // namespace

TEST_SUITE("clip") {

  // ─── timing core: note-on firing ─────────────────────────────────────────

  TEST_CASE("clip: a note fires exactly once when its start crosses the window") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(4.0);
    t.adoptEventsForTest({ev(1.0, 1.0, 1, 60)});

    RecordingSink s;
    t.evaluateWindow(s, 0.0, 2.0); // window (0, 2] contains beat 1
    REQUIRE(s.calls.size() == 1);
    CHECK(s.calls[0].kind == RecordingSink::NoteOn);
    CHECK(s.calls[0].channel == 1);
    CHECK(s.calls[0].pitch == 60);
    CHECK(s.calls[0].value == doctest::Approx(0.8f));
  }

  TEST_CASE("clip: a note whose start is outside the window does not fire") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(4.0);
    t.adoptEventsForTest({ev(3.0, 1.0, 1, 60)});

    RecordingSink s;
    t.evaluateWindow(s, 0.0, 2.0); // beat 3 not in (0, 2]
    CHECK(s.calls.empty());
  }

  TEST_CASE("clip: the window is half-open — a start exactly on `from` waits") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(4.0);
    t.adoptEventsForTest({ev(1.0, 1.0, 1, 60)});

    RecordingSink s;
    t.evaluateWindow(s, 1.0, 2.0); // from == 1.0, start 1.0 is not > from
    CHECK(s.calls.empty());
    t.evaluateWindow(s, 0.0, 1.0); // to == 1.0, start 1.0 <= to -> fires
    CHECK(s.count(RecordingSink::NoteOn) == 1);
  }

  // ─── timing core: note-off scheduling ────────────────────────────────────

  TEST_CASE("clip: a note-off fires when the note's duration elapses") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(8.0);
    t.adoptEventsForTest({ev(1.0, 1.0, 1, 60)}); // on at 1, off at 2

    RecordingSink s;
    t.evaluateWindow(s, 0.0, 1.5); // fires the note-on
    CHECK(s.count(RecordingSink::NoteOn) == 1);
    CHECK(s.count(RecordingSink::NoteOff) == 0);

    t.evaluateWindow(s, 1.5, 3.0); // off-beat 2 falls in this window
    CHECK(s.count(RecordingSink::NoteOff) == 1);
    const auto& off = s.calls.back();
    CHECK(off.channel == 1);
    CHECK(off.pitch == 60);
  }

  // ─── looping ──────────────────────────────────────────────────────────────

  TEST_CASE("clip: an event repeats every loop length") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(4.0);
    t.adoptEventsForTest({ev(1.0, 0.5, 1, 60)});

    RecordingSink s;
    // Beats 0.5 .. 9.0 — the event at loop-phase 1 recurs at absolute beats
    // 1, 5 and 9.
    t.evaluateWindow(s, 0.5, 9.0);
    CHECK(s.count(RecordingSink::NoteOn) == 3);
  }

  TEST_CASE("clip: firing works across a loop boundary") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(4.0);
    t.adoptEventsForTest({ev(1.0, 0.5, 1, 60)});

    RecordingSink s;
    // Window (3, 6] spans the loop boundary at beat 4; the next occurrence is
    // the second loop's phase-1 hit at absolute beat 5.
    t.evaluateWindow(s, 3.0, 6.0);
    CHECK(s.count(RecordingSink::NoteOn) == 1);
  }

  TEST_CASE("clip: loop length <= 0 fires each event at most once") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(0.0);
    t.adoptEventsForTest({ev(2.0, 1.0, 1, 60)});

    RecordingSink s;
    t.evaluateWindow(s, 0.0, 5.0);
    CHECK(s.count(RecordingSink::NoteOn) == 1);
    t.evaluateWindow(s, 5.0, 10.0); // no repeat
    CHECK(s.count(RecordingSink::NoteOn) == 1);
  }

  // ─── list swap survival ─────────────────────────────────────────────────

  TEST_CASE("clip: a sounding note gets its note-off even after it leaves the list") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(8.0);
    t.adoptEventsForTest({ev(1.0, 2.0, 1, 60)}); // on at 1, off at 3

    RecordingSink s;
    t.evaluateWindow(s, 0.5, 1.5); // note-on
    REQUIRE(s.count(RecordingSink::NoteOn) == 1);

    // The event vanishes from the list mid-note.
    t.adoptEventsForTest({});

    t.evaluateWindow(s, 1.5, 3.5); // off-beat 3 still fires from the sounding set
    CHECK(s.count(RecordingSink::NoteOff) == 1);
    CHECK(s.calls.back().pitch == 60);
  }

  // ─── pitch bend ──────────────────────────────────────────────────────────

  TEST_CASE("clip: a per-note pitch bend is emitted just before the note-on") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(4.0);
    t.adoptEventsForTest({ev(1.0, 1.0, 2, 64, 0.5f, 0.25f)});

    RecordingSink s;
    t.evaluateWindow(s, 0.5, 1.5);
    REQUIRE(s.calls.size() == 2);
    CHECK(s.calls[0].kind == RecordingSink::PitchWheel);
    CHECK(s.calls[0].channel == 2);
    CHECK(s.calls[0].value == doctest::Approx(0.25f));
    CHECK(s.calls[1].kind == RecordingSink::NoteOn);
    CHECK(s.calls[1].pitch == 64);
  }

  TEST_CASE("clip: a zero pitch bend emits no pitch-wheel message") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(4.0);
    t.adoptEventsForTest({ev(1.0, 1.0, 1, 60, 0.8f, 0.f)});

    RecordingSink s;
    t.evaluateWindow(s, 0.5, 1.5);
    CHECK(s.count(RecordingSink::PitchWheel) == 0);
    CHECK(s.count(RecordingSink::NoteOn) == 1);
  }

  // ─── scheduled start and stop (issue #1428) ───────────────────────────────

  using Beats = std::vector<double>;
  using Notes = std::vector<ScheduleRig::Note>;

  TEST_CASE("clip: playAt anchors the loop to a beat that is no multiple of it (#1428)") {
    ScheduleRig r("clip.at.loop", 5.0);
    r.t.setLoopForTest(4.0);
    r.t.setEvents({ev(0.0, 0.5, 1, 60), ev(1.0, 0.5, 1, 64)});
    r.t.playAt(6.5);
    r.runTo(6.25);
    CHECK(r.notes.empty());
    CHECK_FALSE(r.t.isPlaying()); // scheduled, not started
    r.runTo(15.0);
    CHECK(r.t.isPlaying());
    CHECK(r.onsOf(60) == Beats{6.5, 10.5, 14.5});
    CHECK(r.onsOf(64) == Beats{7.5, 11.5});
  }

  TEST_CASE("clip: playAt plays a clip without a loop on an advanced clock (#1428)") {
    ScheduleRig r("clip.at.once", 100.0);
    r.t.setLoopForTest(0.0);
    r.t.setEvents({ev(0.0, 0.5, 1, 60), ev(2.0, 0.5, 1, 64)});
    r.t.playAt(101.0);
    r.runTo(110.0);
    CHECK(r.notes ==
          Notes{{true, 60, 101.0}, {false, 60, 101.5}, {true, 64, 103.0}, {false, 64, 103.5}});
  }

  TEST_CASE("clip: an event at the origin fires wherever the start falls in a block (#1428)") {
    for (const double offset : {0.0, 0.1, 0.25}) { // block start, inside, block end
      CAPTURE(offset);
      ScheduleRig r("clip.at.origin", 2.0);
      r.t.setLoopForTest(0.3); // rounds in every pass
      r.t.setEvents({ev(0.0, 0.05, 1, 60)});
      r.t.playAt(2.0 + offset);
      r.block();
      CHECK(r.onsOf(60) == Beats{2.25});
      // Passes at offset + 0.3 k up to 5 beats on, each fired once.
      r.runTo(7.0);
      int passes = 0;
      while (offset + passes * 0.3 <= 5.0)
        ++passes;
      CHECK(r.onsOf(60).size() == static_cast<std::size_t>(passes));
    }
  }

  TEST_CASE("clip: playAt(0) catches beat 0 of a clock that has not run yet (#1428)") {
    ScheduleRig r("clip.at.zero");
    r.t.setEvents({ev(0.0, 0.5, 1, 60)});
    r.t.playAt(0.0);
    r.block(); // the transport's and the clock's first block: beats 0 to 0.25
    CHECK(r.onsOf(60) == Beats{0.25});
  }

  TEST_CASE("clip: playAt on a past beat joins in phase without the missed events (#1428)") {
    ScheduleRig r("clip.at.past", 10.0);
    r.t.setLoopForTest(4.0);
    r.t.setEvents({ev(0.0, 0.5, 1, 60), ev(1.0, 0.5, 1, 64), ev(3.0, 0.5, 1, 67)});
    r.t.playAt(8.5); // 1.5 beats in: 60 and 64 are gone, 67 is at 11.5
    r.block();
    CHECK(r.t.isPlaying());
    CHECK(r.notes.empty());
    r.runTo(13.5);
    CHECK(r.onsOf(67) == Beats{11.5});
    CHECK(r.onsOf(60) == Beats{12.5});
    CHECK(r.onsOf(64) == Beats{13.5});
  }

  TEST_CASE("clip: stopAt inside a block ends the clip on that beat (#1428)") {
    ScheduleRig r("clip.at.stop");
    r.t.setLoopForTest(0.0);
    // The block that ends at 2.25 holds 62 (before the stop), 64 (on it) and 65.
    r.t.setEvents({ev(1.0, 50.0, 1, 60), ev(2.05, 50.0, 1, 62), ev(2.125, 50.0, 1, 64),
                   ev(2.2, 50.0, 1, 65)});
    r.t.playAt(0.0);
    r.t.stopAt(2.125);
    r.runTo(2.0);
    CHECK(r.t.isPlaying());
    CHECK(r.notes == Notes{{true, 60, 1.0}});
    r.runTo(4.0);
    CHECK_FALSE(r.t.isPlaying());
    REQUIRE(r.notes.size() == 4);
    CHECK(r.notes[1] == ScheduleRig::Note{true, 62, 2.25});
    CHECK_FALSE(r.notes[2].on);
    CHECK_FALSE(r.notes[3].on);
    CHECK(r.notes[3].blockEnd == 2.25);
  }

  TEST_CASE("clip: stopAt on a block boundary or a past beat (#1428)") {
    ScheduleRig r("clip.at.stop.edge");
    r.t.setLoopForTest(1.0);
    r.t.setEvents({ev(0.0, 50.0, 1, 60)});
    r.t.playAt(0.0);
    r.t.stopAt(1.0); // the next pass starts on the same beat, and must not
    r.runTo(2.0);
    CHECK(r.notes == Notes{{true, 60, 0.25}, {false, 60, 1.0}});

    r.notes.clear();
    r.t.playAt(3.0);
    r.runTo(3.25);
    r.t.stopAt(2.0);
    r.block();
    CHECK(r.notes == Notes{{true, 60, 3.0}, {false, 60, 3.5}});
    CHECK_FALSE(r.t.isPlaying());
  }

  TEST_CASE("clip: a pending start or stop can be cancelled (#1428)") {
    ScheduleRig r("clip.at.cancel");
    r.t.setLoopForTest(1.0);
    r.t.setEvents({ev(0.0, 0.5, 1, 60)});

    r.t.playAt(2.0);
    r.runTo(1.0);
    r.t.cancelPlayAt();
    r.runTo(3.0);
    CHECK(r.notes.empty());

    r.t.playAt(4.0);
    r.block();
    r.t.stop(); // a plain stop cancels it too ...
    r.t.playAt(5.0); // ... but not the start that comes after it
    r.runTo(5.0);
    CHECK(r.onsOf(60) == Beats{5.0});

    r.t.stopAt(6.0);
    r.block();
    r.t.cancelStopAt();
    r.runTo(7.0);
    CHECK(r.onsOf(60) == Beats{5.0, 6.0, 7.0});

    // Nothing survives a stop: the next play() runs on past the old stop beat.
    r.t.stopAt(8.5);
    r.t.stop();
    r.t.play();
    r.runTo(10.0);
    CHECK(r.t.isPlaying());

    // A beat that is no number is ignored.
    r.t.stopAt(std::numeric_limits<double>::quiet_NaN());
    r.t.playAt(-std::numeric_limits<double>::infinity());
    r.notes.clear();
    r.runTo(12.0);
    CHECK(r.onsOf(60) == Beats{11.0, 12.0});
  }

  TEST_CASE("clip: a scheduled start and stop follow tempo changes and a pause (#1428)") {
    auto& clocks = YSE::CLOCK::Manager();
    ScheduleRig r("clip.at.tempo");
    r.t.setLoopForTest(0.0);
    r.t.setEvents({ev(0.0, 50.0, 1, 60)});
    r.t.playAt(2.0);
    r.t.stopAt(4.0);
    r.runTo(1.0);

    clocks.setTempo(r.name, 0.f, 0.f);
    for (int i = 0; i < 20; ++i)
      r.block();
    CHECK(r.beat() == 1.0);
    CHECK(r.notes.empty());

    clocks.setTempo(r.name, 120.f, 0.f); // half a beat a block
    r.runTo(3.0);
    CHECK(r.notes == Notes{{true, 60, 2.0}});

    clocks.setTempo(r.name, 0.f, 0.f);
    for (int i = 0; i < 20; ++i)
      r.block();
    CHECK(r.notes.size() == 1);
    CHECK(r.t.isPlaying());

    clocks.setTempo(r.name, 30.f, 0.f);
    r.runTo(5.0);
    CHECK(r.notes == Notes{{true, 60, 2.0}, {false, 60, 4.0}});
  }

  TEST_CASE("clip: on a paused clock a start on its beat waits, a reached stop acts (#1428)") {
    auto& clocks = YSE::CLOCK::Manager();
    ScheduleRig r("clip.at.paused", 2.0);
    r.t.setLoopForTest(0.0);
    r.t.setEvents({ev(0.0, 50.0, 1, 60)});
    clocks.setTempo(r.name, 0.f, 0.f);
    r.t.playAt(2.0);
    r.block();
    r.block();
    CHECK(r.notes.empty());
    CHECK_FALSE(r.t.isPlaying());
    clocks.setTempo(r.name, 60.f, 0.f);
    r.block();
    CHECK(r.notes == Notes{{true, 60, 2.25}});

    clocks.setTempo(r.name, 0.f, 0.f);
    r.t.stopAt(2.0);
    r.block();
    CHECK(r.notes == Notes{{true, 60, 2.25}, {false, 60, 2.25}});
    CHECK_FALSE(r.t.isPlaying());
  }

  TEST_CASE("clip: a playing clip starts over on a scheduled beat (#1428)") {
    // Once with playAt alone, and with a stopAt on the same beat in both orders.
    for (const int variant : {0, 1, 2}) {
      CAPTURE(variant);
      ScheduleRig r("clip.at.restart");
      r.t.setLoopForTest(4.0);
      r.t.setEvents({ev(0.0, 4.0, 1, 60)});
      r.t.playAt(0.5);
      r.runTo(1.0);
      if (variant == 1) r.t.stopAt(3.0);
      r.t.playAt(3.0);
      if (variant == 2) r.t.stopAt(3.0);
      r.runTo(7.0);
      CHECK(r.t.isPlaying());
      CHECK(r.notes == Notes{{true, 60, 0.5},
                             {false, 60, 3.0},
                             {true, 60, 3.0},
                             {false, 60, 7.0},
                             {true, 60, 7.0}});
    }
  }

  TEST_CASE("clip: play() keeps counting from the clock's beat 0 (#1428)") {
    ScheduleRig r("clip.at.plain", 5.0);
    r.t.setLoopForTest(4.0);
    r.t.setEvents({ev(0.0, 0.5, 1, 60)});
    r.t.playAt(6.0);
    r.runTo(7.0);
    r.t.play(); // drops the origin at 6
    r.runTo(13.0);
    CHECK(r.onsOf(60) == Beats{6.0, 8.0, 12.0});
  }

  TEST_CASE("clip: scheduled starts and stops do not allocate on the audio thread (#1428)") {
    auto& clocks = YSE::CLOCK::Manager();
    auto& mgr = YSE::CLIP::Manager();
    mgr.clear();
    REQUIRE(clocks.createClock("clip.at.alloc", 60.f));
    clocks.update(0.25f);
    {
      YSE::clip c;
      REQUIRE(c.create("clip.at.alloc"));
      c.loopLength(1.0).setEvents({ev(0.0, 0.5, 1, 60), ev(0.5, 0.5, 1, 64)});
      mgr.update(); // takes the new transport in
      c.playAt(1.0).stopAt(2.5);
      bool played = false;
      int allocations = 0;
      {
        TestHelpers::ProbeScope probe;
        for (int i = 0; i < 12; ++i) {
          clocks.update(0.25f);
          mgr.update();
          played = played || c.isPlaying();
        }
        allocations = TestHelpers::g_alloc_count.load();
      }
      CHECK(allocations == 0);
      CHECK(played);
      CHECK_FALSE(c.isPlaying());
    }
    mgr.update();
    clocks.destroyClock("clip.at.alloc");
    clocks.update(0.01f);
  }

  // ─── releaseAll (stop) ───────────────────────────────────────────────────

  TEST_CASE("clip: releaseAll emits a note-off for everything sounding") {
    YSE::CLIP::transport t(nullptr);
    t.setLoopForTest(8.0);
    t.adoptEventsForTest({ev(1.0, 4.0, 1, 60), ev(1.0, 4.0, 1, 64)});

    RecordingSink s;
    t.evaluateWindow(s, 0.5, 1.5); // both notes on
    REQUIRE(s.count(RecordingSink::NoteOn) == 2);

    t.releaseAll(s);
    CHECK(s.count(RecordingSink::NoteOff) == 2);

    // Idempotent: nothing left sounding.
    RecordingSink s2;
    t.releaseAll(s2);
    CHECK(s2.calls.empty());
  }

  // ─── manager + clock integration ─────────────────────────────────────────

  TEST_CASE("clip: bind resolves a live clock and rejects an unknown name") {
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.bind", 120.f));

    YSE::CLIP::transport t(nullptr);
    CHECK(t.bind("clip.bind"));
    CHECK_FALSE(t.bind("clip.bind.nope"));

    clocks.destroyClock("clip.bind");
    clocks.update(0.01f); // let the audio side retire it
  }

  TEST_CASE("clip: a bound transport survives destroyClock of its clock (#707)") {
    // Issue #707: destroyClock retired the clock, the slow pool freed it, and
    // every bound transport went on dereferencing it in advance() — on the
    // audio thread, every block. The transport cannot notice: isReleased() is
    // itself a load through the dangling pointer. So binding now takes a share
    // of the clock's lifetime and a destroyed clock merely stops advancing.
    //
    // What this case asserts directly is that the sequence completes and the
    // transport keeps running; the *memory* claim is asserted by the asan/tsan
    // CI jobs, for which this is the reproduction — every advance() below is a
    // read that used to be a read of freed memory. The firing consequence is
    // pinned in the MIDI-out case further down, which is this file's only seam
    // onto what advance() actually does.
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.doomed", 60.f)); // 1 beat / second

    YSE::CLIP::transport t(nullptr);
    REQUIRE(t.bind("clip.doomed"));
    t.setLoopForTest(0.0);
    t.setEvents({ev(1.0, 100.0, 1, 60)});
    t.play();

    for (int i = 0; i < 2; ++i) {
      clocks.update(0.25f);
      t.advance();
    }
    CHECK(t.isPlaying());

    REQUIRE(ReapClock("clip.doomed"));
    CHECK_FALSE(clocks.clockExists("clip.doomed"));

    // Reclaim the heap the reap would have freed, and add a same-named
    // replacement: every advance() below is then a read of memory that is
    // definitely somebody else's if the transport is still dangling.
    MakeFillerClocks();
    REQUIRE(clocks.createClock("clip.doomed", 60.f));
    for (int i = 0; i < 16; ++i) {
      clocks.update(0.25f);
      t.advance();
    }
    CHECK(t.isPlaying());
    CHECK(clocks.beatPosition("clip.doomed") == doctest::Approx(4.0));

    t.stop();
    clocks.update(0.25f);
    t.advance();
    CHECK_FALSE(t.isPlaying());

    REQUIRE(ReapClock("clip.doomed"));
    DropFillerClocks();
  }

  TEST_CASE("clip: create -> play -> stop through the manager and a real clock") {
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.run", 60.f)); // 60 BPM -> 1 beat / second

    YSE::clip c;
    REQUIRE(c.create("clip.run"));
    c.loopLength(4.0);
    c.setEvents({ev(1.0, 1.0, 1, 60), ev(2.0, 1.0, 1, 64)});
    CHECK_FALSE(c.isPlaying());

    c.play();
    // Drive a few blocks: clocks first (as in deviceManager::doOnCallback), then
    // the clip transports. This exercises the create->inbox->inUse handoff, the
    // bind, and advance() reading the clock — no synth attached, so we only
    // assert the transport survives and reports the right play state.
    for (int i = 0; i < 8; ++i) {
      clocks.update(0.25f);
      YSE::CLIP::Manager().update();
    }
    CHECK(c.isPlaying());
    CHECK(clocks.beatPosition("clip.run") > 0.0);

    c.stop();
    clocks.update(0.25f);
    YSE::CLIP::Manager().update();
    CHECK_FALSE(c.isPlaying());

    clocks.destroyClock("clip.run");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a clip outliving the session teardown keeps its transport (#974)") {
    // Issue #974: CLIP::Manager().clear() — run by System().close() — freed
    // every transport, including those whose YSE::clip was still alive. The
    // clip's pimpl then dangled: its destructor, and any call, wrote into freed
    // memory. clear() now frees only orphans and re-queues the survivors for
    // the next session. The counts below fail deterministically without the
    // fix (the survivor is gone after clear()); the memory claim itself is
    // gated by the asan run of this suite and of the lifecycle case.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    mgr.clear(); // start from no orphans left behind by earlier cases
    const std::size_t base = mgr.implementationCountForTest();

    REQUIRE(clocks.createClock("clip.teardown", 60.f));
    auto* c = new YSE::clip; // heap: freed storage is poisoned under asan
    REQUIRE(c->create("clip.teardown"));
    c->setEvents({ev(1.0, 1.0, 1, 60)});
    c->play();
    for (int i = 0; i < 4; ++i) {
      clocks.update(0.25f);
      mgr.update();
    }
    CHECK(mgr.implementationCountForTest() == base + 1);

    // Session teardown, in global::close() order: clips, then clocks.
    mgr.clear();
    clocks.clear();
    CHECK(mgr.implementationCountForTest() == base + 1); // survivor kept

    // The clip stays callable with no session, and in the next one.
    c->loopLength(4.0);
    c->setEvents({ev(0.5, 1.0, 1, 62)});
    CHECK(c->isPlaying());
    CHECK_FALSE(c->create("clip.teardown")); // its clock went with the session
    REQUIRE(clocks.createClock("clip.teardown", 60.f));
    CHECK(c->create("clip.teardown"));
    for (int i = 0; i < 4; ++i) {
      clocks.update(0.25f);
      mgr.update(); // picks the re-queued transport up and advances it
    }
    c->stop();
    clocks.update(0.25f);
    mgr.update();
    CHECK_FALSE(c->isPlaying());

    // Destroying it retires the transport through the normal reap path.
    delete c;
    for (int i = 0; i < 3 && mgr.implementationCountForTest() != base; ++i) {
      REQUIRE(DrainSlowPool());
      mgr.update();
    }
    REQUIRE(DrainSlowPool());
    CHECK(mgr.implementationCountForTest() == base);

    clocks.destroyClock("clip.teardown");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: destroying a clip after the session teardown is safe (#974)") {
    // The issue's exact repro at manager level: the clip is destroyed while no
    // session is up. Its transport is left for the next session's reap (or the
    // manager's own destruction at exit); the destructor must only touch live
    // memory.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.teardown.late", 120.f));
    auto* c = new YSE::clip;
    REQUIRE(c->create("clip.teardown.late"));
    mgr.clear();
    clocks.clear();
    delete c; // use-after-free before the fix

    // Next "session": the orphan is reaped normally.
    mgr.update();
    REQUIRE(DrainSlowPool());
    mgr.update();
    REQUIRE(DrainSlowPool());
    mgr.clear();
    CHECK(true);
  }

  TEST_CASE("clip: a clip destroyed just before its synth releases without touching it (#975)") {
    // Destroying a clip now releases its sounding notes on the next block
    // (issue #975). The documented teardown order is clip first, then synth —
    // with nothing in between — so by the time that block runs the synth
    // interface may already be freed. The release must go to the synth's
    // implementation (which outlives the interface until the synth manager
    // reaps it) and never through the interface. Heap-allocated so asan
    // poisons the freed interface: routing the release through it is a
    // use-after-free there.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    mgr.clear();
    const std::size_t base = mgr.implementationCountForTest();
    REQUIRE(clocks.createClock("clip.retire.synth", 60.f)); // 1 beat / second

    auto* s = new YSE::synth;
    s->create();
    int dummyHead = 0;
    YSE::CLIP::transport* t = mgr.addImplementation(reinterpret_cast<YSE::clip*>(&dummyHead));
    REQUIRE(t->bind("clip.retire.synth"));
    t->connect(s);
    t->setEvents({ev(0.5, 100.0, 1, 64)}); // long note: still sounding at destroy
    t->play();
    for (int i = 0; i < 4; ++i) { // -> beat 1: the note-on went to the synth
      clocks.update(0.25f);
      mgr.update();
    }

    t->removeInterface(); // ~clip ...
    delete s; // ... then ~synth, before the engine runs another block
    clocks.update(0.25f);
    mgr.update(); // retire: the note-off goes to the synth's implementation

    for (int i = 0; i < 3 && mgr.implementationCountForTest() != base; ++i) {
      REQUIRE(DrainSlowPool());
      mgr.update();
    }
    REQUIRE(DrainSlowPool());
    CHECK(mgr.implementationCountForTest() == base);

    clocks.destroyClock("clip.retire.synth");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a destroyed clip's synth outlives the synth's delete job (#1447)") {
    // ~clip, then ~synth, then one callback in which the synth manager runs
    // first: it retires the synth's implementation (never attached to a sound,
    // so in one update()) and queues its delete job, which finishes before the
    // CLIP manager's retire() pushes the clip's note-off onto it. Only the
    // reference removeInterface() takes keeps the implementation alive: the
    // count after the job fails without it, and ASan sees the use after free.
    // The last count fails if retire() never gives the reference back.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    auto& synthMgr = YSE::SYNTH::Manager();
    mgr.clear();
    const std::size_t base = mgr.implementationCountForTest();
    REQUIRE(clocks.createClock("clip.retire.reaped", 60.f)); // 1 beat / second

    // Reap the synths earlier cases left behind, so the count moves for ours only.
    const auto synthPass = [&synthMgr] {
      synthMgr.update();
      return DrainSlowPool();
    };
    for (int i = 0; i < 3; ++i)
      REQUIRE(synthPass());
    const std::size_t synths = synthMgr.implementationCount();

    auto* s = new YSE::synth;
    s->create();
    REQUIRE(synthPass()); // into the synth manager's loading list
    REQUIRE(synthMgr.implementationCount() == synths + 1);

    int dummyHead = 0;
    YSE::CLIP::transport* t = mgr.addImplementation(reinterpret_cast<YSE::clip*>(&dummyHead));
    REQUIRE(t->bind("clip.retire.reaped"));
    t->connect(s);
    t->setEvents({ev(0.5, 100.0, 1, 64)}); // long note: still sounding at destroy
    t->play();
    for (int i = 0; i < 4; ++i) { // -> beat 1: the note-on went to the synth
      clocks.update(0.25f);
      mgr.update();
    }

    t->removeInterface(); // ~clip ...
    delete s; // ... then ~synth, before the engine runs another block
    // The next callback: the synth manager first, its delete job done ...
    REQUIRE(synthPass());
    CHECK(synthMgr.implementationCount() == synths + 1); // freed before the fix
    // ... then the clips: retire() pushes the note-off onto the implementation.
    clocks.update(0.25f);
    mgr.update();

    for (int i = 0; i < 3 && synthMgr.implementationCount() != synths; ++i)
      REQUIRE(synthPass());
    CHECK(synthMgr.implementationCount() == synths);
    for (int i = 0; i < 3 && mgr.implementationCountForTest() != base; ++i) {
      REQUIRE(DrainSlowPool());
      mgr.update();
    }
    REQUIRE(DrainSlowPool());
    CHECK(mgr.implementationCountForTest() == base);

    clocks.destroyClock("clip.retire.reaped");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a clip freed by the session teardown gives its synths back (#1450)") {
    // A synth disconnected from a clip, and one still connected when the clip
    // goes, both wait in the clip's release queue with a reference on their
    // implementations. The session closes before another block, so no block
    // retires the transport and clear() frees it. Both synths are destroyed
    // too: their implementations must still be reclaimed. Before the fix the
    // references stayed, and the synth manager's delete job skipped both
    // implementations for good. (clear() now retires the orphan, issue #1453,
    // which drops them.)
    auto& mgr = YSE::CLIP::Manager();
    auto& synthMgr = YSE::SYNTH::Manager();
    mgr.clear();
    const std::size_t base = mgr.implementationCountForTest();

    const auto synthPass = [&synthMgr] {
      synthMgr.update();
      return DrainSlowPool();
    };
    for (int i = 0; i < 3; ++i)
      REQUIRE(synthPass());
    const std::size_t synths = synthMgr.implementationCount();

    auto* leaving = new YSE::synth;
    leaving->create();
    auto* staying = new YSE::synth;
    staying->create();
    REQUIRE(synthPass());
    REQUIRE(synthMgr.implementationCount() == synths + 2);

    int dummyHead = 0;
    YSE::CLIP::transport* t = mgr.addImplementation(reinterpret_cast<YSE::clip*>(&dummyHead));
    t->connect(leaving);
    t->connect(staying);
    mgr.update(); // the transport joins the audio thread's list
    t->disconnect(leaving); // queued for the next block's note-offs
    t->removeInterface(); // ~clip queues `staying` ...
    delete leaving;
    delete staying; // ... and the host destroys both synths

    mgr.clear(); // System::close() before another block
    CHECK(mgr.implementationCountForTest() == base);

    for (int i = 0; i < 3 && synthMgr.implementationCount() != synths; ++i)
      REQUIRE(synthPass());
    CHECK(synthMgr.implementationCount() == synths); // both stayed before the fix
  }

  // ─── Regression: letting go of a synth the audio thread is playing into ─────

  namespace {
    // Eight notes, each starting and ending inside every quarter-beat loop, so a
    // one-beat block keeps the transport delivering for most of its length.
    std::vector<YSE::clipEvent> denseEvents() {
      std::vector<YSE::clipEvent> events;
      events.reserve(8);
      for (int i = 0; i < 8; ++i)
        events.push_back(ev(i * 0.03, 0.01, 1, 60 + i));
      return events;
    }
  } // namespace

  TEST_CASE("clip: a synth can be destroyed right after disconnect while the clip plays (#1439)") {
    // disconnect() used to return while a block could still be using the synth
    // it had loaded. ASan and TSan see the use after free here.
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.disconnect", 60.f)); // 1 beat / second
    {
      YSE::CLIP::transport t(nullptr);
      REQUIRE(t.bind("clip.disconnect"));
      t.loopLength(0.25);
      t.setEvents(denseEvents());
      t.play();

      std::atomic<bool> stop{false};
      std::atomic<int> blocks{0};
      std::thread audio([&] { // stands in for the audio thread
        while (!stop.load(std::memory_order_acquire)) {
          clocks.update(1.f);
          t.advance();
          blocks.fetch_add(1, std::memory_order_relaxed);
        }
      });
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      for (int i = 0; std::chrono::steady_clock::now() < deadline; ++i) {
        auto syn = std::make_unique<YSE::synth>();
        t.connect(syn.get());
        t.disconnect(syn.get());
        syn.reset();
        if (i >= 20000 && blocks.load(std::memory_order_relaxed) >= 5000) break;
      }
      stop.store(true, std::memory_order_release);
      audio.join();
      CHECK(blocks.load() > 0);
    }
    clocks.destroyClock("clip.disconnect");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a synth can be destroyed right after the clip that plays into it (#1439)") {
    // ~clip() used to return while a block that had already seen the interface
    // could still be using the synths. ASan and TSan see the use after free here.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    mgr.clear();
    const std::size_t base = mgr.implementationCountForTest();
    REQUIRE(clocks.createClock("clip.destroy", 60.f)); // 1 beat / second

    std::atomic<bool> stop{false};
    std::atomic<unsigned> blocks{0};
    // Nothing keeps create() out of a block: the constructor already hands the
    // transport to the audio thread, so bind() races openBlock()'s read of the
    // clock pointer (#1444). TSan sees that race without the atomic.
    std::thread audio([&] { // stands in for the audio thread
      while (!stop.load(std::memory_order_acquire)) {
        clocks.update(1.f);
        mgr.update();
        blocks.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::yield();
      }
    });

    bool bound = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (int i = 0; i < 5000 && bound && std::chrono::steady_clock::now() < deadline; ++i) {
      auto syn = std::make_unique<YSE::synth>();
      auto c = std::make_unique<YSE::clip>();
      bound = c->create("clip.destroy");
      c->loopLength(0.25).setEvents(denseEvents()).connect(*syn).play();
      // Destroy it in mid-playback: the first block only seeds play().
      const unsigned start = blocks.load(std::memory_order_relaxed);
      while (blocks.load(std::memory_order_relaxed) - start < 3)
        std::this_thread::yield();
      c.reset();
      syn.reset();
    }
    stop.store(true, std::memory_order_release);
    audio.join();
    CHECK(bound);

    for (int i = 0; i < 5 && mgr.implementationCountForTest() != base; ++i) {
      mgr.update();
      REQUIRE(DrainSlowPool());
    }
    CHECK(mgr.implementationCountForTest() == base);
    clocks.destroyClock("clip.destroy");
    clocks.update(0.01f);
  }

#if YSE_ENABLE_MIDI_DEVICE

  // ─── external MIDI-out sink (issue #350) ──────────────────────────────────
  //
  // The transport's audio-thread side stamps fired events with the block's
  // absolute send time and try_pushes them onto MIDI::OutSender()'s bounded
  // queue; the dedicated sender thread performs the send. The test send-hook
  // intercepts before any RtMidi call, so the "port" below is a dummy pointer
  // that is stored and compared but never dereferenced.

  struct MidiHookRecorder {
    struct Entry {
      YSE::MIDI::outEvent event;
    };
    std::mutex m;
    std::vector<Entry> entries;

    static void hook(const YSE::MIDI::outEvent& e, void* user) {
      auto* self = static_cast<MidiHookRecorder*>(user);
      std::scoped_lock lk(self->m);
      self->entries.push_back({e});
    }

    std::size_t count() {
      std::scoped_lock lk(m);
      return entries.size();
    }
    Entry at(std::size_t i) {
      std::scoped_lock lk(m);
      return entries.at(i);
    }
    // The budget is counted in deliveries of the suite's reference timer rather
    // than in milliseconds, so it stretches with machine load while a wedged
    // sender thread still fails (issue #753).
    bool await(std::size_t n, int ticks = 5000) {
      return TestHelpers::pacedUntil(ticks, [&] { return count() >= n; });
    }
  };

  // ─── the clip's reference on its MIDI-out port (issue #1407) ──────────────
  //
  // A connected clip holds the port open on its own, so the `midiOut` that
  // opened it may go; disconnecting, or freeing the transport, gives it back.
  // These open a real port 0 when the host has one (the ALSA `Midi Through`
  // port on a Linux workstation) and nothing is ever played: the transports
  // never start.

  namespace {
    bool noOutPortOpen() {
      return TestHelpers::pacedUntil(
          5000, [] { return YSE::MIDI::DeviceManager().openMidiOutPortCount() == 0; });
    }
  } // namespace

  TEST_CASE("clip: a connected clip holds its MIDI-out port, disconnect gives it back (#1407)") {
    auto& devices = YSE::MIDI::DeviceManager();
    REQUIRE(noOutPortOpen());

    YSE::CLIP::transport t(nullptr);
    RtMidiOut* port = nullptr;
    {
      YSE::midiOut out;
      out.create(0);
      port = out.rawPort();
      if (port == nullptr) {
        MESSAGE("port 0 cannot open on this host: nothing to hold");
        return;
      }
      t.connectMidiOut(port);
      CHECK(devices.midiOutPortReferences(port) == 2u);
      t.connectMidiOut(port); // already connected: no second reference
      CHECK(devices.midiOutPortReferences(port) == 2u);
    }
    // The midiOut is gone; the clip's reference keeps the device open.
    CHECK(devices.openMidiOutPortCount() == 1u);
    CHECK(devices.midiOutPortReferences(port) == 1u);

    t.disconnectMidiOut(port);
    CHECK(noOutPortOpen());
    YSE::MIDI::OutSender().stop();
  }

  TEST_CASE("clip: a freed transport gives its MIDI-out port back (#1407)") {
    REQUIRE(noOutPortOpen());
    {
      YSE::CLIP::transport t(nullptr);
      YSE::midiOut out; // destroyed first, so the transport holds the last reference
      out.create(0);
      if (out.rawPort() == nullptr) {
        MESSAGE("port 0 cannot open on this host: nothing to hold");
        return;
      }
      t.connectMidiOut(out.rawPort());
    }
    CHECK(noOutPortOpen());
    YSE::MIDI::OutSender().stop();
  }

  TEST_CASE("clip: a connected MIDI-out port receives time-stamped note bytes") {
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.midiout", 60.f)); // 1 beat / second

    MidiHookRecorder rec;
    auto& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);

    int dummy = 0; // never dereferenced — the hook intercepts before the send
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummy);

    {
      YSE::CLIP::transport t(nullptr);
      REQUIRE(t.bind("clip.midiout"));
      t.connectMidiOut(fakePort); // lazily starts the sender thread
      CHECK(sender.isRunning());
      t.setLoopForTest(0.0);
      t.setEvents({ev(1.0, 1.0, 1, 60)}); // on at beat 1, off at beat 2
      t.play();

      // Drive blocks like deviceManager::doOnCallback: clock first, then the
      // transport. 0.25 s per update at 60 BPM = 0.25 beats per block.
      for (int i = 0; i < 6; ++i) { // -> beat 1.5: the note-on has fired
        clocks.update(0.25f);
        t.advance();
      }
      REQUIRE(rec.await(1));
      auto on = rec.at(0);
      CHECK(on.event.port == fakePort);
      CHECK(on.event.bytes[0] == 0x90); // channel 1 -> status nibble 0
      CHECK(on.event.bytes[1] == 60);
      CHECK(on.event.bytes[2] == 102); // round(0.8 * 127)
      CHECK(on.event.dueNs > 0);

      for (int i = 0; i < 4; ++i) { // -> beat 2.5: the note-off has fired
        clocks.update(0.25f);
        t.advance();
      }
      REQUIRE(rec.await(2));
      auto off = rec.at(1);
      CHECK(off.event.bytes[0] == 0x80);
      CHECK(off.event.bytes[1] == 60);
      // Deadlines are paced forward one block at a time — never backwards.
      CHECK(off.event.dueNs >= on.event.dueNs);
    }

    sender.setSendHookForTest(nullptr, nullptr);
    sender.stop();
    clocks.destroyClock("clip.midiout");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: stopping a clip releases sounding notes to the MIDI-out sink") {
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.midiout.stop", 60.f));

    MidiHookRecorder rec;
    auto& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);

    int dummy = 0;
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummy);

    {
      YSE::CLIP::transport t(nullptr);
      REQUIRE(t.bind("clip.midiout.stop"));
      t.connectMidiOut(fakePort);
      t.setLoopForTest(0.0);
      t.setEvents({ev(0.5, 100.0, 1, 64)}); // long note: still sounding at stop
      t.play();

      for (int i = 0; i < 4; ++i) { // -> beat 1: note-on fired, off at beat 100.5
        clocks.update(0.25f);
        t.advance();
      }
      REQUIRE(rec.await(1));
      CHECK(rec.at(0).event.bytes[0] == 0x90);

      t.stop();
      clocks.update(0.25f);
      t.advance(); // releaseAll runs through the same sink

      REQUIRE(rec.await(2));
      CHECK(rec.at(1).event.bytes[0] == 0x80);
      CHECK(rec.at(1).event.bytes[1] == 64);

      // disconnect: further playback reaches no port.
      t.disconnectMidiOut(fakePort);
      t.play();
      for (int i = 0; i < 8; ++i) {
        clocks.update(0.25f);
        t.advance();
      }
      t.stop();
      clocks.update(0.25f);
      t.advance();
      CHECK(rec.count() == 2);
    }

    sender.setSendHookForTest(nullptr, nullptr);
    sender.stop();
    clocks.destroyClock("clip.midiout.stop");
    clocks.update(0.01f);
  }

  // ─── Regression: disconnecting a port the clip is sounding notes on ───────
  //
  // disconnectMidiOut() used to clear the slot and give the reference back, so
  // a note the clip had started on the port never got its note-off there
  // (issue #1443).

  TEST_CASE("clip: a disconnected MIDI-out port gets its note-offs (#1443)") {
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.midiout.letgo", 60.f)); // 1 beat / second

    MidiHookRecorder rec;
    auto& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);
    int dummy = 0;
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummy);
    int otherDummy = 0;
    auto* otherPort = reinterpret_cast<RtMidiOut*>(&otherDummy);

    {
      YSE::CLIP::transport t(nullptr);
      REQUIRE(t.bind("clip.midiout.letgo"));
      t.connectMidiOut(fakePort);
      t.connectMidiOut(otherPort); // stays connected
      t.setLoopForTest(0.0);
      const double start = clocks.beatPosition("clip.midiout.letgo") + 0.5;
      t.setEvents({ev(start, 100.0, 1, 64)}); // long note: sounding at disconnect
      t.play();
      for (int i = 0; i < 4; ++i) { // note-on fired, note-off far ahead
        clocks.update(0.25f);
        t.advance();
      }
      REQUIRE(rec.await(2)); // one note-on per port

      t.disconnectMidiOut(fakePort);
      clocks.update(0.25f);
      t.advance(); // the release block
      REQUIRE(rec.await(3));
      const auto off = rec.at(2);
      CHECK(off.event.port == fakePort);
      CHECK(off.event.bytes[0] == 0x80);
      CHECK(off.event.bytes[1] == 64);

      // The note plays on in the port still connected, and its end goes there
      // only.
      t.stop();
      clocks.update(0.25f);
      t.advance();
      sender.stop(); // joins and flushes: everything handed over is recorded
      REQUIRE(rec.count() == 4);
      CHECK(rec.at(3).event.port == otherPort);
      CHECK(rec.at(3).event.bytes[0] == 0x80);
      sender.start();
      t.disconnectMidiOut(otherPort);
    }

    sender.setSendHookForTest(nullptr, nullptr);
    sender.stop();
    clocks.destroyClock("clip.midiout.letgo");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a port disconnected before ~clip gets its note-offs (#1443)") {
    // The release block never comes: retire() is the clip's last one.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    mgr.clear();
    const std::size_t base = mgr.implementationCountForTest();
    REQUIRE(clocks.createClock("clip.midiout.letgo.retire", 60.f));

    MidiHookRecorder rec;
    auto& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);
    int dummyPort = 0;
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummyPort);
    int dummyHead = 0;
    auto* fakeHead = reinterpret_cast<YSE::clip*>(&dummyHead);

    YSE::CLIP::transport* t = mgr.addImplementation(fakeHead);
    REQUIRE(t->bind("clip.midiout.letgo.retire"));
    t->connectMidiOut(fakePort);
    const double start = clocks.beatPosition("clip.midiout.letgo.retire") + 0.5;
    t->setEvents({ev(start, 100.0, 1, 64)});
    t->play();
    for (int i = 0; i < 4; ++i) {
      clocks.update(0.25f);
      mgr.update();
    }
    REQUIRE(rec.await(1));

    t->disconnectMidiOut(fakePort);
    t->removeInterface(); // what ~clip does
    clocks.update(0.25f);
    mgr.update(); // retire
    sender.stop();
    REQUIRE(rec.count() == 2);
    CHECK(rec.at(1).event.port == fakePort);
    CHECK(rec.at(1).event.bytes[0] == 0x80);
    CHECK(rec.at(1).event.bytes[1] == 64);
    sender.setSendHookForTest(nullptr, nullptr);

    for (int i = 0; i < 3 && mgr.implementationCountForTest() != base; ++i) {
      REQUIRE(DrainSlowPool());
      mgr.update();
    }
    REQUIRE(DrainSlowPool());
    CHECK(mgr.implementationCountForTest() == base);
    clocks.destroyClock("clip.midiout.letgo.retire");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a clip freed by the session teardown sends its ports their note-offs "
            "(#1453)") {
    // The clip is destroyed and the session closes before another block, so
    // no block retires the transport: clear() frees it. One port is still
    // connected, the other was let go of just before: both are owed the
    // note-off of the note the clip sounds. Before the fix clear() freed the
    // transport without them, and hardware behind a port kept the note.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    mgr.clear();
    const std::size_t base = mgr.implementationCountForTest();
    REQUIRE(clocks.createClock("clip.midiout.teardown", 60.f));

    MidiHookRecorder rec;
    auto& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);
    int dummyStaying = 0;
    auto* staying = reinterpret_cast<RtMidiOut*>(&dummyStaying);
    int dummyLeaving = 0;
    auto* leaving = reinterpret_cast<RtMidiOut*>(&dummyLeaving);
    int dummyHead = 0;
    auto* fakeHead = reinterpret_cast<YSE::clip*>(&dummyHead);

    YSE::CLIP::transport* t = mgr.addImplementation(fakeHead);
    REQUIRE(t->bind("clip.midiout.teardown"));
    t->connectMidiOut(staying);
    t->connectMidiOut(leaving);
    const double start = clocks.beatPosition("clip.midiout.teardown") + 0.5;
    t->setEvents({ev(start, 100.0, 1, 64)}); // long note: sounding at teardown
    t->play();
    for (int i = 0; i < 4; ++i) {
      clocks.update(0.25f);
      mgr.update();
    }
    REQUIRE(rec.await(2)); // one note-on per port

    t->disconnectMidiOut(leaving);
    t->removeInterface(); // what ~clip does
    // Session teardown, in global::close() order: clips, clocks, the sender.
    mgr.clear();
    CHECK(mgr.implementationCountForTest() == base);
    clocks.clear();
    sender.stop(); // joins and flushes: everything handed over is recorded
    REQUIRE(rec.count() == 4); // 2 before the fix: no note-off went out
    bool offStaying = false;
    bool offLeaving = false;
    for (std::size_t i = 2; i < 4; ++i) {
      const auto e = rec.at(i).event;
      CHECK(e.bytes[0] == 0x80);
      CHECK(e.bytes[1] == 64);
      offStaying = offStaying || e.port == staying;
      offLeaving = offLeaving || e.port == leaving;
    }
    CHECK(offStaying);
    CHECK(offLeaving);
    sender.setSendHookForTest(nullptr, nullptr);
  }

  TEST_CASE("clip: a port owed note-offs is given back once they are queued (#1443)") {
    // disconnectMidiOut() keeps the reference while the clip still owes the
    // port note-offs, and the manager's delete pass gives it back after the
    // block that queues them. A real port 0, as in the #1407 cases; the send
    // hook keeps the notes off the wire.
    auto& devices = YSE::MIDI::DeviceManager();
    REQUIRE(noOutPortOpen());
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    mgr.clear();
    const std::size_t base = mgr.implementationCountForTest();
    REQUIRE(clocks.createClock("clip.midiout.letgo.ref", 60.f));

    MidiHookRecorder rec;
    auto& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);
    int dummyHead = 0;
    auto* fakeHead = reinterpret_cast<YSE::clip*>(&dummyHead);

    YSE::CLIP::transport* t = mgr.addImplementation(fakeHead);
    RtMidiOut* port = nullptr;
    {
      YSE::midiOut out;
      out.create(0);
      port = out.rawPort();
      if (port != nullptr) t->connectMidiOut(port);
    } // the clip holds the last reference
    if (port == nullptr) {
      MESSAGE("port 0 cannot open on this host: nothing to hold");
    } else {
      REQUIRE(t->bind("clip.midiout.letgo.ref"));
      const double start = clocks.beatPosition("clip.midiout.letgo.ref") + 0.5;
      t->setEvents({ev(start, 100.0, 1, 64)});
      t->play();
      for (int i = 0; i < 4; ++i) {
        clocks.update(0.25f);
        mgr.update();
      }
      REQUIRE(rec.await(1));

      t->disconnectMidiOut(port);
      CHECK(devices.midiOutPortReferences(port) == 1u); // owed a note-off
      clocks.update(0.25f);
      mgr.update(); // queues it, and asks for a delete pass
      REQUIRE(rec.await(2));
      CHECK(rec.at(1).event.bytes[0] == 0x80);
      mgr.update(); // queues the pass
      REQUIRE(DrainSlowPool());
      CHECK(noOutPortOpen());
    }

    sender.setSendHookForTest(nullptr, nullptr);
    t->removeInterface();
    for (int i = 0; i < 4 && mgr.implementationCountForTest() != base; ++i) {
      mgr.update();
      REQUIRE(DrainSlowPool());
    }
    CHECK(mgr.implementationCountForTest() == base);
    sender.stop();
    clocks.destroyClock("clip.midiout.letgo.ref");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a transport on a destroyed clock stops firing rather than dangling (#707)") {
    // The behavioural half of #707. The transport is bound to a clock that is
    // then destroyed and reaped, and a *new* clock of the same name is run well
    // past a later event. If the binding had followed the freed clock's
    // recycled memory, the beat would jump and that later event would fire.
    // With the binding owning a share, the clock it holds simply stopped: the
    // beat is frozen, the window never advances, nothing more comes out.
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.midiout.doomed", 60.f)); // 1 beat / second

    MidiHookRecorder rec;
    auto& sender = YSE::MIDI::OutSender();
    sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);

    int dummy = 0;
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummy);

    {
      YSE::CLIP::transport t(nullptr);
      REQUIRE(t.bind("clip.midiout.doomed"));
      t.connectMidiOut(fakePort);
      t.setLoopForTest(0.0);
      // Beat 1 fires while the clock is alive (the anchor that proves the pipe
      // works); beat 5 must never fire. Both notes are long enough that no
      // note-off is due either.
      t.setEvents({ev(1.0, 100.0, 1, 60), ev(5.0, 100.0, 1, 62)});
      t.play();

      for (int i = 0; i < 6; ++i) { // -> beat 1.5
        clocks.update(0.25f);
        t.advance();
      }
      REQUIRE(rec.await(1));
      CHECK(rec.at(0).event.bytes[1] == 60);

      REQUIRE(ReapClock("clip.midiout.doomed"));
      // Reclaim the reaped clock's heap, then run a same-named replacement well
      // past the beat-5 event. A transport still reading the freed clock sees a
      // beat that jumps, and fires.
      MakeFillerClocks();
      REQUIRE(clocks.createClock("clip.midiout.doomed", 60.f));

      // Eight beats on the replacement — three times past the beat-5 event.
      for (int i = 0; i < 32; ++i) {
        clocks.update(0.25f);
        t.advance();
      }
      CHECK(clocks.beatPosition("clip.midiout.doomed") == doctest::Approx(8.0));
      // "Nothing more arrived" was a fixed 200 ms window, which can only ever
      // show that the window was short. The sender publishes a real handshake
      // instead: stop() joins its worker and then flushes the queue, so on
      // return the recorder holds everything the transport ever handed over and
      // a beat-5 note-on would be in it (issue #753). Restarted immediately for
      // the release below.
      sender.stop();
      CHECK_FALSE(rec.count() >= 2);
      CHECK(rec.count() == 1);
      sender.start();

      t.stop();
      clocks.update(0.25f);
      t.advance(); // releaseAll: the beat-1 note is still sounding
      REQUIRE(rec.await(2));
      CHECK(rec.at(1).event.bytes[0] == 0x80);
      CHECK(rec.at(1).event.bytes[1] == 60);
      t.disconnectMidiOut(fakePort);
    }

    sender.setSendHookForTest(nullptr, nullptr);
    sender.stop();
    REQUIRE(ReapClock("clip.midiout.doomed"));
    DropFillerClocks();
  }

  TEST_CASE("clip: destroying a playing clip releases its sounding notes (#975)") {
    // Issue #975: ~clip only orphans the transport, and the manager used to
    // retire an orphan without advancing it, so releaseAll never ran and a
    // note-on on the wire was never followed by its note-off. The same held for
    // stop() immediately followed by destruction, since stop() is only an
    // intent the next block acts on. Both run here through the real manager:
    // the transport is registered with a stand-in head (stored and compared,
    // never dereferenced) and orphaned exactly as ~clip does it.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    mgr.clear(); // start from no orphans left behind by earlier cases
    const std::size_t base = mgr.implementationCountForTest();
    REQUIRE(clocks.createClock("clip.retire", 60.f)); // 1 beat / second

    auto& sender = YSE::MIDI::OutSender();
    int dummyPort = 0;
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummyPort);
    int dummyHead = 0;
    auto* fakeHead = reinterpret_cast<YSE::clip*>(&dummyHead);

    for (const bool stopFirst : {false, true}) {
      CAPTURE(stopFirst);
      MidiHookRecorder rec;
      sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);

      YSE::CLIP::transport* t = mgr.addImplementation(fakeHead);
      REQUIRE(t->bind("clip.retire"));
      t->connectMidiOut(fakePort); // (re)starts the sender thread
      // No loop, so the start is placed ahead of wherever the clock is now.
      // Long note: still sounding at destroy.
      const double start = clocks.beatPosition("clip.retire") + 0.5;
      t->setEvents({ev(start, 100.0, 1, 64)});
      t->play();
      for (int i = 0; i < 4; ++i) { // -> start + 0.5: note-on fired, off far ahead
        clocks.update(0.25f);
        mgr.update();
      }
      REQUIRE(rec.await(1));
      CHECK(rec.at(0).event.bytes[0] == 0x90);

      // stop() then destroy before the next block: isPlaying() already reads
      // false, so the host has no way to know the stop was never processed.
      if (stopFirst) t->stop();
      t->removeInterface(); // what ~clip does

      clocks.update(0.25f);
      mgr.update(); // retires the orphan — and must release its note first
      sender.stop(); // joins and flushes: everything handed over is recorded
      REQUIRE(rec.count() == 2);
      CHECK(rec.at(1).event.bytes[0] == 0x80);
      CHECK(rec.at(1).event.bytes[1] == 64);
      CHECK(rec.at(1).event.port == fakePort);
      sender.setSendHookForTest(nullptr, nullptr);

      // The orphan is still reaped through the normal slow-pool path.
      for (int i = 0; i < 3 && mgr.implementationCountForTest() != base; ++i) {
        REQUIRE(DrainSlowPool());
        mgr.update();
      }
      REQUIRE(DrainSlowPool());
      CHECK(mgr.implementationCountForTest() == base);
    }

    clocks.destroyClock("clip.retire");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a block in progress leaves a destroyed clip to retire() (#1439)") {
    // The manager checks once per block whether the interface still exists, so
    // ~clip can come between that check and either half of the block. By then
    // the host may have destroyed the synths, so neither half may deliver
    // anything; what they skip must not be lost either, or a note would hang.
    // The MIDI port stands in for the synths: both are fed by the same sink.
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.detach", 60.f)); // 1 beat / second
    auto& sender = YSE::MIDI::OutSender();
    int dummyPort = 0;
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummyPort);

    for (const bool betweenPasses : {false, true}) {
      CAPTURE(betweenPasses);
      MidiHookRecorder rec;
      sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);
      {
        YSE::CLIP::transport t(nullptr);
        REQUIRE(t.bind("clip.detach"));
        t.connectMidiOut(fakePort); // (re)starts the sender thread
        const double start = clocks.beatPosition("clip.detach") + 0.5;
        // The last block below holds the second note's start, and the first
        // note's end only when the clip goes before the note-offs are sent.
        t.setEvents({ev(start, betweenPasses ? 100.0 : 1.0, 1, 64), ev(start + 1.0, 100.0, 1, 67)});
        t.play();
        for (int i = 0; i < 4; ++i) { // -> start + 0.5: the first note sounds
          clocks.update(0.25f);
          t.advance();
        }
        REQUIRE(rec.await(1));

        clocks.update(0.75f); // -> start + 1.25
        if (betweenPasses) t.advanceReleases();
        t.removeInterface(); // what ~clip does
        if (!betweenPasses) t.advanceReleases();
        t.advanceNotes();
        sender.stop(); // joins and flushes: everything handed over is recorded
        CHECK(rec.count() == 1);

        sender.start();
        t.retire(); // the next block
        sender.stop();
        REQUIRE(rec.count() == 2);
        CHECK(rec.at(1).event.bytes[0] == 0x80);
        CHECK(rec.at(1).event.bytes[1] == 64);
      }
      sender.setSendHookForTest(nullptr, nullptr);
    }

    clocks.destroyClock("clip.detach");
    clocks.update(0.01f);
  }

  TEST_CASE("clip: a handover on one beat releases before it plays on MIDI out (#1428)") {
    // Two clips on one port with the same pitch, one stopping where the other
    // starts. The manager hands transports to the audio thread in reverse order
    // of creation; both orders must put the note-off on the wire first.
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    auto& sender = YSE::MIDI::OutSender();
    mgr.clear();
    int dummyPort = 0;
    auto* fakePort = reinterpret_cast<RtMidiOut*>(&dummyPort);
    int dummyHead = 0;
    auto* fakeHead = reinterpret_cast<YSE::clip*>(&dummyHead);

    for (const bool oldFirst : {false, true}) {
      CAPTURE(oldFirst);
      REQUIRE(clocks.createClock("clip.handover", 60.f));
      MidiHookRecorder rec;
      sender.setSendHookForTest(&MidiHookRecorder::hook, &rec);

      YSE::CLIP::transport* a = mgr.addImplementation(fakeHead);
      YSE::CLIP::transport* b = mgr.addImplementation(fakeHead);
      YSE::CLIP::transport* from = oldFirst ? a : b;
      YSE::CLIP::transport* to = oldFirst ? b : a;
      for (auto* t : {a, b}) {
        REQUIRE(t->bind("clip.handover"));
        t->connectMidiOut(fakePort);
        t->loopLength(4.0);
        t->setEvents({ev(0.0, 4.0, 1, 60)});
      }
      from->playAt(0.0);
      from->stopAt(2.6);
      to->playAt(2.6);
      for (int i = 0; i < 12; ++i) { // -> beat 3
        clocks.update(0.25f);
        mgr.update();
      }
      CHECK_FALSE(from->isPlaying());
      CHECK(to->isPlaying());
      sender.stop(); // joins and flushes: everything handed over is recorded
      REQUIRE(rec.count() == 3);
      CHECK(rec.at(0).event.bytes[0] == 0x90);
      CHECK(rec.at(1).event.bytes[0] == 0x80);
      CHECK(rec.at(2).event.bytes[0] == 0x90);

      a->removeInterface();
      b->removeInterface();
      mgr.update();
      sender.stop();
      sender.setSendHookForTest(nullptr, nullptr);
      mgr.clear();
      clocks.destroyClock("clip.handover");
      clocks.update(0.01f);
    }
  }

#endif // YSE_ENABLE_MIDI_DEVICE

  // ─── Regression: a release marked while a delete job is in flight ───────────

  TEST_CASE("clip: a release marked during an in-flight delete job is still reclaimed "
            "(issue #992)") {
    // CLIP::Manager().update() cleared its delete request even when the previous
    // delete job was still running, and that job may already have walked past
    // the transport the request was for — which then stayed in the canonical
    // list, so the settle below could not succeed. Staging: see
    // support/inflight_delete.hpp. The slow pool is live from process start, so no
    // engine session is needed.
    constexpr int kBulk = 2000;
    constexpr int kRounds = 5;
    auto& mgr = YSE::CLIP::Manager();
    auto& clocks = YSE::CLOCK::Manager();
    REQUIRE(clocks.createClock("clip.inflight", 60.f));
    auto tick = [&mgr] { mgr.update(); };

    for (int round = 0; round < kRounds; ++round) {
      const std::size_t before = mgr.implementationCountForTest();

      std::vector<std::unique_ptr<YSE::clip>> bulk;
      bulk.reserve(kBulk);
      for (int i = 0; i < kBulk; ++i) {
        bulk.push_back(std::make_unique<YSE::clip>());
        REQUIRE(bulk.back()->create("clip.inflight"));
      }
      auto x = std::make_unique<YSE::clip>(); // last: heads the canonical list
      REQUIRE(x->create("clip.inflight"));
      tick(); // drains the inbox: every transport is in the working list

      REQUIRE(TestHelpers::releaseDuringInFlightDelete(
          tick, [&] { bulk.clear(); }, [&] { x.reset(); }));

      const bool reclaimed = TestHelpers::pacedPump(
          5000, [&mgr, before] { return mgr.implementationCountForTest() <= before; }, tick, 2);
      CHECK_MESSAGE(reclaimed, "round " << round << " stranded a released clip transport");
      if (!reclaimed) break;
    }

    clocks.destroyClock("clip.inflight");
    clocks.update(0.01f);
  }

} // TEST_SUITE("clip")
