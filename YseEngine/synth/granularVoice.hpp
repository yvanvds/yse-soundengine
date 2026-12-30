/*
  ==============================================================================

    granularVoice.hpp
    A synth voice that plays a sample buffer as a cloud of grains (issue #1601).

  ==============================================================================
*/

#ifndef YSE_SYNTH_GRANULARVOICE_HPP
#define YSE_SYNTH_GRANULARVOICE_HPP

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "../dsp/sampling/grainPlayer.hpp"
#include "../dsp/sampling/rebindable.hpp"
#include "../dsp/sampling/sampleBuffer.hpp"
#include "dspVoice.hpp"
#include "vaADSR.hpp"
#include "voiceParameters.hpp"

namespace YSE {
  namespace SYNTH {

    class granularVoice;

    /** @brief Where in the buffer a note of a ``granularVoice`` starts. */
    enum GRANULAR_START {
      GRANULAR_AT_POSITION, ///< At the parameter ``position``.
      GRANULAR_ANYWHERE, ///< At a random place, another one for each note.
      GRANULAR_START_COUNT_, ///< Sentinel: number of values, not a valid one. Keep last.
    };

    /**
     *  @brief The settings of ``granularParams`` that can change while voices play.
     *
     *  Every field has an entry in ``granularParams::list``, which gives its name and
     *  range. Add nothing but such atomics: a test compares the size of this class with
     *  the length of the list. ``DSP::grainPlayer`` says what the settings of the cloud do.
     */
    class API granularSettings {
    public:
      aFlt position{0.f}; ///< The place in the buffer, in [0, 1]. A change moves the notes there.
      aInt start{GRANULAR_AT_POSITION}; ///< Where a note starts: a ``GRANULAR_START``.
      aFlt speed{0.f}; ///< How fast a note moves through the buffer; 0 stands still.
      aFlt size{100.f}; ///< The length of a grain, in ms.
      aFlt density{30.f}; ///< Grains per second.
      aFlt spray{10.f}; ///< How far from its place a grain may begin, in ms.
      aFlt pressureSpray{0.f}; ///< Added to the spray at full pressure, in ms.
      aFlt rootKey{60.f}; ///< The MIDI note at which the buffer has its own pitch.
      aFlt randomPitch{0.f}; ///< How far a grain may be out of tune, in semitones.
      aFlt reverse{0.f}; ///< The share of the grains that plays backward.
      aFlt jitter{1.f}; ///< 0 for a steady stream of grains, 1 for a random one.
      aFlt window{1.f}; ///< The shape of a grain, from almost square (0) to a bell (1).

      aFlt ampAttack{0.05f}; ///< Attack time (s).
      aFlt ampDecay{0.1f}; ///< Decay time (s).
      aFlt ampSustain{1.f}; ///< Sustain level [0, 1].
      aFlt ampRelease{0.4f}; ///< Release time (s).
      aFlt ampVelocity{0.8f}; ///< How much the velocity counts [0, 1].
      aFlt gain{0.8f}; ///< Voice gain in [0, 1].
    };

    /**
     *  @brief The patch that the voices of a ``granularVoice`` group share: the settings
     *         and the buffer.
     */
    class API granularParams : public granularSettings {
    public:
      granularParams();
      ~granularParams();
      granularParams(const granularParams&) = delete;
      granularParams& operator=(const granularParams&) = delete;

      /** @brief The settings by name. It shows and sets the same values as the fields. */
      voiceParameters list;

      /** @brief Play @p samples in all voices of the group; null plays silence.
       *
       *  For a control thread: it allocates and locks. Notes may sound meanwhile. They go
       *  on in the new buffer at the same place, with a short fade.
       *
       *  A voice that is quiet lets go of its old buffer when it plays again. */
      void setBuffer(const std::shared_ptr<DSP::sampleBuffer>& samples);

      /** @brief The buffer that was given last, or null. */
      std::shared_ptr<DSP::sampleBuffer> buffer() const;

    private:
      friend class granularVoice;
      // A voice hears of new buffers between these two.
      void join(granularVoice& voice);
      void leave(granularVoice& voice);

      mutable std::mutex binding; // for what follows; never locked by the audio thread
      std::shared_ptr<DSP::sampleBuffer> samples;
      std::vector<granularVoice*> voices;
    };

    /**
     *  @brief Plays a recording from the keyboard as a cloud of grains
     *         (``DSP::grainPlayer``).
     *
     *  @code
     *  std::shared_ptr<DSP::sampleBuffer> choir = DSP::sampleBuffer::create();
     *  choir->replace("choir.wav");
     *
     *  SYNTH::granularVoice voice;
     *  voice.parameters().setBuffer(choir);
     *  voice.parameters().rootKey = 57.f;  // it sings an A
     *  voice.parameters().position = 0.3f; // hold this vowel
     *  synth.create().addVoices(voice, 8);
     *  @endcode
     *
     *  **Pitch.** The key says how far the grains are transposed: at ``root_key`` they have
     *  the pitch of the recording. A bend and ``synth::glide`` are heard in the next
     *  grains.
     *
     *  **Place.** A note starts at ``position``, or anywhere with ``start`` on ``random``.
     *  From there it moves on by itself with ``speed``. Each note keeps its own place, until
     *  ``position`` changes: then all go there. The pressure of a key can add to the
     *  ``spray``.
     *
     *  **Level.** An envelope and the velocity. Its settings follow the note from block to
     *  block, but those of a grain do not change after it started.
     *
     *  **In space.** The voice is mono, so that the synth gives each note its place. For
     *  grains spread over two outputs, use the class or ``~grains``.
     *
     *  In a mono mode (``synth::mono``) the grains of the last note ring on when the next
     *  one takes over.
     *
     *  Make one prototype, set it up and give it to ``synth::addVoices``; the clones share
     *  its settings and its buffer. Every voice has random values of its own.
     *  ``YSE::RandomSeed()`` before the prototype is built repeats them.
     */
    class API granularVoice : public dspVoice {
    public:
      /** @brief Construct a voice with a new default patch and no buffer. */
      explicit granularVoice(int outputChannels = 1);
      ~granularVoice() override;
      granularVoice& operator=(const granularVoice&) = delete;

      /** @brief The shared, live-settable patch. Retain it to keep editing after the
       *         prototype is gone. */
      std::shared_ptr<granularParams> patch() const {
        return params;
      }

      /** @brief Convenience reference to the shared patch. */
      granularParams& parameters() {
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
      /** @brief Copy-construct: share the patch, with grains of its own. */
      granularVoice(const granularVoice& other);

    private:
      friend class granularParams;

      void silence();
      void configure(bool starts);

      std::shared_ptr<granularParams> params;
      std::uint32_t seed;
      mutable std::uint32_t clones = 0; // for the seeds of the clones
      std::uint32_t places; // the random state of where notes start

      DSP::detail::rebindable<DSP::sampleBufferReader> reader;
      DSP::grainPlayer cloud{1};
      vaADSR envelope;

      enum STAGE { RESTING, PLAYING, RELEASED };
      STAGE stage = RESTING;
      Flt position = 0.f; // the parameter as it was last
      Flt level = 0.f; // what the last block ended with
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_GRANULARVOICE_HPP
