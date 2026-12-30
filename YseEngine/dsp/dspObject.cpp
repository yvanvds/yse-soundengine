/*
  ==============================================================================

    source.cpp
    Created: 31 Jan 2014 2:53:05pm
    Author:  yvan

  ==============================================================================
*/

#include "dspObject.hpp"
#include "../internal/insertSlot.h"
#include <algorithm>

YSE::DSP::dspSourceObject::dspSourceObject(Int buffers) {
  samples.resize(buffers);
}

std::recursive_mutex& YSE::DSP::dspObject::setupMutex() {
  // Never destroyed: a static object can be destroyed after it.
  static auto* const m = new std::recursive_mutex;
  return *m;
}

void YSE::DSP::dspObject::prepare(UInt /*channels*/) {
  createIfNeeded();
}

void YSE::DSP::dspObject::prepareChain(UInt channels) {
  for (dspObject* object = this; object != nullptr; object = object->next) {
    object->prepare(channels);
    object->preparedFor = std::max(object->preparedFor, channels);
  }
}

void YSE::DSP::dspObject::link(YSE::DSP::dspObject& next) {
  const std::scoped_lock lock(setupMutex());
  // Before the audio thread can reach it, if this chain plays (#1632).
  if (preparedFor > 0) {
    next.prepare(preparedFor);
    next.preparedFor = std::max(next.preparedFor, preparedFor);
  }
  next.next = this->next;
  next.previous = this;
  if (next.next) next.next->previous = &next;
  this->next = &next;
}

YSE::DSP::dspObject* YSE::DSP::dspObject::link() {
  return this->next;
}

void YSE::DSP::dspObject::unlink() {
  // Detach the forward edge only (#391): clear our next pointer and the
  // detached neighbour's previous back-pointer. A chain that is attached stays
  // attached.
  const std::scoped_lock lock(setupMutex());
  if (next != nullptr) {
    next->previous = nullptr;
    next = nullptr;
  }
}

YSE::DSP::dspObject::dspObject()
  : next(nullptr),
    previous(nullptr),
    slot(nullptr),
    preparedFor(0),
    _bypass(false),
    _needsCreate(true),
    _impact(1.f),
    lfoTaken(false),
    _lfoType(LFO_NONE),
    _lfoFrequency(0.f) {
  lfoOsc.reset(new lfo);
  invertedImpact.reset(new inverter);
}

YSE::DSP::dspObject::~dspObject() {
  const std::scoped_lock lock(setupMutex());
  if (previous != nullptr) previous->next = next;
  if (next != nullptr) next->previous = previous;
  if (slot != nullptr) slot->set(nullptr);
}

void YSE::DSP::dspObject::createIfNeeded() {
  if (_needsCreate) {
    create();
    _needsCreate = false;
  }
}

void YSE::DSP::dspObject::calculateImpact(buffer& in, buffer& filtered, std::size_t channel) {
  // The LFO moves on once for all channels (#1642). The gains are of no use for a
  // block of another length.
  const bool fits = wetImpact.getLength() == in.getLength();
  if (channel == 0 || lfoTaken || !fits) {
    // Not twice in a block: getLFO() can have taken it (#1655).
    if (!lfoTaken || !fits) wetImpact = (*lfoOsc)(_lfoType, _lfoFrequency, in.getLength());
    lfoTaken = false;
    wetImpact *= _impact;
    dryImpact = (*invertedImpact)(wetImpact, true);
  }
  in *= dryImpact;
  filtered *= wetImpact;
  in += filtered;
}

YSE::DSP::buffer& YSE::DSP::dspObject::getLFO(UInt length) {
  buffer& block = (*lfoOsc)(_lfoType, _lfoFrequency, length);
  // A copy for the mix, as the caller may change the block.
  wetImpact = block;
  lfoTaken = true;
  return block;
}