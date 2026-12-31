
#include "gMetro.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../pSelector.h"
#include "../patcherImplementation.h"
#include "timeValue.h"
#include <cmath>
#include <cstddef>

using namespace YSE::PATCHER;

#define className gMetro

namespace {

  constexpr char kHotInletDoc[] =
      "A non-zero number or a bang starts the metro (a bang restarts a running one from now); 0 "
      "or 'stop' stops it. 'clock <name>' sets the clock for a beat interval.";

  constexpr char kColdInletDoc[] =
      "Sets the interval, in milliseconds or as a beat time. A running metro keeps going at the "
      "new interval without restarting.";

  // The metro whose timer callback this thread is currently inside, and what
  // the message cycle running inside that callback has left the metro's own
  // millisecond timer set to (issue #721).
  //
  // `Bang()` runs on the timer worker *inside* `timer.func()`, and its outlet
  // can come straight back round to this object's own left inlet — directly, or
  // through anything that passes a bang along. `Toggle` stops before it starts,
  // so that reached `timerBridge::ApplyStop`, which takes the slot mutex and
  // calls `timerThread::ClearTimer` for the id whose callback is on this very
  // stack. `destroyImpl` then waits on a condition variable for
  // `timer.destroyed`, which only the worker sets *after* the callback returns —
  // and the worker is the thread now parked in that wait. It never wakes. One
  // timer worker serves the whole process, so every other `.metro` stopped with
  // it, and the slot mutex the worker still holds took down the next thread to
  // touch this object too.
  //
  // Thread-local, because the question is a property of the calling thread and
  // not of the object: `patcherImplementation::CallingThread` (#690) answers the
  // sibling question — "which thread am I really on" — the same way, and for the
  // same reason, that the `THREAD` tag is dispatch semantics and cannot say.
  // #236's send-depth counter cannot answer it either: it knows how deep a send
  // is, not whose callback the frame at the bottom belongs to.
  //
  // Saved and restored rather than set and cleared, exactly as #690's
  // render-frame guard is, so no path can leave a stale answer behind.
  //
  // Since #722 the deadlock is gone from the primitive as well:
  // `timerThread::ClearTimer` recognises a stop issued from its own worker and
  // retires the timer instead of waiting on itself, so this marker is no longer
  // what stands between the patch and a parked process. It stays because what
  // it decides is not *whether* the stop is safe but *what the tick meant*: a
  // restart from inside the callback wants no work at all (the worker's own
  // `next + period` reschedule is Max's "from the moment we triggered it",
  // measured from the tick rather than from the end of everything the tick set
  // off — going through the bridge would re-phase from now, allocate a fresh
  // timer on the worker every tick, and publish "running" over a stop that
  // landed from another thread while this cycle unwound). The two fixes are
  // independent and both are load-bearing.
  struct bangFrame {
    const YSE::PATCHER::gMetro* owner;
    // False once something in the cycle stopped this metro. Starts true: the
    // timer that is running this callback reschedules itself the moment the
    // callback returns, so "still running" is the state doing nothing leaves.
    bool running;
  };

  thread_local bangFrame* tBangFrame = nullptr;

  struct bangFrameGuard {
    bangFrame frame;
    bangFrame* previous;
    explicit bangFrameGuard(const YSE::PATCHER::gMetro* self)
      : frame{self, true}, previous(tBangFrame) {
      tBangFrame = &frame;
    }
    ~bangFrameGuard() {
      tBangFrame = previous;
    }
    // Whether the cycle that ran inside this callback left the metro stopped,
    // which is the only outcome with anything to publish.
    bool StopWanted() const {
      return !frame.running;
    }
    bangFrameGuard(const bangFrameGuard&) = delete;
    bangFrameGuard& operator=(const bangFrameGuard&) = delete;
    bangFrameGuard(bangFrameGuard&&) = delete;
    bangFrameGuard& operator=(bangFrameGuard&&) = delete;
  };

