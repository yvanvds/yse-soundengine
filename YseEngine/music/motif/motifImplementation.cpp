/*
  ==============================================================================

    motifImplementation.cpp
    Created: 14 Apr 2015 6:19:01pm
    Author:  yvan

  ==============================================================================
*/

#include "motif.hpp"
#include "../../internalHeaders.h"

YSE::MOTIF::implementationObject::implementationObject(motif* head)
  : head(head), length(0.f), validPitches(nullptr) {}

YSE::MOTIF::implementationObject::~implementationObject() {
  if (head.load() != nullptr) {
    head.load()->pimpl = nullptr;
  }
}

bool YSE::MOTIF::implementationObject::update() {
  // The interface first: once it is gone, nothing calls retain() or sends a
  // message any more, so sync() reads the last one.
  const bool orphaned = head.load() == nullptr;
  sync();
  if (!orphaned || users.load(std::memory_order_acquire) > 0) return true;

  if (validPitches != nullptr) {
    validPitches->release();
    validPitches = nullptr;
  }
  return false;
}

void YSE::MOTIF::implementationObject::sync() {
  notes.take();
  messageObject message;
  while (messages.try_pop(message)) {
    parseMessage(message);
  }
}

void YSE::MOTIF::implementationObject::removeInterface() {
  head.store(nullptr);
}

void YSE::MOTIF::implementationObject::parseMessage(const messageObject& message) {
  switch (message.ID) {
  case LENGTH:
    length = message.floatValue;
    break;
  case FIRST_PITCH:
    // The scale comes with a reference on it.
    if (validPitches != nullptr) validPitches->release();
    validPitches = static_cast<SCALE::implementationObject*>(message.ptr);
    validPitches->sync();
    break;
  }
}

const YSE::MUSIC::pNote& YSE::MOTIF::implementationObject::getNote(UInt pos) const {
  return notes.get()[pos];
}

YSE::SCALE::implementationObject* YSE::MOTIF::implementationObject::getValidPitches() {
  return validPitches;
}
