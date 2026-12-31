#include "gScale.h"
#include "../pObjectList.hpp"
#include "gRangeMap.h"

using namespace YSE::PATCHER;

#define className gScale

CONSTRUCT() {
  ADD_IN_0;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_IN_1;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_IN_2;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_IN_3;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_IN_4;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_IN_5;
  REG_FLOAT_IN(SetFloat);
  REG_INT_IN(SetInt);

  ADD_OUT_FLOAT;

  ADD_PARAM(inLow.Param());
  ADD_PARAM(inHigh.Param());
  ADD_PARAM(outLow.Param());
  ADD_PARAM(outHigh.Param());
  ADD_PARAM(exponent.Param());
  ADD_PARAM(clip);

  ADD_DESCRIPTION("Maps a number from the input range onto the output range and sends it as a "
                  "float. An exponent other than 1 bends the mapping into a curve; numbers outside "
                  "the input range map past the output range unless clip is 1.");
  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, "value", "Number to map; sends the result.", "any float");
  INLET_DOC(1, "inLow", "Input value that maps to outLow, stored for the next result.",
            "any float");
  INLET_DOC(2, "inHigh", "Input value that maps to outHigh, stored for the next result.",
            "any float");
  INLET_DOC(3, "outLow", "Output for inLow, stored for the next result.", "any float");
  INLET_DOC(4, "outHigh", "Output for inHigh, stored for the next result.", "any float");
  INLET_DOC(5, "exponent", "Curve exponent, stored for the next result. 1 is a straight line.",
            "any float");
  OUTLET_DOC(0, "out", "The number mapped onto the output range.", "any float");
  PARAM_DOC("inLow", "0", "Input value that maps to outLow.", "any float");
  PARAM_DOC("inHigh", "127", "Input value that maps to outHigh.", "any float");
  PARAM_DOC("outLow", "0", "Output for inLow.", "any float");
  PARAM_DOC("outHigh", "1", "Output for inHigh.", "any float");
  PARAM_DOC("exponent", "1", "Curve exponent; 1 is a straight line.", "any float");
  PARAM_DOC("clip", "0",
            "1 limits the result to the output range; 0 lets numbers outside the input range "
            "map past it.",
            "0 or 1");
}

void gScale::Store(float value, int inlet, YSE::THREAD thread) {
  switch (inlet) {
  case 0:
    // The number is not kept: another thread can send here at the same moment (#1716).
    Send(value, thread);
    break;
  case 1:
    inLow.Set(value);
    break;
  case 2:
    inHigh.Set(value);
    break;
  case 3:
    outLow.Set(value);
    break;
  case 4:
    outHigh.Set(value);
    break;
  case 5:
    exponent.Set(value);
    break;
  default:
    break;
  }
}

FLOAT_IN(SetFloat) {
  Store(value, inlet, thread);
}

INT_IN(SetInt) {
  Store((float)value, inlet, thread);
}

void gScale::Send(float input, YSE::THREAD thread) {
  // The whole mapping — the degenerate-range guard, the mirrored exponent, the
  // non-finite substitution and the ordered clamp — lives in MapRange, which
  // .zmap (#444) shares. A divide, at most one libm call and one Send: no
  // allocation, no lock, no I/O.
  outputs[0].SendFloat(MapRange(input, inLow.Get(), inHigh.Get(), outLow.Get(), outHigh.Get(),
                                exponent.Get(), clip != 0),
                       thread);
}
