#include "gSeq.h"
#include "../../midi/midiBytes.hpp"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../pSelector.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

using namespace YSE::PATCHER;

#define className gSeq

namespace {

  // A running sum of deltas can reach the top of the int range on a long tape.
  // Saturate rather than wrap: a clock that went negative would be worse than
  // one that stopped. `.mtr`'s helper, for `.mtr`'s reason.
  int SatAdd(int a, int b) {
    const std::int64_t sum = (std::int64_t)a + (std::int64_t)b;
    if (sum > 2147483647LL) return 2147483647;
    if (sum < -2147483648LL) return -2147483647 - 1;
    return (int)sum;
  }

  // `hook`'s edit: a delta times a positive multiplier, rounded and saturated.
  // Clamped before the round rather than after, since casting an out-of-range
  // double to int is undefined behaviour rather than a large int.
  int SatScale(int value, float factor) {
    const double scaled = (double)value * (double)factor;
    if (scaled >= 2147483647.0) return 2147483647;
    if (scaled <= 0.0) return 0;
    return (int)std::llround(scaled);
  }

  // `addeventdelay`'s argument, which Max types as a float, as the whole number
  // of milliseconds a delta is stored as. Clamped for the reason above.
  int RoundToInt(float value) {
    const double wide = (double)value;
    if (wide >= 2147483647.0) return 2147483647;
    if (wide <= -2147483648.0) return -2147483647 - 1;
    return (int)std::llround(wide);
  }

  // The bounds of the token starting at or after `from`, or false when there is
  // none. Walked in place rather than through substr: this runs on whichever
  // thread the message arrived on.
  bool NextToken(const char* text, std::size_t length, std::size_t from, std::size_t& begin,
                 std::size_t& end) {
    begin = from;
    while (begin < length && IsSelectorSeparator(text[begin]))
      begin++;
    end = begin;
    while (end < length && !IsSelectorSeparator(text[end]))
      end++;
    return end > begin;
  }

  // Whether the `length` characters at `text` are exactly `word`. Compared in
  // place rather than through a std::string, since this runs on whichever thread
  // the message arrived on.
  bool TokenIs(const char* text, std::size_t length, const char* word, std::size_t wordLength) {
    if (length != wordLength) return false;
    for (std::size_t i = 0; i < length; i++) {
      if (text[i] != word[i]) return false;
    }
    return true;
  }

  // The float argument after a message word — `hook` and `addeventdelay` both
  // take one. Strict, as the rest of the family is: a token that is only partly
  // a number is not a number.
  bool ReadFloatArgAt(const std::string& text, std::size_t offset, float& out) {
    std::size_t begin = 0;
    std::size_t end = 0;
    if (!NextToken(text.c_str(), text.size(), offset, begin, end)) return false;
    return ReadNumericToken(text.c_str() + begin, end - begin, out);
  }

  // Trim the separators off both ends of [begin, end).
  void Trim(const char* text, std::size_t& begin, std::size_t& end) {
    while (begin < end && IsSelectorSeparator(text[begin]))
      begin++;
    while (end > begin && IsSelectorSeparator(text[end - 1]))
      end--;
  }

  // The integer starting at `cursor` in [cursor, end), or false when there is
  // none there. `cursor` is left after it. In place rather than through
  // ReadIntArgAt, which wants a std::string a file's bytes would have to be
  // copied into: this runs in a file completion, which is the audio thread.
  // Saturating rather than wrapping, and a token that is not one whole integer —
  // `12x` — is refused rather than half read, the way the rest of the family
  // reads a numeric token. `.mtr`'s reader, for `.mtr`'s reason.
  bool ReadIntInPlace(const char* text, std::size_t& cursor, std::size_t end, int& out) {
    std::size_t at = cursor;
    while (at < end && IsSelectorSeparator(text[at]))
      at++;

    bool negative = false;
    if (at < end && (text[at] == '-' || text[at] == '+')) {
      negative = text[at] == '-';
      at++;
    }

    std::int64_t value = 0;
    std::size_t digits = 0;
    while (at < end && text[at] >= '0' && text[at] <= '9') {
      if (value <= 2147483647LL) value = (value * 10) + (text[at] - '0');
      at++;
      digits++;
    }
    if (digits == 0) return false;
    // The token has to end here: a trailing letter means this was never a
    // number, and half reading it would invent a time the file did not have.
    if (at < end && !IsSelectorSeparator(text[at])) return false;

    if (value > 2147483647LL) value = 2147483647LL;
    out = (int)(negative ? -value : value);
    cursor = at;
    return true;
  }

  // ── standard MIDI file bytes (issues #692, #698) ────────────────────────────
  //
  // The format's own primitives, shared with `MIDI::fileImpl` — the engine's
  // other reader of standard MIDI files — through midi/midiBytes.hpp. Pulled in
  // unqualified so the parse and the writer below read as they did when these
  // were local to this file.
  //
  // Only the primitives are shared. The two *parsers* stay separate, and
  // midiBytes.hpp says why: `fileImpl` is handed a path and builds and sorts
  // std::vectors, where this one is handed bytes that already came through the
  // host's IO() layer and fills fixed-size tables inside a completion the audio
  // thread delivers. Everything used here is allocation-free except the Append*
  // family, which the write path keeps safe by reserving `fileScratch` up front.

  using YSE::MIDI::AppendByte;
  using YSE::MIDI::AppendU16BE;
  using YSE::MIDI::AppendU32BE;
  using YSE::MIDI::AppendVarLen;
  using YSE::MIDI::ChannelDataBytes;
  using YSE::MIDI::META_END_OF_TRACK;
  using YSE::MIDI::META_PREFIX;
  using YSE::MIDI::META_TEMPO;
  using YSE::MIDI::ReadU16BE;
  using YSE::MIDI::ReadU32BE;
  using YSE::MIDI::ReadVarLen;
  using YSE::MIDI::SYSEX_BEGIN;
  using YSE::MIDI::SYSEX_ESCAPE;

  // Max's names for the meta messages it recognises — "the name of the meta
  // message and the data". Null for anything else, which leaves the type number
  // to stand in for a name rather than the message being swallowed.
  const char* MetaName(unsigned char type) {
    switch (type) {
    case 0x00:
      return "sequencenumber";
    case 0x01:
      return "text";
    case 0x02:
      return "copyright";
    case 0x03:
      return "sequenceortrackname";
    case 0x04:
      return "instrumentname";
    case 0x05:
      return "lyric";
    case 0x06:
      return "marker";
    case 0x07:
      return "cuepoint";
    case 0x20:
      return "midichannelprefix";
    case META_END_OF_TRACK:
      return "endoftrack";
    case META_TEMPO:
      return "tempo";
    case 0x54:
      return "smpteoffset";
    case 0x58:
      return "timesignature";
    case 0x59:
      return "keysignature";
    case 0x7F:
      return "sequencerspecific";
    default:
      return nullptr;
    }
  }

  // Whether a meta's payload is text rather than bytes, which decides how it is
  // spelled out the outlet. Types 1-7 are the specification's text block.
  bool MetaIsText(unsigned char type) {
    return type >= 0x01 && type <= 0x07;
  }

  // A tempo meta's three bytes as microseconds per quarter note.
  std::uint32_t MetaMicros(const std::string& raw) {
    return ((std::uint32_t)(unsigned char)raw[0] << 16) |
           ((std::uint32_t)(unsigned char)raw[1] << 8) | (std::uint32_t)(unsigned char)raw[2];
  }

  // Microseconds per quarter note as Max's beats per minute, and back. A file
  // stores the first; every attribute on this object is the second.
  float TempoFromMicros(std::uint32_t usPerQuarter) {
    if (usPerQuarter == 0) return gSeq::DEFAULT_TEMPO;
    return (float)(60000000.0 / (double)usPerQuarter);
  }

  std::uint32_t MicrosFromTempo(double bpm) {
    if (!(bpm > 0.0)) bpm = (double)gSeq::DEFAULT_TEMPO;
    double micros = 60000000.0 / bpm;
    // Three bytes is all the format has for it.
    if (micros < 1.0) micros = 1.0;
    if (micros > 16777215.0) micros = 16777215.0;
    return (std::uint32_t)std::llround(micros);
  }

} // namespace

