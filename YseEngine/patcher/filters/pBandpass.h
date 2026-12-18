
#pragma once

#include "../pObject.h"
#include "../../dsp/filters.hpp"

namespace YSE {
  namespace PATCHER {

    PATCHER_CLASS(pBandpass, YSE::OBJ::D_BANDPASS)
    _NO_MESSAGES
    _DO_CALCULATE

    _FLOAT_IN(SetFrequency)
    _INT_IN(SetFrequencyInt)
    _FLOAT_IN(SetQ)
    _INT_IN(SetQInt)

  private:
    aFlt frequency, Q;
    YSE::DSP::bandPass filter;
  };
}
}
