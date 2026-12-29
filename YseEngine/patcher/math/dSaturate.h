#pragma once

#include <atomic>
#include <string>
#include <string_view>
#include <vector>
#include "../pObject.h"
#include "../../dsp/operators/saturator.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~saturate``: a waveshaper with drive and bias that hardly aliases,
     *         wrapping ``DSP::saturator`` (issue #1589).
     *
     *  The wrapper only maps pins, messages and arguments onto the DSP class.
     *
     *  - Inlet 0: the signal (unconnected reads 0).
     *  - Inlet 1: the drive in dB, a number or a signal; the number is used while no
     *    signal is connected (#1036).
     *  - Inlet 2: the bias, likewise.
     *  - Any inlet takes the word of a shape (``soft``, ``hard``, ``asymmetric``,
     *    ``fold``), in any letter case; ``drive``, ``bias``, ``output`` and
     *    ``oversampling`` with a number; up to two bare numbers for the drive and the
     *    bias; and ``clear``. One message can have several of these.
     *  - Outlet: the saturated signal.
     *  - Parameter: ``shape``, the creation arguments: the same words and numbers. They
     *    are saved with the patch; a later message is not, as for ``~overdrive``.
     *
     *  Everything reaches the audio thread through atomics, read at the start of each
     *  block.
     */
    PATCHER_CLASS(dSaturate, YSE::OBJ::D_SATURATE)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_CLEAR
    _PARM_PARSE

    _FLOAT_IN(SetDrive)
    _INT_IN(SetDriveInt)
    _FLOAT_IN(SetBias)
    _INT_IN(SetBiasInt)

  private:
    // Where in a list of words and numbers the reading is.
    struct reader {
      std::atomic<float>* named = nullptr; // what the word before a number was for
      int bare = 0; // how many numbers had no word
    };
    // Reads one word or number. False when it means nothing: the rest is skipped then.
    bool Read(std::string_view token, reader& at);

    DSP::saturator fn;

    std::vector<std::string> arguments;

    std::atomic<int> shape{DSP::saturator::SOFT};
    std::atomic<float> drive{0.f};
    std::atomic<float> bias{0.f};
    std::atomic<float> output{0.f};
    std::atomic<float> oversampling{static_cast<float>(DSP::saturator::DEFAULT_OVERSAMPLING)};
    std::atomic<bool> clearRequested{false};
  };

} // namespace PATCHER
} // namespace YSE
