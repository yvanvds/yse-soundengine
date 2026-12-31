#pragma once
#include "../coldInt.h"
#include "../pObject.h"

namespace YSE {
  namespace PATCHER {
    PATCHER_CLASS(mMidiPolyPressure, YSE::OBJ::M_POLYPRESS)
    _NO_MESSAGES
    _NO_CALCULATE

    _INT_IN(SetIntPitch)
    _INT_IN(SetIntPressure)

  private:
    coldInt pressure;
    aInt channel{0};
  };
}
}