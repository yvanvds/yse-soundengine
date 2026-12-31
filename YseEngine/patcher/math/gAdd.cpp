#include "gAdd.h"
#include "../pObjectList.hpp"

using namespace YSE::PATCHER;

#define className gAdd

CONSTRUCT() {
  ADD_IN_0;
  REG_FLOAT_IN(SetLeftFloat);
  REG_INT_IN(SetLeftInt);

  ADD_IN_1;
  REG_FLOAT_IN(SetRightFloat);
  REG_INT_IN(SetRightInt);

  ADD_OUT_FLOAT;

  ADD_PARAM(rightIn.Param());

  ADD_DESCRIPTION("Adds two numbers. A number on the left inlet is added to the stored right "
                  "operand, and the sum is sent as a float.");
  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, "left", "Left operand; sends the result.", "any float");
  INLET_DOC(1, "right", "Right operand, stored for the next result.", "any float");
  OUTLET_DOC(0, "out", "left + right.", "any float");
  PARAM_DOC("right", "0", "Starting right operand.", "any float");
}

FLOAT_IN(SetLeftFloat) {
  // The number is not kept: another thread can send here at the same moment (#1716).
  outputs[0].SendFloat(value + rightIn.Get(), thread);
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
