/*
  ==============================================================================

    insertSlot.cpp
    The insert chain of a sound or channel (issues #1632, #1636).

  ==============================================================================
*/

#include "insertSlot.h"
#include "../dsp/dspObject.hpp"

#include <mutex>
#include <thread>

YSE::INTERNAL::insertSlot::~insertSlot() {
  attach(nullptr);
}

void YSE::INTERNAL::insertSlot::attach(DSP::dspObject* head) {
  const std::scoped_lock lock(DSP::dspObject::setupMutex());
  if (chain == head) return;
  if (head != nullptr) {
    // Before a block can run it here, which is at once if it replaces another.
    if (width > 0) head->prepareChain(width);
    // It moves: an object has one owner.
    if (head->slot != nullptr) head->slot->set(nullptr);
  }
  set(head);
}

void YSE::INTERNAL::insertSlot::set(DSP::dspObject* head) {
  DSP::dspObject* const old = chain.exchange(head);
  if (head != nullptr) head->slot = this;
  if (old == nullptr) return;
  old->slot = nullptr;
  // A block that is under way can have the old chain, a later one cannot.
  const UInt now = uses;
  if (now % 2 == 0) return;
  while (uses == now)
    std::this_thread::yield();
}

void YSE::INTERNAL::insertSlot::channels(UInt count) {
  const std::scoped_lock lock(DSP::dspObject::setupMutex());
  if (count <= width) return;
  width = count;
  if (DSP::dspObject* const head = chain) head->prepareChain(width);
}

YSE::INTERNAL::insertSlot* YSE::INTERNAL::insertSlot::of(const DSP::dspObject& head) {
  const std::scoped_lock lock(DSP::dspObject::setupMutex());
  return head.slot;
}

void YSE::INTERNAL::insertSlot::sync() {
  synced = chain != nullptr;
}

void YSE::INTERNAL::insertSlot::process(MULTICHANNELBUFFER& buffer) {
  if (!synced) return;
  // Sequentially consistent, as is all of this: see the class comment.
  ++uses;
  for (DSP::dspObject* object = chain; object != nullptr; object = object->link())
    if (!object->bypass()) object->process(buffer);
  ++uses;
}