  // The frame of *this* object's callback, or null — null both when no metro is
  // banging on this thread and when the one that is, is another object.
  bangFrame* OwnBangFrame(const YSE::PATCHER::gMetro* self) {
    return (tBangFrame != nullptr && tBangFrame->owner == self) ? tBangFrame : nullptr;
  }

} // namespace

CONSTRUCT() {
  ADD_IN_0;
  REG_INT_IN(Toggle);
  REG_BANG_IN(BangIn);
  REG_FLOAT_IN(ToggleFloat);
  REG_LIST_IN(ListIn);

  ADD_IN_1;
  REG_FLOAT_IN(SetFloatPeriod);
  REG_INT_IN(SetIntPeriod);
  REG_LIST_IN(ListIn);

  ADD_OUT_BANG;

  ADD_PARAM(period);
  ADD_PARAM(periodbeats);

  period = 1000;
  periodbeats = 0.f;

  // The slot this object's millisecond timer lives in for the rest of its life
  // (issue #718). Taken here, on the control thread, so no message handler ever
  // has to; given back in the destructor. A refusal — a process holding
  // timerBridge::CAPACITY metros at once — costs this one its millisecond
  // clock, silently, since a log line is not this constructor's to emit and the
  // beat engine is unaffected.
  timerSlot = TimerBridge().Claim(&gMetro::BangTrampoline, this, this);

  ADD_DESCRIPTION(
      "Sends a bang at a regular interval while it runs, starting with one bang the moment it "
      "starts. The interval is in milliseconds (1000 by default) or a beat time on a domain "
      "clock.");
  ADD_CATEGORY(pCategory::TIME);
  INLET_DOC(0, "on/off", kHotInletDoc, "0 or 1, bang, 'stop', 'clock <name>'");
  INLET_DOC(1, "period", kColdInletDoc, "1+ ms, or a note value / tick count");
  OUTLET_DOC(0, "out", "A bang on every tick, and one when the metro starts.", "");
  PARAM_DOC("period", "1000",
            "The interval in milliseconds. A change reaches a running metro one tick later.",
            "1+ ms");
  PARAM_DOC("periodbeats", "0",
            "The interval in beats on the bound clock. 0 uses the millisecond interval instead. A "
            "plain number in the right inlet sets it back to 0.",
            "0+ beats");
}

// A period change must reach a *running* metro, not just the next start
// (issue #625). Two routes write `period` and neither can be dropped:
//
//  - the cold inlet runs on the caller's thread, so it reschedules eagerly and
//    the new interval is in force before the call returns;
//  - a live SetParams re-parse stores straight into `period` on the caller's
//    thread (ParamsAreControlSide, issue #1218) and notifies nobody,
//    so Bang() re-asserts the interval on every tick as well. That route
//    therefore lands one tick later — the running cycle plays out at the old
//    interval and every cycle after it uses the new one.
//
// Neither path may restart the metro: rescheduling keeps the phase, so a tempo
// tweak does not re-trigger whatever the bang drives.
//
// The beat clock (issue #705) covers the same two routes the same way:
// Arrange is the eager one, and a wakeup comparing the live `periodbeats`
// against the grid's `gridBeats` is the SetParams one.

timerThread::millisec gMetro::Interval() const {
  const Int ms = period.load();
  return ms > 0 ? static_cast<timerThread::millisec>(ms) : 1;
}

double gMetro::PeriodBeats() const {
  const Flt beats = periodbeats.load();
  // Written as a failed `>` so a NaN — which a live SetParams re-parse could
  // store — reads as "no beat interval" rather than as a grid nothing can land
  // on. A metro on a NaN interval would divide by it forever.
  return beats > 0.f ? (double)beats : 0.0;
}

void gMetro::BangTrampoline(void* ctx) {
  static_cast<gMetro*>(ctx)->Bang();
}

