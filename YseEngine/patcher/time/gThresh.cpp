#include "gThresh.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../pSelector.h"
#include "timeValue.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>

using namespace YSE::PATCHER;

#define className gThreshBase

namespace {

  // A float time as the milliseconds it means. Negatives and NaN become 0 — no
  // wait at all, which the scheduler's one-block floor then turns into "next
  // block" — and anything past the int range saturates rather than being cast,
  // since casting a float outside that range is undefined behaviour. `.pipe`,
  // `.qlim`, `.delay` and `.mtr` decide the same question the same way.
  int MillisFromFloat(float value) {
    // Written as a failed `>` rather than `<=` so a NaN takes this branch too.
    if (!(value > 0.f)) return 0;
    if (value >= 2147483647.f) return 2147483647;
    return (int)value;
  }

  // Atoms in a piece of list text — what `Items()` counts, and the honest unit:
  // Max's thresh appends "the entire list" and a three-atom list makes the
  // stored list three longer.
  std::size_t CountTokens(const char* text, std::size_t length) {
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < length) {
      while (i < length && IsSelectorSeparator(text[i]))
        i++;
      if (i >= length) break;
      count++;
      while (i < length && !IsSelectorSeparator(text[i]))
        i++;
    }
    return count;
  }

  // True when the whole of `text` is one token that is wholly a number, which
  // is then written to `value` with the spelling it was given. The
  // leading-token test `.bondo`, `.trigger`, `.pipe` and `.qlim` already use,
  // applied to a finished group so a collection of one reaches the same inlets
  // the single uncollected value would have.
  bool SingleNumber(const char* text, std::size_t length, float& value, bool& isFloat) {
    for (std::size_t i = 0; i < length; i++)
      if (IsSelectorSeparator(text[i])) return false;
    if (!ReadNumericToken(text, length, value)) return false;
    isFloat = TokenLooksLikeFloat(text, length);
    return true;
  }

  // What `messageTurns::Owe` gets: a deadline that found the guard held.
  constexpr unsigned kOwedDeadline = 1;

} // namespace

gThreshBase::gThreshBase() : pObject(false) {
  ADD_IN_0;
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);
  REG_LIST_IN(ListIn);

  // ANY rather than LIST: a group of one number comes out as that number, an
  // int or a float by its spelling, and this patcher does no coercion at an
  // inlet — a grouping object that always retyped its output to a list would
  // stop a single collected value from reaching the `.i` a patch wired it to.
  ADD_OUT_ANY;

  ADD_PARAM(threshold);

  // The one allocation either object ever performs, and it happens here rather
  // than on an arrival: a collected value is appended into storage that is
  // already long enough, on whichever thread the value came in on — routinely
  // the audio callback.
  buffer.reserve(TEXT_CAPACITY);

  ADD_CATEGORY(pCategory::TIME);
}

void gThreshBase::Document(const char* summary, const char* inletDoc, const char* thresholdInletDoc,
                           const char* outletDoc, const char* thresholdDefault,
                           const char* thresholdParamDoc) {
  ADD_DESCRIPTION(summary);
  INLET_DOC(0, "in", inletDoc, "");
  INLET_DOC(1, "threshold", thresholdInletDoc, "0+ ms");
  OUTLET_DOC(0, "out", outletDoc, "any");
  // The default differs per object — Max gives thresh 10 ms and quickthresh 40 —
  // so it comes in from the subclass rather than being a literal here.
  PARAM_DOC("threshold", thresholdDefault, thresholdParamDoc, "0+ ms");
}

int gThreshBase::ClampedMillis(const aInt& value) {
  const Int ms = value.load();
  return ms > 0 ? (int)ms : 0;
}

int gThreshBase::Threshold() const {
  return ClampedMillis(threshold);
}