CONSTRUCT() {
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  ADD_PARAM(creationArgs);

  ADD_IN_0;
  REG_BANG_IN(BangIn);
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);
  REG_LIST_IN(ListIn);

  // Max's left outlet: individual MIDI bytes. Max's middle outlet: the end
  // bang. Max's right outlet, appended at Max's own position with the file half
  // (issue #692): the MIDI-file meta messages of a sequence read from a file.
  ADD_OUT_INT;
  ADD_OUT_BANG;
  ADD_OUT_ANY;
  // And the file outlet after all three, which Max has not got — see the
  // outlet's own documentation for why this one exists.
  ADD_OUT_BANG;

  // The whole of this object's allocation, taken here on the control thread.
  // Nothing on a message path ever resizes it, which is what makes recording
  // and playback from a rendering graph allocation-free.
  events.resize(MAX_EVENTS);
  metas.resize(META_CAPACITY);
  for (Meta& meta : metas)
    meta.raw.reserve(META_BYTES_CAPACITY + 1);
  for (metaText& meta : metaTexts)
    meta.text.reserve(META_TEXT_CAPACITY + 1);

  // Same treatment for the file buffers (issue #692): a `read` or `write` may
  // arrive on the audio thread, so remembering a name and building a MIDI file
  // both have to reuse storage that already exists.
  readPath.reserve(fileScheduler::PATH_CAPACITY);
  writePath.reserve(fileScheduler::PATH_CAPACITY);
  fileScratch.reserve(FILE_TEXT_CAPACITY + 1);

  ADD_DESCRIPTION(
      "Records a stream of raw MIDI bytes with its timing and plays it back. Reads and writes "
      "standard MIDI files; playback can follow its own clock, incoming ticks or a YSE domain "
      "clock.");
  ADD_CATEGORY(pCategory::SEQUENCE);
  INLET_DOC(0, "in",
            "While recording, MIDI bytes (0-255). Also bang, 'record', 'append', 'start [speed]', "
            "'stop', 'tick', 'clock', 'clear', 'delay', 'addeventdelay', 'hook', 'tempo', "
            "'overridetempo', 'read' and 'write'.",
            "0-255");
  OUTLET_DOC(0, "midi", "The sequence, one MIDI byte at a time.", "0-255");
  OUTLET_DOC(1, "end", "A bang just before the last event of the sequence is sent.", "");
  OUTLET_DOC(2, "meta", "Meta events from a MIDI file: 'meta <name> <data>', in their place.", "");
  OUTLET_DOC(3, "file", "A bang when a 'read' has loaded a file. Silent when the read fails.", "");
  PARAM_DOC("filename", "",
            "A file to read when the object is created. Also the default file for a bare 'read' "
            "or 'write'.",
            "any filename");
}

// ─── parameters ───────────────────────────────────────────────────────────────

PARM_CLEAR() {
  // Runs on the control thread before the parameter string is re-read, and is
  // the whole of `SetParams("")`: Parameters::Set returns without calling the
  // parse callback for an empty argument, so this has to leave Max's
  // no-argument object behind rather than one still holding the previous name.
  creationArgs.clear();
  fileName.clear();
  // clear() keeps the capacity reserved at construction, so re-seeding these
  // below never allocates.
  readPath.clear();
  writePath.clear();
  count = 0;
  metaCount = 0;
  position = 0;
  recording = false;
  playing = false;
  speed = NORMAL_SPEED;
  tempo = DEFAULT_TEMPO;
  sequenceTempo = DEFAULT_TEMPO;
  overrideTempo = false;
}

PARM_PARSE() {
  fileName.clear();
  readPath.clear();
  writePath.clear();

  for (const std::string& token : creationArgs) {
    // Parameters::Set splits on single spaces, so a run of them yields empty
    // tokens; an empty token is not a filename.
    if (token.empty()) continue;
    fileName = token;
    break;
  }

  // The argument is both the file SetParent reads and the name a bare `read` or
  // `write` falls back on, there being no dialog to ask with (issue #692). A
  // name the scheduler could not carry anyway is not remembered.
  if (!fileName.empty() && fileName.size() < fileScheduler::PATH_CAPACITY) {
    readPath = fileName;
    writePath = fileName;
  }

  // A re-parse also drops the tape: the object that comes back is the one the
  // arguments describe, and a recording left over from before would belong to a
  // file the object is no longer named after. `.textfile`'s rule.
  count = 0;
  metaCount = 0;
  position = 0;
  recording = false;
  playing = false;
  speed = NORMAL_SPEED;
  tempo = DEFAULT_TEMPO;
  sequenceTempo = DEFAULT_TEMPO;
  overrideTempo = false;
}

// ─── the clock ────────────────────────────────────────────────────────────────

std::uint64_t gSeq::NowBlock() const {
  const messageScheduler* scheduler = Scheduler();
  // A standalone object has no patcher and so no clock. Everything then records
  // at delta 0 and plays straight through, which is the only honest answer:
  // there is no time for it to be measured against.
  return scheduler == nullptr ? 0 : scheduler->Now();
}

int gSeq::ScaledMillis(int deltaMs) const {
  if (deltaMs <= 0) return 0;
  // Max's multiplier is a speed — "start 2048 plays it back at twice the
  // original speed" — so it divides. `speed` is never zero here: a `start`
  // refuses a non-positive multiplier, and tick mode never reaches this.
  std::int64_t scaled = ((std::int64_t)deltaMs * (std::int64_t)NORMAL_SPEED) / (std::int64_t)speed;
  if (scaled > 2147483647LL) scaled = 2147483647LL;
  return (int)scaled;
}

bool gSeq::ArmStep(int waitMs) {
  messageScheduler* scheduler = Scheduler();
  if (scheduler == nullptr) return false;

  CancelStep();
  // One clock per object, Max's shape — `.bondo`'s rule, arrived at for the
  // same reason. The tag says which kind of step a delivery is answering: a
  // millisecond one here, a domain-clock tick in ArmTick (issue #704).
  pending = scheduler->ScheduleInt(this, TAG_STEP, waitMs, playRun);
  return pending != 0;
}

void gSeq::CancelStep() {
  if (pending == 0) return;
  messageScheduler* scheduler = Scheduler();
  if (scheduler != nullptr) scheduler->Cancel(pending);
  pending = 0;
}

// ─── the domain clock (issue #704) ────────────────────────────────────────────

void gSeq::SetClock(const char* name, std::size_t length) {
  clockBridge::Handle bound = 0;
  if (name != nullptr && length != 0) {
    // A standalone object has no patcher and so no bridge, exactly as it has no
    // scheduler to defer into. Silent, since this may be the audio thread.
    clockBridge* clocks = Clocks();
    if (clocks == nullptr) return;

    // Wait-free: a bounded walk over the patcher's binding table and a memcpy
    // of the name into a slot that already exists. The name is *not* looked up
    // here — that takes the clock manager's mutex and happens on the background
    // pool.
    bound = clocks->Bind(name, length);
    // A refusal (a full table, or a name longer than a slot holds) leaves the
    // object on whatever it was on rather than silently handing the ticks to a
    // source the patch did not ask for.
    if (bound == 0) return;
  }

  tickClock.store(bound, std::memory_order_relaxed);
  busy.Ask(asked::CLOCK);
}

void gSeq::FollowClock() {
  const clockBridge::Handle bound = tickClock.load(std::memory_order_relaxed);
  if (bound == runClock) return;
  runClock = bound;

  // Unlike `start`'s speed, this takes effect at once rather than at the next
  // `start`: a patch that sends `start -1` before it names its clock would
  // otherwise sit waiting for ticks nobody is going to send. The tick count
  // itself is kept and only its baseline moved, so the sequence carries on
  // from where it stands rather than rewinding.
  if (!playing || speed != TICK_SPEED) return;
  CancelStep();
  tickBased = false;
  if (bound == 0) return;
  BaseTicks(bound);
  ArmTick(bound);
}

const char* gSeq::ClockName() const {
  const clockBridge::Handle bound = tickClock.load(std::memory_order_relaxed);
  if (bound == 0) return "";
  const clockBridge* clocks = Clocks();
  if (clocks == nullptr) return "";
  return clocks->NameOf(bound);
}

bool gSeq::ArmTick(clockBridge::Handle bound, double ahead) {
  messageScheduler* scheduler = Scheduler();
  if (scheduler == nullptr) return false;

  CancelStep();
  // One tick is 1/24 of a beat: Max's "48 tick messages per second" at the
  // recorded tempo is 24 per quarter note at 120 BPM, which is the MIDI clock.
  // This is a wakeup interval and not the time base — a delivery is quantised
  // to the block it lands in, and SyncTicks is what keeps that quantisation
  // from accumulating.
  pending = scheduler->ScheduleBangOnClock(this, TAG_TICK, bound, ahead / (double)TICKS_PER_BEAT);
  return pending != 0;
}

void gSeq::BaseTicksAt(double beat) {
  // The beat every later tick count is measured from, offset by the count
  // already reached — so a rebase mid-playback (a `clock` message changing the
  // tick source under a running sequence) carries the sequence on from where it
  // stands rather than winding it back through events it has already sent.
  tickBase = beat - ((double)ticks / (double)TICKS_PER_BEAT);
  tickBased = true;
}

void gSeq::BaseTicks(clockBridge::Handle bound) {
  tickBased = false;
  const clockBridge* clocks = Clocks();
  if (clocks == nullptr) return;

  double beat = 0.0;
  // An unresolved binding has no beat to take. SyncTicks then baselines at the
  // beat the clock is found at — `messageScheduler`'s ResolveBeat rule, for the
  // same reason.
  if (!clocks->Beat(bound, beat)) return;
  BaseTicksAt(beat);
}

void gSeq::SyncTicks(clockBridge::Handle bound) {
  const clockBridge* clocks = Clocks();
  if (clocks == nullptr) return;

  double beat = 0.0;
  // Unresolved: the clock does not exist yet, so no time has passed on it. The
  // arm stays live and the bridge's own Poll is what makes the name resolve.
  if (!clocks->Beat(bound, beat)) return;

  // The playback started before its clock resolved. Tick 0 stands where the clock
  // was found, which is what this wakeup was counted from; taking its own beat
  // would lose a tick (issue #1692). `bound` is always the one that was waited
  // for: FollowClock takes a new baseline with the guard held.
  if (!tickBased) BaseTicksAt(clocks->ResolveBeat(bound));

  double elapsed = (beat - tickBase) * (double)TICKS_PER_BEAT;
  // Also the NaN case, no comparison accepting one. A beat position that went
  // backwards leaves the count where it was rather than winding the sequence
  // back through events it has already sent.
  if (!(elapsed > 0.0)) return;
  // Far past any beat position a running clock can reach, and short enough that
  // `ticks * 1000` in TakeTickStep still fits an int64.
  if (elapsed > 1.0e12) elapsed = 1.0e12;

  const std::int64_t target = (std::int64_t)std::floor(elapsed);
  if (target > ticks) ticks = target;
}

