#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include "../pObject.h"
#include "../../dsp/sampling/grainPlayer.hpp"
#include "../../dsp/sampling/sampleBuffer.hpp"
#include "bufferBinding.h"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief ``~grains``: plays a named sample buffer as a cloud of grains, wrapping
     *         ``DSP::grainPlayer`` (issue #1601).
     *
     *  - Arguments: ``name position size density``. Only these are saved.
     *  - Inlet 0: the position, from 0 to 1, and the words ``speed``, ``size``,
     *    ``spray``, ``random_pitch``, ``reverse``, ``jitter``, ``window``, ``spread``
     *    with one number, ``clear``, and ``set <name>``.
     *  - Inlet 1: the pitch in semitones. Inlet 2: the density in grains per second.
     *  - Each inlet also takes a signal, which sets it once per block, from the first
     *    sample of the block.
     *  - Outlets 0 and 1: left and right.
     *
     *  ``CALC()`` alone uses the player. Values are atomics that it reads; a position and
     *  ``clear`` are requests that the next block carries out. ``set`` goes through a
     *  ``bufferBinding``.
     */
    PATCHER_CLASS(dGrains, YSE::OBJ::D_GRAINS)
    _DO_MESSAGES
    _DO_CALCULATE

    _PARM_PARSE

    _FLOAT_IN(SetPosition)
    _INT_IN(SetPositionInt)
    _FLOAT_IN(SetPitch)
    _INT_IN(SetPitchInt)
    _FLOAT_IN(SetDensity)
    _INT_IN(SetDensityInt)

    void SetParent(pObject* newParent) override;

    /** @brief The buffer played, or null without a name. Only while no block runs
     *         (tests). */
    const std::shared_ptr<DSP::sampleBuffer>& Buffer() const {
      return binding.Current().buffer();
    }

    /** @brief The DSP class. Only while no block runs (tests). */
    const DSP::grainPlayer& Player() const {
      return player;
    }

  private:
    // The settings that are a word, in the order of the table in dGrains.cpp.
    enum : std::size_t { SPEED, SIZE, SPRAY, RANDOM_PITCH, REVERSE, JITTER, WINDOW, SPREAD, WORDS };

    // Taken and pinned by CALC() only.
    bufferBinding<DSP::sampleBufferReader> binding;
    DSP::grainPlayer player;

    std::string bufferName;
    aFlt position;
    aBool moved{true}; // to `position`, at the next block
    aBool cleared{false};
    aFlt pitch;
    aFlt density;
    std::array<aFlt, WORDS> settings;
  };

} // namespace PATCHER
} // namespace YSE
