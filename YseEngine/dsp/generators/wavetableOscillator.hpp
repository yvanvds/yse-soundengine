/*
  ==============================================================================

    wavetableOscillator.hpp
    An oscillator that moves through the frames of a wavetableSet (issue #1597).

  ==============================================================================
*/

#ifndef YSE_DSP_GENERATORS_WAVETABLEOSCILLATOR_HPP
#define YSE_DSP_GENERATORS_WAVETABLEOSCILLATOR_HPP

#include <array>
#include <mutex>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../../utils/objectHandoff.hpp"
#include "../buffer.hpp"
#include "../filters/rampSmooth.hpp"
#include "wavetableSet.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A wavetable oscillator: it moves through the frames of a ``wavetableSet`` and
     *         can bend the cycle, with hardly any aliasing.
     *
     *  @code
     *  DSP::wavetableOscillator osc(DSP::wavetableSet::builtIn(DSP::wavetableSet::VOWELS));
     *  osc.frequency(110.f).warp(DSP::wavetableOscillator::BEND).amount(0.3f);
     *  // each block
     *  osc.position(lfo);
     *  DSP::buffer& output = osc();
     *  @endcode
     *
     *  **Position.** 0 is the first frame of the set and 1 the last. Between two frames it
     *  mixes both.
     *
     *  **Aliasing.** It plays the version of the set whose partials fit below half the sample
     *  rate at the highest speed of the phase, so a warp or a modulated phase counts too. In
     *  the tenth of a frequency range where the next version takes over it mixes both, so a
     *  sweep has no step. As versions are an octave apart, the partials above a quarter of
     *  the sample rate are there for some notes only. Those below 10 kHz always are.
     *
     *  **Warp.** Changes the cycle, by an ``amount`` from 0 to 1. At 0 nothing changes.
     *
     *  - ``BEND``: the phase goes faster in the first half of the cycle and slower in the
     *    second, up to 5.7 times faster at its fastest point.
     *  - ``SYNC``: the cycle repeats faster inside the period, up to 8 times, for the sound of
     *    hard sync. A window that ends at zero avoids the jump at the end of the period. It
     *    is complete from an amount of 0.25.
     *  - ``MIRROR``: mixes in the cycle played forward and then back in each period, and at 1
     *    that is all there is.
     *  - ``PHASE``: phase modulation. The phase input is multiplied by the amount.
     *
     *  A warp makes partials of its own, which the versions of a set can't hold back. With a
     *  high amount on a high note some of these alias.
     *
     *  **Phase input.** In cycles, added to the running phase. As a signal it is phase
     *  modulation, with any warp. Only ``PHASE`` multiplies it by the amount.
     *
     *  **Changes.** Position, amount and the phase input as a number move to a new value in
     *  128 samples. A signal for the position or the amount is smoothed as much, so a jump in
     *  it does not click. The frequency, and the phase input as a signal, are followed at
     *  once. The first block after the constructor or ``reset()`` starts at the values as
     *  they are set. A frequency below 0 plays the cycle backwards. It is held to half the
     *  sample rate, near which the oscillator is silent.
     *
     *  **Another set while it plays.** ``set()`` is for a control thread. The next block takes
     *  the new set and fades to it in 512 samples. The oscillator hands the old one back, and
     *  the next ``set()`` or ``collect()`` lets go of it, never the audio thread. Without a
     *  set the oscillator is silent.
     *
     *  **Threads.** ``set()``, ``collect()`` and copying are for control threads, and lock.
     *  Everything else is for one audio thread, and allocates and locks nothing. A block has
     *  at most ``STANDARD_BUFFERSIZE`` samples.
     */
    class API wavetableOscillator {
    public:
      /** @brief What the amount does to the cycle; see the class description. */
      enum WARP : Int {
        NONE = 0,
        BEND = 1,
        SYNC = 2,
        MIRROR = 3,
        PHASE = 4,
      };

      static constexpr Flt DEFAULT_FREQUENCY = 440.f; ///< In Hz.

      /** @brief One that plays @p set, at position 0 and without a warp. Allocates. */
      explicit wavetableOscillator(wavetableSet::pointer set = nullptr);

      /** @brief One with the same set and settings, which starts at the phase of @p other:
       *         for a voice that is cloned. Control thread, while no thread plays @p other.
       *         Allocates. */
      wavetableOscillator(const wavetableOscillator& other);
      wavetableOscillator& operator=(const wavetableOscillator&) = delete;
      ~wavetableOscillator();

      // ---- control threads -------------------------------------------------------

      /** @brief Play @p next from the next block on; null is silence. Of several that come
       *         before a block or during a fade, the last one is played. Allocates. */
      void set(wavetableSet::pointer next);

      /** @brief The set that was given last. */
      wavetableSet::pointer set() const;

      /** @brief Let go of the sets that are not played any more. ``set()`` does this too. */
      void collect();

      /** @brief Whether there is something for ``collect()``. Any thread. */
      bool collectPending() const {
        return handoff.pending();
      }

      // ---- the audio thread --------------------------------------------------------

      /** @brief The frequency in Hz. A number that is not finite is ignored, here and
       *         below. */
      wavetableOscillator& frequency(Flt hertz);

      /** @brief The place in the set, held to 0 (the first frame) to 1 (the last). */
      wavetableOscillator& position(Flt place);

      /** @brief The phase input as a number, in cycles. */
      wavetableOscillator& phase(Flt cycles);

      /** @brief The warp. There can be a click if it changes while the amount is not 0. */
      wavetableOscillator& warp(WARP which);

      /** @brief How strong the warp is, held to 0 to 1. */
      wavetableOscillator& amount(Flt strength);

      /** @brief Start the next block at @p startPhase of the cycle, with all settings at
       *         their values at once: for a new note. */
      wavetableOscillator& reset(Flt startPhase = 0.f);

      Flt frequency() const {
        return hertz;
      }
      /** @brief The position as last set. A signal does not change it, here and below. */
      Flt position() const {
        return positionNumber;
      }
      Flt phase() const {
        return phaseNumber;
      }
      WARP warp() const {
        return shape;
      }
      Flt amount() const {
        return amountNumber;
      }

      /**
       *  @brief One block.
       *
       *  @param length           How many samples.
       *  @param frequencySignal  The frequency in Hz for each sample, or null for the number.
       *                          A value that is not a number stops the phase.
       *  @param positionSignal   The position, likewise. A value that is not a finite number
       *                          is skipped, here and below.
       *  @param amountSignal     The amount of the warp, likewise.
       *  @param phaseSignal      The phase input, likewise.
       *  @return  As many samples as the shortest of these. It belongs to this object, and is
       *           valid until the next call.
       */
      buffer& operator()(UInt length = STANDARD_BUFFERSIZE, buffer* frequencySignal = nullptr,
                         buffer* positionSignal = nullptr, buffer* amountSignal = nullptr,
                         buffer* phaseSignal = nullptr);

    private:
      // A set on its way to the audio thread and back.
      struct holder {
        wavetableSet::pointer set;
        holder* older = nullptr; // for the handoff
      };
      // Which versions fit, and how much there is of the first.
      struct fit {
        UInt version = 0;
        Flt share = 1.f;

        void Follow(Dbl speed);
      };
      // One place of the cycle that is heard. A warp has up to two.
      struct tap {
        Dbl phase = 0.0;
        Flt gain = 1.f;
        Dbl speed = 1.0; // the highest of the phase, for a speed of 1 before the warp
      };
      using tapPair = std::array<tap, 2>;

      UInt Warp(Dbl at, Flt strength, tapPair& taps) const;
      Flt Read(const holder* from, const fit& versions, Flt place, Dbl at) const;
      void Take();

      // Control threads.
      mutable std::mutex edit;
      wavetableSet::pointer given;

      objectHandoff<holder> handoff;

      // The audio thread.
      holder* current = nullptr;
      holder* previous = nullptr; // while it fades to `current`
      UInt fading = 0; // samples left of that

      Flt hertz = DEFAULT_FREQUENCY;
      Flt positionNumber = 0.f;
      Flt phaseNumber = 0.f;
      Flt amountNumber = 0.f;
      WARP shape = NONE;

      bool fresh = true; // no block since reset()
      Dbl running = 0.0; // the phase, 0 to 1
      rampSmooth::state positionRamp;
      rampSmooth::state amountRamp;
      rampSmooth::state phaseRamp;
      Dbl lastOffset = 0.0; // the phase input of the last sample
      Dbl offsetSpeed = 0.0; // how fast it moves, in cycles for each sample
      Dbl speedFall = 0.0;
      UInt speedFallRate = 0; // the sample rate that is for
      std::array<fit, 2> fits; // for each tap

      buffer output;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_GENERATORS_WAVETABLEOSCILLATOR_HPP
