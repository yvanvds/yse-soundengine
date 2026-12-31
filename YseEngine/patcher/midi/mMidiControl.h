#pragma once
#include "../pObject.h"

namespace YSE {
  namespace PATCHER {
    PATCHER_CLASS(mMidiControl, YSE::OBJ::M_CONTROL)
    _NO_MESSAGES
    _NO_CALCULATE

    _INT_IN(SetIntValue)

  private:
    aInt controller{0};
    aInt channel{0};
  };
}
}