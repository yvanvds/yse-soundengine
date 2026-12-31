#include "gDictPack.h"
#include "../../implementations/logImplementation.h"
#include "../coldText.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../patcherImplementation.h"

#include <cstring>
#include <string>
#include <string_view>

using namespace YSE::PATCHER;
#define className gDictPack

namespace {

  constexpr std::size_t kReferenceLength = sizeof(kDictReferenceWord) - 1;
  constexpr std::size_t kSetWordLength = 3;

  // An int as text, through the patcher's one int formatter rather than
  // std::to_string. Control-thread only (the construction-time logs).
  std::string IntText(int value) {
    char digits[YSE::PATCHER::FORMAT_INT_WIDTH];
    const std::size_t written = YSE::PATCHER::WriteInt(value, digits);
    return std::string(digits, written);
  }

  // Doc strings, hoisted out of CONSTRUCT() because they are long enough that
  // the constructor stops being readable with them inline — gDict's
  // arrangement. Kept at namespace scope so ShapePorts can re-document the
  // ports it rebuilds on a re-parse.
  constexpr char kHotInletDoc[] =
      "Hot. Stores the value for the first key path, writes the dictionary and sends its "
      "reference. A whole list is one value. A bang writes and sends without storing; 'set "
      "<value>' stores without sending.";
  constexpr char kColdInletDoc[] =
      "Cold. Stores the value for this key path and sends nothing. A whole list is one value.";
  constexpr char kTriggerInletDoc[] =
      "With no key paths, a bang writes an empty dictionary and sends its reference.";
  constexpr char kOutletDoc[] =
      "'dictionary <name>' after each write. Silent for an unnamed dictionary.";

} // namespace

CONSTRUCT() {
  ADD_PARAM(dictName);
  ADD_PARAM(keyArgs);
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  // A private, empty store to start with, so `store` is never null and no
  // message handler needs a null check. Rebind() trades it for a shared one
  // as soon as there is both a name and a patcher to prefix it with.
  Rebind();
  RefreshReference();

  // Every port is built by ShapePorts(), because the argument list *is* the
  // port list — gPack's arrangement.
  ShapePorts();

  ADD_DESCRIPTION("Builds a named dictionary from its inlets, one inlet per key path: '.dict.pack "
                  "synth freq gain'. The left inlet stores its value, writes the dictionary and "
                  "sends its reference; the other inlets only store.");
  ADD_CATEGORY(pCategory::DICT);
  PARAM_DOC("name", "",
            "The name of the dictionary to write. Empty writes a private dictionary and sends "
            "nothing.",
            "any identifier");
  PARAM_DOC_REST("keys", "",
                 "One key path per inlet, in order. Paths nest with '::'. A path longer than 128 "
                 "characters is logged and gets no inlet.",
                 "key paths");
}

// A re-parse must not leave half of the previous configuration standing:
// Parameters::Set() calls this before parsing and returns early on an empty
// argument string, so this is what makes SetParams("") a real reset —
// dropping the name and the keys, going back to a private store and the bare
// trigger shape. gDict's rule, plus gPack's for the ports.
PARM_CLEAR() {
  dictName.clear();
  keyArgs.clear();
  Rebind();
  RefreshReference();
  ShapePorts();
}

PARM_PARSE() {
  Rebind();
  RefreshReference();
  ShapePorts();
}

// `parent` is a patcherImplementation by construction (the patcher hands
// itself to every object via SetParent); the cast mirrors gDict's.
void gDictPack::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  Rebind();
}

void gDictPack::RefreshBinding() {
  Rebind();
}

void gDictPack::Rebind() {
  // No name, or no patcher to prefix it with, means no address — and no
  // address means a private, empty dictionary. See gDict.h for why an
  // unnamed object does not pool on "patcher.<patcherName>.".
  std::string address;
  if (!dictName.empty() && parent != nullptr) {
    auto* p = static_cast<patcherImplementation*>(parent);
    address = p->ScopedAddress(dictName);
  }

  // Unchanged binding: keep the store. A live SetParams that leaves the name
  // alone must not re-anchor it, and neither must the second Rebind() a
  // Set() makes (clear, then parse).
  if (store != nullptr && address == boundAddress) return;

  bool created = false;
  store.Bind(address.empty() ? std::make_shared<dictStore>()
                             : AcquireNamedStore<dictStore>(address, created),
             parent);
  boundAddress = address;
}

void gDictPack::RefreshReference() {
  reference.clear();
  if (dictName.empty()) return;
  reference.reserve(kReferenceLength + 1 + dictName.size());
  reference += kDictReferenceWord;
  reference += ' ';
  reference += dictName;
}

// ─── the creation arguments ───────────────────────────────────────────────────

