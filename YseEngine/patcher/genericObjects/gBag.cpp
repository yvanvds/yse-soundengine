#include "gBag.h"
#include "../../internal/global.h"
#include "../../internal/namedBus.h"
#include "../coldInt.h"
#include "../math/gExprEval.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../pSelector.h"
#include "../patcherImplementation.h"

using namespace YSE::PATCHER;

#define className gBag

namespace {

  using YSE::INTERNAL::Bus;
  using YSE::INTERNAL::BusValue;

  // The bus is owned by INTERNAL::Global() between init() and close(); skip
  // publishing outside that window so tests instantiating a patcher without
  // first calling `System::init()` keep working through the local path — the
  // gSend / gForward / gTable rule, and for the same reason.
  inline bool busAvailable() {
    return YSE::INTERNAL::Global().isActive();
  }

  // The bus truncates a published name at kNameCapacity while the in-patcher
  // PassData path does not, so the two would disagree about where an over-long
  // destination points. `send` refuses such a name outright; this keeps the limit
  // it refuses by pinned to the slot share of the patcher's address budget,
  // whose sum patcherImplementation.cpp asserts fits the bus (#921) —
  // gForward's assertion.
  static_assert(gBag::MAX_NAME_LENGTH == patcherImplementation::MAX_SLOT_NAME_LENGTH,
                "gBag::MAX_NAME_LENGTH must track the patcher's slot-name budget");

  // The bounds of the token starting at or after `from`, or false when there is
  // none. Walked in place rather than through substr: this runs on whichever
  // thread the message arrived on.
  bool NextToken(const char* text, std::size_t length, std::size_t from, std::size_t& begin,
                 std::size_t& end) {
    begin = from;
    while (begin < length && IsSelectorSeparator(text[begin]))
      begin++;
    end = begin;
    while (end < length && !IsSelectorSeparator(text[end]))
      end++;
    return end > begin;
  }

  // Whether the `length` characters at `text` are exactly `word`.
  bool TokenIs(const char* text, std::size_t length, const char* word, std::size_t wordLength) {
    if (length != wordLength) return false;
    for (std::size_t i = 0; i < length; i++) {
      if (text[i] != word[i]) return false;
    }
    return true;
  }

} // namespace

CONSTRUCT() {
  // The duplicate flag is read for its presence, so the callbacks are what turn
  // an argument into the mode — and what returns the object to Max's
  // no-argument shape when SetParams("") clears it.
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  ADD_PARAM(duplicateArg);

  // Inlet 0 is the value and is hot; inlet 1 is the flag and is cold. Max's
  // split, and the object's whole interface.
  ADD_IN_0;
  REG_BANG_IN(BangIn);
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);
  REG_LIST_IN(ListIn);

  ADD_IN_1;
  REG_INT_IN(IntIn);
  REG_FLOAT_IN(FloatIn);

  // Everything that leaves is a number: Max's bag stores ints and hands back
  // ints, and `length` is an int too.
  ADD_OUT_INT;

  // The whole table, taken once here on the control thread. Nothing on a
  // message path ever resizes it, which is what makes an add from a rendering
  // graph allocation-free.
  entries.resize(MAX_ENTRIES);

  // The two allocations `send` would otherwise need on the message path. Taken
  // here, on the control thread, for the longest name the object will accept
  // under the longest patcher name, so a rename never has to touch either
  // buffer (issue #1435) — gTable's pattern.
  sendName.reserve(MAX_NAME_LENGTH);
  busAddress.reserve(patcherImplementation::MAX_SCOPED_ADDRESS_LENGTH);

  ADD_DESCRIPTION(
      "Holds a collection of numbers that a patch adds to and removes from, such as the notes "
      "currently held down. A bang sends every number, newest first.");
  ADD_CATEGORY(pCategory::COLLECTION);
  INLET_DOC(0, "value",
            "A number to add or remove, depending on the flag. Also bang, '<value> <flag>', "
            "'cut', 'length', 'clear' and 'send <name>'.",
            "any int");
  INLET_DOC(1, "flag",
            "Non-zero: numbers on the left inlet are added. 0: they are removed. Starts at 0.",
            "0 or non-zero");
  OUTLET_DOC(0, "out", "Stored numbers, on bang or 'cut', and the count on 'length'.", "any int");
  PARAM_DOC("duplicates", "",
            "Any argument lets the same number be stored more than once. Without one, each "
            "number is held at most once.",
            "any symbol");
}