bool gMetro::OnAudioThread(YSE::THREAD thread) const {
  // The `THREAD` tag is dispatch semantics, not thread identity: in-patcher
  // delivery dispatches T_DSP, and the drains at the top of Calculate dispatch
  // T_GUI *from the audio callback*. Only the patcher knows, and only since
  // #690 — so ask it, exactly as `.s`, `.forward` and `.bag` do, and pass the
  // tag itself on unaltered. A standalone object has no patcher and is never
  // rendered, so it answers false and keeps the direct path it always had.
  if (parent == nullptr) return false;
  return static_cast<patcherImplementation*>(parent)->CallingThread(thread) == YSE::T_DSP;
}

void gMetro::EnterVoiceCopy() {
  pObject::EnterVoiceCopy();
  TimerBridge().Release(timerSlot);
  timerSlot = 0;
}

void gMetro::StartMillis(YSE::THREAD thread) {
  if (timerSlot == 0 && !InVoiceCopy()) return;

  // Inside this object's own timer callback the right amount of work is none
  // (issue #721). The timer being restarted is the one running this callback,
  // and the worker reschedules it at `next + period` the instant the callback
  // returns — which is Max's "begin scheduling subsequent bang messages from the
  // moment we triggered it", measured from the tick rather than from the end of
  // whatever the tick set off, so the run does not drift by the cycle's own
  // length. Going through the bridge would be wrong twice over: the blocking
  // route deadlocks (it waits for this callback to finish), and even the
  // wait-free one publishes "running", which would put the metro back on over a
  // stop that landed from another thread while this cycle was unwinding.
  if (bangFrame* frame = OwnBangFrame(this)) {
    frame->running = true;
    return;
  }
  if (InVoiceCopy()) {
    tickerOn.store(true, std::memory_order_relaxed);
    busy.Ask(asked::START);
    return;
  }

  // Off the callback the timer is armed before this returns, which is what the
  // object has always promised; on it, the arming is a wait-free request and
  // the pool does the locking part a hop later. Max's immediate bang is *not*
  // deferred with it — the caller sends it either way.
  const timerThread::millisec ms = Interval();
  if (OnAudioThread(thread))
    TimerBridge().RequestStart(timerSlot, ms);
  else
    TimerBridge().ApplyStart(timerSlot, ms);
  // Another thread set a new interval meanwhile, and this start put the old one back
  // (issue #1700).
  if (Interval() != ms) ApplyPeriod(thread);
}

void gMetro::StopMillis(YSE::THREAD thread) {
  if (timerSlot == 0 && !InVoiceCopy()) return;

  // Recorded rather than performed, for StartMillis's reasons: `Bang()` issues
  // the one request the whole cycle adds up to, once, after the send has
  // unwound. A stop is the case that has to reach the bridge at all — the
  // worker's own reschedule has to be undone — but it is the safe direction to
  // publish late: `RequestStop` can only ever stop, never resurrect.
  if (bangFrame* frame = OwnBangFrame(this)) {
    frame->running = false;
    return;
  }
  if (InVoiceCopy()) {
    tickerOn.store(false, std::memory_order_relaxed);
    busy.Ask(asked::STOP);
    return;
  }

  // The inline stop keeps `ClearTimer`'s handshake: once it returns, no further
  // bang can come out of a callback that was already in flight. Except on the
  // background pool, which must not wait for a callback that can be waiting for
  // it (issue #1525). The deferred one cannot promise that either — blocking on
  // a condition variable is the whole thing it exists to avoid — so a metro
  // stopped from the audio callback may emit the tick it was already inside.
  // That is the honest cost, and it is bounded by one bang.
  if (OnAudioThread(thread))
    TimerBridge().RequestStop(timerSlot);
  else
    TimerBridge().ApplyStop(timerSlot);
}

