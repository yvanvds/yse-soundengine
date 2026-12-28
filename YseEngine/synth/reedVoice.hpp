/*
  ==============================================================================

    reedVoice.hpp
    A clarinet for YSE::synth (issue #1596).

  ==============================================================================
*/

#ifndef YSE_SYNTH_REEDVOICE_HPP
#define YSE_SYNTH_REEDVOICE_HPP

#include <memory>

#include "../dsp/physical/reedModel.hpp"
#include "dspVoice.hpp"
#include "voiceParameters.hpp"

namespace YSE {
  namespace SYNTH {

    /** @brief Where the breath of a ``reedVoice`` comes from. */
    enum REED_BREATH_SOURCE {
      REED_ENVELOPE, ///< From the velocity of the note, so that any keyboard can play it.
      REED_PRESSURE, ///< From the pressure on the keys (aftertouch), during the note.
      REED_CONTROLLER, ///< From a breath controller (MIDI controller 2), during the note.
      REED_BREATH_SOURCE_COUNT_, ///< Sentinel: number of values, not a valid one. Keep last.
    };

    /**
     *  @brief The settings of ``reedParams`` that can change while voices play.
     *
     *  Every field has an entry in ``reedParams::list``, which gives its name and
     *  range. Add nothing but such atomics: a test compares the size of this class
     *  with the length of the list. ``DSP::reedModel`` tells what they do to the
     *  sound.
     */
    class API reedSettings {
    public:
      aInt breathSource{REED_ENVELOPE}; ///< REED_BREATH_SOURCE.
      /** How hard it is blown by a note with a velocity of 1, or by full pressure or a
       *  full controller, in [0, 1]. */
      aFlt breath{0.85f};
      /** How much softer a note with a low velocity is blown, in [0, 1]: at 0 the
       *  velocity makes no difference. Only for ``REED_ENVELOPE``. */
      aFlt dynamics{0.6f};
      aFlt attack{0.03f}; ///< The seconds in which the breath comes up.
      aFlt release{0.06f}; ///< The seconds in which it goes away when the key is up.
      aFlt stiffness{0.5f}; ///< Of the reed, in [0, 1].
      aFlt embouchure{0.5f}; ///< How far the reed is open at rest, in [0, 1].
      aFlt noise{0.25f}; ///< In the breath, in [0, 1].
      aFlt bell{0.5f}; ///< How much of the high part goes out, in [0, 1].
      aFlt vibratoDepth{0.f}; ///< In cents.
      aFlt vibratoRate{5.f}; ///< In Hz.
      aFlt gain{0.8f}; ///< Voice gain in [0, 1].
    };

    /** @brief Live-settable patch shared by every voice of one group. */
    class API reedParams : public reedSettings {
    public:
      reedParams();

      reedParams(const reedParams&) = delete;
      reedParams& operator=(const reedParams&) = delete;

      /** @brief The settings by name. It shows and sets the same values as the
       *         fields. */
      voiceParameters list;
    };

    /**
     *  @brief A clarinet, one for each voice, that sounds for as long as the key is
     *         down.
     *
     *  A note is blown: the breath comes up in ``attack`` seconds, stays, and goes away
     *  in ``release`` seconds when the key comes up. How hard follows from the velocity,
     *  or during the note from pressure or a breath controller: see ``breathSource``. With
     *  one of these the key only opens and closes the note, and a key that is down
     *  without breath is silent. More breath is louder and brighter.
     *
     *  The pitch wheel bends the note (``getPitchBend()``), and ``synth::glide`` slides
     *  along.
     *
     *  **One line.** Like the real one it is at its best with ``synth::mono``. With
     *  ``MONO_LEGATO``, keys that overlap are slurred: the breath goes on and only the
     *  pitch changes. With ``MONO_RETRIGGER`` each note is tongued: the breath stops for a
     *  moment and comes up again.
     *
     *  All tone settings are in a shared ``reedParams``. Make one prototype, set it up and
     *  give it to ``synth::addVoices``; the clones share its settings, which stay editable
     *  through ``patch()``.
     */
    class API reedVoice : public dspVoice {
    public:
      /** @brief Construct a voice with a new default patch. */
      explicit reedVoice(int outputChannels = 1);

      /** @brief The shared, live-settable patch. Retain it to keep editing after the
       *         prototype is gone. */
      std::shared_ptr<reedParams> patch() const {
        return params;
      }

      /** @brief Convenience reference to the shared patch. */
      reedParams& parameters() {
        return *params;
      }

      /** @brief The settings of the shared patch by name. It keeps the patch alive. */
      std::shared_ptr<voiceParameters> parameterList() const override;

      /** @brief Render one block. Audio thread only. */
      void process(SOUND_STATUS& intent) override;

      /** @brief A new voice that shares this voice's patch, with a tube of its own.
       *         Setup thread only. */
      dspVoice* clone() override;

      /** @brief A note that takes over is tongued: see ``MONO_RETRIGGER`` above. */
      bool restarts() const override {
        return true;
      }

    protected:
      /** @brief Copy-construct: share the patch, with a new quiet tube. */
      reedVoice(const reedVoice& other);

    private:
      void configure();
      // How hard it is blown when the key is down, from the source of the breath.
      Flt effort() const;
      // The breath of this block, in `wind`.
      void blow();

      std::shared_ptr<reedParams> params;
      DSP::reedModel reed;
      DSP::buffer wind;
      bool released = false;
      Flt open = 0.f; // the envelope, from 0 to 1
      Flt blown = 0.f; // the effort the last block ended with
      UInt tongued = 0; // samples that the tongue stays on the reed
      Flt level = 0.f; // the gain the last block ended with
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_REEDVOICE_HPP