int gThreshBase::MillisSince(std::uint64_t block) const {
  const messageScheduler* scheduler = Scheduler();
  if (scheduler == nullptr) return 0;
  const std::uint64_t now = scheduler->Now();
  // The comparison is defensive: the block clock is monotonic, but a group
  // opened before the patcher started would otherwise read a gap backwards.
  return messageScheduler::MillisForBlocks(now > block ? now - block : 0);
}

bool gThreshBase::Arm(int delayMs) {
  messageScheduler* scheduler = Scheduler();
  if (scheduler == nullptr) return false;
  // The tag names the group, not the slot: a deadline that comes due for a
  // group already sent finds a generation that has moved on and does nothing.
  const int tag = (int)(generation.load(std::memory_order_acquire) & TAG_MASK);
  const messageScheduler::Handle armed = scheduler->ScheduleBang(this, tag, delayMs);
  if (armed == 0) return false;
  handle.store(armed, std::memory_order_relaxed);
  return true;
}

void gThreshBase::SetTime(int inlet, int millis) {
  if (inlet == 1) threshold = millis;
}

bool gThreshBase::Command(const std::string&, std::size_t, std::size_t, YSE::THREAD) {
  return false;
}

void gThreshBase::EmitBuffer(YSE::THREAD thread) {
  if (buffer.empty()) return;
  float number = 0.f;
  bool isFloat = false;
  if (SingleNumber(buffer.c_str(), buffer.size(), number, isFloat)) {
    if (isFloat) {
      outputs[0].SendFloat(number, thread);
    } else {
      // ReadNumericToken only promised a finite float, so the token may still
      // be wider than an int: truncate through the range-checked conversion
      // rather than casting.
      outputs[0].SendInt(ExprToInt(number), thread);
    }
    return;
  }
  // By reference, out of the buffer the constructor reserved: the send that
  // closes a group allocates nothing.
  outputs[0].SendList(buffer, thread);
}

void gThreshBase::EmitDirect(const char* text, std::size_t length, YSE::THREAD thread) {
  float number = 0.f;
  bool isFloat = false;
  if (SingleNumber(text, length, number, isFloat)) {
    if (isFloat) {
      outputs[0].SendFloat(number, thread);
    } else {
      outputs[0].SendInt(ExprToInt(number), thread);
    }
    return;
  }
  // The one place a std::string is built rather than reused: this path is only
  // reached by a standalone object, which has no patcher, so it is not an
  // audio-thread path by construction — nothing is rendering.
  outputs[0].SendList(std::string(text, length), thread);
}

void gThreshBase::Collect(const char* text, std::size_t length, YSE::THREAD thread) {
  // Trimmed in place: a substr here would allocate on whichever thread the
  // message arrived on. The buffer holds single-space-separated atoms, which is
  // what makes the one-token test at the end of a group a test of the whole
  // buffer.
  while (length > 0 && IsSelectorSeparator(*text)) {
    text++;
    length--;
  }
  while (length > 0 && IsSelectorSeparator(text[length - 1]))
    length--;
  if (length == 0) return;

  if (Scheduler() == nullptr) {
    // A standalone object has no patcher and so no clock: "close together" has
    // no referent, and every value is its own group. `.pipe`'s and `.qlim`'s
    // answer to the same dead end, and the one that keeps a standalone object
    // testable rather than a black hole that swallows everything it is sent.
    EmitDirect(text, length, thread);
    return;
  }

  // Sent back here from the outlet, while the group is being sent from the buffer.
  if (turns.Nested()) {
    CountDrop();
    return;
  }
  if (turns.Enter()) {
    Append(text, length);
    turns.Leave(*this, thread);
    return;
  }

  // Another thread is busy with the group. Never waited for: this is a path the
  // audio callback takes. What is longer than a group can be is refused there too.
  bool placed = false;
  if (length <= TEXT_CAPACITY) {
    Message message;
    message.length = (std::uint16_t)length;
    std::copy_n(text, length, message.text);
    placed = turns.Push(message);
  }
  if (!placed) CountDrop();
  turns.Settle(*this, thread);
}

