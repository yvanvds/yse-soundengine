#include "gVexpr.h"
#include "../pObjectList.hpp"
#include "../../implementations/logImplementation.h"
#include <algorithm>
#include <cstring>

using namespace YSE::PATCHER;

#define className gVexpr

namespace {

  // Inlet labels follow the placeholders rather than the ports: an expression
  // author counts $1..$9, not 0..8.
  const char* const kInletLabels[] = {"$1", "$2", "$3", "$4", "$5", "$6", "$7", "$8", "$9"};

  // What a textMessage is, in `what`.
  constexpr int kBang = 0;
  constexpr int kNumber = 1;
  constexpr int kList = 2;

} // namespace

CONSTRUCT() {
  // Room for all nine inlets up front, so ParseParams' emplace_back can never
  // reallocate — the peers hold pointers into this vector. See gExpr's
  // constructor for the full argument.
  inputs.reserve(kExprMaxVars);

  // The left inlet always exists — an expression that names no placeholder at
  // all can still be banged. Inlets 1..8 are created in ParseParams, once the
  // expression says how many of them the patch needs.
  ADD_IN_0;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);
  REG_BANG_IN(SetBang);
  REG_LIST_IN(SetList);

  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  // ANY rather than LIST: a one-element result leaves as an int or a float,
  // exactly as in Max, and only a longer one leaves as a list.
  ADD_OUT_ANY;

  ADD_PARAM(expression);

  ProcessTexts<TEXT_CAPACITY>(); // allocated here and not by the first list

  ResizeStorage();

  ADD_DESCRIPTION("Evaluates an expression for every item of a list, as .expr does for single "
                  "numbers, and sends the results as a list. A single number on an inlet is used "
                  "for every item.");
  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, kInletLabels[0],
            "List for $i1 and $f1; sends the results. A single number counts as a one-item list. "
            "Bang: calculate again.",
            "any list of floats");
  OUTLET_DOC(0, "out", "One result per item, as a list; a single result as an int or a float.",
             "any list of floats");
  PARAM_DOC_REST("expression", "",
                 "The expression to evaluate for every item, for example \"$f1 * $f2\". Its "
                 "placeholders decide how many inlets there are.",
                 "any expression");
}

void gVexpr::ResizeStorage() {
  // Control thread only: this is the object's one allocation, and it happens
  // at construction or in ParseParams, never while a list is being mapped.
  lists.assign((std::size_t)inputs.size() * (std::size_t)kVexprMaxList, 0.f);
  for (int i = 0; i < kExprMaxVars; i++) {
    counts[i].Set(1); // "never received" evaluates as a single 0, as in Max
    singles[i].Set(0.f);
  }
}

PARM_CLEAR() {
  // Back to the bare object the constructor built: one inlet, no program. The
  // stored lists go too — a list received for an inlet that the new expression
  // re-uses for something else would otherwise leak across.
  while (inputs.size() > 1) {
    inputs.pop_back();
  }
  expression.clear();
  program.Clear();
  ResizeStorage();
}

PARM_PARSE() {
  // Parameters::Set split the argument string on spaces; glue it back together
  // before compiling. Whitespace is not significant inside an expression, and
  // GetParams() still returns the string the caller passed, so a DumpJSON
  // round trip is exact.
  std::string source;
  for (std::size_t i = 0; i < expression.size(); i++) {
    if (i != 0) source += ' ';
    source += expression[i];
  }

  // The one compile. Control thread, at construction or on SetParams; a live
  // SetParams cannot reach here in place because the clear/parse callbacks
  // make ParamsNeedRebuild() true (issue #234).
  if (!program.Compile(source)) {
    INTERNAL::LogImpl().emit(E_ERROR, "patcher: .vexpr cannot compile \"" + source +
                                          "\": " + program.Error());
    return; // one inlet, empty program, sends 0
  }

  const int wanted = program.InletCount();
  while ((int)inputs.size() < wanted) {
    const std::size_t index = inputs.size();
    inputs.emplace_back(this, false, (int)index);
    REG_FLOAT_IN(SetFloat);
    REG_INT_IN(SetInt);
    REG_LIST_IN(SetList);
    inputs.back().SetDoc(kInletLabels[index],
                         program.UsesInlet((int)index)
                             ? "List for the $i and $f placeholders with this number, stored for "
                               "the next result. A single number is used for every item."
                             : "Unused by the current expression; it exists so the inlets to its "
                               "right keep their numbering.",
                         "any list of floats");
  }

  // Sized for the inlets the expression grew, not for all nine: a one-inlet
  // expression has no use for eight idle kilobytes.
  ResizeStorage();
}

void gVexpr::Store(float value, int inlet) {
  if (inlet < 0 || inlet >= (int)inputs.size()) return;
  singles[inlet].Set(value);
  counts[inlet].Set(1);
}

