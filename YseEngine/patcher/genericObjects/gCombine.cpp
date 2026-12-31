#include "gCombine.h"
#include "../../implementations/logImplementation.h"
#include "../coldText.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"

using namespace YSE::PATCHER;

#define className gCombine

namespace {

  // The separators Parameters::Set and the list outlets use. Hand-rolled rather
  // than std::isspace, which reads locale state another thread may be mutating
  // and is undefined for a negative char.
  inline bool IsSeparator(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
  }

  // Max's leading attribute, spelled here as a creation argument the way
  // .sprintf spells Max's `symout`. Not a reserved word on inlet 0 — see the
  // class documentation on why that distinction matters for this object in
  // particular.
  constexpr const char* kTriggersFlag = "triggers";

  // Max's "-1 makes all inlets hot".
  constexpr int kAllInletsHot = -1;

  constexpr char kInletDocHot[] =
      "Hot. Stores the message as this inlet's item and sends the joined symbol. A number is "
      "stored as its text. A list fills this item and the ones to its right, one token each. An "
      "empty message clears this item.";

  constexpr char kInletDocCold[] =
      "Cold. Stores the message as this inlet's item and sends nothing. A number is stored as its "
      "text. A list fills this item and the ones to its right, one token each. An empty message "
      "clears this item.";

  constexpr char kBangSentence[] =
      " A bang sends the joined symbol, whichever inlets the triggers argument makes hot.";

  constexpr char kOutletDoc[] =
      "The items joined with nothing between them, as one symbol. Nothing is sent while every "
      "item is empty.";

} // namespace

CONSTRUCT() {
  // Every port is built by ShapePorts(), because how many inlets there are is a
  // property of the arguments. The clear callback is what makes SetParams("")
  // return the object to its no-argument shape rather than leaving the previous
  // argument list's inlets standing.
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  ADD_PARAM(creationArgs);

  // The unconfigured object: one inlet, one item, nothing in it — and so
  // nothing sent. Also the shape ClearParams() restores.
  ShapePorts();

  // gCombine.h explains the design: items as inlets, `triggers` as a leading
  // argument rather than a reserved word, no padding option. A join is one
  // walk of the items into a buffer ShapePorts() reserved for every item at
  // full length, so no message path allocates, locks or blocks, and
  // Calculate() does nothing.
  ADD_DESCRIPTION("Joins the items held in its inlets into one symbol, with nothing between them. "
                  "Each creation argument is an item and the starting value of its own inlet. By "
                  "default inlet 0 sends and the other inlets only store.");
  ADD_CATEGORY(pCategory::STRING);

  PARAM_DOC_REST(
      "items", "",
      "An optional 'triggers <n>' followed by the items, one inlet each. 'triggers -1' "
      "makes every inlet hot and 'triggers <n>' makes inlet n the only hot one; without it "
      "inlet 0 is hot. An item longer than 64 characters is logged and left empty.",
      "optional 'triggers <n>' then up to 32 items of at most 64 characters");
}

