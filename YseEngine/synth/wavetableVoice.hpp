/*
  ==============================================================================

    wavetableVoice.hpp
    A synth voice with two wavetable oscillators and a filter (issue #1598).

  ==============================================================================
*/

#ifndef YSE_SYNTH_WAVETABLEVOICE_HPP
#define YSE_SYNTH_WAVETABLEVOICE_HPP

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../dsp/filters/analogFilter.hpp"
#include "../dsp/generators/wavetableOscillator.hpp"
#include "../dsp/generators/wavetableSet.hpp"
#include "../dsp/lfo.hpp"
#include "dspVoice.hpp"
#include "vaADSR.hpp"
#include "voiceParameters.hpp"

namespace YSE {
  namespace SYNTH {

    class wavetableVoice;

    /** @brief Where a sound source of a ``wavetableVoice`` goes. */
    enum WAVETABLE_ROUTE {
      WAVETABLE_FILTER, ///< Through the filter.
      WAVETABLE_DIRECT, ///< Past the filter, but as late as what goes through it.
      WAVETABLE_ROUTE_COUNT_, ///< Sentinel: number of values, not a valid one. Keep last.
    };

    /**
     *  @brief The settings of ``wavetableParams`` that can change while voices play.
     *
     *  Every field has an entry in ``wavetableParams::list``, which gives its name
     *  and range. Add nothing but such atomics: a test compares the size of this
     *  class with the length of the list.
     *
     *  What moves a setting is added to it: the second envelope, the LFO, the
     *  pressure and the velocity each have an amount, which can be negative.
     */
    class API wavetableSettings {
    public:
      static constexpr int OSCILLATORS = 2; ///< The oscillators of a voice.

      // ---- each oscillator ----------------------------------------------------
      aFlt oscPosition[OSCILLATORS]{0.5f, 0.f}; ///< The place in its wavetable, in [0, 1].
      aFlt oscEnvelope[OSCILLATORS]{0.f, 0.f}; ///< Second envelope to position.
      aFlt oscLfo[OSCILLATORS]{0.f, 0.f}; ///< LFO to position.
      aFlt oscPressure[OSCILLATORS]{0.f, 0.f}; ///< Pressure (aftertouch) to position.
      /** ``DSP::wavetableOscillator::WARP``, but not ``PHASE``: ``phaseModulation`` does
       *  that, and works with every warp. */
      aInt oscWarp[OSCILLATORS]{DSP::wavetableOscillator::NONE, DSP::wavetableOscillator::NONE};
      aFlt oscAmount[OSCILLATORS]{0.f, 0.f}; ///< Of the warp, in [0, 1].
      aFlt oscCoarse[OSCILLATORS]{0.f, 0.f}; ///< Tuning in semitones, rounded to whole ones.
      aFlt oscFine[OSCILLATORS]{0.f, 0.f}; ///< Tuning in cents, on top of that.
      aFlt oscLevel[OSCILLATORS]{0.8f, 0.f}; ///< In [0, 1].
      aInt oscRoute[OSCILLATORS]{WAVETABLE_FILTER, WAVETABLE_FILTER}; ///< WAVETABLE_ROUTE
      aFlt oscPhase[OSCILLATORS]{0.f, 0.f}; ///< Where a note starts in the cycle, in [0, 1].
      aInt oscRandom[OSCILLATORS]{0, 0}; ///< 1: each note starts anywhere in the cycle.

      // ---- between the oscillators --------------------------------------------
      aFlt phaseModulation{0.f}; ///< How far the second moves the phase of the first, in cycles.
      /** How much of the first is multiplied by the second, in [0, 1]. The level of the
       *  second makes no difference, here and above. */
      aFlt ringModulation{0.f};

      // ---- the other sources --------------------------------------------------
      aInt subShape{0}; ///< 0 is a sine and 1 a square.
      aInt subOctave{0}; ///< 0 is one octave below the first oscillator and 1 two.
      aFlt subLevel{0.f}; ///< In [0, 1].
      aInt subRoute{WAVETABLE_FILTER}; ///< WAVETABLE_ROUTE
      aFlt noiseLevel{0.f}; ///< In [0, 1].
      aInt noiseRoute{WAVETABLE_FILTER}; ///< WAVETABLE_ROUTE

      // ---- filter -------------------------------------------------------------
      /** ``DSP::analogFilter::MODEL``. Another one fades in over 11 ms. */
      aInt filterModel{DSP::analogFilter::TRANSISTOR_LADDER};
      /** ``DSP::analogFilter::MODE``. One that the model does not have becomes its
       *  low-pass. It fades in as a model does. */
      aInt filterMode{DSP::analogFilter::LOWPASS_24};
      aFlt filterDrive{0.f}; ///< Into the filter, in dB.
      aFlt cutoff{2000.f}; ///< In Hz.
      aFlt resonance{0.1f}; ///< In [0, 1].
      aFlt keyTracking{0.5f}; ///< How far the cutoff follows the key: 1 is all the way.
      aFlt filterEnvelope{2.f}; ///< Second envelope to cutoff, in octaves.
      aFlt filterLfo{0.f}; ///< LFO to cutoff, in octaves.
      aFlt filterVelocity{0.f}; ///< Velocity to cutoff, in octaves at full velocity.