// ─── recording ────────────────────────────────────────────────────────────────

void gSeq::Record(int value) {
  // Max stores raw MIDI bytes, and a number outside a byte is not one. Refused
  // rather than masked or clamped: the family's rule everywhere else is that
  // something that does not fit is refused whole, and a byte folded into range
  // would be a different MIDI message rather than a rejected one.
  if (value < 0 || value > 255) return;

  const std::uint64_t now = NowBlock();

  storeGuard guard(busy);
  if (!guard.Held()) return;

  if (!recording) return;
  // Dropped rather than growing the tape, which would allocate on whichever
  // thread this is.
  if (count >= MAX_EVENTS) return;

  // The gap since the previous byte, measured on the block clock playback will
  // wait on. The comparison is defensive: the clock is monotonic, but an object
  // that began recording before the patcher started would otherwise be able to
  // read a gap backwards.
  events[count].deltaMs = messageScheduler::MillisForBlocks(now > lastBlock ? now - lastBlock : 0);
  events[count].byte = (unsigned char)value;
  // Cleared rather than left: this slot may be one a file read used for a meta
  // event, and only `count` says which slots are live (issue #692).
  events[count].meta = false;
  events[count].metaIndex = 0;
  lastBlock = now;
  count++;
}

// ─── playing back ─────────────────────────────────────────────────────────────

gSeq::Step gSeq::TakeStep(int run, Outgoing& out, bool& armed) {
  armed = false;

  storeGuard guard(busy, asked::WAKEUP);
  if (!guard.Held()) return Step::DROP;

  // A `start` on another thread began a new run, or the next step is armed already.
  // Going on would play the sequence twice at once.
  if (run != playRun) return Step::END;
  const messageScheduler* scheduler = Scheduler();
  if (scheduler != nullptr && scheduler->Pending(pending)) return Step::END;

  // Whatever armed this step has fired; the handle it left behind is stale.
  pending = 0;
  // Stopped, cleared or switched to recording between the arm and the delivery.
  if (!playing) return Step::END;
  if (position >= count) {
    playing = false;
    return Step::END;
  }

  // Copied out rather than referenced: the send happens with the guard
  // released, so a patch that records into this object from downstream must not
  // be able to move the byte still being fanned out.
  PrepareSend(position, out);
  position++;
  out.last = position >= count;

  if (out.last) {
    playing = false;
  } else {
    // Armed here, under the guard and before the send, so a step needs the
    // guard once rather than twice — `.mtr`'s arrangement, for `.mtr`'s reason.
    // A gap that scales to nothing arms nothing at all and the walk carries on
    // in this same dispatch, which is what keeps the bytes of one MIDI message
    // together; the scheduler's one-block floor would otherwise spread them
    // over three blocks.
    const int wait = ScaledMillis(events[position].deltaMs);
    if (wait > 0) armed = ArmStep(wait);
  }
  return Step::OUTPUT;
}

void gSeq::Resume(int run, YSE::THREAD thread) {
  // Bounded by the tape: every step either advances the cursor or ends the
  // walk. It runs more than once for a run of zero-delta events — the bytes of
  // one MIDI message — and when there is no clock to arm on at all, a
  // standalone object or a full pending set, where playing straight through is
  // better than abandoning the sequence half played.
  for (std::size_t steps = 0; steps <= MAX_EVENTS; steps++) {
    Outgoing out;
    bool armed = false;
    switch (TakeStep(run, out, armed)) {
    case Step::OUTPUT:
      SendStep(out, thread);
      if (armed) return;
      break;
    case Step::END:
    case Step::DROP:
      return;
    }
  }
}

gSeq::Step gSeq::TakeTickStep(Outgoing& out) {
  storeGuard guard(busy);
  if (!guard.Held()) return Step::DROP;

  if (!playing || speed != TICK_SPEED) return Step::END;
  if (position >= count) {
    playing = false;
    return Step::END;
  }

  // Max: "in order to play the sequence at its original recorded tempo, seq
  // must receive 48 tick messages per second". Derived from the count rather
  // than accumulated per tick, so 48 ticks is exactly one second however many
  // have gone by.
  const std::int64_t elapsedMs = (ticks * 1000) / TICKS_PER_SECOND;
  // Not due yet. END rather than a state of its own: both answers stop the
  // walk, and the next tick asks again.
  if (dueMs > elapsedMs) return Step::END;

  PrepareSend(position, out);
  position++;
  out.last = position >= count;

  if (out.last) {
    playing = false;
  } else {
    dueMs += events[position].deltaMs;
  }
  return Step::OUTPUT;
}

void gSeq::Tick(YSE::THREAD thread) {
  {
    storeGuard guard(busy);
    if (!guard.Held()) {
      // Counted by the thread that has the guard. What it makes due comes with the
      // next tick.
      askedTicks.fetch_add(1, std::memory_order_relaxed);
      busy.Ask(asked::TICK);
      return;
    }
    // A tick outside Max's `start -1` mode means nothing — the millisecond
    // clock is already running the sequence.
    if (!playing || speed != TICK_SPEED) return;
    // And a tick from the patch means nothing while a domain clock is driving
    // (issue #704): that clock is the tick source, and a second unsynchronised
    // one would only be overwritten by the next wakeup.
    if (runClock != 0) return;
    ticks++;
  }

  DrainTicks(thread);
}

void gSeq::ClockTick(YSE::THREAD thread) {
  {
    // A message path may never wait for a guard. The thread that holds it sees to it
    // that this wakeup comes again.
    storeGuard guard(busy, asked::WAKEUP);
    if (!guard.Held()) return;

    // A message on another thread has armed the next one already.
    const messageScheduler* scheduler = Scheduler();
    if (scheduler != nullptr && scheduler->Pending(pending)) return;

    // Whatever armed this wakeup has fired; the handle it left behind is stale.
    pending = 0;
    if (!playing || speed != TICK_SPEED) return;
    // A bare `clock` handed the ticks back to the patch between the arm and the
    // delivery. Nothing is re-armed: `tick` messages drive it from here.
    if (runClock == 0) return;

    // Re-armed before anything is emitted, so the next wakeup is a fixed
    // fraction of a beat from *here* whatever this one turns out to send. A
    // send that stops the object — a `stop` coming back through a cord — takes
    // it out again on the way past, and a sequence that ends leaves it to
    // arrive once more and find nothing playing.
    ArmTick(runClock);
    SyncTicks(runClock);
  }

  DrainTicks(thread);
}

void gSeq::DrainTicks(YSE::THREAD thread) {
  // Every event the tick clock has just made due, which is more than one
  // whenever the sequence is denser than the tick grid — or whenever one wakeup
  // covered several ticks, which is what a domain clock running faster than the
  // block rate does (issue #704). Bounded by the tape.
  for (std::size_t steps = 0; steps <= MAX_EVENTS; steps++) {
    Outgoing out;
    switch (TakeTickStep(out)) {
    case Step::OUTPUT:
      SendStep(out, thread);
      break;
    case Step::END:
    case Step::DROP:
      return;
    }
  }
}

// ─── sending ──────────────────────────────────────────────────────────────────

void gSeq::PrepareSend(std::size_t index, Outgoing& out) {
  const Event& event = events[index];
  out.meta = event.meta;
  if (!out.meta) {
    out.byte = event.byte;
    return;
  }

  // Formatted here rather than in SendStep, because the payload it reads is
  // guarded state and the send happens with the guard released — `.mtr`'s
  // arrangement for the same reason.
  for (metaText& meta : metaTexts) {
    if (meta.taken.exchange(true, std::memory_order_acquire)) continue;
    FormatMeta(event.metaIndex, meta.text);
    out.text = &meta;
    break;
  }

  // Max: "if the seq has read a MIDI file with tempo information, the tempo
  // attribute will reflect the current tempo at the current playback time",
  // which is this: the tempo the playhead has just passed. Unless the patch has
  // taken the tempo over, which is exactly what `overridetempo` is — Max's "the
  // value of the tempo attribute will override any tempo requested by the
  // sequence".
  if (overrideTempo || event.metaIndex >= metaCount) return;
  const Meta& meta = metas[event.metaIndex];
  if (meta.type == META_TEMPO && meta.raw.size() == 3)
    tempo = TempoFromMicros(MetaMicros(meta.raw));
}

void gSeq::SendStep(const Outgoing& out, YSE::THREAD thread) {
  // Max: "the bang is sent out immediately before the final event of the
  // sequence is played." Odd, documented, and useful — a patch learns that the
  // byte about to arrive is the last one rather than finding out afterwards.
  // A meta event is an event like any other here, so it gets the same warning.
  if (out.last && outputs.size() > 1) outputs[1].SendBang(thread);

  if (out.meta) {
    if (out.text == nullptr) return;
    // Max's rightmost outlet, "prepended with the word meta" (issue #692).
    if (outputs.size() > 2) outputs[2].SendList(out.text->text, thread);
    out.text->taken.store(false, std::memory_order_release);
    return;
  }
  if (!outputs.empty()) outputs[0].SendInt((int)out.byte, thread);
}

