#include "gParam.h"

#include "../../implementations/logImplementation.h"
#include "../pListArgs.h"
#include "../patcherImplementation.h"
#include "../voiceSource.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

using namespace YSE::PATCHER;

namespace {
  std::uint32_t Bits(float value) {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "a float is 32 bits");
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
  }

  float FromBits(std::uint32_t bits) {
    float value = 0.f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  }

  std::uint64_t Pack(std::uint32_t high, std::uint32_t low) {
    return (static_cast<std::uint64_t>(high) << 32) | low;
  }

  std::uint32_t High(std::uint64_t word) {
    return static_cast<std::uint32_t>(word >> 32);
  }

  std::uint32_t Low(std::uint64_t word) {
    return static_cast<std::uint32_t>(word);
  }

  // `range` holds the minimum in its high half, the maximum in its low one.
  float Clamped(float value, std::uint64_t range) {
    return std::min(std::max(value, FromBits(High(range))), FromBits(Low(range)));
  }

  // Longer than any use for it, and an Int in DSP::ramp.
  constexpr float MAX_RAMP_MS = 3600000.f;
} // namespace

// ─── the cell ─────────────────────────────────────────────────────────────────

// The value in the low half of state_. In the high one the count, above the
// depth of the cause.
namespace {
  constexpr unsigned int DEPTH_BITS = 4;
  constexpr std::uint32_t DEPTH_MASK = (1U << DEPTH_BITS) - 1;
  static_assert(voiceSource::DEPTH_MAX + 1 <= static_cast<int>(DEPTH_MASK),
                "the depth of a message fits in the state of a parameter");

  // The high half after one more write.
  std::uint32_t Next(std::uint64_t word, const messageCause& cause) {
    const std::uint32_t count = (High(word) >> DEPTH_BITS) + 1;
    return (count << DEPTH_BITS) | (static_cast<std::uint32_t>(cause.depth) & DEPTH_MASK);
  }
} // namespace

parameterCell::state parameterCell::Load() const {
  const std::uint64_t word = state_.load(std::memory_order_acquire);
  messageCause cause;
  cause.depth = static_cast<int>(High(word) & DEPTH_MASK);
  cause.message = message_.load(std::memory_order_relaxed);
  cause.start = start_.load(std::memory_order_relaxed);
  return {FromBits(Low(word)), High(word) >> DEPTH_BITS, cause};
}

bool parameterCell::Set(float value) {
  if (!std::isfinite(value) || !Declared()) return false;
  const messageCause& cause = voiceSource::Cause();
  message_.store(cause.message, std::memory_order_relaxed);
  start_.store(cause.start, std::memory_order_relaxed);
  std::uint64_t range = range_.load(std::memory_order_seq_cst);
  for (;;) {
    const std::uint32_t held = Bits(Clamped(value, range));
    std::uint64_t now = state_.load(std::memory_order_relaxed);
    while (!state_.compare_exchange_weak(now, Pack(Next(now, cause), held),
                                         std::memory_order_seq_cst, std::memory_order_relaxed)) {}
    // Declare writes the range and then clamps the value, so either it clamps
    // this one, or the new range is seen here. Goes round once per edit made
    // meanwhile.
    const std::uint64_t after = range_.load(std::memory_order_seq_cst);
    if (after == range) return true;
    range = after;
  }
}

void parameterCell::Touch() {
  const messageCause& cause = voiceSource::Cause();
  message_.store(cause.message, std::memory_order_relaxed);
  start_.store(cause.start, std::memory_order_relaxed);
  std::uint64_t now = state_.load(std::memory_order_relaxed);
  while (!state_.compare_exchange_weak(now, Pack(Next(now, cause), Low(now)),
                                       std::memory_order_seq_cst, std::memory_order_relaxed)) {}
}

void parameterCell::Declare(const parameterDeclaration& from) {
  const std::uint64_t range = Pack(Bits(from.minimum), Bits(from.maximum));
  range_.store(range, std::memory_order_seq_cst);
  ramp_.store(from.rampMs, std::memory_order_relaxed);
  const float before = std::exchange(default_, from.defaultValue);
  if (!everDeclared_) {
    // Nothing could write it yet. The count stays: the value goes out when the
    // patch has loaded, not because it is declared.
    everDeclared_ = true;
    state_.store(Pack(0, Bits(from.defaultValue)), std::memory_order_seq_cst);
  } else {
    std::uint64_t now = state_.load(std::memory_order_seq_cst);
    for (;;) {
      const float value = FromBits(Low(now));
      const float next = value == before ? from.defaultValue : Clamped(value, range);
      if (next == value) break;
      if (state_.compare_exchange_weak(now, Pack(Next(now, {}), Bits(next)),
                                       std::memory_order_seq_cst, std::memory_order_seq_cst))
        break;
    }
  }
  declared_.store(true, std::memory_order_release);
}