// ─── parameters ───────────────────────────────────────────────────────────────

PARM_CLEAR() {
  // Parameters::Set leaves a STRING parameter alone when there are no arguments
  // at all, so the no-argument shape has to be restored here or `SetParams("")`
  // would keep the previous object's duplicate mode.
  duplicateArg.clear();
  duplicates = false;
}

PARM_PARSE() {
  duplicates = !duplicateArg.empty();
}

// ─── the patcher's name, for `send` ───────────────────────────────────────────

// `parent` is a patcherImplementation by construction (the patcher hands itself
// to every object via SetParent); the cast mirrors the PassData call in SendTo.
void gBag::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  RefreshBusPrefix();
}

void gBag::RefreshBusPrefix() {
  auto* p = static_cast<patcherImplementation*>(parent);
  busPrefix.Bind(p == nullptr ? std::string() : p->ScopedAddressPrefix(), parent);
}

// ─── the store ────────────────────────────────────────────────────────────────

void gBag::Insert(int value) {
  // Max: "otherwise it holds only one of each number at a time". The entry that
  // is already there keeps the position it had — "holds only one of each" is a
  // statement about the contents, not about their order.
  if (!duplicates) {
    for (std::size_t i = 0; i < count; i++) {
      if (entries[i] == value) return;
    }
  }

  // Full: refused rather than grown, since growing the table would allocate on
  // whichever thread the message arrived on.
  if (count >= MAX_ENTRIES) return;

  entries[count] = value;
  count++;
}

void gBag::Remove(int value) {
  // The newest matching instance, walking back from the new end. Max leaves the
  // choice open and it is observable once duplicates are on; taking the newest
  // makes an add and a remove of the same value an exact undo of each other,
  // which is what a held-note tracker needs to unwind in key order.
  for (std::size_t i = count; i > 0; i--) {
    if (entries[i - 1] != value) continue;
    for (std::size_t j = i - 1; j + 1 < count; j++) {
      entries[j] = entries[j + 1];
    }
    count--;
    return;
  }
}

void gBag::Apply(int value, bool add) {
  if (add) {
    Insert(value);
  } else {
    Remove(value);
  }
}

void gBag::Cut(YSE::THREAD thread) {
  // Max: "sends out the oldest (earliest received) number stored in the bag
  // object, and deletes it from the bag" — a pop from the old end, which is
  // index 0.
  if (count == 0) return;
  const int oldest = entries[0];
  for (std::size_t i = 0; i + 1 < count; i++) {
    entries[i] = entries[i + 1];
  }
  count--;
  // Last, so what comes back from the outlet finds it gone.
  outputs[0].SendInt(oldest, thread);
}

std::size_t gBag::CaptureNewestFirst(int* out) const {
  // Newest first: Max's "in reverse order from that in which they were stored".
  for (std::size_t i = 0; i < count; i++) {
    out[i] = entries[count - 1 - i];
  }
  return count;
}

void gBag::SendAll(YSE::THREAD thread) {
  // Captured whole before the first send — .bucket's stack array, and for
  // .bucket's reason: a member buffer would be overwritten by exactly the
  // re-entrant burst the capture exists to protect against. 1 KB of stack is
  // the cheapest honest way to make each burst independent.
  int burst[MAX_ENTRIES];
  const std::size_t written = CaptureNewestFirst(burst);
  for (std::size_t i = 0; i < written; i++) {
    outputs[0].SendInt(burst[i], thread);
  }
}