void gSeq::DeliverDeferred(const deferredMessage& msg, YSE::THREAD thread) {
  // A tick wakeup from a bound domain clock is the other kind of pending step
  // this object has, and the tag is what tells the two apart (issue #704).
  if (msg.tag == TAG_TICK) {
    ClockTick(thread);
    return;
  }

  // The wait has elapsed. The scheduler wraps this in a fresh messageEventScope,
  // so everything the resumed step goes on to cause is one logical event (#628).
  //
  // The delivered tag is passed straight through. It is T_GUI — "let the
  // block's own traversal render it" — which is the right reading for an outlet
  // send, and since #690 the only reading there is: `patcherImplementation::
  // PassData` decides lock-free-vs-queued from `CallingThread`, not from the
  // tag, so a T_GUI delivery on the audio callback no longer takes `mtx`.
  Resume(msg.intValue, thread);
}

// ─── commands ─────────────────────────────────────────────────────────────────

void gSeq::AskTransport(int what, unsigned also) {
  transport.store(what, std::memory_order_relaxed);
  busy.Ask(asked::START | also);
}

void gSeq::Arrange(unsigned what) {
  // Before a `start`, which counts them from 0.
  if ((what & asked::TICK) != 0) {
    const int more = askedTicks.exchange(0, std::memory_order_relaxed);
    if (playing && speed == TICK_SPEED && runClock == 0) ticks += more;
  }

  // Before what comes after it: a `clear` asks for a stop too, so if there is something
  // else in `transport`, that is newer.
  if ((what & asked::CLEAR) != 0) Empty();
  if ((what & asked::START) != 0) {
    const int last = transport.load(std::memory_order_relaxed);
    if (last == ASK_STOP)
      Halt();
    else if (last == ASK_RECORD || last == ASK_APPEND)
      BeginRecording(last == ASK_APPEND);
    // Nothing may be sent from here, so the first event comes with the next block.
    else if (BeginPlaying(last))
      ArmStep(0);
  }
  if ((what & asked::CLOCK) != 0) FollowClock();

  if ((what & asked::WAKEUP) != 0 && playing) {
    // In the next block. Unless there is a newer one.
    const messageScheduler* scheduler = Scheduler();
    if (scheduler == nullptr || scheduler->Pending(pending)) return;
    if (speed != TICK_SPEED)
      ArmStep(0);
    else if (runClock != 0)
      ArmTick(runClock, 0.0);
  }
}

void gSeq::StartRecording(bool keepContents) {
  storeGuard guard(busy);
  if (guard.Held())
    BeginRecording(keepContents);
  else
    AskTransport(keepContents ? ASK_APPEND : ASK_RECORD);
}

void gSeq::BeginRecording(bool keepContents) {
  // Max: "a stop message need not be received when switching directly from
  // playing to recording, or vice-versa."
  CancelStep();
  playing = false;
  recording = true;

  // Max's `record` starts a fresh take; `append` "starts recording at the end
  // of the stored sequence, without erasing the existing sequence", which is
  // the whole difference between the two.
  if (!keepContents) count = 0;
  position = 0;

  // The first gap of a take is measured from this message, which is what gives
  // Max's `delay` something to overwrite. An `append` measures the gap to the
  // byte it stored last from here too: the time the object spent stopped is not
  // part of the recording.
  lastBlock = NowBlock();
}

void gSeq::StartPlaying(int requested, YSE::THREAD thread) {
  int run = 0;
  {
    storeGuard guard(busy);
    if (!guard.Held()) {
      AskTransport(requested);
      return;
    }
    if (!BeginPlaying(requested)) return;
    run = playRun;
  }
  Resume(run, thread);
}

bool gSeq::BeginPlaying(int requested) {
  CancelStep();
  recording = false;
  playing = false;
  playRun = playRun < 0x7fffffff ? playRun + 1 : 0;

  // Max's `bang`: "plays the sequence stored in seq", from the beginning.
  // Nothing recorded is nothing to play, and there is no final event for the
  // end bang to precede either.
  if (count == 0) return false;

  position = 0;
  playing = true;
  // Max: the speed is settable "only at the time you start it", so this is
  // the one place it is written.
  speed = requested;

  if (speed == TICK_SPEED) {
    // Max: "starts the sequencer, but rather than follow Max's millisecond
    // clock, seq waits for a tick message to advance its clock." So nothing
    // happens here at all — not even a zero-delta first event, which falls
    // due on the first tick.
    ticks = 0;
    dueMs = events[0].deltaMs;
    // Unless a domain clock has been bound to supply those ticks (issue
    // #704), in which case this is where it starts supplying them: tick 0 is
    // the beat this `start` landed on rather than the beat the first wakeup
    // lands on, so the sequence begins where the message did.
    tickBased = false;
    runClock = tickClock.load(std::memory_order_relaxed);
    if (runClock != 0) {
      BaseTicks(runClock);
      ArmTick(runClock);
    }
    return false;
  }

  // Either the first event is due immediately, or there is no clock to wait on
  // — a standalone object, or a full pending set. Playing on is better than not
  // playing at all, and the walk is bounded by the tape.
  const int wait = ScaledMillis(events[0].deltaMs);
  return wait <= 0 || !ArmStep(wait);
}

void gSeq::StopAll() {
  storeGuard guard(busy);
  if (guard.Held())
    Halt();
  else
    AskTransport(ASK_STOP);
}

void gSeq::Halt() {
  // Max: "stops the sequencer if it is recording or playing." The cursor stays
  // where it is; only a `start` rewinds.
  CancelStep();
  playing = false;
  recording = false;
}

void gSeq::Clear() {
  storeGuard guard(busy);
  if (guard.Held())
    Empty();
  else
    AskTransport(ASK_STOP, asked::CLEAR);
}

void gSeq::Empty() {
  // Max: "clears the sequence currently stored in the seq object." A cleared
  // sequence has nothing left to play, so a walk in progress ends with it.
  CancelStep();
  playing = false;
  recording = false;
  count = 0;
  metaCount = 0;
  position = 0;
}

