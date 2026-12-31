#include "openEvent.h"

#include "inlet.h"

using namespace YSE::PATCHER;

namespace {
  // The place of the event that this thread is in, or of the message that it carries out.
  // Constant-initialised, on the RT-safety terms of the event id in inlet.cpp.
  thread_local openEvent* tOpen = nullptr;

  openEvent places[openEvent::COUNT];
} // namespace

openEvent* openEvent::Hold() {
  const std::uint64_t event = CurrentMessageEvent();
  if (event == 0 || tOpen != nullptr) return tOpen;
  for (openEvent& place : places) {
    std::uint64_t free = 0;
    if (place.event_.load(std::memory_order_relaxed) != 0) continue;
    if (!place.event_.compare_exchange_strong(free, event, std::memory_order_acq_rel,
                                              std::memory_order_relaxed))
      continue;
    place.holders_.store(1, std::memory_order_relaxed);
    tOpen = &place;
    break;
  }
  return tOpen;
}

openEvent* openEvent::Current() {
  return tOpen;
}

openEvent* openEvent::Share() {
  if (tOpen != nullptr) tOpen->holders_.fetch_add(1, std::memory_order_relaxed);
  return tOpen;
}

void openEvent::Release() {
  if (holders_.fetch_sub(1, std::memory_order_acq_rel) == 1)
    event_.store(0, std::memory_order_release);
}

void openEvent::Over() {
  if (tOpen == nullptr) return;
  tOpen->Release();
  tOpen = nullptr;
}

openEvent::carried::carried(openEvent* shared, bool own) : outer_(tOpen), own_(own) {
  tOpen = shared;
}

openEvent::carried::~carried() {
  openEvent* const mine = tOpen;
  tOpen = outer_;
  if (mine == nullptr) return;
  // A message that the thread left itself can be the first one that needed a place. The rest
  // of the event then goes on with it.
  if (own_ && outer_ == nullptr)
    tOpen = mine;
  else
    mine->Release();
}