void gMetro::ApplyPeriod(YSE::THREAD thread) {
  if (InVoiceCopy()) {
    busy.Ask(asked::RETIME);
    return;
  }
  if (timerSlot == 0) return;
  // A retime is the one of the three that may go straight through the bridge
  // from inside the callback: it never writes `wantOn`, so it cannot resurrect a
  // stopped metro, and only the *blocking* route has to be avoided there.
  const bool wait = OwnBangFrame(this) == nullptr && !OnAudioThread(thread);
  timerThread::millisec ms = 0;
  do {
    ms = Interval();
    if (wait)
      TimerBridge().ApplyPeriod(timerSlot, ms);
    else
      TimerBridge().RequestPeriod(timerSlot, ms);
    // Again when another thread set yet another one meanwhile, or the older of the
    // two could be the one that stays (issue #1700).
  } while (Interval() != ms);
}

// ─── the domain clock (issue #705) ──────────────────────────────────────────

const char* gMetro::ClockName() const {
  const clockBridge::Handle bound = binding.load(std::memory_order_relaxed);
  if (bound == 0) return "";
  const clockBridge* clocks = Clocks();
  if (clocks == nullptr) return "";
  return clocks->NameOf(bound);
}

void gMetro::SetClock(const char* name, std::size_t length) {
  // Max's bare `clock`: back to "Max's regular millisecond clock". A run in
  // progress keeps the engine and the clock it started on (`runClock`), so this
  // reaches the next start, as a name does (issue #1698).
  if (name == nullptr || length == 0) {
    binding.store(0, std::memory_order_relaxed);
    return;
  }

  // A standalone object has no patcher and so no bridge, exactly as it has no
  // scheduler to defer into. Silent, since this may be the audio thread.
  clockBridge* clocks = Clocks();
  if (clocks == nullptr) return;

  // Wait-free: a bounded walk over the patcher's binding table and a memcpy of
  // the name into a slot that already exists. The name is *not* looked up here
  // — that takes the clock manager's mutex and happens on the background pool.
  const clockBridge::Handle bound = clocks->Bind(name, length);
  // A refusal (the table is full, or the name is longer than a slot holds)
  // leaves the object on whatever clock it was on rather than silently falling
  // back to milliseconds, which would change what a stored beat interval means.
  if (bound == 0) return;
  binding.store(bound, std::memory_order_relaxed);
}

void gMetro::CancelWakeup() {
  if (pending == 0) return;
  messageScheduler* scheduler = Scheduler();
  if (scheduler != nullptr) scheduler->Cancel(pending);
  pending = 0;
}

void gMetro::ArmNext() {
  messageScheduler* scheduler = Scheduler();
  if (scheduler == nullptr) return;

  CancelWakeup();
  FindBase();

  double ahead = gridBeats;
  const clockBridge* clocks = Clocks();
  double beat = 0.0;
  if (beatBased && clocks != nullptr && clocks->Beat(runClock, beat)) {
    // The *absolute* next grid point, not one interval from here. A delivery
    // lands at the first audio block boundary at or after its deadline, so
    // asking for a fixed interval every time would hand back that overshoot on
    // every bang and run the metro slow. Asking for the distance to the grid
    // point instead absorbs it. (The delivery still takes its bang count off
    // the clock rather than from this arm — see the header. Both halves are
    // needed: this one keeps the wakeups on the grid, that one keeps the count
    // right when a wakeup is late or covers several intervals.)
    ahead = (beatBase + (double)(emitted + 1) * gridBeats) - beat;
    // Already past it — a wakeup that covered more than one interval. 0 beats
    // is due at the next drain, which is the next block, so the catch-up
    // continues one block at a time instead of stalling.
    if (!(ahead > 0.0)) ahead = 0.0;
  }
  // An unresolved binding leaves `ahead` at one plain interval, which the
  // scheduler baselines at the beat the binding resolves on: the run starts
  // when the clock starts existing.
  pending = scheduler->ScheduleBangOnClock(this, 0, runClock, ahead);
}

void gMetro::TakeGrid() {
  emitted = 0;
  beatBased = false;
  const clockBridge* clocks = Clocks();
  double beat = 0.0;
  // An unresolved binding has no beat to take: FindBase.
  if (clocks != nullptr && clocks->Beat(runClock, beat)) {
    beatBase = beat;
    beatBased = true;
  }
  ArmNext();
}