bool gSeq::HandleCommand(const char* word, std::size_t length, const std::string& message,
                         std::size_t argOffset, YSE::THREAD thread) {
  if (TokenIs(word, length, "record", 6)) {
    StartRecording(false);
    return true;
  }

  if (TokenIs(word, length, "append", 6)) {
    StartRecording(true);
    return true;
  }

  if (TokenIs(word, length, "start", 5)) {
    // Max: "the word start by itself has the same effect as bang", and with a
    // number, "start 1024 indicates normal tempo".
    int requested = NORMAL_SPEED;
    int argument = 0;
    if (ReadIntArg(message, argOffset, argument)) {
      if (argument == TICK_SPEED) {
        requested = TICK_SPEED;
      } else if (argument > 0) {
        requested = argument;
      }
      // Anything else — 0, or a negative that is not -1 — cannot scale a
      // duration into something a clock can wait for, so it is refused and the
      // recorded tempo used instead.
    }
    StartPlaying(requested, thread);
    return true;
  }

  if (TokenIs(word, length, "stop", 4)) {
    StopAll();
    return true;
  }

  if (TokenIs(word, length, "tick", 4)) {
    Tick(thread);
    return true;
  }

  if (TokenIs(word, length, "clock", 5)) {
    // The domain-clock tick source (issue #704). `clock <name>` makes that
    // clock supply the ticks of Max's `start -1` mode, one tick to 1/24 of a
    // beat; a bare `clock` hands them back to the patch. Max's own vocabulary —
    // `setclock` documents its name as something "passed as the argument to a
    // 'clock' message to numerous objects that use timing in Max" — though
    // Max's `seq` reference lists no `clock` method of its own, so this is an
    // addition and not a port, exactly as `.qlist`'s is. The whole remainder is
    // the name, so a clock named with spaces still works.
    std::size_t begin = argOffset;
    std::size_t end = message.size();
    Trim(message.c_str(), begin, end);
    SetClock(message.c_str() + begin, end > begin ? end - begin : 0);
    return true;
  }

  if (TokenIs(word, length, "clear", 5)) {
    Clear();
    return true;
  }

  if (TokenIs(word, length, "delay", 5)) {
    // Max: "sets the onset time, in milliseconds, of the first event in the
    // recorded sequence. All events in the sequence are shifted so that the
    // first event occurs at the specified onset time." With deltas stored
    // rather than absolute times, that shift *is* writing the first delta.
    int value = 0;
    if (!ReadIntArg(message, argOffset, value)) return true;
    storeGuard guard(busy);
    if (!guard.Held()) return true;
    if (count > 0) events[0].deltaMs = value > 0 ? value : 0;
    return true;
  }

  if (TokenIs(word, length, "addeventdelay", 13)) {
    // Max: "adds to the delay onset time, in milliseconds, of the first event
    // in the recorded sequence" — the same edit as `delay`, made relative.
    float value = 0.f;
    if (!ReadFloatArgAt(message, argOffset, value)) return true;
    storeGuard guard(busy);
    if (!guard.Held()) return true;
    if (count > 0) {
      const int added = SatAdd(events[0].deltaMs, RoundToInt(value));
      events[0].deltaMs = added > 0 ? added : 0;
    }
    return true;
  }

  if (TokenIs(word, length, "hook", 4)) {
    // Max: "multiplies all the event times in the stored sequence by that
    // number. For example, if the number is 2.0, all event times will be
    // doubled, and the sequence will play back twice as slowly.
    // Multiplications can even be performed while the sequence is playing" —
    // so this is an edit rather than a setting, and a hook mid-playback reaches
    // every event from the next step onward. The step already armed keeps the
    // wait it was armed with, there being no way to shorten a deadline that has
    // already been handed to the scheduler.
    float value = 0.f;
    if (!ReadFloatArgAt(message, argOffset, value)) return true;
    // A multiplier of zero or less cannot scale a duration into anything a
    // clock can wait for, so it is refused and the tape left alone.
    if (!(value > 0.f)) return true;
    storeGuard guard(busy);
    if (!guard.Held()) return true;
    for (std::size_t i = 0; i < count; i++)
      events[i].deltaMs = SatScale(events[i].deltaMs, value);
    return true;
  }

  // The file half (issue #692). Both are a claim on a patcher-owned slot and
  // nothing more: whichever thread is dispatching, no file is opened here. The
  // remainder is the path, so a name with spaces in it still works, and a bare
  // form reuses the last name given — Max's opens a file dialog, which a
  // headless patcher has no equivalent of.
  const bool isRead = TokenIs(word, length, "read", 4);
  if (isRead || TokenIs(word, length, "write", 5)) {
    std::size_t begin = argOffset;
    std::size_t end = message.size();
    Trim(message.c_str(), begin, end);

    // Max's `write <filename> <format>`: "a non-zero int argument creates a
    // multi-track (format 1) MIDI file". Taken off the end rather than as the
    // second token, so that the whole-remainder-is-the-path rule the family
    // shares survives — and only when there is a name in front of it, so a file
    // actually called `1` can still be written. The cost is that a name whose
    // last word is a bare number has to be written without it, which is
    // documented rather than guessed at.
    int format = 0;
    if (!isRead && end > begin) {
      std::size_t tail = end;
      while (tail > begin && !IsSelectorSeparator(message[tail - 1]))
        tail--;
      std::size_t nameEnd = tail;
      while (nameEnd > begin && IsSelectorSeparator(message[nameEnd - 1]))
        nameEnd--;

      int value = 0;
      std::size_t cursor = tail;
      if (nameEnd > begin && ReadIntInPlace(message.c_str(), cursor, end, value)) {
        format = value;
        end = nameEnd;
      }
    }

    RequestFile(isRead ? FILE_OP::READ : FILE_OP::WRITE, message.c_str() + begin, end - begin,
                format);
    return true;
  }

  if (TokenIs(word, length, "tempo", 5)) {
    // Max's tempo attribute, in beats per minute. What a read converts a file's
    // ticks with when `overridetempo` is on, what a write puts in its header,
    // and what a tempo meta passing the playhead overwrites when it is off.
    float value = 0.f;
    if (!ReadFloatArgAt(message, argOffset, value)) return true;
    // A tempo of zero or less cannot convert a duration into anything, so it is
    // refused and the previous one kept.
    if (!(value > 0.f)) return true;
    storeGuard guard(busy);
    if (!guard.Held()) return true;
    tempo = value;
    return true;
  }

  if (TokenIs(word, length, "overridetempo", 13)) {
    // Max: "if enabled (default = 0 (disabled)), the value of the tempo
    // attribute will override any tempo requested by the sequence." It decides
    // what the *next* read converts its ticks with — see the class
    // documentation on why the read rather than the sequence already loaded.
    int value = 0;
    if (!ReadIntArg(message, argOffset, value)) return true;
    storeGuard guard(busy);
    if (!guard.Held()) return true;
    overrideTempo = value != 0;
    return true;
  }

  // Max's `sequencetempo` is get-only — "this is a read-only value for
  // convenience purposes" — so it is consumed and changes nothing, which is
  // what Max does with a write to a read-only attribute.
  if (TokenIs(word, length, "sequencetempo", 13)) return true;

  // Consumed and inert. `dump` "is opened as text in a new Untitled text
  // window", which is the editing window this patcher is headless for, and
  // `print` would build a log string and take the log's lock on a path that may
  // be the audio callback. See the class documentation.
  if (TokenIs(word, length, "dump", 4)) return true;
  if (TokenIs(word, length, "print", 5)) return true;

  return false;
}

// ─── files (issue #692) ───────────────────────────────────────────────────────

bool gSeq::RequestFile(FILE_OP op, const char* name, std::size_t length, int format) {
  fileScheduler* io = FileIO();
  // A standalone .seq has no patcher and so no plumbing. Silent: this may be the
  // audio thread, where a log line would allocate.
  if (io == nullptr) return false;

  std::string& remembered = op == FILE_OP::READ ? readPath : writePath;
  if (name != nullptr && length > 0) {
    if (length >= fileScheduler::PATH_CAPACITY) return false;
    // assign() into a string reserved at construction reuses its storage.
    remembered.assign(name, length);
  }
  // Nothing named yet, and no dialog to ask with.
  if (remembered.empty()) return false;

  if (op == FILE_OP::READ) {
    return io->RequestRead(this, FILE_TAG_READ, remembered.c_str(), remembered.size());
  }

  // The bytes are built here rather than on the pool thread, because the pool
  // must never touch this object: by the time the job runs, a live edit may have
  // deleted it.
  if (!Serialize(format)) return false;
  return io->RequestWrite(this, FILE_TAG_WRITE, remembered.c_str(), remembered.size(),
                          fileScratch.data(), fileScratch.size());
}

// ─── writing a standard MIDI file ─────────────────────────────────────────────

bool gSeq::NextMessage(Walk& walk, Message& out) const {
  while (walk.at < count) {
    const std::size_t index = walk.at;
    walk.absMs = SatAdd(walk.absMs, events[index].deltaMs);
    const int absMs = walk.absMs;
    walk.at = index + 1;

    if (events[index].meta) {
      // A meta cancels running status, as everything that is not a channel
      // message does.
      walk.running = 0;
      out.begin = index;
      out.dataBegin = index;
      out.end = index + 1;
      out.absMs = absMs;
      out.channel = -1;
      out.meta = true;
      out.metaIndex = events[index].metaIndex;
      out.status = 0;
      return true;
    }

    const unsigned char byte = events[index].byte;

    // Max: seq "supports channel and system exclusive messages but not
    // real-time messages", and a file has nowhere to put one anyway.
    if (byte >= 0xF8) continue;

    if (byte == SYSEX_BEGIN) {
      // Everything up to and including the terminator, or up to whatever cut it
      // short. The clock still passes over the bytes it swallows.
      std::size_t stop = walk.at;
      while (stop < count && !events[stop].meta) {
        const unsigned char next = events[stop].byte;
        if (next == SYSEX_ESCAPE) {
          stop++;
          break;
        }
        if (next >= 0x80) break;
        stop++;
      }
      for (std::size_t i = walk.at; i < stop; i++)
        walk.absMs = SatAdd(walk.absMs, events[i].deltaMs);
      walk.at = stop;
      walk.running = 0;

      out.begin = index;
      out.dataBegin = index + 1;
      out.end = stop;
      out.absMs = absMs;
      out.channel = -1;
      out.meta = false;
      out.metaIndex = 0;
      out.status = SYSEX_BEGIN;
      return true;
    }

    unsigned char status = 0;
    std::size_t dataBegin = 0;
    if (byte >= 0x80) {
      // System common (F1-F7) has no length a file could carry and is not part
      // of what Max says seq stores, so it is skipped rather than guessed at.
      if (byte >= 0xF1) {
        walk.running = 0;
        continue;
      }
      status = byte;
      walk.running = byte;
      dataBegin = index + 1;
    } else {
      // A data byte under running status, which is what a recorded stream is
      // full of. The status byte is implied and has to be written out rather
      // than copied.
      if (walk.running == 0) continue;
      status = walk.running;
      dataBegin = index;
    }

    const std::size_t wanted = ChannelDataBytes(status);
    std::size_t stop = dataBegin;
    while (stop < dataBegin + wanted && stop < count && !events[stop].meta &&
           events[stop].byte < 0x80)
      stop++;
    for (std::size_t i = walk.at; i < stop; i++)
      walk.absMs = SatAdd(walk.absMs, events[i].deltaMs);
    walk.at = stop > walk.at ? stop : walk.at;

    // Cut short by the end of the tape or by the next status byte: half a
    // message is a different message, so it is dropped rather than written.
    if (stop != dataBegin + wanted) continue;

    out.begin = index;
    out.dataBegin = dataBegin;
    out.end = stop;
    out.absMs = absMs;
    out.channel = (int)(status & 0x0F);
    out.meta = false;
    out.metaIndex = 0;
    out.status = status;
    return true;
  }
  return false;
}

