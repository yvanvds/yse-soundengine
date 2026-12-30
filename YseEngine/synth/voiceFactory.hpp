/*
  ==============================================================================

    voiceFactory.hpp
    Makes a voice of a built-in type (issue #1586).

  ==============================================================================
*/

#ifndef YSE_SYNTH_VOICEFACTORY_HPP
#define YSE_SYNTH_VOICEFACTORY_HPP

#include <memory>

#include "../headers/defines.hpp"
#include "dspVoice.hpp"

namespace YSE {
  namespace SYNTH {

    /** @brief The voice types that need nothing but their parameters. The sampler
     *         and the patcher voice need an instrument or a patch, so they are not
     *         here. */
    enum VOICE_TYPE {
      VOICE_SINE, ///< ``sineVoice``: a sine with an ADSR envelope. No parameter list.
      VOICE_VA, ///< ``vaVoice``: virtual analog and wavetable.
      VOICE_FM, ///< ``fmVoice``: the FM of a DX7, for its patches. No parameter list.
      VOICE_STRING, ///< ``stringVoice``: a plucked or struck string.
      VOICE_MODAL, ///< ``modalVoice``: a struck bar, bell, plate, skin or glass.
      VOICE_REED, ///< ``reedVoice``: a clarinet.
      VOICE_WAVETABLE, ///< ``wavetableVoice``: two wavetable oscillators and a filter.
      VOICE_DRUMS, ///< ``drumVoice``: a drum kit on the General MIDI notes.
      VOICE_GRANULAR, ///< ``granularVoice``: a sample buffer as a cloud of grains.
      VOICE_MATRIX_FM, ///< ``matrixFmVoice``: six operators with a free modulation matrix.
      VOICE_TYPE_COUNT_, ///< Sentinel: number of types, not a valid value. Keep last.
    };

    /** @brief A new voice of @p type with its default settings, to use as the
     *         prototype of ``synth::addVoices``. Null for a value that is no type.
     *
     *  Allocates, so not on the audio thread. The voice must live until the synth
     *  has cloned it, see ``synth::addVoices``. */
    API std::unique_ptr<dspVoice> createVoice(VOICE_TYPE type);

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_VOICEFACTORY_HPP
