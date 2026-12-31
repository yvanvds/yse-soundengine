#include "gBitwise.h"
#include "../pObjectList.hpp"

using namespace YSE::PATCHER;

namespace {

  // A shift count is only well defined in C++ for 0..31 on a 32-bit int, and a
  // patch can feed any integer into the right inlet. Rather than leave that as
  // undefined behaviour the counts are clamped to the mathematically obvious
  // answer: a negative count shifts by nothing, a count of 32 or more shifts
  // every bit out. Both helpers are branch-only — RT-safe.
  const int kIntBits = 32;

  int ShiftLeftOp(int left, int right) {
    if (right <= 0) {
      return left;
    }
    if (right >= kIntBits) {
      return 0;
    }
    // Shift through unsigned: shifting a bit into (or past) the sign bit of a
    // signed int is UB, while the unsigned round trip is the two's-complement
    // result every Max patch expects.
    return (int)((unsigned int)left << right);
  }

  int ShiftRightOp(int left, int right) {
    if (right <= 0) {
      return left;
    }
    // Arithmetic shift: the sign bit is replicated, so shifting a negative
    // value far enough saturates at -1 rather than 0.
    if (right >= kIntBits) {
      return left < 0 ? -1 : 0;
    }
    return left >> right;
  }

} // namespace

#define className gBitwiseBase

gBitwiseBase::gBitwiseBase(operation op) : pObject(false), apply(op) {
  ADD_IN_0;
  REG_FLOAT_IN(SetLeftFloat);
  REG_INT_IN(SetLeftInt);

  ADD_IN_1;
  REG_FLOAT_IN(SetRightFloat);
  REG_INT_IN(SetRightInt);

  ADD_OUT_INT;

  ADD_PARAM(rightIn.Param());

  ADD_CATEGORY(pCategory::MATH);
  INLET_DOC(0, "left", "Left operand; sends the result. Floats are truncated toward zero.",
            "any int");
  INLET_DOC(1, "right",
            "Right operand, stored for the next result. Floats are truncated toward zero.",
            "any int");
  PARAM_DOC("right", "0", "Starting right operand.", "any int");
}

void gBitwiseBase::Document(const char* summary, const char* outletDoc) {
  ADD_DESCRIPTION(summary);
  OUTLET_DOC(0, "out", outletDoc, "any int");
}

FLOAT_IN(SetLeftFloat) {
  SetLeftInt((int)value, inlet, thread);
}

FLOAT_IN(SetRightFloat) {
  rightIn.Set((int)value);
}

INT_IN(SetLeftInt) {
  // The number is not kept: another thread can send here at the same moment (#1716).
  outputs[0].SendInt(apply(value, rightIn.Get()), thread);
}

INT_IN(SetRightInt) {
  rightIn.Set(value);
}

#undef className

// ─── the four operators ───────────────────────────────────────────────────────
// Each captureless lambda decays to a plain int(*)(int, int).

gBitAnd::gBitAnd() : gBitwiseBase([](int left, int right) { return left & right; }) {
  Document("Bitwise AND of two integers, sent as an int. Floats are truncated toward zero first.",
           "The bitwise AND of both operands.");
}

gBitOr::gBitOr() : gBitwiseBase([](int left, int right) { return left | right; }) {
  Document("Bitwise OR of two integers, sent as an int. Floats are truncated toward zero first.",
           "The bitwise OR of both operands.");
}

gShiftLeft::gShiftLeft() : gBitwiseBase(&ShiftLeftOp) {
  Document("Shifts the bits of the left operand left by the right operand. A count below 0 "
           "shifts nothing, and a count of 32 or more gives 0.",
           "The left operand shifted left by the right operand.");
}

gShiftRight::gShiftRight() : gBitwiseBase(&ShiftRightOp) {
  Document("Shifts the bits of the left operand right by the right operand, keeping the sign. A "
           "count below 0 shifts nothing; past 31, a negative number gives -1 and any other 0.",
           "The left operand shifted right by the right operand.");
}
