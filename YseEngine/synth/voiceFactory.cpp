/*
  ==============================================================================

    voiceFactory.cpp
    See voiceFactory.hpp and issue #1586.

  ==============================================================================
*/

#include "voiceFactory.hpp"

#include "../dsp/fm/fmVoice.hpp"
#include "drumVoice.hpp"
#include "granularVoice.hpp"
#include "matrixFmVoice.hpp"
#include "modalVoice.hpp"
#include "reedVoice.hpp"
#include "sineVoice.hpp"
#include "stringVoice.hpp"
#include "vaVoice.hpp"
#include "wavetableVoice.hpp"

namespace YSE {
  namespace SYNTH {

    std::unique_ptr<dspVoice> createVoice(VOICE_TYPE type) {
      switch (type) {
      case VOICE_SINE:
        return std::make_unique<sineVoice>();
      case VOICE_VA:
        return std::make_unique<vaVoice>();
      case VOICE_FM:
        return std::make_unique<fmVoice>();
      case VOICE_STRING:
        return std::make_unique<stringVoice>();
      case VOICE_MODAL:
        return std::make_unique<modalVoice>();
      case VOICE_REED:
        return std::make_unique<reedVoice>();
      case VOICE_WAVETABLE:
        return std::make_unique<wavetableVoice>();
      case VOICE_DRUMS:
        return std::make_unique<drumVoice>();
      case VOICE_GRANULAR:
        return std::make_unique<granularVoice>();
      case VOICE_MATRIX_FM:
        return std::make_unique<matrixFmVoice>();
      case VOICE_TYPE_COUNT_:
        break;
      }
      return nullptr;
    }

  } // namespace SYNTH
} // namespace YSE