FLOAT_IN(SetFloat) {
  textMessage message;
  message.inlet = inlet;
  message.what = kNumber;
  message.real = value;
  Send(message, thread);
}

INT_IN(SetInt) {
  SetFloat((float)value, inlet, thread);
}

BANG_IN(SetBang) {
  textMessage message;
  message.inlet = inlet;
  message.what = kBang;
  Send(message, thread);
}

LIST_IN(SetList) {
  textMessage message;
  message.text = value.c_str();
  message.length = value.size();
  message.inlet = inlet;
  message.what = kList;
  message.whole = &value;
  Send(message, thread);
}

void gVexpr::Send(const textMessage& message, YSE::THREAD thread) {
  // Nested too: a result that comes back to a cold inlet is stored, as in an
  // expression that adds to its own last result.
  if (!turns.SendNested(*this, message, thread)) dropped.fetch_add(1, std::memory_order_relaxed);
}

void gVexpr::Carry(const textMessage& message, YSE::THREAD thread) {
  if (message.what == kNumber)
    Store(message.real, message.inlet);
  else if (message.what == kList)
    StoreList(message);
  if (message.inlet == 0) Evaluate(thread);
}

void gVexpr::StoreList(const textMessage& message) {
  const int inlet = message.inlet;
  if (inlet < 0 || inlet >= (int)inputs.size()) return;

  // The copy of a message that waited is not terminated, and the parser below
  // stops at a terminator.
  char copy[waitingText::CAPACITY + 1];
  const char* text = message.text;
  if (message.whole == nullptr) {
    const std::size_t length = std::min(message.length, waitingText::CAPACITY);
    std::memcpy(copy, message.text, length);
    copy[length] = '\0';
    text = copy;
  }

  // Parsed with strtof over the characters rather than by splitting into
  // strings: a list can arrive on the audio thread, where an allocation is not
  // allowed. Items past kVexprMaxList are dropped, matching the way Max's
  // maxsize truncates.
  const int count = ExprParseFloatList(text, Slot(inlet), kVexprMaxList);

  // A list with nothing numeric in it leaves the stored list alone rather than
  // emptying the inlet — there is no such thing as a zero-element inlet here,
  // and silently substituting 0 would be worse than ignoring the message.
  if (count <= 0) return;
  singles[inlet].Set(Slot(inlet)[0]);
  counts[inlet].Set(count);
}

void gVexpr::Evaluate(YSE::THREAD thread) {
  const int inlets = (int)inputs.size();

  // How many times to evaluate: the shortest list among the inlets the
  // expression reads. An inlet holding a single item is a scalar and does not
  // take part — it is broadcast instead.
  int elements = 0;
  int stored[kExprMaxVars] = {};
  for (int i = 0; i < inlets; i++) {
    stored[i] = counts[i].Get();
    if (!program.UsesInlet(i)) continue;
    const int c = stored[i];
    if (c <= 1) continue;
    if (elements == 0 || c < elements) elements = c;
  }
  if (elements < 1) elements = 1; // all scalars, or an expression with no placeholder

  // The entire RT budget from here: one walk of the pre-compiled program per
  // element over a stack in this frame, the digits appended to a text that was
  // reserved before, then one Send. No parsing, no allocation, no lock, no I/O.
  const auto evaluate = [&](int e) {
    float vars[kExprMaxVars] = {};
    for (int i = 0; i < inlets; i++) {
      const int c = stored[i];
      // Clamped rather than assumed: a *referenced* inlet always has e < c by
      // the loop bound above, but an unreferenced one may hold a shorter list.
      vars[i] = (c > 1) ? Slot(i)[e < c ? e : c - 1] : singles[i].Get();
    }
    return program.Evaluate(vars);
  };

  if (elements == 1) {
    // "If the input in one of the inlets was a single number rather than a
    // list ... a single result is sent out as a float rather than a list."
    const ExprValue only = evaluate(0);
    if (only.isInt) {
      outputs[0].SendInt(only.AsInt(), thread);
    } else {
      outputs[0].SendFloat(only.AsFloat(), thread);
    }
    return;
  }

  // The text is of this send alone: a result that comes back to an inlet makes
  // another one while this one is handed out.
  const sendTexts::lease lease(ProcessTexts<TEXT_CAPACITY>());
  std::string* const result = lease.Get();
  if (result == nullptr) {
    dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  result->clear();

  for (int e = 0; e < elements; e++) {
    if (e != 0) result->push_back(' ');
    char text[kExprValueTextMax];
    const int length = ExprFormatValue(evaluate(e), text, kExprValueTextMax);
    result->append(text, (std::size_t)length);
  }
  outputs[0].SendList(*result, thread);
}
