#pragma once

#include <atomic>
#include "../pObject.h"
#include "../../dsp/physical/stringModel.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~string``: a string that is plucked, struck or played by a signal,
     *         wrapping ``DSP::stringModel`` (issue #1594).
     *
     *  The wrapper only maps pins, messages and parameters onto the DSP class.
     *
     *  - Left inlet: a bang plucks the string at velocity 1, a number at that
     *    velocity. A signal plays the string too. Messages: ``pluck`` and
     *    ``strike`` with a velocity (1 without), ``decay``, ``brightness``,
     *    ``stiffness``, ``position``, ``hardness`` and ``detune`` with one number,
     *    and ``clear``.
     *  - Inlet 2: the frequency in Hz, a number or a signal; the number is used
     *    while no signal is connected (#1036).
     *  - Inlet 3: the damping, 0 to 1, likewise.
     *  - Outlet: the string.
     *  - Parameters: ``frequency`` (220) and ``decay`` (4). A later number or
     *    message is not saved, as for ``~adsr``.
     *
     *  Control values reach the audio thread through atomics, read at the start of
     *  each block. Of several plucks before a block only the last one counts, and
     *  the same for strikes.
     */
    PATCHER_CLASS(dString, YSE::OBJ::D_STRING)
    _DO_MESSAGES
    _DO_CALCULATE

    _BANG_IN(Pluck)
    _FLOAT_IN(PluckFloat)
    _INT_IN(PluckInt)
    _FLOAT_IN(SetFrequency)
    _INT_IN(SetFrequencyInt)
    _FLOAT_IN(SetDamping)
    _INT_IN(SetDampingInt)

  private:
    DSP::stringModel fn;

    aFlt frequency;
    aFlt decay;
    aFlt damping;
    aFlt brightness;
    aFlt stiffness;
    aFlt position;
    aFlt hardness;
    aFlt detune;
    aFlt pluck{0.f}; // the velocity of one that waits for the audio thread
    aFlt strike{0.f};
    std::atomic<bool> clearRequested{false};
  };

} // namespace PATCHER
} // namespace YSE