void gMetro::FindBase() {
  const clockBridge* clocks = Clocks();
  if (beatBased || clocks == nullptr || !clocks->Resolved(runClock)) return;
  // The run started before its clock resolved. Bang 0 stands where the clock was
  // found, which is what the first wakeup is counted from; taking the beat of that
  // wakeup would skip a bang (issue #1692).
  beatBase = clocks->ResolveBeat(runClock);
  beatBased = true;
  emitted = 0;
}

void gMetro::Arrange(unsigned what) {
  const bool beats = beatOn.load(std::memory_order_relaxed);
  if (InVoiceCopy()) {
    const int ms = static_cast<int>(Interval());
    if (beats || !tickerOn.load(std::memory_order_relaxed))
      ticker.Stop(Scheduler());
    else if ((what & asked::START) != 0)
      ticker.Start(Scheduler(), this, ms);
    else if ((what & asked::RETIME) != 0)
      ticker.Retime(Scheduler(), this, ms);
    if ((what & asked::WAKEUP) != 0) ticker.Again(Scheduler(), this);
  }

  if (!beats) {
    CancelWakeup();
    return;
  }

  // 0 when the interval stopped being tempo-relative. The unit of a run is fixed at
  // the toggle, so the grid then stays as it is and the millisecond interval takes
  // effect at the next start.
  const double interval = PeriodBeats();
  if ((what & asked::START) != 0) {
    // The run begins where the message did.
    runClock = startClock.load(std::memory_order_relaxed);
    gridBeats = interval > 0.0 ? interval : startBeats.load(std::memory_order_relaxed);
    TakeGrid();
    return;
  }
  // No grid yet: a first start on another thread is about to ask for it.
  if (runClock == 0) return;
  if (interval > 0.0 && interval != gridBeats) {
    // Rebase rather than rescale: #625's rule for the millisecond path is that
    // retiming keeps the phase and does not re-trigger, and measuring the new
    // grid from *here* is what that means on a beat clock. The bang already
    // emitted at this instant is not emitted again.
    gridBeats = interval;
    TakeGrid();
    return;
  }
  if ((what & asked::WAKEUP) != 0) {
    // Due already, so it comes again in the next block. Unless there is a newer one.
    const messageScheduler* scheduler = Scheduler();
    if (scheduler != nullptr && !scheduler->Pending(pending)) ArmNext();
  }
}

void gMetro::StopRun(YSE::THREAD thread) {
  StopMillis(thread);
  beatOn.store(false, std::memory_order_relaxed);
  busy.Ask(asked::STOP);
}

INT_IN(Toggle) {
  // Stop first on either edge: a restart while running must not leak the
  // previous timer or the previous wakeup (the double-start case).
  StopRun(thread);

  if (value == 0) return;

  // Which engine this run uses is decided here, once, and does not change under
  // it (issue #705).
  const double interval = PeriodBeats();
  if (interval > 0.0) {
    const clockBridge::Handle bound = binding.load(std::memory_order_relaxed);
    // A tempo-relative interval with no clock bound has nothing to be measured
    // against — this patcher has no transport for a note value to fall back on
    // — so the metro does not run. Falling back to the millisecond interval
    // would be a metronome at a tempo nobody asked for; a later `clock <name>`
    // makes the next toggle work.
    if (bound == 0) return;
    startClock.store(bound, std::memory_order_relaxed);
    startBeats.store(interval, std::memory_order_relaxed);
    beatOn.store(true, std::memory_order_relaxed);
    busy.Ask(asked::START);
  } else {
    StartMillis(thread);
  }
  // Max's metro bangs the moment it is started, on either engine. Sent with the
  // tag this dispatch carried, rather than through Bang() — that one is the
  // *timer thread's* entry point, and it hard-codes T_GUI because that is the
  // right reading there and nowhere else. And sent outside the guard: a patch
  // that wires this outlet back into this object must not find the grid held.
  outputs[0].SendBang(thread);
}

