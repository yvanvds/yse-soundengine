#pragma once

#include <atomic>
#include "../pObject.h"
#include "../../dsp/physical/reedModel.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~reed``: a clarinet that sounds for as long as it is blown, wrapping
     *         ``DSP::reedModel`` (issue #1596).
     *
     *  The wrapper only maps pins, messages and parameters onto the DSP class.
     *
     *  - Left inlet: the breath, 0 to 1, a number or a signal; the number is used
     *    while no signal is connected (#1036). Messages: ``noise`` and ``bell`` with
     *    one number, ``vibrato`` with a depth and a rate, and ``clear``.
     *  - Inlet 2: the frequency in Hz, likewise.
     *  - Inlet 3: the stiffness of the reed, 0 to 1, likewise.
     *  - Inlet 4: the embouchure, 0 to 1, likewise.
     *  - Outlet: the sound.
     *  - Parameter: ``frequency`` (220). A later number or message is not saved, as
     *    for ``~string``.
     *
     *  Control values reach the audio thread through atomics, read at the start of
     *  each block.
     */
    PATCHER_CLASS(dReed, YSE::OBJ::D_REED)
    _DO_MESSAGES
    _DO_CALCULATE

    _FLOAT_IN(SetBreath)
    _INT_IN(SetBreathInt)
    _FLOAT_IN(SetFrequency)
    _INT_IN(SetFrequencyInt)
    _FLOAT_IN(SetStiffness)
    _INT_IN(SetStiffnessInt)
    _FLOAT_IN(SetEmbouchure)
    _INT_IN(SetEmbouchureInt)

  private:
    DSP::reedModel fn;

    aFlt breath;
    aFlt frequency;
    aFlt stiffness;
    aFlt embouchure;
    aFlt noise;
    aFlt bell;
    aFlt vibratoDepth;
    aFlt vibratoRate;
    std::atomic<bool> clearRequested{false};
  };

} // namespace PATCHER
} // namespace YSE
