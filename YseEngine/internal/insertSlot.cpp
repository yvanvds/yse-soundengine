/*
  ==============================================================================

    insertSlot.cpp
    The insert chain of a sound or channel, as its owner set it (issue #1632).

  ==============================================================================
*/

#include "insertSlot.h"
#include "../dsp/dspObject.hpp"

#include <mutex>

YSE::INTERNAL::insertSlot::~insertSlot() {
  attach(nullptr);
}

void YSE::INTERNAL::insertSlot::attach(DSP::dspObject* head) {
  const std::scoped_lock lock(DSP::dspObject::setupMutex());
  if (chain != nullptr) chain->slot = nullptr;
  chain = head;
  if (chain == nullptr) return;
  // It moves: an object has one owner.
  if (chain->slot != nullptr) chain->slot->chain = nullptr;
  chain->slot = this;
  if (width > 0) chain->prepareChain(width);
}

void YSE::INTERNAL::insertSlot::channels(UInt count) {
  const std::scoped_lock lock(DSP::dspObject::setupMutex());
  if (count <= width) return;
  width = count;
  if (chain != nullptr) chain->prepareChain(width);
}