BANG_IN(BangIn) {
  // Max, left inlet: "starts the metro object" — the same sentence the int
  // method's non-zero half carries, so the same method (issue #711). Registered
  // on inlet 0 only, which is where Max documents it.
  //
  // Starting a metro that is already running is a *re-start*, not a no-op: Max
  // Basic Tutorial 4 (Metro and Toggle) — "when a metro receives a bang, the
  // metro will 're-start' itself and begin scheduling subsequent bang messages
  // from the moment we triggered it", and "the button forces the metro objects
  // to restart in sync". Toggle already stops before it starts, so that falls
  // out; on the beat clock it means a fresh `beatBase` taken here, which is what
  // "from the moment we triggered it" is on a clock that counts beats.
  //
  // The tag travels unchanged. Toggle's start bang goes out synchronously from
  // inside this dispatch, so this outlet wired back into this inlet is a cycle —
  // a bounded one, #236's send-depth ceiling breaking it at 64 frames. See the
  // header on why deferring it instead would be the wrong fix.
  Toggle(1, inlet, thread);
}

FLOAT_IN(ToggleFloat) {
  // Max: "float — performs the same function as int" (issue #711). Compared
  // against zero rather than cast: Max's rule is "any number other than 0
  // starts", and 0.5 is a number other than 0 while `(int)0.5` is the stop
  // value. NaN takes the start branch for the same reason — it is not 0.
  Toggle(value == 0.f ? 0 : 1, inlet, thread);
}

INT_IN(SetIntPeriod) {
  period = value;
  // Max: "the number is the time interval, in milliseconds", which is a
  // statement about the *unit*, so a plain number puts the object back on
  // milliseconds whatever tempo-relative interval it was carrying (issue #705).
  // A beat run in progress keeps its grid; the unit of a run is fixed at the
  // toggle.
  periodbeats = 0.f;
  ApplyPeriod(thread);
}

FLOAT_IN(SetFloatPeriod) {
  SetIntPeriod((int)value, inlet, thread);
}

LIST_IN(ListIn) {
  // The leading token, matched in place: a substr here would allocate on
  // whichever thread the message arrived on.
  std::size_t begin = 0;
  while (begin < value.size() && IsSelectorSeparator(value[begin]))
    begin++;
  std::size_t end = begin;
  while (end < value.size() && !IsSelectorSeparator(value[end]))
    end++;
  if (end <= begin) return;

  const std::size_t length = end - begin;

  // Max's `stop`, left inlet only: "in left inlet: stops metro" (issue #711).
  // `int 0` under another name, which is what it is on `.delay` too, so it goes
  // through the one Toggle path rather than growing a second way to stop: a
  // running millisecond timer and an armed beat wakeup are both retired there,
  // and only there.
  if (inlet == 0 && length == 4 && value.compare(begin, length, "stop", 4) == 0) {
    Toggle(0, inlet, thread);
    return;
  }

  // Max's `clock` (issue #705), left inlet, where this object's other command
  // would go: setclock's name is "passed as the argument to a 'clock' message
  // to numerous objects that use timing in Max, such as metro, line and pipe".
  // The whole remainder is the name, so a clock named with spaces still works.
  if (inlet == 0 && length == 5 && value.compare(begin, length, "clock", 5) == 0) {
    std::size_t nameBegin = end;
    while (nameBegin < value.size() && IsSelectorSeparator(value[nameBegin]))
      nameBegin++;
    std::size_t nameEnd = value.size();
    while (nameEnd > nameBegin && IsSelectorSeparator(value[nameEnd - 1]))
      nameEnd--;
    SetClock(value.c_str() + nameBegin, nameEnd - nameBegin);
    return;
  }

  // Max's list / anything method on the right inlet: "a list may be used to
  // specify time in one of the Max time formats." The tempo-relative half is
  // read first, because its tick spelling *starts* with a number — `1440
  // ticks` read as a leading number would silently become 1440 ms.
  if (inlet != 1) return;

  double beats = 0.0;
  if (ReadBeatTime(value.c_str() + begin, value.size() - begin, beats)) {
    periodbeats = (Flt)beats;
    busy.Ask(asked::RETIME);
    return;
  }

  // A leading number means the same thing a bare number does; everything else —
  // bars.beats.units, an unknown word — does nothing, deliberately, rather than
  // being read as some number it is not.
  float number = 0.f;
  if (!ReadNumericToken(value.c_str() + begin, length, number)) return;
  SetFloatPeriod(number, inlet, thread);
}

