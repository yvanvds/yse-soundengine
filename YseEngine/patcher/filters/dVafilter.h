#pragma once

#include <atomic>
#include <string>
#include <string_view>
#include <vector>
#include "../pObject.h"
#include "../../dsp/filters/analogFilter.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~vafilter``: a resonant filter that behaves like an analog circuit,
     *         with drive, wrapping ``DSP::analogFilter`` (issue #1590).
     *
     *  The wrapper only maps pins, messages and arguments onto the DSP class.
     *
     *  - Inlet 0: the signal to filter (unconnected reads 0).
     *  - Inlet 1: the cutoff in Hz, a number or a signal; the number is used while
     *    no signal is connected (#1036).
     *  - Inlet 2: the resonance, 0 to 1, likewise.
     *  - Inlet 3: the drive in dB, likewise.
     *  - Any inlet takes the words of a model (``transistor``, ``diode``,
     *    ``sallenkey``, ``statevariable``) and of a mode (``lowpass24``,
     *    ``lowpass12``, ``lowpass``, ``bandpass``, ``highpass``, ``notch``), in any
     *    letter case; ``cutoff``, ``resonance``, ``drive``, ``makeup`` and
     *    ``oversampling`` with a number; up to three bare numbers for the cutoff,
     *    the resonance and the drive; and ``clear``. One message can have several of
     *    these.
     *  - Outlet: the filtered signal.
     *  - Parameter: ``model``, the creation arguments: the same words and numbers.
     *    They are saved with the patch; a later message is not, as for ``~svf``.
     *
     *  Everything reaches the audio thread through atomics, read at the start of each
     *  block. The mode is kept as it was asked for: a model that does not have it is a
     *  low-pass until there is one that does.
     */
    PATCHER_CLASS(dVafilter, YSE::OBJ::D_VAFILTER)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_CLEAR
    _PARM_PARSE

    _FLOAT_IN(SetCutoff)
    _INT_IN(SetCutoffInt)
    _FLOAT_IN(SetResonance)
    _INT_IN(SetResonanceInt)
    _FLOAT_IN(SetDrive)
    _INT_IN(SetDriveInt)

  private:
    // Where in a list of words and numbers the reading is.
    struct reader {
      std::atomic<float>* named = nullptr; // what the word before a number was for
      int bare = 0; // how many numbers had no word
    };
    // Reads one word or number. False when it means nothing: the rest is skipped then.
    bool Read(std::string_view token, reader& at);

    DSP::analogFilter fn;

    std::vector<std::string> arguments;

    std::atomic<int> model{DSP::analogFilter::TRANSISTOR_LADDER};
    std::atomic<int> mode{DSP::analogFilter::LOWPASS_24};
    std::atomic<float> cutoff{1000.f};
    std::atomic<float> resonance{0.f};
    std::atomic<float> drive{0.f};
    std::atomic<float> makeup{0.f};
    std::atomic<float> oversampling{static_cast<float>(DSP::analogFilter::DEFAULT_OVERSAMPLING)};
    std::atomic<bool> clearRequested{false};
  };

} // namespace PATCHER
} // namespace YSE