// ─── send ─────────────────────────────────────────────────────────────────────

void gBag::SendTo(const char* name, std::size_t nameLength, YSE::THREAD thread) {
  // Nothing but whitespace names nothing, and an over-long name would address one
  // receiver locally and a truncated one on the bus — gForward's rule, refused
  // silently since this may be the audio thread.
  if (nameLength == 0 || nameLength > MAX_NAME_LENGTH) return;
  if (parent == nullptr) return;

  // The name strings are members, and PassData delivers synchronously when this
  // is the audio thread, so a `send` that came back round into this object would
  // rewrite the name under the burst still using it. That one is dropped, which
  // also ends a cycle that sends to itself.
  if (sending) return;

  // Max: "sends the result of a bang message", so this is SendAll's capture — a
  // bang's numbers in a bang's order, taken whole before the first send.
  int burst[MAX_ENTRIES];
  const std::size_t written = CaptureNewestFirst(burst);
  // An empty collection sends nothing, because that is what its bang sends.
  if (written == 0) return;
  sending = true;

  // Both strings were reserved for this on the control thread, so refilling them
  // here allocates nothing.
  sendName.assign(name, nameLength);
  busAddress.assign(busPrefix.Get());
  busAddress.append(sendName);

  auto* p = static_cast<patcherImplementation*>(parent);
  // CallingThread, not the tag: this send is reachable from a deferred delivery,
  // where T_GUI is carried on the audio callback and the bus's parked-publish
  // path takes a mutex. gSend.cpp carries the note (issue #690). Everything here
  // is an int, which the bus carries on both paths — only bang and list payloads
  // fall under its audio-thread drop contract. Asked once: the answer cannot
  // change part-way through a burst.
  const YSE::THREAD physical = p->CallingThread(thread);
  const bool toBus = busAvailable() && p->SendsOnBus(*loadSends);

  for (std::size_t i = 0; i < written; i++) {
    // Outlet 0 is deliberately not touched: Max's "instead of out the bag
    // object's outlet".
    p->PassData(burst[i], sendName, thread);
    if (toBus) {
      // With the patcher's origin: its own .r objects have each value from the
      // PassData above, so they skip the bus copy (issues #943, #1571).
      Bus().publish(busAddress, BusValue{burst[i]}, physical, p->BusOrigin());
    }
  }
  sending = false;
}

// ─── taking turns ─────────────────────────────────────────────────────────────

void gBag::Take(const textMessage& message, YSE::THREAD thread) {
  if (!turns.SendNested(*this, message, thread)) dropped.fetch_add(1, std::memory_order_relaxed);
}

void gBag::Carry(const textMessage& message, YSE::THREAD thread) {
  switch (message.what) {
  case NUMBER:
    Apply(message.number, addMode);
    break;
  case NUMBER_AND_FLAG:
    Apply(message.number, message.second != 0);
    break;
  case FLAG:
    addMode = message.second != 0;
    break;
  case LIST:
    // The flag is applied first, which is what right-to-left delivery means, and
    // it stays behind for later bare numbers.
    addMode = message.second != 0;
    Apply(message.number, addMode);
    break;
  case CUT:
    Cut(thread);
    break;
  case LENGTH:
    outputs[0].SendInt((int)count, thread);
    break;
  case CLEAR:
    // Only `count` says which entries are live, so clearing is O(1) and the
    // storage a later add needs is still there.
    count = 0;
    break;
  case SEND:
    SendTo(message.text, message.length, thread);
    break;
  case BANG:
  default:
    SendAll(thread);
    break;
  }
}

// ─── commands ─────────────────────────────────────────────────────────────────

