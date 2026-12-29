#pragma once

#include "dsp/dspObject.hpp"
#include "internal/insertSlot.h"

namespace TestHelpers {

  // Whether a sound or channel runs this insert: it was set there, and an update
  // has run since. Only for the thread that runs the updates.
  inline bool insertActive(const YSE::DSP::dspObject& insert) {
    const YSE::INTERNAL::insertSlot* slot = YSE::INTERNAL::insertSlot::of(insert);
    return slot != nullptr && slot->active();
  }

} // namespace TestHelpers
