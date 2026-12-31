#include "gExtremum.h"
#include "../pObjectList.hpp"
#include "gExprEval.h"
#include <string>

using namespace YSE::PATCHER;

#define className gExtremumBase

gExtremumBase::gExtremumBase(ExtremumOrder order)
  : pObject(false), beats(order), initial(0.f), lastOutput(0.f) {
  // Inlet 0 is hot: it compares and emits. Inlet 1 only stores.
  ADD_IN_0;
  REG_FLOAT_IN(SetLeftFloat);
  REG_INT_IN(SetLeftInt);
  REG_BANG_IN(SetLeftBang);
  REG_LIST_IN(SetLeftList);

  ADD_IN_1;
  REG_FLOAT_IN(SetRightFloat);
  REG_INT_IN(SetRightInt);

  ADD_OUT_FLOAT;

  ADD_PARAM(initial);
  // The comparand and the bang's stand-in have to be loaded from the argument
  // *after* it is parsed, or a saved `.maximum 5` would compare against 0 and
  // answer 0 to its first bang. That is what the parse callback is for.
  REG_PARM_PARSE;

  ADD_CATEGORY(pCategory::MATH);
}

void gExtremumBase::Document(const char* summary, const char* inletDoc, const char* comparandDoc,
                             const char* outletDoc, const char* paramDoc) {
  ADD_DESCRIPTION(summary);
  INLET_DOC(0, "in", inletDoc, "any float");
  INLET_DOC(1, "compare", comparandDoc, "any float");
  OUTLET_DOC(0, "out", outletDoc, "any float");
  PARAM_DOC("initial", "0", paramDoc, "any float");
}

PARM_PARSE() {
  // Runs on the control thread once the creation parameters have been read.
  // Both members move: the argument is the first comparand *and* the value a
  // bang reports before anything has been emitted.
  const float first = ExtremumSanitize(initial);
  comparand.Set(first);
  lastOutput = first;
}

void gExtremumBase::Emit(float value, YSE::THREAD thread) {
  lastOutput = value;
  outputs[0].SendFloat(value, thread);
}

FLOAT_IN(SetLeftFloat) {
  if (inlet != 0) return;
  // Max: "If the number is greater than the value currently stored in maximum,
  // it is sent out the outlet. Otherwise, the stored value is sent out." The
  // comparand deliberately does not move — that is `peak`'s job (#463), not
  // this object's.
  Emit(ExtremumBest(ExtremumSanitize(value), comparand.Get(), beats), thread);
}

INT_IN(SetLeftInt) {
  // One numeric type throughout — see "One numeric type" in the header for why
  // Max's int variant is not reproduced.
  SetLeftFloat(static_cast<float>(value), inlet, thread);
}

BANG_IN(SetLeftBang) {
  if (inlet != 0) return;
  // Max: "Sends the most recent output out the outlet again." Before there has
  // been one, `lastOutput` holds the creation argument.
  Emit(lastOutput, thread);
}

LIST_IN(SetLeftList) {
  if (inlet != 0) return;

  // Bounded by MAX_LIST_ITEMS into a stack array: the shared reader neither
  // allocates nor touches locale state, so this is safe on whichever thread the
  // message arrived on. Non-finite items already read as 0 there, which is the
  // same substitution ExtremumSanitize makes on the scalar path.
  float items[MAX_LIST_ITEMS];
  const int read = ExprParseFloatList(value.c_str(), items, MAX_LIST_ITEMS);

  // A message with no numbers in it at all is not a list, it is a word this
  // object does not know. Ignored rather than treated as an empty list, which
  // would have to emit something.
  if (read == 0) return;

  // Max routes a one-element list to the int / float method, where it is
  // compared against the comparand and leaves it untouched.
  if (read == 1) {
    SetLeftFloat(items[0], 0, thread);
    return;
  }

  // Max: "The numbers in the list are all compared to each other, and the
  // greatest value is sent out the outlet. The value stored in maximum is
  // replaced by the next greatest value in the list." The comparand takes no
  // part in the comparison, and it is settled before the Send so nothing
  // reached from the outlet can observe the object half-updated.
  float best = 0.f;
  float runnerUp = 0.f;
  ExtremumScan(items, read, beats, best, runnerUp);
  comparand.Set(runnerUp);
  Emit(best, thread);
}

FLOAT_IN(SetRightFloat) {
  if (inlet != 1) return;
  // Max: "The number is stored for comparison with subsequent numbers received
  // in the left inlet." Silent, and it does not touch what a bang replays —
  // a bang is a replay, and nothing has been sent.
  comparand.Set(ExtremumSanitize(value));
}

INT_IN(SetRightInt) {
  SetRightFloat(static_cast<float>(value), inlet, thread);
}

GUI_VALUE() {
  // What the outlet last carried, which is what a bang would send.
  return std::to_string(lastOutput.load());
}

#undef className

// ─── the two directions ───────────────────────────────────────────────────────
// The only thing that differs is the ordering and the words describing it.

gMaximum::gMaximum() : gExtremumBase(ExtremumGreater) {
  Document("Sends the larger of a number and a stored value. The right inlet sets the stored "
           "value; a list sends its largest item.",
           "Number: send the larger of it and the stored value. Bang: send the last result again. "
           "List: send its largest item, and store the second largest.",
           "Value to compare with, stored without sending.",
           "The larger of the input and the stored value.",
           "Starting value to compare with, and what a bang sends before the first result.");
}

gMinimum::gMinimum() : gExtremumBase(ExtremumLess) {
  Document("Sends the smaller of a number and a stored value. The right inlet sets the stored "
           "value; a list sends its smallest item.",
           "Number: send the smaller of it and the stored value. Bang: send the last result again. "
           "List: send its smallest item, and store the second smallest.",
           "Value to compare with, stored without sending.",
           "The smaller of the input and the stored value.",
           "Starting value to compare with, and what a bang sends before the first result.");
}
