#include "textTurns.h"

#include <cstring>

using namespace YSE::PATCHER;

namespace {

  // Zero from the start: no constructor to run, and a place takes no memory until it is used.
  waitingText places[waitingText::COUNT];

  // Whether each of them is taken. Apart from the places, so that a search stays in a few
  // cache lines.
  std::atomic<bool> taken[waitingText::COUNT];

} // namespace

waitingText* waitingText::Keep(const textMessage& message) {
  if (message.length > CAPACITY) return nullptr;
  for (std::size_t i = 0; i < COUNT; i++) {
    if (taken[i].load(std::memory_order_relaxed)) continue;
    if (taken[i].exchange(true, std::memory_order_acquire)) continue;
    waitingText& place = places[i];
    place.message_ = message;
    place.message_.text = place.text_;
    place.message_.whole = nullptr;
    place.cause_ = voiceSource::Cause();
    if (message.length != 0) std::memcpy(place.text_, message.text, message.length);
    return &place;
  }
  return nullptr;
}

void waitingText::Release() {
  taken[this - places].store(false, std::memory_order_release);
}
