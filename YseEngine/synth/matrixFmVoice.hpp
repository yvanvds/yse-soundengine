/*
  ==============================================================================

    matrixFmVoice.hpp
    A synth voice of six operators with a free modulation matrix (issue #1602).

  ==============================================================================
*/

#ifndef YSE_SYNTH_MATRIXFMVOICE_HPP
#define YSE_SYNTH_MATRIXFMVOICE_HPP

#include <memory>

#include "../dsp/fm/fmMatrix.hpp"
#include "dspVoice.hpp"
#include "voiceParameters.hpp"

namespace YSE {
  namespace SYNTH {

    /** @brief What an operator of a ``matrixFmVoice`` is tuned to. */
    enum MATRIX_FM_TUNING {
      MATRIX_FM_RATIO, ///< The key, times its ratio.
      MATRIX_FM_FIXED, ///< Its own frequency, whatever the key is.
      MATRIX_FM_TUNING_COUNT_, ///< Sentinel: number of values, not a valid one. Keep last.
    };

    /** @brief How many times the sample rate the operators of a ``matrixFmVoice`` run at. */
    enum MATRIX_FM_QUALITY {
      MATRIX_FM_1X, ///< The cheapest: what is over half the sample rate folds back.
      MATRIX_FM_2X, ///< For most sounds.
      MATRIX_FM_4X, ///< For bright sounds with a large index.
      MATRIX_FM_QUALITY_COUNT_, ///< Sentinel: number of values, not a valid one. Keep last.
    };

    /**
     *  @brief The settings of ``matrixFmParams`` that can change while voices play.
     *
     *  Every field has an entry in ``matrixFmParams::list``, which gives its name and
     *  range. Add nothing but such atomics: a test compares the size of this class with
     *  the length of the list. ``DSP::fmMatrix`` says what they do.
     *
     *  The operators are numbered from 0 here, and from 1 in the names of the parameters.
     */
    class API matrixFmSettings {
    public:
      static constexpr int OPERATORS = 6; ///< As many as ``DSP::fmMatrix`` has.

      aInt waveform[OPERATORS]{0, 0, 0, 0, 0, 0}; ///< ``DSP::fmMatrix::WAVEFORM``
      aInt tuning[OPERATORS]{0, 0, 0, 0, 0, 0}; ///< MATRIX_FM_TUNING
      aFlt ratio[OPERATORS]{1.f, 1.f, 1.f, 1.f, 1.f, 1.f}; ///< Times the frequency of the key.
      aFlt frequency[OPERATORS]{440.f, 440.f, 440.f, 440.f, 440.f, 440.f}; ///< If fixed, in Hz.
      aFlt fine[OPERATORS]{0.f, 0.f, 0.f, 0.f, 0.f, 0.f}; ///< On top of either, in cents.
      /** In [0, 1]: for what is heard of it, and for what it modulates. */
      aFlt level[OPERATORS]{1.f, 1.f, 1.f, 1.f, 1.f, 1.f};
      /** How much the velocity counts for the level, in [0, 1]. The first operator, which is
       *  the one that is heard, listens to it. */
      aFlt velocity[OPERATORS]{0.8f, 0.f, 0.f, 0.f, 0.f, 0.f};
      aFlt keyTracking[OPERATORS]{0.f, 0.f, 0.f, 0.f, 0.f, 0.f}; ///< In dB per octave.
      aFlt phase[OPERATORS]{0.f, 0.f, 0.f, 0.f, 0.f, 0.f}; ///< Of the next notes, in [0, 1].

      // ---- envelopes (seconds; sustain in [0, 1]) -----------------------------
      aFlt delay[OPERATORS]{0.f, 0.f, 0.f, 0.f, 0.f, 0.f};
      aFlt attack[OPERATORS]{0.002f, 0.002f, 0.002f, 0.002f, 0.002f, 0.002f};
      aFlt hold[OPERATORS]{0.f, 0.f, 0.f, 0.f, 0.f, 0.f};
      aFlt decay[OPERATORS]{1.f, 1.f, 1.f, 1.f, 1.f, 1.f};
      aFlt sustain[OPERATORS]{1.f, 1.f, 1.f, 1.f, 1.f, 1.f};
      aFlt release[OPERATORS]{0.2f, 0.2f, 0.2f, 0.2f, 0.2f, 0.2f};

