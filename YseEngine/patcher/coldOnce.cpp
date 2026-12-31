#include "coldOnce.h"

#include "inlet.h"
#include "openEvent.h"
#include <atomic>

using namespace YSE::PATCHER;

struct YSE::PATCHER::storedOnce {
  std::uint64_t event;
  const openEvent* open;
  storedOnce* next;
  int value;
};

namespace {
  constexpr std::size_t COUNT = openEvent::COUNT;

  storedOnce places[COUNT];

  // Whether each of them is taken.
  std::atomic<bool> taken[COUNT];

  storedOnce* Claim() {
    for (std::size_t i = 0; i < COUNT; i++) {
      if (taken[i].load(std::memory_order_relaxed)) continue;
      if (!taken[i].exchange(true, std::memory_order_acquire)) return &places[i];
    }
    return nullptr;
  }

  void Free(const storedOnce* place) {
    taken[place - places].store(false, std::memory_order_release);
  }
} // namespace

coldOnce::~coldOnce() {
  while (first_ != nullptr) {
    const storedOnce* const one = first_;
    first_ = one->next;
    Free(one);
  }
}

void coldOnce::Set(int value) {
  Settle();
  const std::uint64_t event = CurrentMessageEvent();
  const openEvent* const open = openEvent::Current();
  storedOnce** end = &first_;
  for (; *end != nullptr; end = &(*end)->next) {
    storedOnce* const one = *end;
    if (one->event != event) continue;
    one->value = value;
    if (open != nullptr) one->open = open;
    return;
  }
  storedOnce* const place = open != nullptr ? Claim() : nullptr;
  if (place == nullptr) {
    last_ = value;
    waits_ = true;
    return;
  }
  *place = {event, open, nullptr, value};
  *end = place;
}

bool coldOnce::Take(int& value) {
  const storedOnce* const own = Unlink(CurrentMessageEvent());
  Settle();
  if (own == nullptr && !waits_) return false;
  value = own != nullptr ? own->value : last_;
  if (own != nullptr) Free(own);
  waits_ = false;
  return true;
}

void coldOnce::Clear() {
  int ignored = 0;
  Take(ignored);
}

bool coldOnce::Waits(int& value) const {
  value = last_;
  for (const storedOnce* one = first_; one != nullptr; one = one->next)
    value = one->value;
  return waits_ || first_ != nullptr;
}

void coldOnce::Settle() {
  storedOnce** at = &first_;
  while (*at != nullptr) {
    storedOnce* const one = *at;
    if (one->open->GoesOn(one->event)) {
      at = &one->next;
      continue;
    }
    last_ = one->value;
    waits_ = true;
    *at = one->next;
    Free(one);
  }
}

storedOnce* coldOnce::Unlink(std::uint64_t event) {
  for (storedOnce** at = &first_; *at != nullptr; at = &(*at)->next) {
    storedOnce* const one = *at;
    if (one->event != event) continue;
    *at = one->next;
    return one;
  }
  return nullptr;
}