      // ---- amplitude envelope (seconds; sustain in [0, 1]) --------------------
      aFlt ampAttack{0.005f}, ampDecay{0.1f}, ampSustain{0.8f}, ampRelease{0.2f};
      aFlt ampVelocity{1.f}; ///< How much the velocity counts for the level, in [0, 1].

      // ---- second envelope (seconds; sustain in [0, 1]) -----------------------
      aFlt envAttack{0.005f}, envDecay{0.2f}, envSustain{0.3f}, envRelease{0.2f};

      // ---- LFO ----------------------------------------------------------------
      aInt lfoShape{DSP::LFO_SINE}; ///< DSP::LFO_TYPE
      aFlt lfoRate{5.f}; ///< In Hz.
      aFlt lfoPitch{0.f}; ///< LFO to the pitch of all oscillators, in semitones.

      // ---- output -------------------------------------------------------------
      aFlt gain{0.8f}; ///< Voice gain in [0, 1].
    };

    /**
     *  @brief The sound of one group of ``wavetableVoice``: its settings, and the
     *         wavetable of each oscillator.
     *
     *  **Wavetables.** Both oscillators start with ``DSP::wavetableSet::SINE_TO_SAW``.
     *  The functions below give one of them another wavetable, in all voices of the
     *  group. They are for control threads: they allocate and lock, and one that reads
     *  a file or cuts samples in frames takes a while. Notes may sound meanwhile. They go
     *  on with the old wavetable, take the new one at the start of a block and fade to it
     *  in 512 samples. When there is no new one, the old one stays.
     *
     *  The oscillators are numbered from 0 here, and from 1 in the names of the
     *  parameters.
     *
     *  The wavetable before the last one stays in memory until the next is loaded, or
     *  until the voices are gone.
     */
    class API wavetableParams : public wavetableSettings {
    public:
      wavetableParams();
      ~wavetableParams();

      wavetableParams(const wavetableParams&) = delete;
      wavetableParams& operator=(const wavetableParams&) = delete;

      /** @brief The settings by name. It shows and sets the same values as the
       *         fields. */
      voiceParameters list;

      /** @brief Play the wavetable of a sound file.
       *  @param oscillator 0 or 1.
       *  @param file       See ``DSP::wavetableSet::load``.
       *  @param length     The length of a frame in samples, or 0 for what the file says.
       *                    See ``DSP::wavetableSet::create``.
       *  @param error      Gets the reason when it returns false. May be null.
       *  @return False, with nothing changed, for a file without a wavetable and when
       *          there is no such oscillator. */
      bool loadWavetable(int oscillator, const char* file, UInt length = 0,
                         std::string* error = nullptr);

      /** @brief Play the wavetable in memory.
       *  @param oscillator 0 or 1.
       *  @param samples    The frames, one after the other. They are copied.
       *  @param count      How many samples there are.
       *  @param length     The length of a frame. See ``DSP::wavetableSet::create``, also for
       *                    0 and for what is refused.
       *  @param error      As above.
       *  @return As above. */
      bool loadWavetable(int oscillator, const Flt* samples, std::size_t count, UInt length = 0,
                         std::string* error = nullptr);

      /** @brief Play a wavetable that is there already, such as a built-in one.
       *  @param oscillator 0 or 1.
       *  @param set        The wavetable.
       *  @return False, with nothing changed, for null and when there is no such oscillator. */
      bool setWavetable(int oscillator, DSP::wavetableSet::pointer set);

      /** @brief The wavetable that was given to @p oscillator last. Null when there is no
       *         such oscillator. */
      DSP::wavetableSet::pointer wavetable(int oscillator) const;

    private:
      friend class wavetableVoice;
      // A voice hears of new wavetables between these two.
      void join(wavetableVoice& voice);
      void leave(wavetableVoice& voice);

      mutable std::mutex loading; // for what follows; never locked by the audio thread
      std::array<DSP::wavetableSet::pointer, OSCILLATORS> sets;
      std::vector<wavetableVoice*> voices;
    };

