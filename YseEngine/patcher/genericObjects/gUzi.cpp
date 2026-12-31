#include "gUzi.h"
#include "../../implementations/logImplementation.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>

using namespace YSE::PATCHER;

#define className gUzi

namespace {

  // Truncate a float to an int the way C would, but answer what C leaves
  // undefined. `ExprToInt` is deliberately not used here: it folds *everything*
  // outside the int range to 0, which is right for an expression result and
  // wrong for a count — `.uzi 1e30` is a huge number of bangs and belongs at the
  // ceiling, not at the floor, and reporting it as "0 requested" would make the
  // clamp report a lie.
  int SaturateToInt(float value) {
    if (std::isnan(value)) return 0;
    if (value >= 2147483648.f) return std::numeric_limits<int>::max();
    if (value <= -2147483648.f) return std::numeric_limits<int>::min();
    return static_cast<int>(value);
  }

  // An int as text, through the patcher's one int formatter rather than
  // std::to_string. Control-thread only (the clamp log and GetGuiValue).
  std::string IntText(int value) {
    char digits[YSE::PATCHER::FORMAT_INT_WIDTH];
    const std::size_t written = YSE::PATCHER::WriteInt(value, digits);
    return std::string(digits, written);
  }

} // namespace

CONSTRUCT() {
  // The start inlet. Max: bang begins the run, int sets the count and then
  // begins it, and the five words (pause / break / resume / continue / offset)
  // are scoped here.
  ADD_IN_0;
  REG_BANG_IN(SetBang);
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);

  // The count inlet. Cold, and int-only in Max — "In right inlet: Sets the
  // number of bang messages to send, without causing output." No bang and no
  // list handler is registered, so the object reports honestly through
  // GetAcceptedTypes() that neither means anything here, rather than accepting
  // them and doing nothing.
  ADD_IN_1;
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);

  // Max's three, left to right. The middle one is the carry, as on `.counter`;
  // the right one is the index, and it is sent *before* each bang.
  ADD_OUT_BANG;
  ADD_OUT_BANG;
  ADD_OUT_INT;

  // Both creation arguments are read in the parse callback rather than written
  // straight into scalar fields, because both are clamped and the count's clamp
  // is reported. The clear callback is what makes `SetParams("")` return the
  // object to Max's no-argument shape (one bang, base 1) rather than leaving the
  // previous count in place.
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  ADD_PARAM(countArg);
  ADD_PARAM(baseArg);

  count = DEFAULT_COUNT;
  requestedCount = DEFAULT_COUNT;
  base = DEFAULT_BASE;

  ADD_DESCRIPTION(
      "Sends a burst of bangs at once, each preceded by its index, then a carry bang when the run "
      "is done. The patcher's loop: '.uzi 16' runs sixteen iterations inside one message.");
  ADD_CATEGORY(pCategory::CONTROL);
  INLET_DOC(0, "start",
            "A bang runs the loop; an int or float sets the count, then runs it. Also 'pause', "
            "'resume' and 'offset <n>'.",
            "any");
  INLET_DOC(1, "count",
            "Sets the count for the next run without starting it. Clamped to 0-4096; a float is "
            "truncated.",
            "0-4096");
  OUTLET_DOC(0, "bang", "One bang per iteration, right after its index.", "bang");
  OUTLET_DOC(1, "carry", "A bang once a run has finished. Not sent when a run is paused.", "bang");
  OUTLET_DOC(2, "index", "The iteration's number, sent just before its bang.",
             "base to base+count-1");
  PARAM_DOC("count", "1",
            "Bangs per run, clamped to 0-4096 (a larger value is logged). A float is truncated.",
            "0-4096");
  PARAM_DOC("base", "1", "The first index. '.uzi 8 0' counts 0 to 7.", "-1000000000 to 1000000000");
}

PARM_CLEAR() {
  // Runs on the control thread before the parameter string is re-read, and is
  // the whole of `SetParams("")`: Parameters::Set returns without calling the
  // parse callback for an empty argument, so this has to leave Max's
  // no-argument object behind rather than one still holding the previous count.
  // `refusedStarts` is deliberately not reset — it is a lifetime diagnostic, not
  // part of the object's configured state.
  countArg.clear();
  baseArg.clear();
  count = DEFAULT_COUNT;
  requestedCount = DEFAULT_COUNT;
  base = DEFAULT_BASE;
  offset = 0;
  runLength = 0;
  progress = 0;
  paused = false;
}