void gMetro::Teardown(YSE::THREAD thread) {
  // The patcher is about to unwire and retire this object (issue #758). Exactly
  // what `Toggle(0)` does, which is what the type-name check in
  // patcherImplementation used to send here: stop whichever engine is running,
  // both idempotent, so the destructor is entered with no timer and no wakeup
  // outstanding (issue #663).
  StopRun(thread);
}

void gMetro::StopTimer() {
  TimerBridge().Close(timerSlot);
}

void gMetro::Bang() {
  // Two starts on two threads, one on each engine: the one on beats is the run
  // (issue #1700). The timer goes with the next stop.
  if (beatOn.load(std::memory_order_relaxed)) return;

  // Timer thread, inside `timer.func()`. Marked as such for the whole frame
  // (issue #721): the send below can come back round to this object's own
  // Toggle, where waiting on this callback's completion — which is what the
  // blocking half of the bridge does — would be waiting on this thread. The
  // mark travels with the thread and not with the send, so a cycle closed
  // through a `.t` is covered exactly as the single-cord one is.
  bangFrameGuard frame(this);

  // Picks up an interval stored by the parameter path, which has no way to call
  // in here itself.
  //
  // Deferred rather than inline: requesting is wait-free and takes nothing.
  // timerBridge drops a request that does not move the interval, so the common
  // tick costs two loads and a compare.
  //
  // The wanted interval is taken *before* `period` is read, and the refresh
  // publishes only over it (#1206): a cold inlet that stores and retimes
  // between this read of `period` and the publish has made the value read here
  // stale, and storing it anyway put the metro back on the old interval for a
  // cycle — an extra bang after the growth had already been applied.
  if (timerSlot != 0) {
    const std::int64_t seen = TimerBridge().WantedPeriod(timerSlot);
    TimerBridge().RefreshPeriod(timerSlot, seen, Interval());
  }
  outputs[0].SendBang(T_GUI);

  // Whatever the cycle above did to this metro, netted out and issued once,
  // now that nothing is left on the stack to deadlock against. A cycle that
  // left the metro running has nothing to publish at all — the worker's own
  // reschedule is that state — so the ordinary self-banging tick reaches the
  // bridge exactly never.
  if (timerSlot != 0 && frame.StopWanted()) TimerBridge().RequestStop(timerSlot);
}

void gMetro::TickOnBlock(YSE::THREAD thread) {
  int bangs = 0;
  {
    storeGuard guard(busy, asked::WAKEUP);
    if (!guard.Held()) return;
    bangs =
        ticker.Take(Scheduler(), this, static_cast<int>(Interval()), static_cast<int>(MAX_CATCHUP));
  }
  // The same rule as on the timer thread: a start or a stop that these bangs
  // cause is recorded, so a metro that starts itself stays on its beat.
  bool stopped = false;
  {
    bangFrameGuard frame(this);
    for (int i = 0; i < bangs && !frame.StopWanted(); i++)
      outputs[0].SendBang(thread);
    stopped = frame.StopWanted();
  }
  if (stopped) StopMillis(thread);
}

