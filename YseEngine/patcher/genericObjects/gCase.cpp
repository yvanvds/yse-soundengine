#include "gCase.h"
#include "../pObjectList.hpp"

using namespace YSE::PATCHER;

#define className gCaseBase

namespace {

  // Hand-rolled rather than std::tolower / std::toupper, for the two reasons
  // the rest of this family gives for hand-rolling its character tests: those
  // read locale state another thread may be mutating, and they are undefined
  // for a negative char — which every byte of a UTF-8 sequence is on a platform
  // where char is signed. These two are pure, branch on a value range, and are
  // defined for all 256 byte values.
  //
  // Only A-Z / a-z move. Every byte of a multi-byte UTF-8 sequence is 0x80 or
  // above and so is left exactly as it was, which is what makes a byte-wise
  // fold safe on text that is not ASCII rather than merely blind to it.
  inline char ToLowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
  }

  inline char ToUpperAscii(char c) {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
  }

} // namespace

gCaseBase::gCaseBase(caseDirection fold) : pObject(false), direction(fold) {
  // The message to fold. Every kind: a list is what gets folded, and a bang, an
  // int and a float pass through, because the fold is the identity on a message
  // with no letters in it and an object that is transparent by definition must
  // not be the one in a chain that drops or retypes a message.
  ADD_IN_0;
  REG_BANG_IN(SetBang);
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);

  // ANY: a folded message leaves as a list, but a bang, an int and a float
  // leave as themselves, and a reader should not have to know which arrived to
  // wire to this object.
  ADD_OUT_ANY;

  // The one allocation a fold would otherwise need, taken here on the control
  // thread. The transform is length-preserving, so this covers the result of
  // any message the patcher's queues can deliver.
  sender.Reserve(TEXT_CAPACITY);

  ADD_CATEGORY(pCategory::STRING);
}

void gCaseBase::Document(const char* summary, const char* inDoc, const char* outDoc) {
  ADD_DESCRIPTION(summary);
  INLET_DOC(0, "in", inDoc, "any");
  OUTLET_DOC(0, "out", outDoc, "");
}

void gCaseBase::Fold(const char* text, std::size_t length, YSE::THREAD thread) {
  // The send path is synchronous, so a patch looping the outlet back into the
  // inlet re-enters this function inside the SendList below. It gets another text
  // then. Appends only, into capacity reserved at construction.
  const textSender::text sends(sender);
  std::string* const outText = sends.Get();
  if (outText == nullptr) return;

  // The direction is fixed for the object's lifetime, so the choice is made
  // once here rather than once per byte.
  if (direction == caseDirection::Lower) {
    for (std::size_t i = 0; i < length; i++)
      outText->push_back(ToLowerAscii(text[i]));
  } else {
    for (std::size_t i = 0; i < length; i++)
      outText->push_back(ToUpperAscii(text[i]));
  }

  // An empty message is forwarded rather than swallowed: it is what arrived,
  // not something this object produced out of nothing, and a wire that ate it
  // would not be a wire. See the class documentation.
  outputs[0].SendList(*outText, thread);
}

void gCaseBase::Carry(const textMessage& message, YSE::THREAD thread) {
  // Nothing to fold in a bang, and the digits of a number have no case, so the
  // fold is the identity. The type is preserved: a bang that came back as the
  // symbol `bang` would be a conversion nobody asked this object for, and an int
  // stays an int, so the numeric objects downstream keep working.
  if (message.what != textSender::LIST) {
    sender.PassOn(outputs[0], message, thread);
    return;
  }
  Fold(message.text, message.length, thread);
}

BANG_IN(SetBang) {
  sender.Bang(*this, inlet, thread);
}

INT_IN(SetInt) {
  sender.Int(*this, value, inlet, thread);
}

FLOAT_IN(SetFloat) {
  sender.Float(*this, value, inlet, thread);
}

LIST_IN(SetList) {
  sender.List(*this, value, inlet, thread);
}

#undef className

// ─── the two directions ───────────────────────────────────────────────────────

// The fold is ASCII only and leaves whitespace alone; gCase.h explains both
// choices. Every message path is one walk of the bytes into the buffer
// reserved at construction, so nothing allocates, locks or blocks, and
// Calculate() does nothing.
gToLower::gToLower() : gCaseBase(caseDirection::Lower) {
  Document("Converts the letters A-Z in a message to lower case and leaves everything else as it "
           "was: other characters, spacing and tokens. Put it in front of a .route or .sel to "
           "make the match ignore case.",
           "The message to convert. In a list, every A-Z becomes a-z and every other character is "
           "unchanged. A bang, an int or a float passes through as it is.",
           "The converted message, as a list with the same tokens and spacing. A bang, an int or "
           "a float leaves in its own type.");
}

gToUpper::gToUpper() : gCaseBase(caseDirection::Upper) {
  Document("Converts the letters a-z in a message to upper case and leaves everything else as it "
           "was: other characters, spacing and tokens. The mirror of .tolower.",
           "The message to convert. In a list, every a-z becomes A-Z and every other character is "
           "unchanged. A bang, an int or a float passes through as it is.",
           "The converted message, as a list with the same tokens and spacing. A bang, an int or "
           "a float leaves in its own type.");
}