void gThreshBase::Carry(const Message& message, YSE::THREAD thread) {
  if (message.length > 0)
    Append(message.text, message.length);
  else
    Flush(thread);
}

void gThreshBase::CatchUp(unsigned, YSE::THREAD thread) {
  Due(owedDeadline.load(std::memory_order_relaxed), thread);
}

void gThreshBase::Append(const char* text, std::size_t length) {
  const bool opening = !open.load(std::memory_order_relaxed);

  // Longer than the buffer holds. Refused rather than truncated (a group this
  // object silently shortened would be a different list) and rather than
  // allocated for — and the values already collected are kept, so an over-long
  // group loses its tail and not its head.
  if ((opening ? length : buffer.size() + 1 + length) > TEXT_CAPACITY) {
    CountDrop();
    return;
  }

  if (opening) {
    buffer.assign(text, length);
    items.store(CountTokens(text, length), std::memory_order_relaxed);
    ResetGroup();
  } else {
    buffer.push_back(' ');
    buffer.append(text, length);
    items.fetch_add(CountTokens(text, length), std::memory_order_relaxed);
  }
  // What a gap is measured from, and what the fudge zone is measured against.
  lastBlock.store(Scheduler()->Now(), std::memory_order_relaxed);

  // A group is armed once, when it opens. `.thresh`'s reset-on-every-item is
  // done by measuring the gap again at the deadline rather than by cancelling
  // and re-arming per value, which would cost a scheduler round trip per value
  // on the audio thread for the same answer.
  if (!opening) return;
  open.store(true, std::memory_order_release);
  if (Arm(Threshold())) return;

  // The patcher-wide pending set is full, so this group has no way to ever
  // close. Give it back and count the refusal rather than open a group nothing
  // will ever send — and rather than emit the value immediately, which would
  // let an object wired back into its own inlet recurse on the audio thread.
  buffer.clear();
  items.store(0, std::memory_order_relaxed);
  open.store(false, std::memory_order_release);
  CountDrop();
}

void gThreshBase::CollectInt(int value, YSE::THREAD thread) {
  char text[kExprValueTextMax];
  const int written = ExprFormatValue(ExprValue::Int(value), text, kExprValueTextMax);
  if (written <= 0) return;
  Collect(text, (std::size_t)written, thread);
}

void gThreshBase::CollectFloat(float value, YSE::THREAD thread) {
  char text[kExprValueTextMax];
  const int written = ExprFormatValue(ExprValue::Float(value), text, kExprValueTextMax);
  if (written <= 0) return;
  Collect(text, (std::size_t)written, thread);
}

void gThreshBase::Bang(YSE::THREAD thread) {
  // Sent back here from the outlet: the group is on its way out already.
  if (turns.Nested()) return;
  if (turns.Enter()) {
    Flush(thread);
    turns.Leave(*this, thread);
    return;
  }
  Message message;
  message.length = 0;
  if (!turns.Push(message)) CountDrop();
  turns.Settle(*this, thread);
}

void gThreshBase::Flush(YSE::THREAD thread) {
  if (!open.load(std::memory_order_relaxed)) return;

  // The group is over: no deadline armed for it can act any more. The bump is
  // what makes that true, and the cancel is best effort on top of it — a cancel
  // that loses its race leaves a message that comes due, finds a generation
  // that has moved on, and does nothing.
  generation.fetch_add(1, std::memory_order_acq_rel);
  const messageScheduler::Handle armed = handle.exchange(0, std::memory_order_relaxed);
  messageScheduler* scheduler = Scheduler();
  if (scheduler != nullptr && armed != 0) scheduler->Cancel(armed);

  EmitBuffer(thread);

  // Emptied only once the send has finished, so nothing can overwrite the text
  // the send is reading.
  buffer.clear();
  items.store(0, std::memory_order_relaxed);
  open.store(false, std::memory_order_release);
}

