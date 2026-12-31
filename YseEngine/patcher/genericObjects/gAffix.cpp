#include "gAffix.h"
#include "../../implementations/logImplementation.h"
#include "../coldText.h"
#include "../math/gExprEval.h"
#include "../pObjectList.hpp"

using namespace YSE::PATCHER;

#define className gAffixBase

namespace {
  // Room for the longest stored message, the separator, and the longest list
  // the patcher's own queues carry (patcherImplementation::kValueListCap, which
  // is the same 256 MESSAGE_CAPACITY is). Anything reaching the object through
  // the patcher therefore joins without the buffer growing at all.
  constexpr std::size_t kOutTextCapacity = (2 * gAffixBase::MESSAGE_CAPACITY) + 1;

  inline bool IsSeparator(char c) {
    return c == ' ' || c == '\t';
  }

  // Both ends: the stored message is joined with a single separator, so leading or
  // trailing whitespace inside it would show up as a second one and give the result
  // an empty token no .route matches.
  std::string_view Trimmed(std::string_view text) {
    while (!text.empty() && IsSeparator(text.front()))
      text.remove_prefix(1);
    while (!text.empty() && IsSeparator(text.back()))
      text.remove_suffix(1);
    return text;
  }
} // namespace

gAffixBase::gAffixBase(affixSide affix) : pObject(false), side(affix) {
  ADD_IN_0;
  REG_BANG_IN(SetBang);
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);

  // The stored message. A list is taken whole (a stored message may be several
  // words); an int and a float are spelled the way a creation argument spells
  // them. Bang is declined rather than swallowed — see the class documentation.
  ADD_IN_1;
  REG_INT_IN(SetInt);
  REG_FLOAT_IN(SetFloat);
  REG_LIST_IN(SetList);

  // ANY rather than LIST: with nothing stored the object is the identity and
  // hands on whatever type arrived.
  ADD_OUT_ANY;

  ADD_PARAM(message);
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  // The two allocations the message path would otherwise need, taken here on
  // the control thread for the longest message the object will accept.
  stored.reserve(MESSAGE_CAPACITY);
  sender.Reserve(kOutTextCapacity);

  ADD_CATEGORY(pCategory::LIST);
}

void gAffixBase::Document(const char* summary, const char* dataDoc, const char* outDoc,
                          const char* paramDoc) {
  ADD_DESCRIPTION(summary);
  INLET_DOC(0, "in", dataDoc, "");
  INLET_DOC(1, "message",
            "Replaces the stored message, without emitting anything. A list is taken whole, an int "
            "or a float as the number it spells. An empty list clears the stored message and makes "
            "the object a pass-through; one longer than 256 characters is refused and the previous "
            "message kept.",
            "any message, at most 256 characters");
  OUTLET_DOC(0, "out", outDoc, "");
  PARAM_DOC_REST("message", "", paramDoc, "any message, at most 256 characters");
}

// A re-parse must not leave half of the previous configuration standing:
// Parameters::Set() calls this before parsing and returns early on an empty
// argument string, so this is the only thing that makes `SetParams("")` a real
// reset — back to the pass-through — rather than a no-op that leaves the object
// joining on its old message.
PARM_CLEAR() {
  message.clear();
  stored.clear();
}

PARM_PARSE() {
  // Control thread only (Parameters::Set), so unlike the inlet path this can
  // afford both a temporary and a reason. The tokens are rejoined with single
  // spaces, which is how the patcher spells a list everywhere else.
  std::string joined;
  for (std::size_t i = 0; i < message.size(); i++) {
    if (i > 0) joined += ' ';
    joined += message[i];
  }

  // Refused rather than truncated, and the object left as a pass-through rather
  // than joining on half a message a downstream .route would not recognise.
  if (joined.size() > MESSAGE_CAPACITY) {
    INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() +
                                          " message is longer than 256 characters; ignored");
    joined.clear();
  }

  stored.assign(joined);
}

