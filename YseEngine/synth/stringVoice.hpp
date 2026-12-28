/*
  ==============================================================================

    stringVoice.hpp
    A plucked or struck string for YSE::synth (issue #1594).

  ==============================================================================
*/

#ifndef YSE_SYNTH_STRINGVOICE_HPP
#define YSE_SYNTH_STRINGVOICE_HPP

#include <memory>

#include "../dsp/physical/stringModel.hpp"
#include "dspVoice.hpp"
#include "voiceParameters.hpp"

namespace YSE {
  namespace SYNTH {

    /** @brief What plays the string of a ``stringVoice``. */
    enum STRING_EXCITATION {
      STRING_PLUCK, ///< Pulled aside and let go: ``stringModel::pluck``.
      STRING_STRIKE, ///< Struck by a hammer: ``stringModel::strike``.
      STRING_EXCITATION_COUNT_, ///< Sentinel: number of values, not a valid one. Keep last.
    };

    /**
     *  @brief The settings of ``stringParams`` that can change while voices play.
     *
     *  Every field has an entry in ``stringParams::list``, which gives its name and
     *  range. Add nothing but such atomics: a test compares the size of this class
     *  with the length of the list. ``DSP::stringModel`` tells what they do to the
     *  string.
     */
    class API stringSettings {
    public:
      aInt excitation{STRING_PLUCK}; ///< STRING_EXCITATION, of the next notes.
      aFlt decay{5.f}; ///< Seconds to -60 dB of the fundamental, for a middle C.
      /** How much shorter the decay is for a higher note: 0 is the same for each, and
       *  at 1 an octave up halves it. */
      aFlt decayTracking{0.5f};
      aFlt release{0.25f}; ///< The longest decay once the key is up, in seconds.
      aFlt brightness{0.5f}; ///< How long the high partials ring, in [0, 1].
      aFlt stiffness{0.3f}; ///< In [0, 1].
      aFlt position{0.13f}; ///< Where the string is played, in [0.01, 0.5].
      aFlt hardness{0.5f}; ///< Of what plays it, in [0, 1].
      aFlt damping{0.f}; ///< A hand on the string, in [0, 1].
      aFlt detune{1.5f}; ///< Of the second polarization, in cents.
      aFlt gain{0.8f}; ///< Voice gain in [0, 1].
    };

    /** @brief Live-settable patch shared by every voice of one group. */
    class API stringParams : public stringSettings {
    public:
      stringParams();

      stringParams(const stringParams&) = delete;
      stringParams& operator=(const stringParams&) = delete;

      /** @brief The settings by name. It shows and sets the same values as the
       *         fields. */
      voiceParameters list;
    };

    /**
     *  @brief A string that is plucked or struck, one for each voice.
     *
     *  A note plays the string, louder and brighter with more velocity. When its
     *  key comes up a damper falls on the string: it dies in ``release`` seconds.
     *  Pressure (aftertouch) is a hand on the string, on top of ``damping``. The
     *  pitch wheel bends it by up to two semitones, and ``synth::glide`` slides
     *  along it. The voice ends when nothing is left of the sound, also while the
     *  key is still down.
     *
     *  A note that takes over a voice that sounds (``synth::mono``) plays the string
     *  that still rings.
     *
     *  All tone settings are in a shared ``stringParams``. Make one prototype, set
     *  it up and give it to ``synth::addVoices``; the clones share its settings,
     *  which stay editable through ``patch()``.
     *
     *  A voice takes about 80 kB for its string.
     */
    class API stringVoice : public dspVoice {
    public:
      /** @brief Construct a voice with a new default patch. */
      explicit stringVoice(int outputChannels = 1);

      /** @brief The shared, live-settable patch. Retain it to keep editing after the
       *         prototype is gone. */
      std::shared_ptr<stringParams> patch() const {
        return params;
      }

      /** @brief Convenience reference to the shared patch. */
      stringParams& parameters() {
        return *params;
      }

      /** @brief The settings of the shared patch by name. It keeps the patch alive. */
      std::shared_ptr<voiceParameters> parameterList() const override;

      /** @brief Render one block. Audio thread only. */
      void process(SOUND_STATUS& intent) override;

      /** @brief A new voice that shares this voice's patch, with a string of its own.
       *         Setup thread only. */
      dspVoice* clone() override;

      /** @brief A note can be played on the string that still rings. */
      bool restarts() const override {
        return true;
      }

    protected:
      /** @brief Copy-construct: share the patch, with a new quiet string. */
      stringVoice(const stringVoice& other);

    private:
      void configure();

      std::shared_ptr<stringParams> params;
      DSP::stringModel string;
      bool released = false;
      Flt level = 0.f; // the gain the last block ended with
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_STRINGVOICE_HPP