bool gSeq::Serialize(int format) {
  storeGuard guard(busy);
  if (!guard.Held()) return false;

  // clear() keeps the capacity reserved at construction, so every append below
  // writes into storage that already exists.
  fileScratch.clear();

  // Format 1 is Max's "multi-track": a conductor chunk carrying the meta events
  // and anything with no channel of its own, then one chunk per MIDI channel the
  // sequence actually uses. Counting them is a pass of its own, because the
  // header has to say how many there are before the first one is written.
  bool used[16] = {};
  std::uint16_t chunks = 1;
  if (format != 0) {
    Walk walk;
    Message message;
    while (NextMessage(walk, message)) {
      if (message.channel < 0 || used[message.channel]) continue;
      used[message.channel] = true;
      chunks++;
    }
  }

  // "MThd" <length 6> <format> <chunks> <division>.
  fileScratch.append("MThd", 4);
  AppendU32BE(fileScratch, 6);
  AppendU16BE(fileScratch, format == 0 ? 0 : 1);
  AppendU16BE(fileScratch, chunks);
  AppendU16BE(fileScratch, (std::uint16_t)WRITE_DIVISION);

  if (format == 0) return WriteChunk(TRACK_EVERYTHING);

  if (!WriteChunk(TRACK_CONDUCTOR)) return false;
  for (int channel = 0; channel < 16; channel++) {
    if (!used[channel]) continue;
    if (!WriteChunk(channel)) return false;
  }
  return true;
}

bool gSeq::WriteChunk(int filter) {
  if (fileScratch.size() + 8 > FILE_TEXT_CAPACITY) return false;
  fileScratch.append("MTrk", 4);
  const std::size_t lengthAt = fileScratch.size();
  AppendU32BE(fileScratch, 0);
  const std::size_t bodyAt = fileScratch.size();

  // The tick timeline, which every chunk shares: each one follows the whole
  // tape's tempo map whether or not it is the chunk that writes the tempo metas,
  // because a channel chunk of a file with a tempo change would otherwise drift
  // away from the conductor.
  //
  // It starts at the tempo attribute, and a tempo meta saying so is written at
  // tick 0 unless the tape already opens with one — which makes the round trip
  // exact and, after the first one, stable: what comes back already opens with
  // the meta, so writing it again adds nothing.
  double bpm = tempo > 0.f ? (double)tempo : (double)DEFAULT_TEMPO;
  bool declareTempo = true;
  if (count > 0 && events[0].meta && events[0].deltaMs == 0 && events[0].metaIndex < metaCount) {
    const Meta& first = metas[events[0].metaIndex];
    if (first.type == META_TEMPO && first.raw.size() == 3) {
      declareTempo = false;
      bpm = (double)TempoFromMicros(MetaMicros(first.raw));
    }
  }

  if (declareTempo && (filter == TRACK_EVERYTHING || filter == TRACK_CONDUCTOR)) {
    if (fileScratch.size() + 7 > FILE_TEXT_CAPACITY) return false;
    AppendVarLen(fileScratch, 0);
    AppendByte(fileScratch, META_PREFIX);
    AppendByte(fileScratch, META_TEMPO);
    AppendVarLen(fileScratch, 3);
    const std::uint32_t micros = MicrosFromTempo(bpm);
    AppendByte(fileScratch, (unsigned char)((micros >> 16) & 0xFF));
    AppendByte(fileScratch, (unsigned char)((micros >> 8) & 0xFF));
    AppendByte(fileScratch, (unsigned char)(micros & 0xFF));
  }

  Walk walk;
  Message message;
  double absTicks = 0.0;
  std::int64_t lastTicks = 0;
  int lastMs = 0;

  while (NextMessage(walk, message)) {
    // The clock first, at the tempo in force over the gap that led up to this
    // message — a tempo meta takes effect from its own time onward, so it is
    // applied *after* the gap before it.
    if (message.absMs > lastMs) {
      absTicks += ((double)(message.absMs - lastMs) * (double)WRITE_DIVISION * bpm) / 60000.0;
      lastMs = message.absMs;
    }

    bool accept = false;
    if (message.meta) {
      // End of track is structural: every chunk writes its own, and one carried
      // on the tape would land in the middle of a chunk, where the format says
      // nothing may follow it.
      const bool structural =
          message.metaIndex < metaCount && metas[message.metaIndex].type == META_END_OF_TRACK;
      accept = !structural && (filter == TRACK_EVERYTHING || filter == TRACK_CONDUCTOR);
    } else if (message.channel < 0) {
      accept = filter == TRACK_EVERYTHING || filter == TRACK_CONDUCTOR;
    } else {
      accept = filter == TRACK_EVERYTHING || filter == message.channel;
    }

    if (accept) {
      // Rounded against the running total rather than per gap, so a long
      // sequence does not drift by half a tick per event.
      const std::int64_t ticks = (std::int64_t)std::llround(absTicks);
      std::int64_t delta = ticks - lastTicks;
      if (delta < 0) delta = 0;
      lastTicks = ticks;

      if (message.meta) {
        const Meta& meta = metas[message.metaIndex];
        if (fileScratch.size() + 10 + meta.raw.size() > FILE_TEXT_CAPACITY) return false;
        AppendVarLen(fileScratch, (std::uint32_t)delta);
        AppendByte(fileScratch, META_PREFIX);
        AppendByte(fileScratch, meta.type);
        AppendVarLen(fileScratch, (std::uint32_t)meta.raw.size());
        fileScratch.append(meta.raw);
      } else if (message.status == SYSEX_BEGIN) {
        // "F0 <length> <data>", the leading F0 being the status byte itself and
        // the terminator part of the data, which is the format's own shape.
        const std::size_t bytes = message.end - message.dataBegin;
        if (fileScratch.size() + 9 + bytes > FILE_TEXT_CAPACITY) return false;
        AppendVarLen(fileScratch, (std::uint32_t)delta);
        AppendByte(fileScratch, SYSEX_BEGIN);
        AppendVarLen(fileScratch, (std::uint32_t)bytes);
        for (std::size_t i = message.dataBegin; i < message.end; i++)
          AppendByte(fileScratch, events[i].byte);
      } else {
        const std::size_t bytes = message.end - message.dataBegin;
        if (fileScratch.size() + 5 + bytes > FILE_TEXT_CAPACITY) return false;
        AppendVarLen(fileScratch, (std::uint32_t)delta);
        // Written out rather than copied: under running status the tape has no
        // status byte to copy. No running status is written either — it is legal
        // and it costs one byte a message that a sequencer will not notice.
        AppendByte(fileScratch, message.status);
        for (std::size_t i = message.dataBegin; i < message.end; i++)
          AppendByte(fileScratch, events[i].byte);
      }
    }

    // And only now the tempo change, for the reason above.
    if (message.meta && message.metaIndex < metaCount) {
      const Meta& meta = metas[message.metaIndex];
      if (meta.type == META_TEMPO && meta.raw.size() == 3)
        bpm = (double)TempoFromMicros(MetaMicros(meta.raw));
    }
  }

  // "FF 2F 00", which every chunk ends with and nothing may follow.
  if (fileScratch.size() + 4 > FILE_TEXT_CAPACITY) return false;
  AppendVarLen(fileScratch, 0);
  AppendByte(fileScratch, META_PREFIX);
  AppendByte(fileScratch, META_END_OF_TRACK);
  AppendByte(fileScratch, 0);

  // The chunk length, which could only be known once the chunk was written.
  const std::uint32_t body = (std::uint32_t)(fileScratch.size() - bodyAt);
  fileScratch[lengthAt] = (char)(unsigned char)((body >> 24) & 0xFF);
  fileScratch[lengthAt + 1] = (char)(unsigned char)((body >> 16) & 0xFF);
  fileScratch[lengthAt + 2] = (char)(unsigned char)((body >> 8) & 0xFF);
  fileScratch[lengthAt + 3] = (char)(unsigned char)(body & 0xFF);
  return true;
}

// ─── reading a sequence ───────────────────────────────────────────────────────

void gSeq::ResetForLoad() {
  // A read replaces the sequence, so whatever the transport was doing to the old
  // one ends with it: a sequence left playing would already have a step armed at
  // a delta belonging to a tape that no longer exists. `.mtr`'s rule, and where
  // both part company with `.qlist`, whose walk carries on into the list it just
  // loaded.
  CancelStep();
  playing = false;
  recording = false;
  count = 0;
  metaCount = 0;
  position = 0;
  ticks = 0;
  dueMs = 0;
}

bool gSeq::PushByte(int deltaMs, unsigned char byte) {
  if (count >= MAX_EVENTS) return false;
  events[count].deltaMs = deltaMs > 0 ? deltaMs : 0;
  events[count].byte = byte;
  events[count].meta = false;
  events[count].metaIndex = 0;
  count++;
  return true;
}

bool gSeq::PushMeta(int deltaMs, unsigned char type, const unsigned char* data,
                    std::size_t length) {
  if (count >= MAX_EVENTS) return false;
  // Dropped rather than truncated or refused, and the sequence loads around it:
  // a meta is information *about* the music rather than part of it, so losing
  // one is not losing the take. The caller keeps the gap, which then belongs to
  // whatever event comes next.
  if (metaCount >= META_CAPACITY || length > META_BYTES_CAPACITY) return true;

  metas[metaCount].type = type;
  // assign() into a payload reserved at construction, so this allocates nothing.
  metas[metaCount].raw.assign((const char*)data, length);

  events[count].deltaMs = deltaMs > 0 ? deltaMs : 0;
  events[count].byte = 0;
  events[count].meta = true;
  events[count].metaIndex = (std::uint16_t)metaCount;
  metaCount++;
  count++;
  return true;
}