    /**
     *  @brief A wavetable synth: two oscillators that move through wavetables and can work
     *         on each other, a sub oscillator, noise and a filter.
     *
     *  @code
     *  SYNTH::wavetableVoice voice;
     *  auto patch = voice.patch();
     *  patch->loadWavetable(0, "bells.wav");
     *  patch->oscEnvelope[0] = 0.5f; // each note moves through the bells
     *  synth.create().addVoices(voice, 8);
     *  @endcode
     *
     *  **Sources.** The oscillators are ``DSP::wavetableOscillator``. The second can
     *  modulate the phase of the first, or ring modulate it, whether it is heard itself or
     *  not. The sub oscillator is one or two octaves below the first and follows its
     *  tuning. Each source has a level, and goes through the filter or past it.
     *
     *  **Filter.** ``DSP::analogFilter``. It delays the voice by 27 samples.
     *
     *  **Modulation.** An envelope for the level, a second one for the cutoff and the
     *  positions, and an LFO for the pitch, the cutoff and the positions. Each voice has its
     *  own. The LFO does not start again with a note. Velocity works on the level and the
     *  cutoff, pressure on the positions. These values move once in a block, in a straight
     *  line.
     *
     *  **Bend and glide.** The pitch wheel (``getPitchBend()``) and ``synth::glide`` move
     *  all oscillators. In a mono mode (``synth::mono``) a note that takes over goes on
     *  from the levels and phases there are.
     *
     *  All settings are in a shared ``wavetableParams``. Make one prototype, set it up and
     *  give it to ``synth::addVoices``; the clones share its settings and wavetables, which
     *  stay editable through ``patch()``.
     *
     *  Every voice has noise and random phases of its own. ``YSE::RandomSeed()`` before the
     *  prototype is built repeats those of the prototype and of all its clones.
     */
    class API wavetableVoice : public dspVoice {
    public:
      /** @brief Construct a voice with a new default patch. */
      explicit wavetableVoice(int outputChannels = 1);
      ~wavetableVoice() override;
      wavetableVoice& operator=(const wavetableVoice&) = delete;

      /** @brief The shared, live-settable patch. Retain it to keep editing after the
       *         prototype is gone. */
      std::shared_ptr<wavetableParams> patch() const {
        return params;
      }

      /** @brief Convenience reference to the shared patch. */
      wavetableParams& parameters() {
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
      /** @brief Copy-construct: share the patch, with DSP state of its own. */
      wavetableVoice(const wavetableVoice& other);

    private:
      friend class wavetableParams;

      static constexpr std::size_t OSCILLATORS = wavetableSettings::OSCILLATORS;
      static constexpr std::size_t SUB = OSCILLATORS;
      static constexpr std::size_t NOISE = SUB + 1;
      static constexpr std::size_t SOURCES = NOISE + 1;

      // A value that goes to its target in a straight line over a block.
      struct line {
        // Returns whether it is anything but 0 in this block.
        bool Go(Flt target, bool atOnce);
        Flt At(UInt sample) const {
          return from + step * static_cast<Flt>(sample + 1);
        }
        Flt from = 0.f;
        Flt step = 0.f;
        Flt last = 0.f;
      };
      struct source {
        line filtered;
        line direct;
        bool heard = false;
      };
      // What the settings are in this block, with all that moves them.
      struct moved {
        std::array<Flt, OSCILLATORS> position{};
        Flt semitones = 0.f; // on top of the note
        Flt cutoff = 0.f; // in Hz
        Flt gain = 0.f;
      };

      void silence();
      void start();
      moved modulate();
      void tune(Flt semitones, bool newNote);
      DSP::buffer* pitch(DSP::wavetableOscillator& osc, Dbl factor);
      DSP::buffer& play(std::size_t oscillator, Flt position, bool newNote,
                        DSP::buffer* phase = nullptr);
      void add(const source& from, const Flt* sound);
      void render(const moved& now, bool newNote);
      void chooseFilter(bool newNote);
      void filter(const moved& now);

      std::shared_ptr<wavetableParams> params;
      const UInt seed;
      UInt random = seed; // the state of the noise
      mutable UInt clones = 0; // made of this voice; setup thread

      std::array<DSP::wavetableOscillator, OSCILLATORS> oscillators;
      DSP::wavetableOscillator sub;
      std::array<source, SOURCES> sources;
      line phaseDepth;
      line ringDepth;
      line level;

      // The pitch of the note in this block, in Hz, with all that is the same for each
      // oscillator.
      Flt semitones = 0.f; // that the last block ended with
      Dbl hertz = 0.0; // at the end of this block
      bool slides = false; // then `slide` has it for each sample
      std::array<Dbl, STANDARD_BUFFERSIZE> slide{};

      // The filter is filters[active]. While its model or mode changes the other one is
      // the next: `fading` counts the samples until that has taken over.
      std::array<DSP::analogFilter, 2> filters;
      std::size_t active = 0;
      UInt fading = 0;

      DSP::buffer mix; // into the filter
      DSP::buffer phaseInput; // of the first oscillator
      DSP::buffer scratch;
      // What goes past it, after as many samples as the filter is late.
      std::vector<Flt> bypass = std::vector<Flt>(STANDARD_BUFFERSIZE + filters[0].latency());

      DSP::lfo lfo;
      vaADSR ampEnvelope;
      vaADSR envelope;
      enum { RESTING, PLAYING, RELEASED } stage = RESTING;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_WAVETABLEVOICE_HPP
