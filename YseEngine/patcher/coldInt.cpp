#include "coldInt.h"

#include "inlet.h"
#include <algorithm>
#include <cstring>

using namespace YSE::PATCHER;

namespace {
  // What this thread stored last, and what counts instead while it carries out a message of
  // another one. Constant-initialised, on the RT-safety terms of the event id in inlet.cpp.
  thread_local storedInts tOwn = {};
  thread_local storedInts* tCarried = nullptr;

  storedInts& Stored() {
    return tCarried != nullptr ? *tCarried : tOwn;
  }

  std::size_t Filled(const storedInts& stored) {
    return std::min(stored.total, storedInts::COUNT);
  }

  void Add(storedInts& stored, const storedInts::one& what) {
    stored.all[stored.total % storedInts::COUNT] = what;
    stored.total++;
  }

  // What was stored at @p where in @p event, or null.
  storedInts::one* Find(storedInts& stored, const void* where, std::uint64_t event) {
    // The newest first, and not further than this event: ids only go up here, as a message of
    // another event is carried out with values of its own (`carriedInts`). So most messages end
    // at the first one, for an operand is seldom set again.
    for (std::size_t back = 1; back <= Filled(stored); back++) {
      storedInts::one& one = stored.all[(stored.total - back) % storedInts::COUNT];
      if (one.event < event) break;
      if (one.event == event && one.where == where) return &one;
    }
    return nullptr;
  }

  // One place for each inlet in an event. Otherwise an event that stores in one inlet again and
  // again, as a loop over the bytes of a dump does, pushes out what it stored in another one
  // (issue #1715).
  void Put(storedInts& stored, const storedInts::one& what) {
    if (storedInts::one* const before = Find(stored, what.where, what.event))
      *before = what;
    else
      Add(stored, what);
  }

  // What a cold inlet does with the numbers of its event. Outside of one there is nothing to keep.
  void Remember(const void* where, int value, bool real = false, bool none = false) {
    const std::uint64_t event = CurrentMessageEvent();
    if (event != 0) Put(Stored(), {where, event, value, false, real, none});
  }
  const storedInts::one* Recall(const void* where) {
    const std::uint64_t event = CurrentMessageEvent();
    return event == 0 ? nullptr : Find(Stored(), where, event);
  }

  int BitsOf(float value) {
    int bits = 0;
    static_assert(sizeof bits == sizeof value);
    std::memcpy(&bits, &value, sizeof bits);
    return bits;
  }
  float FloatOf(int bits) {
    float value = 0.f;
    std::memcpy(&value, &bits, sizeof value);
    return value;
  }

  // Zero from the start: no constructor to run, and a place takes no memory until it is used.
  waitingInts places[waitingInts::COUNT];

  // Whether each of them is taken. Apart from the places, so that a search stays in a few
  // cache lines.
  std::atomic<bool> taken[waitingInts::COUNT];
} // namespace

void coldInt::Set(int value) {
  last_.store(value, std::memory_order_relaxed);
  Remember(this, value);
}

int coldInt::Get() const {
  if (const storedInts::one* const stored = Recall(this)) return stored->value;
  return last_.load(std::memory_order_relaxed);
}

void coldFloat::Set(float value) {
  last_.store(value, std::memory_order_relaxed);
  Remember(this, BitsOf(value));
}

float coldFloat::Get() const {
  if (const storedInts::one* const stored = Recall(this)) return FloatOf(stored->value);
  return last_.load(std::memory_order_relaxed);
}

namespace {
  constexpr std::uint64_t REAL = std::uint64_t{1} << 32;
}

void coldNumber::Set(int value) {
  last_.store(static_cast<std::uint32_t>(value), std::memory_order_relaxed);
  Remember(this, value);
}

void coldNumber::Set(float value) {
  const int bits = BitsOf(value);
  last_.store(REAL | static_cast<std::uint32_t>(bits), std::memory_order_relaxed);
  Remember(this, bits, true);
}

