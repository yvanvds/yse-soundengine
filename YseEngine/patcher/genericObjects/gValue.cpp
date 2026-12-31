#include "gValue.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../patcherImplementation.h"

#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

using namespace YSE::PATCHER;
#define className gValue

namespace {
  // The registry behind AcquireValueSlot. Control thread only: every caller
  // reaches it from SetParams / SetParent / SetName, never from a message
  // handler, so the mutex here is never on an audio path.
  struct valueRegistry {
    std::mutex mutex;
    std::unordered_map<std::string, std::weak_ptr<valueSlot>> slots;
  };

  valueRegistry& Registry() {
    static valueRegistry registry;
    return registry;
  }

  // Expired entries are cheap to leave and cheap to sweep, so they are swept
  // when the map has grown past a size no realistic patch reaches by itself.
  // Without this a long live-coding session — every patcher a fresh
  // "patcher_<N>" prefix — would accumulate one dead key per name it ever
  // spelled.
  constexpr std::size_t kPruneThreshold = 64;

  void PruneExpired(valueRegistry& registry) {
    for (auto it = registry.slots.begin(); it != registry.slots.end();) {
      if (it->second.expired()) {
        it = registry.slots.erase(it);
      } else {
        ++it;
      }
    }
  }
} // namespace

std::shared_ptr<valueSlot> YSE::PATCHER::AcquireValueSlot(const std::string& address,
                                                          bool& created) {
  created = false;
  valueRegistry& registry = Registry();
  const std::lock_guard<std::mutex> lock(registry.mutex);

  auto it = registry.slots.find(address);
  if (it != registry.slots.end()) {
    if (std::shared_ptr<valueSlot> existing = it->second.lock()) return existing;
    // The name outlived the last .value that held it; the key is stale.
    registry.slots.erase(it);
  }

  if (registry.slots.size() >= kPruneThreshold) PruneExpired(registry);

  std::shared_ptr<valueSlot> slot = LeaseStore(std::make_shared<valueSlot>());
  registry.slots[address] = slot;
  created = true;
  return slot;
}

CONSTRUCT() {
  ADD_IN_0;
  REG_BANG_IN(Emit);
  REG_INT_IN(StoreIntValue);
  REG_FLOAT_IN(StoreFloatValue);
  REG_LIST_IN(StoreListValue);

  ADD_OUT_ANY;

  ADD_PARAM(valueName);
  ADD_PARAM(initial);
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  // A private cell to start with, so `slot` is never null and no message
  // handler needs a null check. Rebind() trades it for a shared one as soon as
  // there is both a name and a patcher to prefix it with.
  Rebind();

  // The longest payload the cell can hold fits in the texts that Emit sends from.
  static_assert(valueSlot::kTextCapacity <= AtomList::RENDER_CAPACITY);

  ADD_DESCRIPTION(
      "Holds a value shared by every .value with the same name. A value at the inlet is stored "
      "for all of them without being sent; a bang sends out what is stored.");
  ADD_CATEGORY(pCategory::IO);
  INLET_DOC(0, "in",
            "An int, float or list stores a new value. A bang sends out the stored value. A list "
            "longer than 256 characters is refused.",
            "");
  OUTLET_DOC(0, "out", "The stored value, on a bang. Nothing until a value has been stored.", "");
  PARAM_DOC("valueName", "", "The shared name. Without one the object has a private value.",
            "any name");
  PARAM_DOC_REST(
      "initial", "",
      "The starting value: the rest of the arguments, so '0 0' is a list. Only the first "
      ".value with this name applies it.",
      "any int, float or list");
}

// A re-parse must not leave half of the previous configuration standing:
// Parameters::Set() calls this before parsing and returns early on an empty
// argument string, so this is the only thing that makes `SetParams("")` a real
// reset — dropping the shared name and going back to a private cell — rather
// than a no-op that leaves the object on its old name.
PARM_CLEAR() {
  valueName.clear();
  initial.clear();
  Rebind();
}

PARM_PARSE() {
  Rebind();
  // A private cell belongs to this object and nothing else, so re-parsing the
  // creation argument is exactly the moment to seed it — there is no other
  // .value whose reading would be disturbed. A shared cell is seeded only by
  // whoever brought it into existence, which Rebind() does.
  if (!IsShared()) ApplyInitial();
}

// `parent` is a patcherImplementation by construction (the patcher hands itself
// to every object via SetParent); the cast mirrors gSend's.
void gValue::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  Rebind();
}

void gValue::RefreshBinding() {
  Rebind();
}

