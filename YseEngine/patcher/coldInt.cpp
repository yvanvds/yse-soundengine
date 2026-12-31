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
  storedInts::one* Find(storedInts& stored, const coldInt* where, std::uint64_t event) {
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

waitingInts* waitingInts::Keep() {
  const std::uint64_t event = CurrentMessageEvent();
  if (event == 0) return nullptr;
  const storedInts& stored = Stored();
  waitingInts* place = nullptr;
  for (std::size_t back = Filled(stored); back > 0; back--) {
    const storedInts::one& one = stored.all[(stored.total - back) % storedInts::COUNT];
    if (one.event != event) continue;
    // Most messages have nothing to take along, so not before there is something.
    for (std::size_t i = 0; place == nullptr && i < COUNT; i++) {
      if (taken[i].load(std::memory_order_relaxed)) continue;
      if (taken[i].exchange(true, std::memory_order_acquire)) continue;
      place = &places[i];
      place->ints_.total = 0;
    }
    if (place == nullptr) return nullptr;
    Add(place->ints_, {one.where, one.event, one.value, true});
  }
  return place;
}

void waitingInts::Release() {
  taken[this - places].store(false, std::memory_order_release);
}

carriedInts::carriedInts(waitingInts* waited, std::uint64_t event)
  : outer_(tCarried), own_(event == CurrentMessageEvent()) {
  ints_.total = 0;
  if (waited != nullptr) {
    for (std::size_t i = 0; i < waited->ints_.total; i++)
      Add(ints_, waited->ints_.all[i]);
    waited->Release();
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