// ─── what the two objects share ───────────────────────────────────────────────

parameterObject::parameterObject(bool isDSPObject)
  : pObject(isDSPObject), cell_(std::make_shared<parameterCell>()) {}

void parameterObject::Shape(bool ramp) {
  inputs.emplace_back(this, true, 0);
  inputs.back().RegisterBang([this](int inlet, YSE::THREAD thread) { SetBang(inlet, thread); });
  inputs.back().RegisterInt(
      [this](int value, int inlet, YSE::THREAD thread) { SetInt(value, inlet, thread); });
  inputs.back().RegisterFloat(
      [this](float value, int inlet, YSE::THREAD thread) { SetFloat(value, inlet, thread); });
  inputs.back().RegisterList([this](const std::string& value, int inlet, YSE::THREAD thread) {
    SetList(value, inlet, thread);
  });
  INLET_DOC(0, "value",
            "A number sets the parameter, for every object with its name. A bang sends the value "
            "again. A list of one number counts as that number; other lists are ignored.",
            "min to max");

  parms.RegisterClear([this] { ClearParams(); });
  parms.RegisterParse([this] { ParseParams(); });
  ADD_PARAM(dataName);
  ADD_PARAM(defaultArg_);
  ADD_PARAM(minimumArg_);
  ADD_PARAM(maximumArg_);
  ADD_PARAM(unitArg_);
  PARAM_DOC("name", "",
            "The name of the parameter, which is also a receiver name. With only a name, the "
            "object follows the one that declares it. A longer name is refused.",
            "any name, at most 63 characters");
  PARAM_DOC("default", "", "The value the parameter starts at.", "min to max");
  PARAM_DOC("min", "", "The lowest value. A lower one is raised to it.", "any float");
  PARAM_DOC("max", "", "The highest value. A higher one is lowered to it.", "any float");
  PARAM_DOC("unit", "", "What the number means, for the host to show: Hz, dB, ms.",
            "a word that is not a number");
  if (!ramp) return;
  ADD_PARAM(rampArg_);
  PARAM_DOC("ramp", "20",
            "How long the signal takes to reach a new value, in milliseconds. 0 steps to it.",
            "0 or more");
}

void parameterObject::ClearParams() {
  dataName.clear();
  defaultArg_.clear();
  minimumArg_.clear();
  maximumArg_.clear();
  unitArg_.clear();
  rampArg_.clear();
  declaration_ = parameterDeclaration();
}

void parameterObject::ParseParams() {
  // Control thread, before the object has a patcher.
  declaration_ = parameterDeclaration();
  if (dataName.size() > patcherImplementation::MAX_SLOT_NAME_LENGTH) {
    // .r's rule (issue #922): the bus would cut the address short.
    INTERNAL::LogImpl().emit(
        E_ERROR, std::string("patcher: ") + Type() + " name \"" + dataName + "\" is longer than " +
                     std::to_string(patcherImplementation::MAX_SLOT_NAME_LENGTH) +
                     " characters; ignored");
    dataName.clear();
    return;
  }
  if (defaultArg_.empty()) return; // only a name: it follows

  parameterDeclaration& d = declaration_;
  if (!ReadNumericToken(defaultArg_, d.defaultValue) || !ReadNumericToken(minimumArg_, d.minimum) ||
      !ReadNumericToken(maximumArg_, d.maximum)) {
    INTERNAL::LogImpl().emit(E_ERROR, std::string("patcher: ") + Type() + " " + dataName +
                                          " needs a default, a minimum and a maximum; it declares "
                                          "nothing");
    d = parameterDeclaration();
    return;
  }
  if (d.minimum > d.maximum) std::swap(d.minimum, d.maximum);
  d.defaultValue = std::min(std::max(d.defaultValue, d.minimum), d.maximum);
  d.rampMs = parameterCell::DEFAULT_RAMP_MS;
  // The ramp is a number and the unit is not, so either can be left out. A
  // .param has no ramp, and drops the number.
  for (const std::string* arg : {&unitArg_, &rampArg_}) {
    if (arg->empty()) continue;
    float number = 0.f;
    if (ReadNumericToken(*arg, number)) {
      if (IsDSPObject()) d.rampMs = std::min(std::max(number, 0.f), MAX_RAMP_MS);
    } else {
      d.unit = *arg;
    }
  }
  d.valid = true;
}