void gDictPack::ShapePorts() {
  // Rebuilt rather than resized: the key count *is* the inlet count, so the
  // ports, the key list and the value slots all have to agree. Safe because
  // every caller runs before the object is wired or published — the
  // constructor, and the two parameter callbacks, which
  // patcherImplementation::CreateObjectUnlocked runs before AssignGraphIds.
  keys.clear();
  slots.clear();

  // Parameters::Set splits on single spaces, so a run of them yields empty
  // tokens; an empty token declares no key.
  int requested = 0;
  for (const std::string& token : keyArgs) {
    if (!token.empty()) requested++;
  }

  for (const std::string& token : keyArgs) {
    if (token.empty()) continue;
    if (keys.size() >= MAX_KEYS) break;
    // Refused, never truncated: a clipped path would silently pack a key
    // nobody spelled. The skip is logged below — this is the control
    // thread, the one place a refusal can be *said*.
    if (token.size() > KEY_CAPACITY) continue;
    keys.push_back(token);
  }
  slots.resize(keys.size());

  if ((int)keys.size() != requested) {
    INTERNAL::LogImpl().emit(E_WARNING, std::string("patcher: ") + Type() + " asked for " +
                                            IntText(requested) + " key paths; only " +
                                            IntText((int)keys.size()) + " fitted (at most " +
                                            IntText((int)MAX_KEYS) + " paths of at most " +
                                            IntText((int)KEY_CAPACITY) + " characters each)");
  }

  inputs.clear();
  outputs.clear();

  // One inlet per key path — or, with no paths at all, a bare trigger
  // inlet. Inlet 0 is the object's active one, as it is everywhere else in
  // the patcher; the rest are ordinary control inlets.
  const int inletCount = keys.empty() ? 1 : (int)keys.size();
  for (int i = 0; i < inletCount; i++) {
    if (i == 0) {
      ADD_IN_0;
      // Bang goes on the releasing inlet only, which is where Max documents
      // it — gPack's rule, and the .zl / .combine discipline of registering
      // handlers only where they mean something.
      REG_BANG_IN(BangIn);
      REG_LIST_IN(ListIn);
      if (!keys.empty()) {
        REG_INT_IN(IntIn);
        REG_FLOAT_IN(FloatIn);
      }
    } else {
      inputs.emplace_back(this, false, i);
      REG_INT_IN(IntIn);
      REG_FLOAT_IN(FloatIn);
      REG_LIST_IN(ListIn);
    }
  }

  ADD_OUT_LIST;

  ApplyDocs();
}

void gDictPack::ApplyDocs() {
  if (keys.empty()) {
    inputs[0].SetDoc("pack", kTriggerInletDoc, "");
  } else {
    for (std::size_t i = 0; i < keys.size(); i++) {
      // The label is the key path itself — what this inlet writes is the
      // one thing worth saying about it.
      inputs[i].SetDoc(keys[i], i == 0 ? kHotInletDoc : kColdInletDoc, "any");
    }
  }
  outputs[0].SetDoc("reference", kOutletDoc, "");
}

// ─── the pack ─────────────────────────────────────────────────────────────────

void gDictPack::Take(const textMessage& message, YSE::THREAD thread) {
  if (!turns.Send(*this, message, thread)) Refuse();
}

void gDictPack::TakeValue(const char* text, std::size_t length, int inlet, bool emit,
                          YSE::THREAD thread) {
  // A value where no key inlet exists — the bare-trigger shape handed a
  // list. Nothing to store it in, so it is refused and counted rather than
  // silently swallowed.
  if (inlet < 0 || inlet >= (int)slots.size()) {
    Refuse();
    return;
  }

  if (length > VALUE_CAPACITY) {
    // Refused whole rather than truncated: a prefix nobody sent is not the
    // value the patch chose. The slot keeps what it had, and the hot inlet
    // still packs.
    Refuse();
    if (emit) Take({nullptr, 0, inlet, BANG}, thread);
    return;
  }

  // Kept for its event before it can have to wait, so that the number is with the
  // thread that sends the rest. The slots take more than one byte each, so their
  // addresses do for a coldRow. What comes back from the outlet is refused, so that
  // is not kept either.
  if (!turns.Nested()) coldTexts::Set(slots.data(), (std::size_t)inlet, {text, length});
  Take({text, length, inlet, emit ? STORE_AND_SEND : STORE}, thread);
}

void gDictPack::Carry(const textMessage& message, YSE::THREAD thread) {
  if (message.what != BANG) {
    packSlot& slot = slots[(std::size_t)message.inlet];
    std::memcpy(slot.text, message.text, message.length);
    slot.text[message.length] = 0;
    slot.length = message.length;
  }

  // The store is settled before the release, so a patch that loops the
  // outlet back into an inlet finds the dictionary it is being handed — and
  // finds the guard taken, which is what stops it recursing on the audio
  // thread.
  if (message.what != STORE) Pack(thread);
}

