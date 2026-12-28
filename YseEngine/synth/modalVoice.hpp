/*
  ==============================================================================

    modalVoice.hpp
    A struck bar, bell, plate, skin or glass for YSE::synth (issue #1595).

  ==============================================================================
*/

#ifndef YSE_SYNTH_MODALVOICE_HPP
#define YSE_SYNTH_MODALVOICE_HPP

#include <memory>

#include "../dsp/physical/modalResonator.hpp"
#include "dspVoice.hpp"
#include "voiceParameters.hpp"

namespace YSE {
  namespace SYNTH {

    /** @brief What happens to a note of a ``modalVoice`` when its key comes up. */
    enum MODAL_KEY_UP {
      MODAL_DAMP, ///< It dies in ``release`` seconds.
      MODAL_RING, ///< It rings on, as if the key is still down.
      MODAL_KEY_UP_COUNT_, ///< Sentinel: number of values, not a valid one. Keep last.
    };

    /**
     *  @brief The settings of ``modalParams`` that can change while voices play.
     *
     *  Every field has an entry in ``modalParams::list``, which gives its name and
     *  range. Add nothing but such atomics: a test compares the size of this class
     *  with the length of the list. ``DSP::modalResonator`` tells what they do to the
     *  sound.
     */
    class API modalSettings {
    public:
      aInt table{DSP::MODAL_MARIMBA}; ///< DSP::MODAL_TABLE; not ``MODAL_OWN``.
      aFlt structure{0.f}; ///< On the way to the next table, in [0, 1].
      aFlt decay{2.f}; ///< Seconds to -60 dB of the mode with ratio 1, for a middle C.
      /** How much shorter the decay is for a higher note: 0 is the same for each, and
       *  at 1 an octave up halves it. */
      aFlt decayTracking{0.5f};
      aInt keyUp{MODAL_DAMP}; ///< MODAL_KEY_UP.
      aFlt release{0.5f}; ///< The longest decay once the key is up, in seconds.
      aFlt brightness{0.5f}; ///< How long the high modes ring, in [0, 1].
      aFlt position{0.3f}; ///< Where it is struck, in [0, 1].
      aFlt hardness{0.5f}; ///< Of the mallet, in [0, 1].
      aFlt damping{0.f}; ///< A hand on it, in [0, 1].
      aFlt modes{64.f}; ///< How many modes sound, in [1, 64].
      aFlt gain{0.8f}; ///< Voice gain in [0, 1].
    };

    /** @brief Live-settable patch shared by every voice of one group. */
    class API modalParams : public modalSettings {
    public:
      modalParams();

      modalParams(const modalParams&) = delete;
      modalParams& operator=(const modalParams&) = delete;

      /** @brief The settings by name. It shows and sets the same values as the
       *         fields. */
      voiceParameters list;
    };

    /**
     *  @brief Something that is struck by a mallet, one for each voice: a bar, a
     *         bell, a plate, a skin, a glass.
     *
     *  A note strikes it, louder and brighter with more velocity. When its key comes
     *  up it is damped, and dies in ``release`` seconds, or it rings on: see
     *  ``keyUp``. Pressure (aftertouch) is a hand on it, on top of ``damping``. The
     *  pitch wheel bends it by up to two semitones, and ``synth::glide`` slides
     *  along. The voice ends when nothing is left of the sound, also while the key
     *  is still down.
     *
     *  A note that takes over a voice that sounds (``synth::mono``) strikes what
     *  still rings.
     *
     *  The voice is mono, since the synth gives each note a place of its own.
     *
     *  All tone settings are in a shared ``modalParams``. Make one prototype, set it
     *  up and give it to ``synth::addVoices``; the clones share its settings, which
     *  stay editable through ``patch()``.
     */
    class API modalVoice : public dspVoice {
    public:
      /** @brief Construct a voice with a new default patch. */
      explicit modalVoice(int outputChannels = 1);

      /** @brief The shared, live-settable patch. Retain it to keep editing after the
       *         prototype is gone. */
      std::shared_ptr<modalParams> patch() const {
        return params;
      }

      /** @brief Convenience reference to the shared patch. */
      modalParams& parameters() {
        return *params;
      }

      /** @brief The settings of the shared patch by name. It keeps the patch alive. */
      std::shared_ptr<voiceParameters> parameterList() const override;

      /** @brief Render one block. Audio thread only. */
      void process(SOUND_STATUS& intent) override;

      /** @brief A new voice that shares this voice's patch, with resonances of its
       *         own. Setup thread only. */
      dspVoice* clone() override;

      /** @brief A note can strike what still rings. */
      bool restarts() const override {
        return true;
      }

    protected:
      /** @brief Copy-construct: share the patch, with new quiet resonances. */
      modalVoice(const modalVoice& other);

    private:
      void configure();

      std::shared_ptr<modalParams> params;
      DSP::modalResonator resonator;
      bool released = false;
      Flt level = 0.f; // the gain the last block ended with
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_MODALVOICE_HPP
