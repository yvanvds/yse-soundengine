/*
  ==============================================================================

    scaleImplementation.cpp
    Created: 14 Apr 2015 2:54:18pm
    Author:  yvan

  ==============================================================================
*/

#include "scale.hpp"
#include "../../internalHeaders.h"
#include <algorithm>

YSE::SCALE::implementationObject::implementationObject(scale* head) : head(head) {}

YSE::SCALE::implementationObject::~implementationObject() {
  if (head.load() != nullptr) {
    head.load()->pimpl = nullptr;
  }
}

bool YSE::SCALE::implementationObject::update() {
  // The interface first: once it is gone, nothing calls retain() any more.
  const bool orphaned = head.load() == nullptr;
  sync();
  return !orphaned || users.load(std::memory_order_acquire) > 0;
}

void YSE::SCALE::implementationObject::removeInterface() {
  head.store(nullptr);
}

Flt YSE::SCALE::implementationObject::getNearest(Flt pitch) const {
  const std::vector<Flt>& pitches = this->pitches.get();

  // Empty scale has no nearest pitch — return the query unchanged.
  if (pitches.empty()) return pitch;

  std::vector<Flt>::const_iterator low, high;
  high = std::lower_bound(pitches.begin(), pitches.end(), pitch);

  // Query is strictly above the highest pitch — snap to the last entry.
  if (high == pitches.end()) return pitches.back();

  // lower bound might be equal to pitch, in which case we just return pitch
  if (*high == pitch) return pitch;

  // if this points to the first element, return this value
  if (high == pitches.begin()) return *high;

  // if not, find the pitch below
  low = high;
  low--;
  return (pitch - *low < *high - pitch) ? *low : *high;
}

UInt YSE::SCALE::implementationObject::size() const {
  return static_cast<UInt>(pitches.get().size());
}
