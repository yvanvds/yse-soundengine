#include "gPolar.h"
#include "../pObjectList.hpp"
#include <cmath>

using namespace YSE::PATCHER;

#define className gPolarBase

gPolarBase::gPolarBase(operation op) : pObject(false), apply(op) {
  ADD_IN_0;
  REG_FLOAT_IN(SetLeftFloat);
  REG_INT_IN(SetLeftInt);

  ADD_IN_1;
  REG_FLOAT_IN(SetRightFloat);
  REG_INT_IN(SetRightInt);

  ADD_OUT_FLOAT;
  ADD_OUT_FLOAT;

  ADD_PARAM(rightIn.Param());

  ADD_CATEGORY(pCategory::MATH);
}

void gPolarBase::Document(const char* summary, const char* leftLabel, const char* leftDoc,
                          const char* leftRange, const char* rightLabel, const char* rightDoc,
                          const char* rightRange, const char* out0Label, const char* out0Doc,
                          const char* out0Range, const char* out1Label, const char* out1Doc,
                          const char* out1Range, const char* paramDoc) {
  ADD_DESCRIPTION(summary);
  INLET_DOC(0, leftLabel, leftDoc, leftRange);
  INLET_DOC(1, rightLabel, rightDoc, rightRange);
  OUTLET_DOC(0, out0Label, out0Doc, out0Range);
  OUTLET_DOC(1, out1Label, out1Doc, out1Range);
  PARAM_DOC(rightLabel, "0", paramDoc, rightRange);
}

FLOAT_IN(SetLeftFloat) {
  // The number is not kept: another thread can send here at the same moment (#1716).
  float out0 = 0.f;
  float out1 = 0.f;
  apply(value, rightIn.Get(), out0, out1);

  // std::hypot / std::atan2 / std::cos / std::sin are all finite for finite
  // operands, so the only way to a NaN or an infinity here is a non-finite
  // value arriving from elsewhere in the patch. Substitute 0 rather than let it
  // escape and poison every object downstream — the same convention ./ , .sqrt
  // and .atan2 use. Two branches on a register: no allocation, no lock, no I/O.
  if (!std::isfinite(out0)) out0 = 0.f;
  if (!std::isfinite(out1)) out1 = 0.f;

  // Right outlet first: Max fires outlets right to left, so a downstream object
  // fed from both outlets already holds the second value when the first one
  // triggers it.
  outputs[1].SendFloat(out1, thread);
  outputs[0].SendFloat(out0, thread);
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

#undef className

// ─── the two conversions ──────────────────────────────────────────────────────
// Each captureless lambda decays to a plain gPolarBase::operation.

gCarToPol::gCarToPol()
  : gPolarBase([](float x, float y, float& amplitude, float& angle) {
      // hypot rather than sqrt(x*x + y*y): it does not overflow for operands
      // whose squares would.
      amplitude = std::hypot(x, y);
      angle = std::atan2(y, x);
    }) {
  Document("Converts the point (x, y) to polar form: its distance from the origin on the left "
           "outlet and its angle in radians on the right one.",
           "x", "x coordinate; sends the result.", "any float", "y",
           "y coordinate, stored for the next result.", "any float", "amplitude",
           "Distance of (x, y) from the origin. Sent after the angle.", "0 or higher", "angle",
           "Angle of (x, y) in radians, measured from the positive x axis.", "-pi to pi",
           "Starting y coordinate.");
}

gPolToCar::gPolToCar()
  : gPolarBase([](float amplitude, float angle, float& x, float& y) {
      x = amplitude * std::cos(angle);
      y = amplitude * std::sin(angle);
    }) {
  Document("Converts a polar point, a distance from the origin and an angle in radians, to its x "
           "and y coordinates. The inverse of .cartopol.",
           "amplitude", "Distance from the origin; sends the result.", "any float", "angle",
           "Angle in radians from the positive x axis, stored for the next result.", "any float",
           "x", "x coordinate of the point. Sent after y.", "any float", "y",
           "y coordinate of the point.", "any float", "Starting angle in radians.");
}
