#include "gRound.h"
#include "../pObjectList.hpp"
#include <cmath>

using namespace YSE::PATCHER;

#define className gRound

CONSTRUCT() {
  ADD_IN_0;
  REG_FLOAT_IN(SetLeftFloat);
  REG_INT_IN(SetLeftInt);

  ADD_IN_1;
  REG_FLOAT_IN(SetRightFloat);
  REG_INT_IN(SetRightInt);

  ADD_OUT_FLOAT;

  ADD_PARAM(rightIn.Param());

  ADD_DESCRIPTION("Rounds a number to the nearest multiple of the step and sends it as a float: "
                  "a step of 1, the default, rounds to whole numbers and 0.5 to halves. Halfway "
                  "values round away from zero; a step of 0 passes the number unchanged.");
  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, "in", "Number to round; sends the result.", "any float");
  INLET_DOC(1, "step", "Step to round to, stored for the next result. 0 turns rounding off.",
            "any float");
  OUTLET_DOC(0, "out", "The input rounded to the nearest multiple of the step.", "any float");
  PARAM_DOC("step", "1", "Starting step. 0 passes numbers through unchanged.", "any float");
}

FLOAT_IN(SetLeftFloat) {
  // The number is not kept: another thread can send here at the same moment (#1716).

  // A step of 0 would divide by zero; Max treats it as "no rounding", which is
  // more useful here than the 0 the other math objects emit — it lets a patch
  // switch rounding off without rewiring. Branch only: no allocation, no lock,
  // no I/O.
  const float step = rightIn.Get();
  float result = value;
  if (step != 0.f) {
    result = std::round(value / step) * step;
    // A tiny step can push the intermediate quotient past the float range; fall
    // back to the unrounded value rather than emitting an infinity or a NaN.
    if (!std::isfinite(result)) {
      result = value;
    }
  }
  outputs[0].SendFloat(result, thread);
}

FLOAT_IN(SetRightFloat) {
  rightIn.Set(value);
}

INT_IN(SetLeftInt) {
  SetLeftFloat((float)value, inlet, thread);
}

INT_IN(SetRightInt) {
  rightIn.Set((float)value);
}
