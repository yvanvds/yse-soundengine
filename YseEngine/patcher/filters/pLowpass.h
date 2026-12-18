
#pragma once

#include "../pObject.h"
#include "../../dsp/filters.hpp"

namespace YSE {
  namespace PATCHER {

    PATCHER_CLASS(pLowpass, YSE::OBJ::D_LOWPASS)
    _NO_MESSAGES
    _DO_CALCULATE

    _FLOAT_IN(SetFrequency)
    _INT_IN(SetFrequencyInt)

  private:
    aFlt frequency;
    DSP::lowPass filter;
  };
}
}
