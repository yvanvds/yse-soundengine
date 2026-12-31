#include "gSlide.h"
#include "../pObjectList.hpp"
#include "gExprEval.h"
#include <algorithm>
#include <cmath>
#include <string>

using namespace YSE::PATCHER;

#define className gSlide

namespace {

  // How close to the target counts as having arrived, relative to the target
  // and never coarser than this in absolute terms. See "Convergence" in the
  // header: the recursion only approaches its target, and in floating point it
  // stops moving a hair short of it, so the arrival has to be defined rather
  // than waited for. 1e-6 is about eight ulps of the float the outlet carries,
  // so the snap is invisible to anything downstream.
  constexpr double SNAP_TOLERANCE = 1e-6;

} // namespace

CONSTRUCT() {
  ADD_IN_0;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);
  REG_BANG_IN(Bang);
  REG_LIST_IN(SetList);

  ADD_IN_1;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_IN_2;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_OUT_FLOAT;

  ADD_PARAM(slideUp.Param());
  ADD_PARAM(slideDown.Param());

  ADD_DESCRIPTION("Smooths a stream of numbers. Each number moves the output part of the way "
                  "towards it: 1/slideUp of the distance when rising, 1/slideDown when falling. A "
                  "slide of 1 passes numbers straight through.");
  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, "value",
            "Number: take one step towards it and send the output. Bang: take another step "
            "towards the last number. 'set <n>': set the target without sending. 'reset': set "
            "the output to 0 without sending.",
            "any float");
  INLET_DOC(1, "slideUp", "Slide used while the output rises. Below 1 counts as 1.", "1+");
  INLET_DOC(2, "slideDown", "Slide used while the output falls. Below 1 counts as 1.", "1+");
  OUTLET_DOC(0, "out", "The smoothed value.", "between the previous output and the input");
  PARAM_DOC("slideUp", "1", "Starting slide while rising. Below 1 counts as 1.", "1+");
  PARAM_DOC("slideDown", "1", "Starting slide while falling. Below 1 counts as 1.", "1+");
}

double gSlide::Effective(float slide) {
  // Max documents 1 and 10 and nothing else. Below 1 the error is multiplied
  // by more than one per step, so the value overshoots the target and then
  // oscillates around it — the opposite of smoothing — and 0 divides by zero.
  // A NaN fails this comparison and therefore also reads as 1, which is the
  // answer we want for it anyway.
  return (slide > 1.f) ? static_cast<double>(slide) : 1.0;
}

void gSlide::Slide(float value, YSE::THREAD thread) {
  // A non-finite input has to be caught before it reaches the running value:
  // an infinity would pin the state at infinity and the *next* finite input
  // would then compute inf + (x - inf) = NaN, poisoning the object for good.
  // Substituting 0 is the convention ./ , .sqrt, .zmap and .clip already use.
  const double target = std::isfinite(value) ? static_cast<double>(value) : 0.0;
  const double up = Effective(slideUp.Get());
  const double down = Effective(slideDown.Get());

  // Arrival, defined rather than waited for. Scaling the tolerance by the
  // target keeps it meaningful for a 20000 Hz value as well as a 0-1 one; the
  // floor of 1 keeps a target of 0 (or any small one) terminating instead of
  // demanding an exactness float cannot deliver.
  const double tolerance = SNAP_TOLERANCE * std::max(1.0, std::fabs(target));

  double from = current;
  double next = 0.0;
  do {
    // Which of the two amounts applies is decided per step by the direction of
    // travel, which is the whole point of having two of them. Each is at least
    // 1, so `next` always lies between `from` and `target` — the output never
    // overshoots.
    next = from + ((target - from) / (target > from ? up : down));
    if (std::fabs(target - next) <= tolerance) next = target;
    // Again from where another thread went in between (#1716).
  } while (!current.compare_exchange_weak(from, next));

  outputs[0].SendFloat(static_cast<float>(next), thread);
}

void gSlide::Store(float value, int inlet, YSE::THREAD thread) {
  switch (inlet) {
  case 0:
    input.Set(value);
    Slide(value, thread);
    break;
  case 1:
    slideUp.Set(value);
    break;
  case 2:
    slideDown.Set(value);
    break;
  default:
    break;
  }
}

FLOAT_IN(SetFloat) {
  Store(value, inlet, thread);
}

INT_IN(SetInt) {
  // Max converts an int to a float here; the object is a float object.
  Store(static_cast<float>(value), inlet, thread);
}

BANG_IN(Bang) {
  if (inlet != 0) return;
  // "Performs the same function as float using the last input value." The
  // running value has moved since that input arrived, so a bang walks the
  // output one more step towards it.
  Slide(input.Get(), thread);
}

LIST_IN(SetList) {
  if (inlet != 0) return;

  if (value == "reset") {
    // Max: "Resets the current output sample to 0." The staged input is left
    // alone, so the next bang slides from 0 back towards it.
    current = 0.0;
    return;
  }

  if (value.compare(0, 4, "set ") == 0) {
    // Max: "set the current input value to the given number without causing
    // output (bang can be used to cause successive output)". So `set n` plus a
    // bang is exactly the float `n` that was not sent — it stages the input,
    // where `reset` loads the running value.
    float argument = 0.f;
    if (ExprParseFloatList(value.c_str() + 4, &argument, 1) == 1) input.Set(argument);
    return;
  }

  // Anything else is not a message this object knows. Ignored rather than
  // guessed at.
}

GUI_VALUE() {
  return std::to_string(current.load());
}