PARM_PARSE() {
  count = DEFAULT_COUNT;
  requestedCount = DEFAULT_COUNT;
  base = DEFAULT_BASE;
  offset = 0;
  runLength = 0;
  progress = 0;
  paused = false;

  float number = 0.f;
  // Strict on purpose, as the rest of the family is: `ExprParseFloatList` would
  // read `16abc` as 16 and fold `1e999` to 0, and neither answers "is this
  // creation argument a number at all".
  if (ReadNumericToken(countArg, number)) {
    ApplyCount(SaturateToInt(number));
    if (CountWasClamped()) {
      // The control thread, before the object is wired or published, so this is
      // the one place a clamp can be *said* rather than merely made observable.
      // A message arriving later cannot log — it may be on the audio thread —
      // which is why RequestedCount() exists alongside Count().
      INTERNAL::LogImpl().emit(E_WARNING, "patcher: .uzi count " + IntText(requestedCount) +
                                              " is outside " + IntText(MIN_COUNT) + "-" +
                                              IntText(MAX_COUNT) + "; clamped to " +
                                              IntText(count));
    }
  }

  if (ReadNumericToken(baseArg, number)) {
    int wanted = SaturateToInt(number);
    if (wanted > BASE_LIMIT) wanted = BASE_LIMIT;
    if (wanted < -BASE_LIMIT) wanted = -BASE_LIMIT;
    base = wanted;
  }
}

void gUzi::ApplyCount(int value) {
  // Both halves matter. `requestedCount` is what the patch asked for and is the
  // report; `count` is what will actually fire. Never logs: this runs on
  // whichever thread sent the message, which may be the audio thread, and
  // building a message there would allocate.
  requestedCount = value;
  if (value > MAX_COUNT) value = MAX_COUNT;
  if (value < MIN_COUNT) value = MIN_COUNT;
  count = value;
}

void gUzi::Start(YSE::THREAD thread) {
  // **The recursion guard.** A start that arrives while a run is in progress
  // came from inside that run — the send path is synchronous with no queue in
  // between, so an outlet wired back to this inlet re-enters here inside the
  // SendBang. Starting a nested run there is unbounded recursion with a
  // branching factor of `count`, which the send-depth ceiling in outlet.cpp
  // would only cut off after count^64 iterations. Refusing is not a stopgap: a
  // restart would reset the counter under the running loop and never terminate,
  // and a second interleaved loop over one shared counter is neither loop.
  if (running) {
    refusedStarts++;
    return;
  }

  // **The bound is pinned here, and this is the line the termination argument
  // rests on.** `count` is read exactly once per run. The count inlet is not a
  // start, so it never meets the guard above, and a patch that raises the count
  // from inside the loop would otherwise extend the loop it is inside, forever.
  runLength = count;

  // Max's `offset`: the first `offset` iterations are skipped, so the run emits
  // `count - offset` bangs. Clamped rather than treated as an error, so a
  // computed offset past the end is an empty run.
  progress = offset;
  if (progress > runLength) progress = runLength;

  Emit(thread);
}

void gUzi::Resume(YSE::THREAD thread) {
  if (running) {
    // A `resume` from inside a run is the same hazard as a `bang` from inside
    // one, and takes the same answer.
    refusedStarts++;
    return;
  }
  // Max: "If uzi has been stopped by a pause message in the midst of sending
  // its output, resume causes it to send out the rest of its output." Only
  // then: without this a `resume` on a finished object would emit no bangs and
  // a second carry for a run nobody started.
  if (!paused) return;
  Emit(thread);
}

