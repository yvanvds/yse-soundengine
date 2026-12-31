#pragma once
#include "../pObject.h"

namespace YSE {
  namespace PATCHER {
    PATCHER_CLASS(mMidiChannelPressure, YSE::OBJ::M_CHANPRESS)
    _NO_MESSAGES
    _NO_CALCULATE

    _INT_IN(SetIntValue)

  private:
    aInt channel{0};
  };
}
}