void parameterObject::DeclaredBy(const parameterDeclaration& other) {
  const parameterDeclaration& d = declaration_;
  if (reported_ || (d.defaultValue == other.defaultValue && d.minimum == other.minimum &&
                    d.maximum == other.maximum && d.unit == other.unit))
    return;
  reported_ = true;
  INTERNAL::LogImpl().emit(E_WARNING, std::string("patcher: ") + Type() + " " + dataName +
                                          " is declared twice; the first one counts");
}

void parameterObject::SetParent(pObject* newParent) {
  pObject::SetParent(newParent);
  if (newParent == nullptr || dataName.empty()) return;
  cell_ = static_cast<patcherImplementation*>(newParent)->ParameterCell(dataName);
}

void parameterObject::Written(YSE::THREAD thread) {
  auto* p = static_cast<patcherImplementation*>(parent);
  if (p != nullptr && p->SendParameter(*cell_, thread)) return;
  SendNow(thread);
}

void parameterObject::SetBang(int /*inlet*/, YSE::THREAD thread) {
  SendNow(thread);
}

void parameterObject::SetInt(int value, int inlet, YSE::THREAD thread) {
  SetFloat(static_cast<float>(value), inlet, thread);
}

void parameterObject::SetFloat(float value, int /*inlet*/, YSE::THREAD thread) {
  if (cell_->Set(value)) Written(thread);
}

void parameterObject::SetList(const std::string& value, int inlet, YSE::THREAD thread) {
  float number = 0.f;
  if (ReadNumericToken(value, number)) SetFloat(number, inlet, thread);
}

// ─── .param ───────────────────────────────────────────────────────────────────

gParam::gParam() : parameterObject(false) {
  Shape(false);
  ADD_OUT_FLOAT;

  ADD_DESCRIPTION("Declares a parameter of the patch that the host can list and set by name, and "
                  "sends its value when the patch has loaded and each time it is set.");
  ADD_CATEGORY(pCategory::IO);
  OUTLET_DOC(0, "out", "The value of the parameter, as a float.", "min to max");
}

void gParam::SetParent(pObject* newParent) {
  parameterObject::SetParent(newParent);
  // An object added to a patch that plays has nothing to send until the next
  // write: it has no cords yet.
  joinedDeclared_ = Cell().Declared();
  sent_.store(Cell().Load().count, std::memory_order_relaxed);
}

void gParam::JoinVoice(polyVoice* /*voice*/) {
  inVoice_ = true;
  sent_.store(OWED, std::memory_order_relaxed);
}

void gParam::Succeed(const gParam& old) {
  const bool same = &old.Cell() == &Cell() && joinedDeclared_;
  // The old one has sent the value, so a synth voice need not (issue #1577).
  if (same) StartAs(old.StartsAs());
  sent_.store(same ? old.sent_.load(std::memory_order_relaxed) : OWED, std::memory_order_relaxed);
}

void gParam::Loadbang(YSE::THREAD thread) {
  // A voice can have rendered, and sent it, between the publish and this.
  if (inVoice_ && sent_.load(std::memory_order_relaxed) != OWED) return;
  SendNow(thread);
}

bool gParam::HasNew() const {
  return sent_.load(std::memory_order_relaxed) != Cell().Load().count && Cell().Declared();
}

void gParam::SendIfNew(YSE::THREAD thread) {
  const parameterCell::state now = Cell().Load();
  if (sent_.load(std::memory_order_relaxed) == now.count || !Cell().Declared()) return;
  sent_.store(now.count, std::memory_order_relaxed);
  const messageEventScope event;
  // The write came earlier, maybe from another thread.
  const voiceSource::causing by(Starting(now.cause));
  outputs[0].SendFloat(now.value, thread);
}

void gParam::SendNow(YSE::THREAD thread) {
  if (!Cell().Declared()) return;
  const parameterCell::state now = Cell().Load();
  sent_.store(now.count, std::memory_order_relaxed);
  {
    const messageEventScope event;
    const voiceSource::causing by(Starting(voiceSource::Cause()));
    outputs[0].SendFloat(now.value, thread);
  }
  // A block may have sent a newer value while this was on its way. Have the
  // next one send again, or the cords would be left with the older.
  if (Cell().Load().count != now.count) sent_.store(OWED, std::memory_order_relaxed);
}