void gSeq::FormatMeta(std::size_t index, std::string& text) const {
  // clear() keeps the capacity reserved at construction, so every append below
  // writes into storage that already exists.
  text.clear();
  // Max: "prepended with the word meta, followed by the name of the meta message
  // and the data".
  text.append("meta ", 5);
  if (index >= metaCount) return;

  const Meta& meta = metas[index];
  char digits[FORMAT_INT_WIDTH];
  const char* name = MetaName(meta.type);
  if (name != nullptr) {
    text.append(name);
  } else {
    // A type Max has no name for. The number stands in for the name rather than
    // the message being swallowed — a patch can still tell two of them apart.
    text.append(digits, WriteInt((int)meta.type, digits));
  }

  if (meta.raw.empty()) return;

  if (MetaIsText(meta.type)) {
    text.push_back(' ');
    // A text meta's payload is arbitrary bytes, and a control character in one
    // would break the message it is being spelled into. Replaced rather than
    // dropped, so the text stays the length it was.
    for (char c : meta.raw) {
      const unsigned char byte = (unsigned char)c;
      text.push_back(byte < 32 || byte == 127 ? ' ' : c);
    }
    return;
  }

  if (meta.type == META_TEMPO && meta.raw.size() == 3) {
    // Spelled as Max's beats per minute, which is what the tempo attribute is
    // in, rather than as the file's microseconds per quarter note.
    char value[kExprValueTextMax];
    const int written = ExprFormatValue(ExprValue::Float(TempoFromMicros(MetaMicros(meta.raw))),
                                        value, kExprValueTextMax);
    if (written > 0) {
      text.push_back(' ');
      text.append(value, (std::size_t)written);
    }
    return;
  }

  for (char c : meta.raw) {
    text.push_back(' ');
    text.append(digits, WriteInt((int)(unsigned char)c, digits));
  }
}

void gSeq::LoadText(const char* text, std::size_t length) {
  ResetForLoad();

  // Max's text form: "each line consists of a start time in milliseconds (the
  // time elapsed since the beginning of the sequence) followed by the
  // (space-separated) bytes of a MIDI message recorded at that start time."
  // Absolute times there, deltas here, which is the whole of the conversion.
  int lastAbsMs = 0;
  std::size_t at = 0;
  while (at < length) {
    std::size_t stop = at;
    while (stop < length && text[stop] != '\n')
      stop++;

    std::size_t begin = at;
    std::size_t end = stop;
    // A `\r` before the break is whitespace the trim removes, so a CRLF file
    // loads as the lines it looks like.
    Trim(text, begin, end);
    at = stop + 1;
    if (end <= begin) continue;

    std::size_t cursor = begin;
    int absMs = 0;
    // A line that does not start with a time is not an event.
    if (!ReadIntInPlace(text, cursor, end, absMs)) continue;
    if (absMs < 0) absMs = 0;
    int delta = absMs - lastAbsMs;
    if (delta < 0) delta = 0;

    int value = 0;
    bool first = true;
    while (ReadIntInPlace(text, cursor, end, value)) {
      // Not a MIDI byte, and folding it into range would be a different message
      // rather than a refused one — `Record`'s rule.
      if (value < 0 || value > 255) continue;
      // The bytes of one line share one start time, so only the first carries
      // the gap. That is also exactly what playback runs out together.
      if (!PushByte(first ? delta : 0, (unsigned char)value)) return;
      first = false;
    }
    // A line whose bytes were all refused never happened, so the next line's gap
    // is still measured from the last one that did.
    if (!first) lastAbsMs = absMs;
  }
}

bool gSeq::LoadMidiFile(const unsigned char* data, std::size_t length) {
  // Validated whole *before* anything is cleared, which is what lets a file that
  // turns out not to be a sequence leave the one already loaded alone.
  if (length < 14) return false;
  const std::uint32_t headerLength = ReadU32BE(data + 4);
  if (headerLength < 6 || headerLength > length - 8) return false;
  const int division = (int)(std::int16_t)ReadU16BE(data + 12);
  if (division == 0) return false;

  // A negative division is SMPTE: frames per second in the high byte (negated),
  // ticks per frame in the low one. Absolute time, so a tempo meta in such a
  // file changes nothing about the timing.
  const bool smpte = division < 0;
  double msPerTick = 0.0;
  if (smpte) {
    const int fps = -(division >> 8);
    const int perFrame = division & 0xFF;
    if (fps <= 0 || perFrame <= 0) return false;
    msPerTick = 1000.0 / ((double)fps * (double)perFrame);
  }

  // The chunk table. Anything that is not an MTrk is skipped, which the format
  // asks for: a reader should expect alien chunks and behave as if they were not
  // there.
  struct Chunk {
    std::size_t at;
    std::size_t end;
  };
  Chunk chunks[MAX_FILE_TRACKS];
  std::size_t chunkCount = 0;

  std::size_t cursor = 8 + (std::size_t)headerLength;
  while (cursor + 8 <= length) {
    const std::uint32_t chunkLength = ReadU32BE(data + cursor + 4);
    const std::size_t body = cursor + 8;
    // A truncated tail is taken as far as it goes rather than read past.
    std::size_t bodyEnd = length;
    if ((std::size_t)chunkLength <= length - body) bodyEnd = body + (std::size_t)chunkLength;

    if (data[cursor] == 'M' && data[cursor + 1] == 'T' && data[cursor + 2] == 'r' &&
        data[cursor + 3] == 'k') {
      // Refused whole rather than half read: a merge missing a track would
      // silently be a different sequence.
      if (chunkCount >= MAX_FILE_TRACKS) return false;
      chunks[chunkCount].at = body;
      chunks[chunkCount].end = bodyEnd;
      chunkCount++;
    }
    if (bodyEnd <= cursor) break;
    cursor = bodyEnd;
  }
  if (chunkCount == 0) return false;

  ResetForLoad();

  // The tempo the ticks are converted with. Max's "the value of the tempo
  // attribute will override any tempo requested by the sequence" is made once,
  // here, because the tape stores milliseconds — see the class documentation.
  double usPerQuarter =
      (double)MicrosFromTempo(overrideTempo ? (double)tempo : (double)DEFAULT_TEMPO);
  if (!smpte) msPerTick = usPerQuarter / (double)division / 1000.0;

  // One cursor per chunk. `nextTick` is the absolute tick of the event the
  // cursor is standing on, which is what the merge compares.
  struct Cursor {
    std::size_t at;
    std::size_t end;
    std::uint64_t nextTick;
    unsigned char running;
    bool done;
  };
  Cursor tracks[MAX_FILE_TRACKS];
  for (std::size_t i = 0; i < chunkCount; i++) {
    tracks[i].at = chunks[i].at;
    tracks[i].end = chunks[i].end;
    tracks[i].nextTick = 0;
    tracks[i].running = 0;
    tracks[i].done = false;
    std::uint32_t delta = 0;
    if (ReadVarLen(data, tracks[i].at, tracks[i].end, delta))
      tracks[i].nextTick = delta;
    else
      tracks[i].done = true;
  }

  std::uint64_t lastTick = 0;
  double absMs = 0.0;
  int emittedMs = 0;
  bool haveSequenceTempo = false;
  float firstTempo = DEFAULT_TEMPO;

  // Bounded rather than merely finite. Every pass either puts an event on the
  // tape, drops one the tape or the meta table has no room for, or finishes a
  // chunk — so the walk cannot outlast the three of them together however large
  // the file is or however much it lies about itself. That is the property that
  // makes this affordable in a completion the audio thread delivers.
  const std::size_t limit = MAX_EVENTS + META_CAPACITY + MAX_FILE_TRACKS;
  for (std::size_t step = 0; step < limit; step++) {
    // The merge: whichever chunk's next event is earliest, ties going to the
    // lower-numbered chunk so the order is the file's own. This is what makes a
    // format 1 file play as one sequence, and it is the identity for format 0.
    std::size_t pick = MAX_FILE_TRACKS;
    for (std::size_t i = 0; i < chunkCount; i++) {
      if (tracks[i].done) continue;
      if (pick == MAX_FILE_TRACKS || tracks[i].nextTick < tracks[pick].nextTick) pick = i;
    }
    if (pick == MAX_FILE_TRACKS) break;

    Cursor& track = tracks[pick];

    // The clock, at the tempo in force over the gap that led up to this event.
    if (track.nextTick > lastTick) {
      absMs += (double)(track.nextTick - lastTick) * msPerTick;
      lastTick = track.nextTick;
    }
    // Rounded against the running total rather than per gap, so a long sequence
    // does not drift by half a millisecond per event.
    double clamped = absMs;
    if (!(clamped > 0.0)) clamped = 0.0;
    if (clamped > 2147483000.0) clamped = 2147483000.0;
    const int nowMs = (int)std::llround(clamped);
    int delta = nowMs - emittedMs;
    if (delta < 0) delta = 0;

    std::size_t at = track.at;
    unsigned char status = 0;
    if (at < track.end && (data[at] & 0x80) != 0) {
      status = data[at];
      at++;
    } else {
      status = track.running;
      // A data byte with no running status behind it: this chunk cannot be
      // walked any further without guessing.
      if (status == 0) {
        track.done = true;
        continue;
      }
    }

    const std::size_t before = count;
    bool full = false;

    if (status == META_PREFIX) {
      // "FF <type> <length> <data>".
      if (at >= track.end) {
        track.done = true;
        continue;
      }
      const unsigned char type = data[at];
      at++;
      std::uint32_t payload = 0;
      if (!ReadVarLen(data, at, track.end, payload) || (std::size_t)payload > track.end - at) {
        track.done = true;
        continue;
      }
      track.running = 0;

      if (!PushMeta(delta, type, data + at, (std::size_t)payload)) full = true;

      // The tempo change takes effect from its own time onward, so it is applied
      // after the gap before it and after the meta is stored — a tempo meta is
      // an event the outlet gets like any other.
      if (!full && type == META_TEMPO && payload == 3 && !smpte) {
        const std::uint32_t micros = ((std::uint32_t)data[at] << 16) |
                                     ((std::uint32_t)data[at + 1] << 8) |
                                     (std::uint32_t)data[at + 2];
        if (!haveSequenceTempo) {
          firstTempo = TempoFromMicros(micros);
          haveSequenceTempo = true;
        }
        if (!overrideTempo && micros != 0) {
          usPerQuarter = (double)micros;
          msPerTick = usPerQuarter / (double)division / 1000.0;
        }
      }
      at += (std::size_t)payload;
    } else if (status == SYSEX_BEGIN || status == SYSEX_ESCAPE) {
      // Max: seq "supports channel and system exclusive messages". A file holds
      // the length rather than relying on the terminator, and an F0 chunk's
      // leading F0 is the status byte itself.
      std::uint32_t payload = 0;
      if (!ReadVarLen(data, at, track.end, payload) || (std::size_t)payload > track.end - at) {
        track.done = true;
        continue;
      }
      track.running = 0;

      const std::size_t needed = (std::size_t)payload + (status == SYSEX_BEGIN ? 1 : 0);
      if (count + needed > MAX_EVENTS) {
        full = true;
      } else {
        bool first = true;
        if (status == SYSEX_BEGIN) {
          PushByte(delta, SYSEX_BEGIN);
          first = false;
        }
        for (std::uint32_t i = 0; i < payload; i++) {
          PushByte(first ? delta : 0, data[at + i]);
          first = false;
        }
      }
      at += (std::size_t)payload;
    } else if (status < 0xF0) {
      const std::size_t wanted = ChannelDataBytes(status);
      if (at + wanted > track.end) {
        track.done = true;
        continue;
      }
      // Checked before anything is stored, so the tape never ends with half a
      // MIDI message on it.
      if (count + 1 + wanted > MAX_EVENTS) {
        full = true;
      } else {
        PushByte(delta, status);
        for (std::size_t i = 0; i < wanted; i++)
          PushByte(0, data[at + i]);
        track.running = status;
      }
      at += wanted;
    } else {
      // F1-F7 and F8-FE carry no length in a file and cannot appear in one;
      // whatever this chunk is, it cannot be walked any further.
      track.done = true;
      continue;
    }

    if (full) break;
    // Only what actually reached the tape moves the gap the next event is
    // measured from — a meta the table had no room for leaves its gap to be
    // carried by whatever comes after it.
    if (count > before) emittedMs = nowMs;

    track.at = at;
    std::uint32_t next = 0;
    if (track.at < track.end && ReadVarLen(data, track.at, track.end, next)) {
      track.nextTick += next;
    } else {
      track.done = true;
    }
  }

  // Max: sequencetempo is "the unmodified tempo of the sequence", so it is what
  // the file declared whether or not the attribute overrode it, and tempo
  // "reflects the current tempo at the current playback time" — which at the
  // start of a freshly read sequence is the tempo it starts at.
  sequenceTempo = firstTempo;
  if (!overrideTempo) tempo = firstTempo;
  return true;
}

