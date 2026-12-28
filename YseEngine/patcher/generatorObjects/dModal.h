#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include "../pObject.h"
#include "../../dsp/physical/modalResonator.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~modal``: a bar, a bell, a plate, a skin or a glass that is struck or
     *         driven by a signal, wrapping ``DSP::modalResonator`` (issue #1595).
     *
     *  The wrapper only maps pins, messages and parameters onto the DSP class.
     *
     *  - Left inlet: a bang strikes at velocity 1, a number at that velocity. A
     *    signal drives it. Messages: ``strike`` with a velocity (1 without),
     *    ``table`` with a name, ``decay``, ``structure``, ``brightness``,
     *    ``hardness``, ``damping``, ``modes`` and ``spread`` with one number,
     *    ``mode`` with an index, a ratio, a level (1 without) and a decay (1
     *    without), and ``clear``.
     *  - Inlet 2: the frequency in Hz, a number or a signal; the number is used
     *    while no signal is connected (#1036).
     *  - Inlet 3: the position, 0 to 1, likewise.
     *  - Outlets: left and right, the same while ``spread`` is 0.
     *  - Parameters: ``table`` (bar), ``frequency`` (220) and ``decay`` (2). A later
     *    number or message is not saved, as for ``~adsr``.
     *
     *  Control values reach the audio thread through atomics, read at the start of
     *  each block. Of several strikes before a block only the last one counts. The
     *  own modes work as the filters of ``~fffb``: a message writes one and then
     *  advances a counter, and a block that finds the counter moved copies them all.
     */
    PATCHER_CLASS(dModal, YSE::OBJ::D_MODAL)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_PARSE

    _BANG_IN(Strike)
    _FLOAT_IN(StrikeFloat)
    _INT_IN(StrikeInt)
    _FLOAT_IN(SetFrequency)
    _INT_IN(SetFrequencyInt)
    _FLOAT_IN(SetPosition)
    _INT_IN(SetPositionInt)

  private:
    static constexpr UInt MODES = DSP::modalResonator::MAX_MODES;

    DSP::modalResonator fn;

    std::string tableName{"bar"}; // the argument
    aInt table{DSP::MODAL_BAR};
    aFlt frequency;
    aFlt decay;
    aFlt position;
    aFlt structure;
    aFlt brightness;
    aFlt hardness;
    aFlt damping;
    aFlt modes;
    aFlt spread;
    aFlt strike{0.f}; // the velocity of one that waits for the audio thread
    std::atomic<bool> clearRequested{false};

    // The own modes.
    std::array<aFlt, MODES> ownRatio;
    std::array<aFlt, MODES> ownLevel;
    std::array<aFlt, MODES> ownDecay;
    std::atomic<std::uint32_t> generation{0};
    std::uint32_t applied = 0; // the audio thread's
  };

} // namespace PATCHER
} // namespace YSE
