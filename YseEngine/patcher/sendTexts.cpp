#include "sendTexts.h"

#include "outlet.h"

using namespace YSE::PATCHER;

namespace {
  // How many texts this thread has, of all sets together. Constant-initialised, on the
  // RT-safety terms of the send depth in outlet.cpp.
  thread_local std::size_t tHeld = 0;
} // namespace

sendTexts::Text* sendTexts::Take() {
  if (tHeld < PER_THREAD) {
    for (Text& text : texts_) {
      if (text.taken.load(std::memory_order_relaxed)) continue;
      if (text.taken.exchange(true, std::memory_order_acquire)) continue;
      tHeld++;
      return &text;
    }
  }
  CountUnsent();
  return nullptr;
}

void sendTexts::Give(Text& text) {
  tHeld--;
  text.taken.store(false, std::memory_order_release);
}