bool gSeq::LoadFrom(const char* text, std::size_t length) {
  storeGuard guard(busy);
  if (!guard.Held()) return false;

  // Max reads two formats and this is the only thing that tells them apart:
  // "MThd" is the standard MIDI file's own magic, and anything else is Max's
  // text form.
  if (length >= 4 && text[0] == 'M' && text[1] == 'T' && text[2] == 'h' && text[3] == 'd')
    return LoadMidiFile((const unsigned char*)text, length);

  LoadText(text, length);
  return true;
}

void gSeq::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  // Control thread, and the one place the patcher's file table can be built: a
  // `read` arriving later on the audio thread has to find it already there
  // (issue #683).
  EnableLargeFileIO();
  // Max's filename argument "specifies the name of a file to be read into seq
  // automatically when the patch is loaded", and this is where an object is
  // loaded — CreateObjectUnlocked parses the parameters and then calls this, so
  // the name is already here. It is the same deferred request a `read` message
  // makes, so the sequence arrives with the patcher's next block and outlet 3
  // bangs then.
  if (!readPath.empty()) RequestFile(FILE_OP::READ, nullptr, 0, 0);
}

void gSeq::DeliverFileResult(const fileResult& result, YSE::THREAD thread) {
  // Max has no outlet for a finished write anywhere in this family, so a write
  // reports only by having happened. A failed read — missing, unopenable, or not
  // a sequence at all — reports by the outlet staying silent.
  if (result.op != FILE_OP::READ || result.tag != FILE_TAG_READ) return;
  if (!result.ok || result.bytes == nullptr) return;
  if (!LoadFrom(result.bytes, result.byteCount)) return;

  // The file outlet, after the sequence is in place so a patch that answers it
  // with a `start` finds it. `thread` is the tag the scheduler delivered —
  // forwarded unchanged, because Pass* picks its mechanism from the render-frame
  // marker rather than from the tag (issue #690).
  if (outputs.size() > 3) outputs[3].SendBang(thread);
}

// ─── inlets ───────────────────────────────────────────────────────────────────

BANG_IN(BangIn) {
  (void)inlet;
  // Max: "bang — starts playing the sequence stored in seq", at the recorded
  // tempo.
  StartPlaying(NORMAL_SPEED, thread);
}

INT_IN(IntIn) {
  (void)inlet;
  (void)thread;
  Record(value);
}

FLOAT_IN(FloatIn) {
  (void)inlet;
  (void)thread;
  // Max: "float — converted to int."
  Record((int)value);
}

LIST_IN(ListIn) {
  (void)inlet;
  const char* text = value.c_str();
  const std::size_t length = value.size();

  std::size_t begin = 0;
  std::size_t end = 0;
  if (!NextToken(text, length, 0, begin, end)) return;

  if (HandleCommand(text + begin, end - begin, value, end, thread)) return;

  // Not a command: a list of numbers is a run of MIDI bytes, recorded in order.
  // Max documents no list method — its own chain feeds seq one int at a time —
  // but every message in this patcher arrives as a list, so a numeric list is
  // the shape midiformat's output actually has here and refusing it would leave
  // the object unreachable. The bytes of one list all record inside one
  // dispatch and so share one block, which gives the second and third of a
  // note-on a delta of zero: exactly what playback runs out together.
  std::size_t cursor = 0;
  int number = 0;
  while (ReadIntArgAt(value, cursor, number))
    Record(number);
}

// ─── diagnostics ──────────────────────────────────────────────────────────────

std::size_t gSeq::Count() const {
  storeGuard guard(busy);
  if (!guard.Held()) return 0;
  return count;
}

std::string gSeq::EventAt(std::size_t index) const {
  storeGuard guard(busy);
  if (!guard.Held() || index >= count) return std::string();

  char digits[FORMAT_INT_WIDTH];
  std::size_t written = WriteInt(events[index].deltaMs, digits);
  std::string text(digits, written);
  text.push_back(' ');

  // A meta event has no byte to show, so it names itself instead (issue #692).
  // The payload is not spelled out here: what a patch actually receives is the
  // meta outlet's message, and building that needs the send buffer a running
  // sequence may be halfway through using.
  if (events[index].meta && events[index].metaIndex < metaCount) {
    const Meta& meta = metas[events[index].metaIndex];
    text.append("meta ");
    const char* name = MetaName(meta.type);
    if (name != nullptr) {
      text.append(name);
    } else {
      text.append(digits, WriteInt((int)meta.type, digits));
    }
    return text;
  }

  written = WriteInt((int)events[index].byte, digits);
  text.append(digits, written);
  return text;
}

std::size_t gSeq::Position() const {
  storeGuard guard(busy);
  if (!guard.Held()) return 0;
  return position;
}

bool gSeq::IsRecording() const {
  storeGuard guard(busy);
  if (!guard.Held()) return false;
  return recording;
}

bool gSeq::IsPlaying() const {
  storeGuard guard(busy);
  if (!guard.Held()) return false;
  return playing;
}

int gSeq::Speed() const {
  storeGuard guard(busy);
  if (!guard.Held()) return NORMAL_SPEED;
  return speed;
}

bool gSeq::IsTickDriven() const {
  storeGuard guard(busy);
  if (!guard.Held()) return false;
  return speed == TICK_SPEED;
}

std::string gSeq::Filename() const {
  storeGuard guard(busy);
  if (!guard.Held()) return std::string();
  return fileName;
}

float gSeq::Tempo() const {
  storeGuard guard(busy);
  if (!guard.Held()) return DEFAULT_TEMPO;
  return tempo;
}

float gSeq::SequenceTempo() const {
  storeGuard guard(busy);
  if (!guard.Held()) return DEFAULT_TEMPO;
  return sequenceTempo;
}

bool gSeq::OverridesTempo() const {
  storeGuard guard(busy);
  if (!guard.Held()) return false;
  return overrideTempo;
}

std::size_t gSeq::MetaCount() const {
  storeGuard guard(busy);
  if (!guard.Held()) return 0;
  return metaCount;
}

#undef className