bool coldNumber::Get(int& whole, float& real) const {
  int bits = 0;
  bool isReal = false;
  if (const storedInts::one* const stored = Recall(this)) {
    bits = stored->value;
    isReal = stored->real;
  } else {
    const std::uint64_t last = last_.load(std::memory_order_relaxed);
    bits = static_cast<int>(static_cast<std::uint32_t>(last));
    isReal = (last & REAL) != 0;
  }
  if (isReal)
    real = FloatOf(bits);
  else
    whole = bits;
  return isReal;
}

void coldRow::Set(const void* row, std::size_t inlet, int number) {
  Remember(static_cast<const char*>(row) + inlet, number);
}

void coldRow::Set(const void* row, std::size_t inlet, float number) {
  Remember(static_cast<const char*>(row) + inlet, BitsOf(number), true);
}

void coldRow::SetNone(const void* row, std::size_t inlet) {
  const void* const where = static_cast<const char*>(row) + inlet;
  // Without a number there is nothing to take back, and then this takes no place of one. A
  // message that waited can't tell: its own thread can have a number, and gets this afterwards.
  if (tCarried != nullptr || Recall(where) != nullptr) Remember(where, 0, false, true);
}

float coldRow::value::Real() const {
  return FloatOf(number);
}

std::size_t coldRow::Get(const void* row, std::size_t count, value* values) {
  const std::uint64_t event = CurrentMessageEvent();
  if (event == 0) return 0;
  const storedInts& stored = Stored();
  const auto first = reinterpret_cast<std::uintptr_t>(row);
  std::size_t found = 0;
  for (std::size_t i = 0; i < Filled(stored); i++) {
    const storedInts::one& one = stored.all[i];
    const std::size_t inlet = reinterpret_cast<std::uintptr_t>(one.where) - first;
    if (one.event == event && inlet < count && !one.none)
      values[found++] = {inlet, one.value, one.real};
  }
  return found;
}

bool coldRow::Get(const void* row, std::size_t inlet, int& number) {
  const storedInts::one* const stored = Recall(static_cast<const char*>(row) + inlet);
  if (stored == nullptr || stored->none) return false;
  number = stored->value;
  return true;
}

waitingInts* waitingInts::Claim() {
  for (std::size_t i = 0; i < COUNT; i++) {
    if (taken[i].load(std::memory_order_relaxed)) continue;
    if (taken[i].exchange(true, std::memory_order_acquire)) continue;
    places[i].ints_.total = 0;
    places[i].open_ = openEvent::Share();
    return &places[i];
  }
  return nullptr;
}

waitingInts* waitingInts::Keep() {
  const std::uint64_t event = CurrentMessageEvent();
  if (event == 0) return nullptr;
  const storedInts& stored = Stored();
  // Most messages have nothing to take along, so not before there is something.
  waitingInts* place = openEvent::Current() != nullptr ? Claim() : nullptr;
  for (std::size_t back = Filled(stored); back > 0; back--) {
    const storedInts::one& one = stored.all[(stored.total - back) % storedInts::COUNT];
    if (one.event != event || one.none) continue;
    if (place == nullptr) place = Claim();
    if (place == nullptr) return nullptr;
    Add(place->ints_, {one.where, one.event, one.value, true, one.real, false});
  }
  return place;
}

void waitingInts::Release() {
  if (open_ != nullptr) open_->Release();
  Free();
}

void waitingInts::Free() {
  taken[this - places].store(false, std::memory_order_release);
}

carriedInts::carriedInts(waitingInts* waited, std::uint64_t event)
  : outer_(tCarried),
    own_(event == CurrentMessageEvent()),
    open_(waited != nullptr ? waited->open_ : nullptr, own_) {
  ints_.total = 0;
  if (waited != nullptr) {
    for (std::size_t i = 0; i < waited->ints_.total; i++)
      Add(ints_, waited->ints_.all[i]);
    waited->Free();
  }
  tCarried = &ints_;
}

carriedInts::~carriedInts() {
  tCarried = outer_;
  if (!own_) return;
  for (std::size_t back = Filled(ints_); back > 0; back--) {
    const storedInts::one& one = ints_.all[(ints_.total - back) % storedInts::COUNT];
    if (!one.brought) Put(Stored(), one);
  }
}
