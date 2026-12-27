/*
  ==============================================================================

    motifInterface.cpp
    Created: 14 Apr 2015 6:18:45pm
    Author:  yvan

  ==============================================================================
*/

#include "../../internalHeaders.h"
#include "motifInterface.hpp"
#include <algorithm>
#include <utility>

Bool noteCompare(const YSE::MUSIC::pNote& a, const YSE::MUSIC::pNote& b) {
  return a.getPosition() < b.getPosition();
}

YSE::motif::motif() : length(0) {
  pimpl = MOTIF::Manager().addImplementation(this);
}

YSE::motif::~motif() {
  // Null when the managers went first, at the end of the process.
  if (pimpl != nullptr) pimpl->removeInterface();
}

YSE::motif& YSE::motif::add(const MUSIC::pNote& note) {
  notes.emplace_back(note);
  sort();
  publish();
  return *this;
}

void YSE::motif::sort() {
  std::sort(notes.begin(), notes.end(), noteCompare);
}

void YSE::motif::publish() {
  std::vector<MUSIC::pNote> sorted(notes);
  // operator[] can have moved a note since the last sort().
  std::sort(sorted.begin(), sorted.end(), noteCompare);
  pimpl->publish(std::move(sorted));
}

YSE::motif& YSE::motif::clear() {
  notes.clear();
  publish();
  return *this;
}

YSE::motif& YSE::motif::setLength(Flt length) {
  this->length = length;

  MOTIF::messageObject m;
  m.ID = MOTIF::LENGTH;
  m.floatValue = length;
  pimpl->sendMessage(m);

  return *this;
}

YSE::motif& YSE::motif::setLength() {
  if (notes.empty()) {
    length = 0;
  } else {
    length = notes.back().getPosition() + notes.back().getLength();
  }

  MOTIF::messageObject m;
  m.ID = MOTIF::LENGTH;
  m.floatValue = length;
  pimpl->sendMessage(m);

  return *this;
}

YSE::motif& YSE::motif::transpose(Flt pitch) {
  FOREACH(notes) {
    notes[i].setPitch(notes[i].getPitch() + pitch);
  }

  publish();
  return *this;
}

YSE::motif& YSE::motif::setFirstPitch(const scale& validPitches) {
  validPitches.pimpl->retain(); // the motif lets go of it
  MOTIF::messageObject m;
  m.ID = MOTIF::FIRST_PITCH;
  m.ptr = validPitches.pimpl;
  pimpl->sendMessage(m);
  return *this;
}

YSE::MUSIC::pNote& YSE::motif::operator[](UInt pos) {
  return notes[pos];
}