void gUzi::Emit(YSE::THREAD thread) {
  // **The loop.** Bounded by `runLength`, which no handler can move while this
  // runs, so the iteration count is at most MAX_COUNT however the patch is
  // wired. No allocation, no lock, no I/O: integer arithmetic and two sends per
  // iteration, neither of which converts or formats anything.
  running = true;
  paused = false;

  while (progress < runLength && !paused) {
    // `base` is clamped to +/- BASE_LIMIT and `progress` to MAX_COUNT, so this
    // addition cannot leave the int range and needs no overflow check.
    const int index = base + progress;

    // Advanced *before* the sends, so a `pause` raised from inside them resumes
    // at the next iteration rather than repeating this one — Max: "numbering
    // begins wherever it left off".
    progress++;

    // The order is the object: index first, then the bang it numbers. The
    // `paused` test is at the top of the loop and not between these two, so an
    // iteration is atomic and an index is never left without its bang.
    outputs[2].SendInt(index, thread);
    outputs[0].SendBang(thread);
  }

  // Cleared before the carry, so anything the carry reaches sees a settled
  // object — and so a `pause` arriving from the carry's subgraph is the no-op
  // it should be rather than a pause of a run that has already ended.
  running = false;

  // Max: "After the last bang is sent out its left outlet, uzi sends one bang
  // out its middle outlet." A run stopped by `pause` has no last bang yet, so
  // no carry; a run of zero bangs has sent all of them, so it does carry.
  if (paused) return;
  outputs[1].SendBang(thread);
}

BANG_IN(SetBang) {
  // Max lists no bang method for the right inlet, and none is registered there.
  if (inlet != 0) return;
  float own = 0.f;
  if (turns.Own(1, own)) {
    const int wanted = SaturateToInt(own);
    if (std::clamp(wanted, MIN_COUNT, MAX_COUNT) != count) ApplyCount(wanted);
  }
  Start(thread);
}

INT_IN(SetInt) {
  // Max: left inlet "Sets the number of bang messages to send, then begins
  // sending them out"; right inlet "without causing output". Taken as an int
  // rather than routed through the float handler, so a large base or count
  // keeps every bit it arrived with.
  ApplyCount(value);
  if (inlet != 0) return;
  turns.SetOwn(1, static_cast<float>(value));
  Start(thread);
}

FLOAT_IN(SetFloat) {
  // Max's uzi takes an int; the patcher has one numeric type, so a float is
  // truncated towards zero here the way Max converts one, rather than ignored.
  ApplyCount(SaturateToInt(value));
  if (inlet != 0) return;
  turns.SetOwn(1, value);
  Start(thread);
}

LIST_IN(SetList) {
  // Max scopes every word to the left inlet and gives the right one an int
  // method only, so a list arriving there means nothing.
  if (inlet != 0) return;

  // Bare, as `.onebang`'s `stop` and `.change`'s `mode` are: `pause 1` is a
  // list, not the message. No allocation — a length check and a memcmp against
  // a literal.
  if (value == "pause" || value == "break") {
    // Max: "Causes uzi to stop in the midst of sending its output. (Since uzi
    // sends its output as fast as possible, this message must be triggered in
    // some way by the output of uzi itself.)" So the only meaningful arrival is
    // re-entrant, and outside a run this is a no-op rather than a pause stored
    // for later — a stored one would make the next `resume` fire a carry for a
    // run nobody started.
    if (running) paused = true;
    return;
  }

  if (value == "resume" || value == "continue") {
    Resume(thread);
    return;
  }

  std::size_t at = 0;
  if (MatchWord(value, "offset", 6, at)) {
    // Max: "the number is subtracted from the previously assigned number of
    // bangs to equal the new total number of bangs" — so this is a start index,
    // and the run emits `count - offset` bangs. Read through the shared
    // allocation-free reader; a malformed argument leaves the previous offset
    // alone rather than resetting it to 0.
    int wanted = 0;
    if (ReadIntArgAt(value, at, wanted)) {
      if (wanted < 0) wanted = 0;
      if (wanted > MAX_COUNT) wanted = MAX_COUNT;
      offset = wanted;
    }
    return;
  }

  // Max lists no `anything` method for this object, so an unrecognised symbol
  // is ignored rather than converted to a bang. That is the opposite of
  // `.bangbang` and `.onebang`, deliberately: there a stray message costs one
  // bang, here it would cost up to MAX_COUNT of them.
}

GUI_VALUE() {
  // The one number that says what the box will do. Reporting the *effective*
  // count rather than the requested one makes a clamp visible from outside the
  // object without a C++ accessor.
  return IntText(count);
}