void gValue::Rebind() {
  // No name, or no patcher to prefix it with, means no address — and no
  // address means a private cell. See the class documentation for why an
  // unnamed .value does not pool on "patcher.<patcherName>.".
  std::string address;
  if (!valueName.empty() && parent != nullptr) {
    auto* p = static_cast<patcherImplementation*>(parent);
    address = p->ScopedAddress(valueName);
  }

  // Unchanged binding: keep the cell, and with it whatever is stored in it. A
  // live SetParams that leaves the name alone must not reset the value, and
  // neither must the second Rebind() a Set() makes (clear, then parse).
  if (slot != nullptr && address == boundAddress) return;

  bool created = false;
  if (address.empty()) {
    slot.Bind(std::make_shared<valueSlot>(), parent);
    created = true;
  } else {
    slot.Bind(AcquireValueSlot(address, created), parent);
  }
  boundAddress = address;

  // Only the object that brought the cell into existence gets to say where it
  // starts; one joining an established name adopts what is there.
  if (created) ApplyInitial();
}

void gValue::ApplyInitial() {
  if (initial.empty()) return;

  if (initial.size() == 1) {
    // One token: a number if it reads as a whole finite number, classified int
    // or float by its spelling — the test .sel and .trigger apply to their own
    // constant arguments, so "120" and "120." start the cell differently.
    float number = 0.0f;
    if (ReadNumericToken(initial[0], number)) {
      if (TokenLooksLikeFloat(initial[0])) {
        StoreScalar(valueKind::Float, 0, number);
      } else {
        StoreScalar(valueKind::Int, static_cast<int>(number), 0.0f);
      }
      return;
    }
  }

  // Anything else is the list it was written as. Control thread, so building
  // the joined text here is free of the constraints the message path has.
  std::string text;
  for (std::size_t i = 0; i < initial.size(); i++) {
    if (i > 0) text += ' ';
    text += initial[i];
  }
  StoreText(text.c_str(), text.size());
}

std::size_t valueSlot::Make(void* slot, const textMessage& change) {
  valueSlot& cell = *static_cast<valueSlot*>(slot);
  cell.kind = static_cast<valueKind>(change.what);
  cell.intValue = change.number;
  cell.floatValue = change.real;
  if (cell.kind == valueKind::List) {
    if (change.length != 0) std::memcpy(cell.text, change.text, change.length);
    cell.text[change.length] = '\0';
    cell.textLength = change.length;
  }
  return 0;
}

void gValue::StoreScalar(valueKind kind, int intPart, float floatPart) {
  slot.Change({nullptr, 0, 0, static_cast<int>(kind), intPart, floatPart});
}

void gValue::StoreText(const char* text, std::size_t length) {
  // Refused rather than truncated: half a list is a different list, and the
  // stored value a patch is reading must not silently become one. Silent
  // because this may be the audio thread.
  if (length > valueSlot::kTextCapacity) return;
  slot.Change({text, length, 0, static_cast<int>(valueKind::List)});
}

valueKind gValue::Kind() const {
  const valueSlotReader guard(slot);
  if (!guard.Held()) return valueKind::None;
  return slot->kind;
}

BANG_IN(Emit) {
  // Copy out under the guard and emit after releasing it. Sending runs the
  // whole downstream graph, which may well store into this same cell — inside
  // the guard that store would find the store busy.
  valueKind kind = valueKind::None;
  int intPart = 0;
  float floatPart = 0.0f;
  std::optional<turnText> text;
  {
    const valueSlotReader guard(slot);
    if (!guard.Held()) {
      turns.Again(*this);
      return;
    }
    kind = slot->kind;
    intPart = slot->intValue;
    floatPart = slot->floatValue;
    if (kind == valueKind::List) {
      text.emplace(turns);
      if (text->Get() == nullptr) return;
      text->Get()->assign(slot->text, slot->textLength);
    }
  }

  switch (kind) {
  case valueKind::Int:
    outputs[0].SendInt(intPart, thread);
    break;
  case valueKind::Float:
    outputs[0].SendFloat(floatPart, thread);
    break;
  case valueKind::List:
    if (text.has_value()) outputs[0].SendList(*text->Get(), thread);
    break;
  case valueKind::None:
    // Nothing stored yet. Emitting a zero here would be indistinguishable from
    // a value a patch actually stored.
    break;
  }
}

INT_IN(StoreIntValue) {
  if (LeavesToSource(slot)) return;
  StoreScalar(valueKind::Int, value, 0.0f);
}

FLOAT_IN(StoreFloatValue) {
  if (LeavesToSource(slot)) return;
  StoreScalar(valueKind::Float, 0, value);
}

LIST_IN(StoreListValue) {
  if (LeavesToSource(slot)) return;
  StoreText(value.c_str(), value.size());
}