void gThreshBase::DeliverDeferred(const deferredMessage& msg, YSE::THREAD thread) {
  // A group's deadline has come due. The scheduler wraps this in a fresh
  // messageEventScope, so everything the emitted list goes on to cause is one
  // logical event (#628) — the causal chain the values came in on, resumed
  // rather than replaced, which is the whole reason neither object uses
  // TimerThread.
  if (turns.Enter()) {
    Due(msg.tag, thread);
    turns.Leave(*this, thread);
    return;
  }
  // A later deadline is of a later group, or a new one of the same, so only the
  // last one counts.
  owedDeadline.store(msg.tag, std::memory_order_relaxed);
  turns.Owe(kOwedDeadline);
  turns.Settle(*this, thread);
}

void gThreshBase::Due(int tag, YSE::THREAD thread) {
  // Not for a group that was sent already.
  if ((std::uint32_t)tag != (generation.load(std::memory_order_acquire) & TAG_MASK)) return;
  handle.store(0, std::memory_order_relaxed);
  if (open.load(std::memory_order_relaxed)) OnDeadline(thread);
}

INT_IN(IntIn) {
  if (inlet == 0) {
    CollectInt(value, thread);
    return;
  }
  SetTime(inlet, value);
}

FLOAT_IN(FloatIn) {
  if (inlet == 0) {
    CollectFloat(value, thread);
    return;
  }
  SetTime(inlet, MillisFromFloat(value));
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

  if (inlet == 0) {
    if (Command(value, begin, end, thread)) return;
    // Max: "The entire list is appended to the list stored in thresh." A list
    // is one value here and travels whole, so the whole of it joins the group
    // rather than only its leading token.
    Collect(value.c_str() + begin, value.size() - begin, thread);
    return;
  }

  // A time inlet. Max's tempo-relative syntax is read *first* and refused as a
  // whole, because its tick spelling starts with a number: `1440 ticks` taken
  // for its leading token would silently become 1440 ms, which is the mistake
  // `.clocker` made before #725. Neither object has a clock to measure a beat
  // against, so the honest answer is to leave the time where it was.
  double beats = 0.0;
  if (ReadBeatTime(value.c_str() + begin, value.size() - begin, beats)) return;

  float number = 0.f;
  if (!ReadNumericToken(value.c_str() + begin, end - begin, number)) return;
  SetTime(inlet, MillisFromFloat(number));
}

// ─── .thresh — close the group on a gap ──────────────────────────────────────

#undef className
#define className gThresh

gThresh::gThresh() : gThreshBase() {
  ADD_IN_1;
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);
  REG_LIST_IN(ListIn);

  threshold = DEFAULT_THRESHOLD;

  Document(
      "Collects values that arrive close together into one list, and sends the list once no new "
      "value has arrived for the threshold (10 ms by default).",
      "An int, float or list to add to the group. Each one restarts the wait.",
      "The quiet time in milliseconds that ends a group.",
      "The group: a list, or a single number when only one number was collected.", "10",
      "The quiet time in milliseconds that ends a group. A negative value counts as 0.");
}

void gThresh::OnDeadline(YSE::THREAD thread) {
  const int limit = Threshold();
  const int idle = MillisSince(LastBlock());
  if (idle < limit) {
    // Max: "each time an item arrives, the time is reset." Measured again from
    // the most recent value rather than cancelled and re-armed per value, which
    // would cost a scheduler round trip per value for the same answer.
    if (Arm(limit - idle)) return;
    // The patcher-wide pending set is full. This group already holds real
    // values, so it is sent now and the shortened wait counted: a group cut
    // short is a smaller loss than a group that never comes out at all.
    CountDrop();
  }
  Flush(thread);
}

// ─── .quickthresh — close the group on a window from the first value ─────────

#undef className
#define className gQuickthresh