void gAffixBase::StoreText(std::string_view text) {
  const std::string_view trimmed = Trimmed(text);
  // Refused rather than truncated, and silently, since this may be the audio
  // thread. Nothing but whitespace is a real request, not a malformed one: it
  // clears the stored message and returns the object to being a pass-through.
  if (trimmed.size() > MESSAGE_CAPACITY) return;

  stored.assign(trimmed);
}

void gAffixBase::Emit(std::string_view text, std::string_view affix, YSE::THREAD thread) {
  // The send path is synchronous, so a patch looping the outlet back into an
  // inlet re-enters here inside the SendList below. It gets another text then.
  // Into memory reserved at construction, so nothing here allocates for a list
  // up to the 256 characters the patcher's own queues carry.
  const textSender::text sends(sender);
  std::string* const outText = sends.Get();
  if (outText == nullptr) return;

  if (text.empty()) {
    // A bang: there is nothing to join, so the stored message goes out on its
    // own from either side.
    outText->assign(affix);
  } else if (side == affixSide::Front) {
    outText->assign(affix);
    outText->push_back(' ');
    outText->append(text);
  } else {
    outText->assign(text);
    outText->push_back(' ');
    outText->append(affix);
  }

  outputs[0].SendList(*outText, thread);
}

void gAffixBase::Carry(const textMessage& message, YSE::THREAD thread) {
  char digits[kExprValueTextMax];
  const std::string_view text = textSender::Spell(message, digits);

  if (message.inlet == 1) {
    StoreText(text);
    return;
  }
  // A number that this event stored goes before what another thread did in between.
  coldTexts own(&stored, 1);
  const std::string_view affix = own.Get(0, stored);
  // With nothing stored there is nothing to join, and the object is a wire: what
  // arrived is handed on unchanged, in the type it arrived as.
  if (affix.empty()) {
    sender.PassOn(outputs[0], message, thread);
    return;
  }
  // Max: bang outputs the stored message on its own. A number is spelled first,
  // and a float keeps its decimal point, so it stays visibly a float in the
  // middle of the list it has just become.
  Emit(text, affix, thread);
}

BANG_IN(SetBang) {
  sender.Bang(*this, inlet, thread);
}

// A stored number is kept for its event before it can have to wait, so that it is
// with the thread that sends the rest.

INT_IN(SetInt) {
  if (inlet == 1) coldRow::Set(&stored, 0, value);
  sender.Int(*this, value, inlet, thread);
}

FLOAT_IN(SetFloat) {
  if (inlet == 1) coldRow::Set(&stored, 0, value);
  sender.Float(*this, value, inlet, thread);
}

LIST_IN(SetList) {
  // Not one that StoreText refuses.
  const std::string_view text = Trimmed(value);
  if (inlet == 1 && text.size() <= MESSAGE_CAPACITY) coldTexts::Set(&stored, 0, text);
  sender.List(*this, value, inlet, thread);
}

#undef className

// ─── the two insertion points ─────────────────────────────────────────────────

gPrepend::gPrepend() : gAffixBase(affixSide::Front) {
  Document("Puts a stored message in front of every message that arrives and sends the result as "
           "one list. Use it to put a selector word such as 'note' or 'set' in front of a "
           "computed value.",
           "Bang emits the stored message on its own; an int, float or list is emitted with the "
           "stored message in front of it. With nothing stored the value is passed through as the "
           "type it arrived as.",
           "The stored message followed by what arrived, as a list — or what arrived unchanged "
           "when nothing is stored.",
           "Message to put in front of every input — the whole argument string, so \"note 60\" is "
           "two words. Empty makes the object a pass-through.");
}

gAppend::gAppend() : gAffixBase(affixSide::Back) {
  Document("Puts a stored message after every message that arrives and sends the result as one "
           "list. Use it to add fixed trailing arguments, such as a channel number, to a computed "
           "value.",
           "Bang emits the stored message on its own; an int, float or list is emitted with the "
           "stored message after it. With nothing stored the value is passed through as the type "
           "it arrived as.",
           "What arrived followed by the stored message, as a list — or what arrived unchanged "
           "when nothing is stored.",
           "Message to put after every input — the whole argument string, so \"note 60\" is two "
           "words. Empty makes the object a pass-through.");
}
