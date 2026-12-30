/*
  ==============================================================================

    drumVoice.hpp
    A drum kit for YSE::synth (issue #1600).

  ==============================================================================
*/

#ifndef YSE_SYNTH_DRUMVOICE_HPP
#define YSE_SYNTH_DRUMVOICE_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "../dsp/drums/handClap.hpp"
#include "../dsp/drums/hiHat.hpp"
#include "../dsp/drums/kickDrum.hpp"
#include "../dsp/drums/snareDrum.hpp"
#include "../dsp/drums/tomDrum.hpp"
#include "dspVoice.hpp"
#include "voiceParameters.hpp"

namespace YSE {
  namespace SYNTH {

    /** @brief The drums of a ``drumVoice``. */
    enum KIT_DRUM {
      KIT_KICK, ///< Notes 35 and 36: ``DSP::kickDrum``, its parameters are ``kick_*``.
      KIT_SNARE, ///< Notes 38 and 40: ``DSP::snareDrum``, ``snare_*``.
      KIT_CLAP, ///< Note 39: ``DSP::handClap``, ``clap_*``.
      KIT_CLOSED_HAT, ///< Notes 42 and 44: ``DSP::hiHat``, ``hat_closed_*``.
      KIT_OPEN_HAT, ///< Note 46: ``DSP::hiHat``, ``hat_open_*``.
      KIT_TOM, ///< Notes 41, 43, 45, 47, 48 and 50: ``DSP::tomDrum``, ``tom_*``.
      KIT_DRUM_COUNT_, ///< Sentinel: number of drums, not a valid value. Keep last.
    };

    /**
     *  @brief The settings of a kit, shared by every voice of one group.
     *
     *  Each drum has a ``level`` and the settings of its class, with the name of the
     *  drum in front: ``kick_level``, ``kick_decay``, ``hat_open_decay``. The toms share
     *  theirs, and ``tom_pitch`` is that of the lowest. ``variation`` is one for the
     *  whole kit: how much the hits differ from each other.
     */
    class API drumParams {
    public:
      drumParams();

      drumParams(const drumParams&) = delete;
      drumParams& operator=(const drumParams&) = delete;

    private:
      friend class drumVoice;
      struct drumSettings {
        aFlt level{0.f};
        std::array<aFlt, DSP::drum::MOST_SETTINGS> values{}; // by the numbers of the class
      };
      std::array<drumSettings, KIT_DRUM_COUNT_> drums;
      aFlt variation{0.f};

      std::vector<voiceParameters::entry> entries();

    public:
      /** @brief The settings by name. Set them from any thread, also during a hit. */
      voiceParameters list;
    };

    /**
     *  @brief A drum kit on the notes of General MIDI. Any voice plays any drum.
     *
     *  @code
     *  SYNTH::drumVoice kit;
     *  synth.create().addVoices(kit, 16, 10);     // on MIDI channel 10
     *  synth.parameterList(0)->set("kick_decay", 0.9f);
     *  ...
     *  synth.noteOn(10, 36, 1.f);                 // a kick
     *  @endcode
     *
     *  ``KIT_DRUM`` lists the notes. Another note does nothing and takes no voice.
     *
     *  **A drum rings out.** A key that comes up and the pedals do nothing. All notes off
     *  stops it, in ``DSP::drum::FADE`` seconds. Give the synth as many voices as there are
     *  hits that ring at once. When there are none left, the oldest hit makes way, without a
     *  click.
     *
     *  **The hats.** A closed or pedal hat stops the open hat on the same channel that was
     *  struck before it, also in the same block.
     *
     *  **In space.** With a ``positionHandler`` each note has a place of its own:
     *  ``voiceContext::note`` says which drum it is. ``synth::notePosition`` moves a hit
     *  that sounds.
     *
     *  Its pitch is that of its settings, so it ignores ``synth::glide``, a pitch bend and
     *  a tuning. Leave ``synth::mono`` off: a key that is still down would strike again
     *  when another comes up.
     */
    class API drumVoice : public dspVoice {
    public:
      /** @brief Construct a voice with a new default kit. */
      explicit drumVoice(int outputChannels = 1);

      /** @brief The shared settings. Retain them to keep editing after the prototype is
       *         gone. */
      std::shared_ptr<drumParams> patch() const {
        return params;
      }

      /** @brief Convenience reference to the shared settings. */
      drumParams& parameters() {
        return *params;
      }

      /** @brief The shared settings by name. It keeps them alive. */
      std::shared_ptr<voiceParameters> parameterList() const override;

      /** @brief Render one block. Audio thread only. */
      void process(SOUND_STATUS& intent) override;

      /** @brief A new voice that shares this voice's settings, with drums of its own.
       *         Setup thread only. */
      dspVoice* clone() override;

      /** @brief What the hats and all notes off know of each other's notes. */
      std::unique_ptr<keyboardState> createKeyboardState() const override;
      void noteStarting(const keyboardState& keyboard) override;

      /** @brief A drum has a pitch of its own, so it does not glide. */
      bool followsPitch() const override {
        return false;
      }

    protected:
      /** @brief Copy-construct: share the settings, with new quiet drums. */
      drumVoice(const drumVoice& other);

    private:
      class kitKeyboard;
      // The place of a note among all that its synth played.
      struct arrival {
        const kitKeyboard* keyboard = nullptr; // null without a synth
        int channel = 0;
        std::uint64_t order = 0;
      };

      void seedDrums();
      // The drum that plays `which`.
      DSP::drum& drumFor(KIT_DRUM which);
      void strike();
      void configure();
      bool stopped() const; // by a closed hat, or by all notes off

      std::shared_ptr<drumParams> params;
      std::uint32_t seed;
      mutable std::uint32_t clones = 0; // for the seeds of the clones

      DSP::kickDrum kick;
      DSP::snareDrum snare;
      DSP::handClap clap;
      DSP::hiHat hat;
      DSP::tomDrum tom;

      DSP::drum* sounding = nullptr; // one of these, or null
      KIT_DRUM playing = KIT_KICK;
      Flt interval = 1.f; // of a tom to the lowest one, as a factor
      bool choked = false;
      Flt level = 0.f; // the one the last block ended with
      arrival now;
      arrival next; // of the note that starts at the next SS_WANTSTOPLAY
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_DRUMVOICE_HPP