gQuickthresh::gQuickthresh() : gThreshBase() {
  // inputs.back() is still the value inlet the base built: Max's bang, which
  // "will reset quickthresh and output the notes in its buffer".
  REG_BANG_IN(BangIn);

  ADD_IN_1;
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);
  REG_LIST_IN(ListIn);

  ADD_IN_2;
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);
  REG_LIST_IN(ListIn);

  ADD_IN_3;
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);
  REG_LIST_IN(ListIn);

  ADD_PARAM(fudge);
  ADD_PARAM(extension);

  threshold = DEFAULT_THRESHOLD;
  fudge = DEFAULT_FUDGE;
  extension = DEFAULT_EXTENSION;

  Document(
      "Collects values that arrive close together into one list, sent a fixed time (40 ms by "
      "default) after the first of them. Made for grouping the notes of a chord.",
      "An int, float or list to add to the group. A bang sends the group now; 'set <threshold> "
      "[<fudge> [<extension>]]' sets the times.",
      "The window length in milliseconds, counted from the first value of a group.",
      "The group: a list, or a single number when only one number was collected.", "40",
      "The window length in milliseconds. A negative value counts as 0.");

  INLET_DOC(2, "fudge",
            "The last part of the window, in milliseconds, in which a value extends the window. 0 "
            "turns the extension off.",
            "0+ ms");
  INLET_DOC(3, "extension",
            "How much longer the window runs, in milliseconds, when a value lands in the fudge "
            "time. It happens once per group.",
            "0+ ms");

  PARAM_DOC("fudge", "10",
            "The last part of the window, in milliseconds, in which a value extends the window. 0 "
            "turns the extension off.",
            "0+ ms");
  PARAM_DOC("extension", "20",
            "How much longer the window runs, in milliseconds, when a value lands in the fudge "
            "time.",
            "0+ ms");
}

int gQuickthresh::Fudge() const {
  return ClampedMillis(fudge);
}

int gQuickthresh::Extension() const {
  return ClampedMillis(extension);
}

void gQuickthresh::ResetGroup() {
  extended.store(false, std::memory_order_relaxed);
}

void gQuickthresh::SetTime(int inlet, int millis) {
  switch (inlet) {
  case 1:
    threshold = millis;
    break;
  case 2:
    fudge = millis;
    break;
  case 3:
    extension = millis;
    break;
  default:
    break;
  }
}

bool gQuickthresh::Command(const std::string& value, std::size_t begin, std::size_t end,
                           YSE::THREAD) {
  // Max's one message word: "the word set, followed by three millisecond
  // values, can be used to set the three threshold parameter values." A word
  // rather than data, as it is in Max, so it cannot be collected as text.
  const std::size_t length = end - begin;
  if (length != 3 || value.compare(begin, length, "set", 3) != 0) return false;

  int times[3] = {0, 0, 0};
  const int read = ReadIntList(value, end, times, 3);
  // Fewer than three values write only what was given: a `set 100` is a base
  // threshold and says nothing about the other two.
  if (read > 0) threshold = times[0];
  if (read > 1) fudge = times[1];
  if (read > 2) extension = times[2];
  return true;
}

BANG_IN(BangIn) {
  // Max: "bang will reset quickthresh and output the notes in its buffer."
  // Registered on the value inlet only, which is where Max documents it.
  if (inlet != 0) return;
  Bang(thread);
}

void gQuickthresh::OnDeadline(YSE::THREAD thread) {
  if (!extended.load(std::memory_order_relaxed)) {
    const int fudgeMs = Fudge();
    const int extensionMs = Extension();
    // "If any notes are played within this amount of time at the end of the
    // base thresh time, the threshold is extended." The deadline *is* the end
    // of the window, so the test is simply how long ago the last value arrived.
    if (fudgeMs > 0 && extensionMs > 0 && MillisSince(LastBlock()) < fudgeMs) {
      // Once per group, which is what bounds a group at threshold + extension.
      extended.store(true, std::memory_order_relaxed);
      if (Arm(extensionMs)) return;
      // The patcher-wide pending set is full. The group already holds real
      // values, so it goes out now and the lost extension is counted.
      CountDrop();
    }
  }
  Flush(thread);
}