bool gBag::HandleCommand(const char* word, std::size_t length, const std::string& message,
                         std::size_t argOffset, YSE::THREAD thread) {
  textMessage command;
  if (TokenIs(word, length, "clear", 5)) {
    command.what = CLEAR;
    Take(command, thread);
    return true;
  }

  if (TokenIs(word, length, "cut", 3)) {
    command.what = CUT;
    Take(command, thread);
    return true;
  }

  if (TokenIs(word, length, "length", 6)) {
    command.what = LENGTH;
    Take(command, thread);
    return true;
  }

  if (TokenIs(word, length, "send", 4)) {
    // Max: "the word send, followed by the name of a receive object, sends the
    // result of a bang message to all receive objects with that name, instead of
    // out the bag object's outlet". One message, not a mode — the shape .table's
    // send (#498) already ports from the same family of objects.
    std::size_t begin = 0;
    std::size_t end = 0;
    // A bare `send` names nothing and does nothing: there is no mode to clear,
    // and the empty name is .forward's "not configured" rather than an address.
    if (!NextToken(message.c_str(), message.size(), argOffset, begin, end)) return true;
    // The first token only, which is what Max does with surplus arguments and
    // what a name has to be to match a .r at all — Parameters::Set tokenises a
    // creation argument the same way.
    command.what = SEND;
    command.text = message.c_str() + begin;
    command.length = end - begin;
    Take(command, thread);
    return true;
  }

  return false;
}

// ─── inlets ───────────────────────────────────────────────────────────────────

BANG_IN(BangIn) {
  (void)inlet;
  textMessage message;
  message.what = BANG;
  Take(message, thread);
}

INT_IN(IntIn) {
  textMessage message;
  if (inlet == 1) {
    message.what = FLAG;
    message.second = value != 0 ? 1 : 0;
    coldRow::Set(&addMode, 0, message.second);
  } else {
    // A flag of its own event goes along: another thread can store one before this is
    // carried out.
    message.number = value;
    message.what = coldRow::Get(&addMode, 0, message.second) ? NUMBER_AND_FLAG : NUMBER;
  }
  Take(message, thread);
}

FLOAT_IN(FloatIn) {
  // Max's float method is "converted to int", on both inlets.
  IntIn(ExprToInt(value), inlet, thread);
}

LIST_IN(ListIn) {
  (void)inlet;
  const char* text = value.c_str();
  const std::size_t length = value.size();

  std::size_t begin = 0;
  std::size_t end = 0;
  if (!NextToken(text, length, 0, begin, end)) return;

  // A command first. Only four words are reserved and none of them is a
  // number, so nothing this inlet legitimately carries can collide with one.
  if (HandleCommand(text + begin, end - begin, value, end, thread)) return;

  // Max documents no `anything` method for bag, so a message that does not
  // start with a number is not one of its messages and is ignored.
  float first = 0.f;
  if (!ReadNumericToken(text + begin, end - begin, first)) return;

  // Max's list method: "<value> <flag>", the first item as though it had been
  // sent to the left inlet and the second as though it had been sent to the
  // right. Anything past the second is ignored: it reads "any list composed of
  // two numbers".
  std::size_t flagBegin = 0;
  std::size_t flagEnd = 0;
  float flag = 0.f;
  if (!NextToken(text, length, end, flagBegin, flagEnd) ||
      !ReadNumericToken(text + flagBegin, flagEnd - flagBegin, flag)) {
    IntIn(ExprToInt(first), 0, thread);
    return;
  }

  textMessage message;
  message.what = LIST;
  message.number = ExprToInt(first);
  message.second = ExprToInt(flag) != 0 ? 1 : 0;
  // Also for the numbers that come after it in this event.
  coldRow::Set(&addMode, 0, message.second);
  Take(message, thread);
}

// ─── diagnostics ──────────────────────────────────────────────────────────────

int gBag::ValueAt(std::size_t position) const {
  return position < count ? entries[position] : 0;
}

bool gBag::Contains(int value) const {
  return CountOf(value) != 0;
}

std::size_t gBag::CountOf(int value) const {
  std::size_t found = 0;
  for (std::size_t i = 0; i < count; i++) {
    if (entries[i] == value) found++;
  }
  return found;
}

#undef className
