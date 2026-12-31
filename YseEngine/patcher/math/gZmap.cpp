#include "gZmap.h"
#include "../pObjectList.hpp"
#include "gRangeMap.h"
#include <algorithm>

using namespace YSE::PATCHER;

#define className gZmap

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

  ADD_OUT_FLOAT;

  ADD_PARAM(inLow.Param());
  ADD_PARAM(inHigh.Param());
  ADD_PARAM(outLow.Param());
  ADD_PARAM(outHigh.Param());

  ADD_DESCRIPTION("Maps a number from the input range onto the output range, in a straight line, "
                  "and sends it as a float. A number outside the input range gives the nearest "
                  "output limit, so the result never leaves the output range.");
  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, "value", "Number to map; sends the result.", "any float");
  INLET_DOC(1, "inLow", "Input value that maps to outLow, stored for the next result.",
            "any float");
  INLET_DOC(2, "inHigh", "Input value that maps to outHigh, stored for the next result.",
            "any float");
  INLET_DOC(3, "outLow", "Output for inLow, stored for the next result.", "any float");
  INLET_DOC(4, "outHigh", "Output for inHigh, stored for the next result.", "any float");
  OUTLET_DOC(0, "out", "The number mapped onto the output range, limited to it.", "any float");
  PARAM_DOC("inLow", "0", "Input value that maps to outLow.", "any float");
  PARAM_DOC("inHigh", "127", "Input value that maps to outHigh.", "any float");
  PARAM_DOC("outLow", "0", "Output for inLow.", "any float");
  PARAM_DOC("outHigh", "1", "Output for inHigh.", "any float");
}

void gZmap::Store(float value, int inlet, YSE::THREAD thread) {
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

void gZmap::Send(float input, YSE::THREAD thread) {
  // Pin the incoming value to the input range before mapping — that is what
  // makes this .zmap rather than .scale. Clipping the input rather than only
  // the output costs two compares and buys a sane answer for an infinity on
  // the hot inlet: it lands on the matching output limit instead of on the 0
  // MapRange substitutes for a non-finite result. The input range may be given
  // high-to-low, so clamp against the ordered pair.
  const float from = inLow.Get();
  const float to = inHigh.Get();
  const float lo = std::min(from, to);
  const float hi = std::max(from, to);
  const float pinned = std::min(std::max(input, lo), hi);

  // clip = true: a NaN, which survives the clamp above, still cannot escape —
  // MapRange substitutes 0 and the clamp pulls that into the output range.
  outputs[0].SendFloat(MapRange(pinned, from, to, outLow.Get(), outHigh.Get(), 1.f, true), thread);
}
