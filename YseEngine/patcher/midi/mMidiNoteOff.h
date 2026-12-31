#pragma once
#include "../coldInt.h"
#include "../pObject.h"

namespace YSE {
  namespace PATCHER {
    PATCHER_CLASS(mMidiNoteOff, YSE::OBJ::M_NOTEOFF)
    _NO_MESSAGES
    _NO_CALCULATE

    _INT_IN(SetIntPitch)
    _INT_IN(SetIntVelocity)

  private:
    coldInt velocity;
    aInt channel{0};
  };
}
}