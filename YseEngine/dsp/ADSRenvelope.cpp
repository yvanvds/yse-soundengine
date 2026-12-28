/*
  ==============================================================================

    ADSRenvelope.cpp
    Created: 26 Jul 2015 3:25:02pm
    Author:  yvan

  ==============================================================================
*/

#include "ADSRenvelope.hpp"
#include "sample_functions.hpp"
#include <algorithm>
#include <cmath>

void YSE::DSP::ADSRenvelope::addPoint(const breakPoint& point) {
  breakPoints.emplace_back(point);
}

void YSE::DSP::ADSRenvelope::generate() {
  if (breakPoints.size() < 2) return;
  loopStart = loopEnd = nullptr;

  envelope.resize((unsigned int)(breakPoints.back().time * SAMPLERATE));

  Flt* ptr = envelope.getPtr();
  UInt currentPoint = 0;
  UInt lastTarget = 0;
  UInt target = (unsigned int)(breakPoints[1].time * SAMPLERATE);
  firstEnd = ptr + std::min(target, std::max(envelope.getLength(), 1u) - 1);

  for (unsigned int i = 0; i < envelope.getLength(); i++) {
    *ptr++ =
        breakPoints[currentPoint].value +
        (breakPoints[currentPoint + 1].value - breakPoints[currentPoint].value) *
            static_cast<float>(std::pow((i - lastTarget) / static_cast<double>(target - lastTarget),
                                        breakPoints[currentPoint].coef));

    if (i == target) {
      lastTarget = target;
      currentPoint++;
      target = (unsigned int)(breakPoints[currentPoint + 1].time * SAMPLERATE);
      if (breakPoints[currentPoint].loopStart) loopStart = ptr;
      if (breakPoints[currentPoint].loopEnd) loopEnd = ptr;
    }
  }
  envelopeEnd = ptr;
  builtRate = SAMPLERATE;
}

void YSE::DSP::ADSRenvelope::restart() {
  if (phase == nullptr) return;
  const Flt level = endReached ? 0.f : *phase;
  if (builtRate != SAMPLERATE) generate(); // as at an ATTACK
  phase = std::lower_bound(envelope.getPtr(), firstEnd, level);
  looping = loopEnd != nullptr && loopStart != nullptr;
  endReached = false;
}

void YSE::DSP::ADSRenvelope::saveToFile(const char* fileName) {
  SaveToFile(fileName, envelope);
}

YSE::DSP::buffer& YSE::DSP::ADSRenvelope::operator()(STATE state, UInt length) {
  if (length != result.getLength()) result.resize(length);

  // envelope should start from the beginning on a new note
  if (state == ADSRenvelope::ATTACK) {
    // The rendered table bakes SAMPLERATE into its sample counts; if the
    // session rate changed across a close()/init() cycle, re-render it at the
    // note-on edge before priming the phase pointer (issue #637). generate()
    // resizes the table, which is the accepted device-restart allocation path
    // (cf. chorus/plateReverb); steady state pays one integer compare.
    if (builtRate != 0 && builtRate != SAMPLERATE) generate();
    phase = envelope.getPtr();
    if (loopEnd != nullptr && loopStart != nullptr)
      looping = true;
    else
      looping = false;
    endReached = false;
  }

  // A RELEASE/RESUME that arrives before any ATTACK has primed `phase` — e.g. a
  // voice released before it ever rendered a block — has nothing to play. Treat
  // it as already ended instead of dereferencing a null phase.
  if (phase == nullptr) {
    endReached = true;
    result = 0.f;
    return result;
  }

  // when called after release has reached zero
  if (endReached) {
    result = 0.f;
    return result;
  }

  // note is released, so go to the loop end (release moment) but
  // take into account that the current amplitude might be different
  else if (state == ADSRenvelope::RELEASE && loopEnd != nullptr) {
    // find the point nearest to the loop end with the same
    // value as the current point as to avoid a glitch when changing phase.
    // The scan is floored at the front of the table: the current value is
    // only guaranteed to occur at or before loopEnd while phase is inside
    // the sustain region. Once phase is past loopEnd — a repeated RELEASE,
    // or a table with a loopEnd but no loopStart — an exact match may not
    // exist, and the unbounded scan walked off the front of the allocation
    // (issue #642). Bounds compare only: RT-safe.
    Flt* const first = envelope.getPtr();
    Flt* search = loopEnd;
    while (search > first && *phase != *search)
      search--;
    if (*search == *phase) phase = search;
    // else: no matching sample before loopEnd, so phase is already in the
    // release tail — keep playing from where it is.
    looping = false;
  }

  // fill the result buffer
  Flt* out = result.getPtr();
  Int i = length;
  while (i--) {
    *out++ = *phase++;
    if (looping && phase == loopEnd) phase = loopStart;
    if (phase == envelopeEnd) {
      endReached = true;
      // fill rest with zeroes
      if (i) {
        while (i--)
          *out++ = 0.f;
      }
      break;
    }
  }

  return result;
}