      // ---- where the operators go ---------------------------------------------
      /** How far the first one moves the phase of the second one, in radians:
       *  ``modulation[from][to]``. */
      aFlt modulation[OPERATORS][OPERATORS]{};
      aFlt output[OPERATORS]{1.f, 0.f, 0.f, 0.f, 0.f, 0.f}; ///< What is heard, in [0, 1].

      aInt quality{MATRIX_FM_2X}; ///< MATRIX_FM_QUALITY
      aInt limitIndex{1}; ///< 1: the modulation becomes less above C6.
      aFlt gain{0.8f}; ///< Voice gain in [0, 1].
    };

    /** @brief Live-settable patch shared by every voice of one group. */
    class API matrixFmParams : public matrixFmSettings {
    public:
      matrixFmParams();

      matrixFmParams(const matrixFmParams&) = delete;
      matrixFmParams& operator=(const matrixFmParams&) = delete;

      /** @brief The settings by name. It shows and sets the same values as the fields. */
      voiceParameters list;
    };

    /**
     *  @brief FM with six operators that modulate each other in any way (``DSP::fmMatrix``),
     *         with other waves than a sine, and settings that move while a note sounds.
     *
     *  @code
     *  SYNTH::matrixFmVoice voice;
     *  voiceParameters& p = voice.parameters().list;
     *  p.set("op2_ratio", 14.f);         // a tine, on a sine at the pitch of the key
     *  p.set("op2_decay", 0.4f);
     *  p.set("op2_sustain", 0.f);
     *  p.set("op2_velocity", 1.f);       // brighter when it is struck harder
     *  p.set("mod_2_to_1", 1.2f);        // radians
     *  synth.create().addVoices(voice, 8);
     *  @endcode
     *
     *  A new one plays a sine. ``op1_output`` to ``op6_output`` say which operators are heard,
     *  and ``mod_2_to_1`` and so on which modulates which, also itself: ``mod_1_to_1``.
     *
     *  For the sounds of a DX7 there is ``fmVoice``, which plays its patches.
     *
     *  **Velocity.** Each operator has its own ``velocity``: one that is heard gets louder, and
     *  a modulator makes the sound brighter.
     *
     *  **Pitch.** The pitch wheel bends all operators but the fixed ones
     *  (``getPitchBend()``), and ``synth::glide`` slides them.
     *
     *  **The end.** A note is over when the release of every operator that is heard is. While
     *  its key is down it stays, also when it cannot be heard any more.
     *
     *  Make one prototype, set it up and give it to ``synth::addVoices``; the clones share its
     *  settings, which stay editable through ``patch()``.
     */
    class API matrixFmVoice : public dspVoice {
    public:
      /** @brief Construct a voice with a new default patch. */
      explicit matrixFmVoice(int outputChannels = 1);

      /** @brief The shared, live-settable patch. Retain it to keep editing after the
       *         prototype is gone. */
      std::shared_ptr<matrixFmParams> patch() const {
        return params;
      }

      /** @brief Convenience reference to the shared patch. */
      matrixFmParams& parameters() {
        return *params;
      }

      /** @brief The settings of the shared patch by name. It keeps the patch alive. */
      std::shared_ptr<voiceParameters> parameterList() const override;

      /** @brief Render one block. Audio thread only. */
      void process(SOUND_STATUS& intent) override;

      /** @brief A new voice that shares this voice's patch, at rest. Setup thread only. */
      dspVoice* clone() override;

      /** @brief A note can take over this voice without a jump. */
      bool restarts() const override {
        return true;
      }

    protected:
      /** @brief Copy-construct: share the patch, with operators of its own. */
      matrixFmVoice(const matrixFmVoice& other);

    private:
      void silence();
      void configure();

      std::shared_ptr<matrixFmParams> params;
      DSP::fmMatrix operators;
      bool sounds = false;
      Flt level = 0.f; // the gain the last block ended with
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_MATRIXFMVOICE_HPP
