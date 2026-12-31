#pragma once
#include "../coldInt.h"
#include "../pObject.h"

namespace YSE {
  namespace PATCHER {

    PATCHER_CLASS(gMultiply, YSE::OBJ::G_MULTIPLY)
    _NO_MESSAGES
    _NO_CALCULATE

    _FLOAT_IN(SetLeftFloat)
    _FLOAT_IN(SetRightFloat)

    _INT_IN(SetLeftInt)
    _INT_IN(SetRightInt)

  private:
    coldFloat rightIn;
  };
}
}
