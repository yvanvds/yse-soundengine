/*
  ==============================================================================

    fmMatrix.hpp
    Six operators that modulate each other through a free matrix (issue #1602).

    Written from the literature; no code was taken over. The method is that of
    J. Chowning, "The Synthesis of Complex Audio Spectra by Means of Frequency
    Modulation", 1973. It has nothing to do with the DX7 engine in fm/msfa.

  ==============================================================================
*/

#ifndef YSE_DSP_FM_FMMATRIX_HPP
#define YSE_DSP_FM_FMMATRIX_HPP

#include <array>
#include <cstddef>
#include <cstdint>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"
#include "../oversampling/oversampler.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief One note of FM synthesis: six oscillators with an envelope, the operators, of
     *         which any can modulate the phase of any other, and its own.
     *
     *  @code
     *  DSP::fmMatrix bell;
     *  DSP::fmMatrix::settings one = bell.get(0);
     *  one.decay = 4.f;
     *  one.sustain = 0.f;
     *  bell.set(0, one);                // operator 0 is heard, see output()
     *  one.ratio = 3.5f;
     *  one.decay = 2.f;
     *  bell.set(1, one);
     *  bell.modulation(1, 0, 3.f);      // operator 1 moves the phase of 0 by 3 radians
     *
     *  bell.start(440.f);               // once
     *  DSP::buffer& out = bell();       // each block
     *  bell.release();                  // the key comes up
     *  @endcode
     *
     *  Operators are numbered from 0. A new one is a sine at the pitch of the note, and only
     *  the first is heard.
     *
     *  **The matrix.** ``modulation(from, to, radians)`` says how far an operator at full
     *  level moves the phase of another one: the modulation index. ``output(op, amount)``
     *  says how much of an operator is heard. An operator can do both. What goes through a
     *  modulator, such as its envelope, counts for every sample.
     *
     *  **Loops.** Any loop is allowed. An operator that modulates itself hears the mean of
     *  its last two samples, so that it does not flip at each sample when that is strong. A
     *  loop of more operators has one sample of delay where one of them modulates one with a
     *  higher number; a loop that is closed while a note sounds has it where it was closed.
     *  Without a loop there is no delay. These are samples at the inner rate,
     *  so ``quality()`` changes the sound of a loop a little.
     *
     *  **Aliasing.** FM makes partials without end, more with a larger index, and those over
     *  half the sample rate fold back. ``quality()`` runs the operators at a higher rate, for
     *  as many times the cost. ``limitIndex()``, which is on, lets the modulation become less
     *  for notes above C6: half as much for each octave, so that the sound does not get wider
     *  there. An operator with a frequency over half the sample rate is silent.
     *
     *  **Settings.** All can change while the note sounds, except ``settings::phase``. They
     *  move smoothly, in about 20 ms, from the next step of 32 samples on. A value outside its
     *  range is brought into it, and one that is not a finite number is ignored.
     *
     *  **Cost.** That of the operators that are heard, directly or through others. One with a
     *  level of 0, or whose envelope is over, costs next to nothing.
     *
     *  **Level.** An operator swings between -1 and 1 at most. The output is their sum,
     *  without what is below 5 Hz: a modulator can make a constant part.
     *
     *  Only the constructors allocate. A block has 1 to ``STANDARD_BUFFERSIZE`` samples, and
     *  how the sound is cut into blocks makes no difference. Use it from one thread at a time.
     */
    class API fmMatrix {
    public:
      /** @brief How many operators there are. */
      static constexpr UInt OPERATORS = 6;

      /** @brief The waves an operator can have. They have no constant part, and all but the
       *         sine have partials of their own, for more to fold back. */
      enum WAVEFORM {
        SINE, ///< One partial.
        HALF_SINE, ///< The upper half of a sine, and then nothing.
        RECTIFIED_SINE, ///< A sine with the lower half turned up: an octave higher.
        QUARTER_SINE, ///< The rising quarters of that one, and nothing between them.
        TRIANGLE, ///< A triangle with rounded corners.
        SAW, ///< A saw with a soft edge.
        SQUARE, ///< A square with soft edges.
        WAVEFORM_COUNT_, ///< Sentinel: number of waves, not a valid one. Keep last.
      };

      static constexpr Flt LOWEST_RATIO = 0.01f; ///< Of ``settings::ratio``.
      static constexpr Flt HIGHEST_RATIO = 64.f; ///< Of ``settings::ratio``.
      static constexpr Flt LOWEST_FREQUENCY = 0.01f; ///< Of a fixed one, in Hz.
      static constexpr Flt HIGHEST_FREQUENCY = 20000.f; ///< Of a fixed one, in Hz.
      static constexpr Flt LARGEST_FINE = 100.f; ///< To either side, in cents.
      static constexpr Flt LARGEST_KEY_TRACKING = 24.f; ///< To either side, in dB per octave.
      static constexpr Flt LONGEST_TIME = 20.f; ///< Of each part of an envelope, in seconds.
      static constexpr Flt LARGEST_INDEX = 20.f; ///< Of ``modulation()``, in radians.

      /** @brief What one operator is. */
      struct settings {
        WAVEFORM waveform = SINE; ///< Another one fades in over 5 ms.
        bool fixed = false; ///< Plays ``frequency``, whatever the note is, and not ``ratio``.
        Flt ratio = 1.f; ///< Times the frequency of the note, from 0.01 to 64.
        Flt frequency = 440.f; ///< When ``fixed``: from 0.01 to 20000 Hz.
        Flt fine = 0.f; ///< Tuning on top of either, from -100 to 100 cents.

        Flt level = 1.f; ///< In [0, 1], for what is heard and for what it modulates.
        Flt velocity = 0.f; ///< How much the velocity counts for the level, in [0, 1].
        /** How much louder it is for a higher key, from -24 to 24 dB per octave, counted from
         *  middle C. The level does not get over 1. */
        Flt keyTracking = 0.f;
        Flt phase = 0.f; ///< Where in the wave a note starts, in [0, 1].

        Flt delay = 0.f; ///< Seconds before the attack.
        Flt attack = 0.002f; ///< Seconds to full level, in a straight line.
        Flt hold = 0.f; ///< Seconds at full level.
        /** Seconds in which it falls to the sustain: the distance to it is 60 dB less then. */
        Flt decay = 1.f;
        Flt sustain = 1.f; ///< The level for as long as the key is down, in [0, 1].
        Flt release = 0.2f; ///< Seconds to 60 dB down, once the key is up.
      };

      /** @brief A quiet one. Allocates. */
      fmMatrix();

      /** @brief One with the same settings, but quiet: for a voice that is cloned.
       *         Allocates. */
      fmMatrix(const fmMatrix& other);
      fmMatrix& operator=(const fmMatrix&) = delete;

      // ---- settings ------------------------------------------------------------

      /** @brief Give operator @p op these settings. Does nothing for a number that is not
       *         one of an operator, as all functions below. */
      fmMatrix& set(UInt op, const settings& to);

      /** @brief The settings of an operator, as far as they were in range; those of the
       *         first for a number that is no operator. */
      const settings& get(UInt op) const;

      /** @brief How far operator @p from moves the phase of @p to, from 0 to 20 radians. The
       *         same number twice is feedback. */
      fmMatrix& modulation(UInt from, UInt to, Flt radians);
      Flt modulation(UInt from, UInt to) const;

      /** @brief How much of an operator is heard, in [0, 1]: 1 for the first, and 0 for the
       *         others. */
      fmMatrix& output(UInt op, Flt amount);
      Flt output(UInt op) const;

      /** @brief How many times the sample rate the operators run at: 1, 2 or 4. Another
       *         number is brought down to one of these, and 0 becomes 1. It starts at 2.
       *
       *  The sound is 0, 27 or 31 samples late. A new quality fades in over 7 ms. */
      fmMatrix& quality(UInt times);
      UInt quality() const {
        return wanted;
      }

      /** @brief Whether the modulation becomes less above C6. */
      fmMatrix& limitIndex(bool on);
      bool limitIndex() const {
        return limited;
      }

      // ---- playing -------------------------------------------------------------

      /** @brief Start a note from rest, whatever sounded before.
       *  @param hertz     Its frequency, also what ``settings::keyTracking`` goes by.
       *  @param velocity  In [0, 1]. */
      fmMatrix& start(Flt hertz, Flt velocity = 1.f);

      /** @brief Start a note from what sounds: the envelopes start from the level they have,
       *         and the phases go on, so that nothing jumps. As ``start()`` when it is
       *         quiet. */
      fmMatrix& restart(Flt hertz, Flt velocity = 1.f);

      /** @brief The key comes up: all envelopes go to their release. */
      fmMatrix& release();

      /** @brief Move the pitch of the note, in a number of samples that starts now, by equal
       *         steps of pitch. */
      fmMatrix& pitch(Flt hertz, UInt samples = 0);

      /** @brief Whether the note is over: released, and nothing that is heard is left. */
      bool quiet() const;

      /** @brief Stop at once, and be quiet. */
      fmMatrix& clear();

      /** @brief The next @p count samples, at most ``STANDARD_BUFFERSIZE``. The buffer
       *         belongs to this object, and is valid until the next call. */
      buffer& operator()(UInt count = STANDARD_BUFFERSIZE);

    private:
      // What moves is computed once for so many samples, and goes in a straight line
      // between. These steps count from the start of the note, not of the block.
      static constexpr UInt STEP = 32;
      static constexpr UInt HIGHEST_QUALITY = 4;

      using mask = std::uint32_t; // a bit for each operator
      template <typename T> using each = std::array<T, OPERATORS>;

      // Goes from `now` to `end` in one step.
      template <typename T> struct line {
        T now = 0;
        T end = 0;
        T rise = 0; // for each sample
        T at(T place) const {
          return now + rise * place;
        }
      };

      enum STAGE { OVER, DELAY, ATTACK, HOLD, DECAY, SUSTAIN, RELEASE };
      struct contour {
        STAGE stage = OVER;
        Dbl level = 0.0;
        Dbl left = 0.0; // of DELAY and HOLD, in samples
      };
      // What the times of an envelope come to at a sample rate.
      struct contourRates {
        Dbl hold = 0.0; // samples
        Dbl rise = 0.0; // for each sample
        Dbl sustain = 0.0;
        Dbl decayLog = 0.0; // the logarithm of the factor for each sample
        Dbl releaseLog = 0.0;
        Dbl decay = 0.0; // the factor for each sample at the inner rate
        Dbl release = 0.0;
      };

      struct oscillator {
        contour envelope;
        contourRates rates;
        Dbl phase = 0.0; // cycles
        line<Dbl> turn; // cycles for each sample
        Dbl tuning = 0.0; // octaves, from the note or from 1 Hz
        bool fixed = false; // which of these
        line<Flt> gain;
        line<Flt> heard;
        WAVEFORM wave = SINE;
        WAVEFORM next = SINE; // fades in by `mix`
        line<Flt> mix;
        Flt last = 0.f; // its last sample, and the one before
        Flt older = 0.f;
      };

      // Everything that a sample changes. None of it depends on the inner rate, but for the
      // factors in contourRates.
      struct state {
        each<oscillator> ops;
        each<each<line<Flt>>> cells; // [to][from], in cycles
        each<mask> sources{}; // what modulates each one, without itself
        each<mask> late{}; // those of them that are read a sample late
        each<UInt> order{}; // in which they are computed
        mask active = 0; // those that are computed in this step
        UInt times = 1;
        UInt place = 0; // in the step
        std::uint64_t clock = 0; // at the start of the step
        Dbl note = 0.0; // at the end of the step, in octaves from 1 Hz
        std::uint32_t seen = 0; // of `revision`
        bool moving = true;
        bool fresh = true; // everything is at its target at once
      };
      struct engine {
        state now;
        oversampler over{HIGHEST_QUALITY};
      };

      template <typename WORK> void withEngines(WORK&& work);
      void weigh();
      void gate(engine& e) const;
      void shape(state& s) const;
      Dbl noteAt(std::uint64_t time) const;
      void cut(state& s) const;
      void step(state& s) const;
      void move(state& s) const;
      static void arrange(state& s, const each<mask>& sources);
      static void choose(state& s);
      static void pass(contour& e, const contourRates& r);
      static void draw(contour& e, const contourRates& r, UInt times, UInt count, Flt* out);
      void run(engine& e, UInt count, Flt* out);
      void operate(state& s, UInt count, Flt* out) const;

      // The settings, and what follows from them.
      each<settings> ops;
      each<each<Flt>> matrix{}; // [to][from], in radians
      each<Flt> outputs{};
      UInt wanted = 2;
      bool limited = true;
      std::uint32_t revision = 1; // goes up with each change

      // The note.
      each<Flt> loudness{};
      Dbl key = 8.0; // in octaves from 1 Hz
      Flt velocity = 1.f;
      bool held = false;
      struct {
        Dbl from = 8.0;
        Dbl to = 8.0;
        std::uint64_t start = 0;
        UInt length = 0;
      } glide;

      std::array<engine, 2> engines; // the second for a change of quality
      std::size_t current = 0;
      UInt fading = 0; // samples left

      const Flt* waves; // the tables, for all of them
      buffer silence;
      buffer result;
      Dbl blockedIn = 0.0; // of the filter that takes away the constant part
      Dbl blockedOut = 0.0;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_FM_FMMATRIX_HPP
