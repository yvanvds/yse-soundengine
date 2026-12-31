#include "coldInt.h"

#include "inlet.h"
#include <algorithm>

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
    // The newest first.
    for (std::size_t back = 1; back <= Filled(stored); back++) {
      storedInts::one& one = stored.all[(stored.total - back) % storedInts::COUNT];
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

  // Zero from the start: no constructor to run, and a place takes no memory until it is used.
  waitingInts places[waitingInts::COUNT];

  // Whether each of them is taken. Apart from the places, so that a search stays in a few
  // cache lines.
  std::atomic<bool> taken[waitingInts::COUNT];
} // namespace

void coldInt::Set(int value) {
  last_.store(value, std::memory_order_relaxed);
  const std::uint64_t event = CurrentMessageEvent();
  if (event != 0) Put(Stored(), {this, event, value, false});
}

int coldInt::Get() const {
  const std::uint64_t event = CurrentMessageEvent();
  if (event != 0) {
    if (const storedInts::one* const stored = Find(Stored(), this, event)) return stored->value;
  }
  return last_.load(std::memory_order_relaxed);
}

void coldRow::Set(const void* row, std::size_t inlet, int number) {
  const std::uint64_t event = CurrentMessageEvent();
  if (event != 0) Put(Stored(), {static_cast<const char*>(row) + inlet, event, number, false});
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
    if (one.event == event && inlet < count) values[found++] = {inlet, one.value};
  }
  return found;
}

bool coldRow::Get(const void* row, std::size_t inlet, int& number) {
  const std::uint64_t event = CurrentMessageEvent();
  if (event == 0) return false;
  const storedInts::one* const stored =
      Find(Stored(), static_cast<const char*>(row) + inlet, event);
  if (stored == nullptr) return false;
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
    if (one.event != event) continue;
    if (place == nullptr) place = Claim();
    if (place == nullptr) return nullptr;
    Add(place->ints_, {one.where, one.event, one.value, true});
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
