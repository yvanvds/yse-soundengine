#include "gForward.h"
#include "../../implementations/logImplementation.h"
#include "../../internal/global.h"
#include "../../internal/namedBus.h"
#include "../pListArgs.h"
#include "../pObjectList.hpp"
#include "../patcherImplementation.h"

using namespace YSE::PATCHER;
#define className gForward

namespace {
  using YSE::INTERNAL::Bus;
  using YSE::INTERNAL::BusValue;

  // The bus is owned by INTERNAL::Global() between init() and close(); skip
  // publishing outside that window so tests instantiating a patcher without
  // first calling `System::init()` keep working through the local path — the
  // gSend rule, and for the same reason.
  inline bool busAvailable() {
    return YSE::INTERNAL::Global().isActive();
  }

  // gSend's origin rule (issue #943): tag the publish with the patcher's origin
  // when the in-patcher path already delivered it, so the patcher's own .r
  // objects skip the bus echo; untagged under globalOnly, where the bus is the
  // only path.
  inline YSE::INTERNAL::BusOrigin OriginFor(int globalOnly, const patcherImplementation* p) {
    return globalOnly ? p->GlobalOrigin() : p->BusOrigin();
  }

  // The bus truncates a published name at kNameCapacity while the in-patcher
  // PassData path does not, so the two would disagree about where an over-long
  // destination points. gForward refuses such a name outright; this keeps the
  // limit it refuses by pinned to the slot share of the patcher's address
  // budget, whose sum patcherImplementation.cpp asserts fits the bus (#921).
  static_assert(gForward::MAX_NAME_LENGTH == patcherImplementation::MAX_SLOT_NAME_LENGTH,
                "gForward::MAX_NAME_LENGTH must track the patcher's slot-name budget");
} // namespace

CONSTRUCT() {
  ADD_IN_0;
  REG_BANG_IN(SetBangValue);
  REG_INT_IN(SetIntValue);
  REG_FLOAT_IN(SetFloatValue);
  REG_LIST_IN(SetListValue);

  // The destination inlet. A list is a symbol; an int is a computed name,
  // spelled the way a creation argument spells one. Bang and float are declined
  // rather than swallowed — see the class documentation.
  ADD_IN_1;
  REG_INT_IN(SetDestinationInt);
  REG_LIST_IN(SetDestinationList);

  ADD_PARAM(destination);
  ADD_PARAM(globalOnly);
  REG_PARM_CLEAR;
  REG_PARM_PARSE;

  // The one allocation a re-aim would otherwise need on the message path.
  // Reserved here, on the control thread, for the longest destination the
  // object will accept.
  destination.reserve(MAX_NAME_LENGTH);

  ADD_DESCRIPTION(
      "Sends what arrives to every .r with a given name, like .s, but the name can be changed "
      "with a message to the right inlet. Sends nothing until it has a destination.");
  ADD_CATEGORY(pCategory::IO);
  INLET_DOC(0, "in",
            "Bang, int, float or list, sent unchanged to the current destination. No word is "
            "reserved.",
            "");
  INLET_DOC(1, "destination",
            "Sets the destination name: the first word of a list, or the digits of an int. A name "
            "longer than 63 characters is ignored.",
            "any name, at most 63 characters");
  PARAM_DOC("destination", "", "The starting destination. Empty sends nothing until one is set.",
            "any name, at most 63 characters");
  PARAM_DOC("globalOnly", "0", "1 sends only on the named bus, not inside the patcher.", "0 or 1");
}

// A re-parse must not leave half of the previous configuration standing:
// Parameters::Set() calls this before parsing and returns early on an empty
// argument string, so this is the only thing that makes `SetParams("")` a real
// reset rather than a no-op.
PARM_CLEAR() {
  destination.clear();
  globalOnly = 0;
}

PARM_PARSE() {
  // Control thread only (Parameters::Set), so unlike the inlet path this can
  // afford to say why it refused. An over-long creation argument leaves the
  // object with no destination at all rather than a truncated one that would
  // reach a different receiver on each of the two delivery paths.
  if (destination.size() > MAX_NAME_LENGTH) {
    INTERNAL::LogImpl().emit(E_ERROR, "patcher: .forward destination \"" + destination +
                                          "\" is longer than 63 characters; ignored");
    destination.clear();
  }
}

// `parent` is a patcherImplementation by construction (the patcher hands itself
// to every object via SetParent); the cast mirrors the PassData calls below.
void gForward::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  RefreshBusPrefix();
}