void gCombine::ShapePorts() {
  // Rebuilt rather than patched: the inlet *count* comes from the arguments, so
  // the items, the trigger mask and the ports all have to agree. Safe because
  // every caller runs before the object is wired or published — the constructor,
  // and the two parameter callbacks, which
  // patcherImplementation::CreateObjectUnlocked runs before AssignGraphIds. A
  // *live* SetParams never reaches here on a published object: registering the
  // callbacks makes ParamsNeedRebuild() true, so #234 replaces the object.

  // Max's @triggers, as a leading argument. Consumed only when it is followed by
  // a whole integer: `triggers` on its own, or followed by something that is not
  // a number, is a patch author's typo rather than a request, and reading it as
  // an item silently would move every item after it.
  int requested = 0;
  std::size_t first = 0;
  if (!creationArgs.empty() && creationArgs[0] == kTriggersFlag) {
    std::size_t cursor = 0;
    int parsed = 0;
    if (creationArgs.size() >= 2 && ReadIntArgAt(creationArgs[1], cursor, parsed) &&
        cursor == creationArgs[1].size()) {
      requested = parsed;
      first = 2;
    } else {
      INTERNAL::LogImpl().emit(E_ERROR,
                               std::string("patcher: ") + Type() +
                                   " expects an inlet number (or -1 for all) after \"triggers\"; "
                                   "read as an item instead");
    }
  }

  std::size_t itemCount = creationArgs.size() - first;
  if (itemCount > MAX_ITEMS) {
    INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() +
                                          " takes at most 32 items; the rest are ignored");
    itemCount = MAX_ITEMS;
  }

  // Always at least one inlet: an object with no arguments still has somewhere
  // for a patch to send, and it is the identity on the one item it then holds.
  const std::size_t inletCount = itemCount == 0 ? 1 : itemCount;

  items.clear();
  items.resize(inletCount);
  for (std::size_t i = 0; i < inletCount; i++) {
    // The one allocation a store would otherwise need, taken here on the control
    // thread. Reserved after resize(), which is what may reallocate the vector.
    items[i].reserve(ITEM_CAPACITY);
  }

  for (std::size_t i = 0; i < itemCount; i++) {
    const std::string& arg = creationArgs[first + i];
    // Refused rather than truncated, and loudly: this is the control thread, so
    // unlike the inlet path it can afford a reason. The item is left empty,
    // which renders as nothing, rather than as half a word no .route matches.
    if (arg.size() > ITEM_CAPACITY) {
      INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() + " item \"" + arg +
                                            "\" is longer than 64 characters; left empty");
      continue;
    }
    items[i].assign(arg);
  }

  // Max: "setting to -1 makes all inlets hot". An index outside the inlets the
  // arguments actually built would leave the object unable to send at all, which
  // is never what was meant.
  if (requested == kAllInletsHot) {
    triggerMask = inletCount >= 32 ? 0xFFFFFFFFu : ((1u << inletCount) - 1u);
  } else if (requested >= 0 && (std::size_t)requested < inletCount) {
    triggerMask = 1u << requested;
  } else {
    if (first == 2) {
      INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() +
                                            " has no such inlet to trigger on; inlet 0 kept");
    }
    triggerMask = 1u;
  }

  inputs.clear();
  outputs.clear();

  for (std::size_t pin = 0; pin < inletCount; pin++) {
    if (pin == 0) {
      // Inlet 0 is the object's active one, as it is everywhere else in the
      // patcher, and the only one a bang means anything on: a cold inlet has
      // nothing to do with one, so it does not register a handler and
      // GetAcceptedTypes() keeps reporting the real contract.
      ADD_IN_0;
      REG_BANG_IN(SetBang);
    } else {
      inputs.emplace_back(this, false, (int)pin);
    }
    REG_INT_IN(SetInt);
    REG_FLOAT_IN(SetFloat);
    REG_LIST_IN(SetList);

    const bool hot = ((triggerMask >> pin) & 1u) != 0u;
    std::string doc = hot ? kInletDocHot : kInletDocCold;
    if (pin == 0) doc += kBangSentence;
    inputs.back().SetDoc(InletLabel((int)pin), doc, "any");
  }

  // ANY rather than LIST: the object always sends text, but a reader should not
  // have to know that to wire to it.
  ADD_OUT_ANY;
  outputs.back().SetDoc("out", kOutletDoc, "any");

  // The allocation the join would otherwise need, taken here for every item at
  // full length.
  sender.Reserve((inletCount * ITEM_CAPACITY) + 1);
}

PARM_CLEAR() {
  // Runs on the control thread before the parameter string is re-read, and is
  // the whole of `SetParams("")`: Parameters::Set returns without calling the
  // parse callback for an empty argument, so this has to leave the no-argument
  // object behind rather than one still wearing the previous arguments' inlets.
  creationArgs.clear();
  ShapePorts();
}