void gDictPack::Pack(YSE::THREAD thread) {
  // Called with the object's guard held. The bound store is replaced whole
  // under its own guard alone — the object's turn is not a dictStore
  // guard, so no two dict guards ever nest — and the guard is released
  // before the send, which runs the whole downstream graph and may well
  // store into this same dictionary. The numbers of this event go before what
  // another thread stored in between.
  coldTexts own(slots.data(), slots.size());
  if (!LeavesToSource(store)) {
    const dictStoreGuard guard(store);
    if (guard.Held()) {
      for (std::size_t i = 0; i < store->count; i++) {
        store->entries[i].key.clear();
        store->entries[i].value.clear();
      }
      store->count = 0;
      for (std::size_t i = 0; i < keys.size(); i++) {
        // Cannot fail by construction — keys are validated at parse time and
        // a slot is bounded by VALUE_CAPACITY — but a refusal is counted
        // rather than assumed away.
        const std::string_view value = own.Get(i, {slots[i].text, slots[i].length});
        if (!DictStoreAt(*store, keys[i].data(), keys[i].size(), value.data(), value.size())) {
          Refuse();
        }
      }
    } else if (!LeavePack(own)) {
      if (!turns.Again(*this)) Refuse();
      return;
    }
  }

  // An unnamed dictionary has no name to pass on — gDict's rule for an
  // unnamed reference. The pack itself still landed in the private store.
  if (reference.empty()) return;
  outputs[0].SendList(reference, thread);
}

bool gDictPack::LeavePack(coldTexts& own) {
  char text[waitingText::CAPACITY];
  std::size_t length = 0;
  for (std::size_t i = 0; i < keys.size(); i++) {
    const std::string_view value = own.Get(i, {slots[i].text, slots[i].length});
    const dictPackEntry entry{static_cast<std::uint16_t>(keys[i].size()),
                              static_cast<std::uint16_t>(value.size())};
    if (length + sizeof entry + keys[i].size() + value.size() > sizeof text) return false;
    std::memcpy(text + length, &entry, sizeof entry);
    length += sizeof entry;
    std::memcpy(text + length, keys[i].data(), keys[i].size());
    length += keys[i].size();
    std::memcpy(text + length, value.data(), value.size());
    length += value.size();
  }
  return store.Change({text, length, 0, dictStore::PACK}) == 0;
}

// ─── the inlets ───────────────────────────────────────────────────────────────

BANG_IN(BangIn) {
  // Max: bang packs and outputs the dictionary. Stores nothing; registered
  // on the releasing inlet only.
  if (inlet != 0) return;
  Take({nullptr, 0, inlet, BANG}, thread);
}

INT_IN(IntIn) {
  // Formatted through the patcher's one spelling of a number into a stack
  // buffer, then stored through the same path a list takes — one storage
  // rule.
  char text[kExprValueTextMax];
  const int written = ExprFormatValue(ExprValue::Int(value), text, kExprValueTextMax);
  if (written <= 0) return;
  TakeValue(text, (std::size_t)written, inlet, inlet == 0, thread);
}

FLOAT_IN(FloatIn) {
  char text[kExprValueTextMax];
  const int written = ExprFormatValue(ExprValue::Float(value), text, kExprValueTextMax);
  if (written <= 0) return;
  TakeValue(text, (std::size_t)written, inlet, inlet == 0, thread);
}

LIST_IN(ListIn) {
  std::size_t at = 0;
  if (MatchWord(value, "set", kSetWordLength, at)) {
    // Exactly the store the same message without the word would have
    // performed, suppressing only the release — one storage rule, so the
    // two paths cannot drift apart. gPack's reading of Max's "set". A bare
    // "set" with nothing after it is not this message (MatchWord requires a
    // separator) and falls through as a value.
    TakeValue(value.c_str() + at, value.size() - at, inlet, false, thread);
    return;
  }

  if (DictReferenceNames(value, dictName)) {
    // The bound dictionary's own reference — the message its .dict emits on
    // a bang. A trigger on the hot inlet, and an acknowledgment — nothing
    // stored, nothing sent — on a cold one, so a reference wired across is
    // not counted as an error.
    if (inlet == 0) Take({nullptr, 0, inlet, BANG}, thread);
    return;
  }

  if (MatchWord(value, kDictReferenceWord, kReferenceLength, at)) {
    // A reference naming a dictionary this object is not bound to. Max
    // embeds it as a subdictionary; that needs a registry resolve — a mutex
    // — on whatever thread this message arrived on, so it is refused and
    // counted rather than resolved, and not stored either: an identity is
    // not a value, and burying a mis-wire in the data would hide it.
    Refuse();
    return;
  }

  TakeValue(value.c_str(), value.size(), inlet, inlet == 0, thread);
}

// ─── diagnostics ──────────────────────────────────────────────────────────────

std::string gDictPack::KeyAt(std::size_t index) const {
  if (index >= keys.size()) return std::string();
  return keys[index];
}

std::string gDictPack::ValueAt(std::size_t index) const {
  if (index >= slots.size()) return std::string();
  return std::string(slots[index].text, slots[index].length);
}

std::string gDictPack::Lookup(const std::string& path) const {
  const dictStoreReader guard(store);
  if (!guard.Held()) return std::string();
  const std::size_t at = DictFind(*store, path.c_str(), path.size());
  if (at >= store->count) return std::string();
  return store->entries[at].value;
}
