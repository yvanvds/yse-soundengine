/*
  ==============================================================================

    synthReleaseQueue.cpp
    Synths an audio-thread producer has let go of (issue #1442).

  ==============================================================================
*/

#include "synthReleaseQueue.h"

#include "../implementations/logImplementation.h"
#include "synthImplementation.h"
#include "synthInterface.hpp"
#include "synthManager.h"

YSE::SYNTH::releaseQueue::releaseQueue() {
  for (auto& entry : entries)
    entry.store(nullptr, std::memory_order_relaxed);
}

bool YSE::SYNTH::releaseQueue::post(const interfaceObject& target) {
  implementationObject* impl = target.pimpl;
  if (impl == nullptr) return false;
  // Taken before the audio thread can see the entry, so its drop in letGo()
  // always follows this.
  impl->retainPlayer();
  for (auto& entry : entries) {
    implementationObject* expected = nullptr;
    if (entry.compare_exchange_strong(expected, impl, std::memory_order_seq_cst)) return true;
  }
  impl->releasePlayer();
  INTERNAL::LogImpl().emit(E_WARNING,
                           "SYNTH: release queue full, a disconnected synth keeps its notes");
  return false;
}

void YSE::SYNTH::releaseQueue::letGo(implementationObject& impl) {
  impl.releasePlayer();
  Manager().requestDeletePass();
}