PARM_PARSE() {
  ShapePorts();
}

const std::string& gCombine::Item(int index) const {
  static const std::string empty;
  if (index < 0 || index >= (int)items.size()) return empty;
  return items[(std::size_t)index];
}

template <typename Store>
void gCombine::Distribute(std::string_view text, std::size_t first, const Store& store) const {
  // Max: "each item in the list is treated as if it had been received in a
  // separate inlet, up to the number of inlets". Tokens past the last item have
  // nowhere to go and are dropped. Walked in place, so without an allocation on
  // whichever thread the message arrived on.
  const std::size_t size = text.size();
  std::size_t i = 0;
  std::size_t index = first;
  bool any = false;

  const auto give = [&](std::string_view item) {
    // Refused rather than truncated, and silently, since this may be the audio
    // thread. Half an item is a different item.
    if (index < items.size() && item.size() <= ITEM_CAPACITY) store(index, item);
  };

  while (i < size && index < items.size()) {
    while (i < size && IsSeparator(text[i]))
      i++;
    if (i >= size) break;

    const std::size_t begin = i;
    while (i < size && !IsSeparator(text[i]))
      i++;

    give(text.substr(begin, i - begin));
    index++;
    any = true;
  }

  // Nothing but whitespace is a real request, not a malformed one — the
  // .prepend reading of an empty message. It clears the receiving item, which
  // is the only way a patch can take a component back out of the symbol it is
  // building.
  if (!any) give({});
}

void gCombine::Emit(YSE::THREAD thread) {
  // The send path is synchronous, so a patch looping the outlet back into an
  // inlet re-enters this function inside the SendList below. It gets another text
  // then. Appends only, into capacity reserved by ShapePorts().
  const textSender::text sends(sender);
  std::string* const outText = sends.Get();
  if (outText == nullptr) return;

  // The numbers of this event go before what another thread stored in between.
  coldTexts own(items.data(), items.size());
  for (std::size_t i = 0; i < items.size(); i++)
    outText->append(own.Get(i, items[i]));

  // A .combine holding nothing is inert rather than a source of empty messages —
  // the .prepend / .sprintf rule that makes an unconfigured object safe to drop
  // into a working patch.
  if (outText->empty()) return;

  outputs[0].SendList(*outText, thread);
}

void gCombine::Carry(const textMessage& message, YSE::THREAD thread) {
  if (message.what == textSender::BANG) {
    // Max: "bang — sends stored items as combined symbol." Registered on inlet 0
    // alone, and it sends whatever the triggers setting is: a patch always has
    // an explicit way to ask.
    Emit(thread);
    return;
  }

  // The store settles before the send, so a patch that loops the outlet back
  // into an inlet finds the message it is being handed.
  // A float keeps its decimal point, so it stays visibly a float inside the
  // symbol it has just become part of.
  char digits[kExprValueTextMax];
  Distribute(textSender::Spell(message, digits), (std::size_t)message.inlet,
             [this](std::size_t index, std::string_view item) { items[index].assign(item); });
  if (IsHot(message.inlet)) Emit(thread);
}

BANG_IN(SetBang) {
  sender.Bang(*this, inlet, thread);
}

// What comes in is kept for its event before it can have to wait, so that it is
// with the thread that sends the rest. The items take more than one byte each, so
// their addresses do for a coldRow.

INT_IN(SetInt) {
  coldRow::Set(items.data(), (std::size_t)inlet, value);
  sender.Int(*this, value, inlet, thread);
}

FLOAT_IN(SetFloat) {
  coldRow::Set(items.data(), (std::size_t)inlet, value);
  sender.Float(*this, value, inlet, thread);
}

LIST_IN(SetList) {
  Distribute(value, (std::size_t)inlet, [this](std::size_t index, std::string_view item) {
    coldTexts::Set(items.data(), index, item);
  });
  sender.List(*this, value, inlet, thread);
}

#undef className