void gForward::RefreshBusPrefix() {
  auto* p = static_cast<patcherImplementation*>(parent);
  busPrefix.Bind(p == nullptr ? std::string() : p->ScopedAddressPrefix(), parent);
}

void gForward::Publish(const BusValue& value, const std::string& name, YSE::THREAD physical) {
  auto* p = static_cast<patcherImplementation*>(parent);
  if (!(globalOnly ? p->SendsOnBus(*loadSends, value, name, physical)
                   : p->SendsOnBus(*loadSends))) {
    return;
  }
  const INTERNAL::BusOrigin origin = OriginFor(globalOnly, p);
  const std::string& prefix = busPrefix.Get();
  if (physical != YSE::T_DSP) {
    Bus().publish(prefix + name, value, physical, origin);
    return;
  }
  // SetName bounds the prefix and SetDestination the rest, so the address
  // always fits; the bus copies it into its queue entry.
  char address[patcherImplementation::MAX_SCOPED_ADDRESS_LENGTH];
  std::size_t length = prefix.copy(address, prefix.size());
  length += name.copy(address + length, MAX_NAME_LENGTH);
  Bus().publishAudio({address, length}, value, origin);
}

void gForward::SetDestination(const char* text, std::size_t length) {
  // Take the first whitespace-separated token: a name with a space in it can
  // never match a .r, whose creation argument is tokenised the same way.
  std::size_t begin = 0;
  while (begin < length && (text[begin] == ' ' || text[begin] == '\t'))
    begin++;
  std::size_t end = begin;
  while (end < length && text[end] != ' ' && text[end] != '\t')
    end++;

  const std::size_t size = end - begin;
  // Nothing but whitespace names nothing, and an over-long name would address
  // one receiver locally and a truncated one on the bus. Keep the destination
  // the object already had in both cases — silently, since this may be the
  // audio thread.
  if (size == 0 || size > MAX_NAME_LENGTH) return;

  destination.assign(text + begin, size);
}

LIST_IN(SetDestinationList) {
  SetDestination(value.c_str(), value.size());
}

INT_IN(SetDestinationInt) {
  // WriteInt is the patcher's only int-to-text writer, so the name this spells
  // is the name `.r <n>` was given by its own creation argument. Stack buffer,
  // no allocation, no locale.
  char digits[FORMAT_INT_WIDTH];
  const std::size_t written = WriteInt(value, digits);
  SetDestination(digits, written);
}

BANG_IN(SetBangValue) {
  if (!Addressable()) return;
  const turnText name(turns);
  if (name.Get() == nullptr) return;
  name.Get()->assign(destination);
  auto* p = static_cast<patcherImplementation*>(parent);
  if (!globalOnly) {
    p->PassBang(*name.Get(), thread);
  }
  // CallingThread, not the tag: a `.forward` reached from a deferred delivery
  // carries T_GUI on the audio callback, where the bus's parked-publish path
  // takes a mutex and allocates. gSend.cpp carries the full note (issue #690).
  if (busAvailable() && p->CallingThread(thread) == YSE::T_GUI) {
    // Bang on the bus is a monostate publish — only delivered on T_GUI.
    Publish(BusValue{}, *name.Get(), thread);
  }
}

INT_IN(SetIntValue) {
  if (!Addressable()) return;
  const turnText name(turns);
  if (name.Get() == nullptr) return;
  name.Get()->assign(destination);
  auto* p = static_cast<patcherImplementation*>(parent);
  if (!globalOnly) {
    p->PassData(value, *name.Get(), thread);
  }
  if (busAvailable()) {
    Publish(BusValue{value}, *name.Get(), p->CallingThread(thread));
  }
}

FLOAT_IN(SetFloatValue) {
  if (!Addressable()) return;
  const turnText name(turns);
  if (name.Get() == nullptr) return;
  name.Get()->assign(destination);
  auto* p = static_cast<patcherImplementation*>(parent);
  if (!globalOnly) {
    p->PassData(value, *name.Get(), thread);
  }
  if (busAvailable()) {
    Publish(BusValue{value}, *name.Get(), p->CallingThread(thread));
  }
}

LIST_IN(SetListValue) {
  if (!Addressable()) return;
  const turnText name(turns);
  if (name.Get() == nullptr) return;
  name.Get()->assign(destination);
  auto* p = static_cast<patcherImplementation*>(parent);
  if (!globalOnly) {
    p->PassData(value, *name.Get(), thread);
  }
  // Built only when it can be delivered: the variant copy is the allocation.
  if (busAvailable() && p->CallingThread(thread) == YSE::T_GUI) {
    Publish(BusValue{value}, *name.Get(), thread);
  }
}