void gMetro::DeliverDeferred(const deferredMessage& msg, YSE::THREAD thread) {
  if (msg.tag == blockTicker::TAG) {
    TickOnBlock(thread);
    return;
  }
  std::int64_t bangs = 0;
  {
    // A message path may never wait for a guard. The thread that holds it sees to it
    // that this wakeup comes again.
    storeGuard guard(busy, asked::WAKEUP);
    if (!guard.Held()) return;

    // A message on another thread took the grid afresh while this wakeup was on its
    // way, and armed the next one. Going on would leave two of them armed, for good.
    const messageScheduler* scheduler = Scheduler();
    if (scheduler != nullptr && scheduler->Pending(pending)) return;

    // Whatever armed this wakeup has fired; the handle it left behind is stale.
    pending = 0;
    if (!beatOn.load(std::memory_order_relaxed)) return;

    const clockBridge* clocks = Clocks();
    double beat = 0.0;
    if (clocks == nullptr || !clocks->Beat(runClock, beat)) {
      // The clock does not exist yet, so no time has passed on it. Re-arm and
      // let the bridge's own Poll resolve the name; this is what makes a clock
      // named before the host creates it start the run when it appears.
      ArmNext();
      return;
    }

    FindBase();

    // The SetParams route into the interval (issue #625's second route), which
    // stores from the audio thread and notifies nobody. Rebasing rather than
    // rescaling keeps the phase, as it does in Arrange.
    const double interval = PeriodBeats();
    if (interval > 0.0 && interval != gridBeats) {
      gridBeats = interval;
      beatBase = beat;
      emitted = 0;
    }
    if (!(gridBeats > 0.0)) {
      // Nothing to divide by. Cannot happen from a toggle, which refuses a
      // non-positive interval, but a grid is a grid only while it has a step.
      beatOn.store(false, std::memory_order_relaxed);
      return;
    }

    // The time base: how many intervals the *clock* has moved, never how many
    // wakeups have arrived. See the header — this is the whole reason the run
    // does not drift, and the reason it does not cap at one bang per block
    // when the interval is shorter than a block.
    double elapsed = (beat - beatBase) / gridBeats;
    // Also the NaN case, no comparison accepting one. A beat position that went
    // backwards emits nothing rather than winding the count back.
    if (!(elapsed > 0.0)) elapsed = 0.0;
    // Far past any grid index a running clock can reach, and small enough that
    // the int64 below cannot overflow.
    if (elapsed > 1.0e12) elapsed = 1.0e12;

    const std::int64_t target = (std::int64_t)std::floor(elapsed);
    bangs = target - emitted;
    if (bangs < 0) bangs = 0;
    // A domain that jumped many intervals in one block skips what it missed
    // rather than emptying an unbounded burst onto the audio thread. The count
    // still advances to `target`, so nothing accumulates into the next wakeup.
    if (bangs > MAX_CATCHUP) bangs = MAX_CATCHUP;
    emitted = target;

    // Re-armed before anything is emitted, so the next wakeup is on the grid
    // whatever this one turns out to send. A send that stops the metro — a
    // toggle coming back through a cord — takes it out again on the way past.
    ArmNext();
  }

  for (std::int64_t i = 0; i < bangs; i++)
    outputs[0].SendBang(thread);
}

gMetro::~gMetro() {
  if (timerSlot != 0) {
    // Giving the slot back stops the timer and *waits out* a callback already
    // in flight, `timerBridge::Release` keeping `timerThread::ClearTimer`'s
    // handshake for exactly this caller. That handshake is the point:
    // everything Bang() touches is still alive here — `outputs` is a base-class
    // member, destroyed only after this body — and a destructor never runs on
    // the audio thread, so it is allowed to block.
    //
    // Before #718 this was a direct `TimerThread().ClearTimer(id)`, and before
    // #663 it was `timerThread().ClearTimer(id)` — the lowercase *class*,
    // value-constructed as a throwaway on the stack, asked to drop an id it had
    // never issued. That left the real timer alive with a callback bound to a
    // dying `this`.
    TimerBridge().Release(timerSlot);
    timerSlot = 0;
  }
  // The beat wakeup needs no such handshake: a pending scheduler message is
  // re-resolved against the block's pinned GraphState before it is delivered,
  // and an object being destroyed is absent from it, so the message is dropped
  // rather than delivered to a dying object. `.delay` relies on the same rule.
}
