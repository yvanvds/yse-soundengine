#include "textTurns.h"
#include "inlet.h"
#include "pObject.h"
#include "patcherImplementation.h"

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
    if (message.length != 0) std::memcpy(place.text_, message.text, message.length);
    return &place;
  }
  return nullptr;
}

void waitingText::Release() {
  taken[this - places].store(false, std::memory_order_release);
}

bool textTurns::Again(pObject& object, int step) {
  // Only what is carried out here can wait, and not what the control thread does to an object
  // while it makes or renames it.
  if (!turns_.Nested() || attempt_ == nullptr) return false;
  if (attempt_->again) return true;
  // An object that was never added to its patcher is not in the graph, so nobody comes for it.
  auto* const patcher = static_cast<patcherImplementation*>(object.Parent());
  if (patcher == nullptr || !object.UsesStore() || object.NumInputs() == 0 ||
      object.GetInlet(0)->GraphId() < 0) {
    return false;
  }
  waitingText* const place = attempt_->place != nullptr ? attempt_->place : Keep(attempt_->message);
  if (place == nullptr) return false;
  place->SetStep(step);
  attempt_->again = true;
  keepsBack_ = true;
  turns_.PutBack(place);
  // After it sleeps: whoever sees this has to find it.
  patcher->ResumeSoon();
  return true;
}
