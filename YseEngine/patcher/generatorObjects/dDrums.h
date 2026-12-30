#pragma once

#include <array>
#include <string>
#include "../pObject.h"
#include "../../dsp/drums/handClap.hpp"
#include "../../dsp/drums/hiHat.hpp"
#include "../../dsp/drums/kickDrum.hpp"
#include "../../dsp/drums/snareDrum.hpp"
#include "../../dsp/drums/tomDrum.hpp"

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief What ``~kick``, ``~snare``, ``~tom``, ``~hat`` and ``~clap`` share: the
     *         pins and messages of a ``DSP::drum`` (issue #1599).
     *
     *  - Left inlet: a bang hits it at velocity 1, a number at that velocity. Messages:
     *    ``choke``, and the name of a setting with a number (``drop 24``). The names are
     *    those of ``DSP::drum::setting()``.
     *  - Inlets 2 and 3: the pitch in Hz and the decay in seconds, as numbers.
     *  - Outlet: the sound.
     *  - Parameters: ``pitch`` and ``decay``. A later number or message is not saved, as
     *    for ``~modal``.
     *
     *  Control values reach the audio thread through atomics, read at the start of each
     *  block. Of several hits and chokes before a block only the last one counts.
     */
    class dDrumBase : public pObject {
    public:
      _DO_MESSAGES
      _DO_CALCULATE

      _BANG_IN(Hit)
      _FLOAT_IN(HitFloat)
      _INT_IN(HitInt)
      _FLOAT_IN(SetPitch)
      _INT_IN(SetPitchInt)
      _FLOAT_IN(SetDecay)
      _INT_IN(SetDecayInt)

    protected:
      dDrumBase();

      // From the constructor of an object: the pins and the parameters, documented with
      // the defaults and ranges of `fn`. `pitch` says what the pitch is, and `words`
      // names the settings that are messages.
      void Build(const DSP::drum& fn, const std::string& pitch, const std::string& words);

      virtual DSP::drum& Drum() = 0;

    private:
      static constexpr UInt MOST_SETTINGS = 12;

      std::array<aFlt, MOST_SETTINGS> settings;
      UInt count = 0;
      const DSP::drumSetting* names = nullptr; // `count` of them
      aFlt hit{0.f}; // the velocity of one that waits for the audio thread, or below 0 a choke
    };

// The rest of an object: its drum.
#define DRUM_CLASS(className, name, drumClass)                                                     \
  class className : public dDrumBase {                                                             \
  public:                                                                                          \
    className();                                                                                   \
    const char* Type() const override {                                                            \
      return name;                                                                                 \
    }                                                                                              \
    CREATE(className)                                                                              \
                                                                                                   \
  private:                                                                                         \
    DSP::drum& Drum() override {                                                                   \
      return fn;                                                                                   \
    }                                                                                              \
    drumClass fn;                                                                                  \
  };

    /** @brief ``~kick``: a kick drum, ``DSP::kickDrum``. */
    DRUM_CLASS(dKick, YSE::OBJ::D_KICK, DSP::kickDrum)

    /** @brief ``~snare``: a snare drum, ``DSP::snareDrum``. */
    DRUM_CLASS(dSnare, YSE::OBJ::D_SNARE, DSP::snareDrum)

    /** @brief ``~tom``: a tom, ``DSP::tomDrum``. */
    DRUM_CLASS(dTom, YSE::OBJ::D_TOM, DSP::tomDrum)

    /** @brief ``~hat``: an open or closed hi-hat, ``DSP::hiHat``. */
    DRUM_CLASS(dHat, YSE::OBJ::D_HAT, DSP::hiHat)

    /** @brief ``~clap``: a hand clap, ``DSP::handClap``. */
    DRUM_CLASS(dClap, YSE::OBJ::D_CLAP, DSP::handClap)

#undef DRUM_CLASS

  } // namespace PATCHER
} // namespace YSE
