/*
  ==============================================================================

    stringModel.hpp
    A plucked or struck string as a digital waveguide (issue #1594).

    Written from the literature; no code was taken over. The loop with its loss
    filter and its tuning is the extended Karplus-Strong algorithm (D. Jaffe and
    J. Smith, "Extensions of the Karplus-Strong Plucked-String Algorithm", 1983;
    V. Valimaki et al., "Physical Modeling of Plucked String Instruments with
    Application to Real-Time Sound Synthesis", 1996). The way the dispersion
    filter is computed is our own, see stringModel.cpp.

  ==============================================================================
*/

#ifndef YSE_DSP_PHYSICAL_STRINGMODEL_HPP
#define YSE_DSP_PHYSICAL_STRINGMODEL_HPP

#include <array>
#include <cstddef>
#include <vector>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A string that is plucked or struck, rings on, and can be damped,
     *         bent and played again while it sounds.
     *
     *  A wave runs around a delay line of one period. Each time around it passes
     *  a loss filter, in which the high partials die faster than the low ones,
     *  and an allpass filter that spreads the partials as the stiffness of a real
     *  string does. The delay of these filters is taken off the line, so the
     *  pitch stays right at every setting.
     *
     *  @code
     *  DSP::stringModel string;
     *  string.frequency(110.f).decay(6.f).brightness(0.7f);
     *  string.pluck();                  // once
     *  DSP::buffer& out = string();     // each block
     *  @endcode
     *
     *  **Playing.** ``pluck()`` and ``strike()`` put a wave in the string, and add
     *  to what still rings. A signal at the input plays it too. The sound of a
     *  pluck or a strike depends on ``position()`` and ``hardness()`` at that
     *  moment; they do not change what rings already.
     *
     *  **Settings.** All others can change while the string sounds. They move
     *  smoothly, in about 20 ms, and at once while it is quiet. A value outside
     *  its range is brought into it, and one that is not a finite number is
     *  ignored.
     *
     *  **Level.** A full pluck peaks at about 1. The string cannot swing further
     *  than ``LOUDEST``, however it is played: over half of that it is held back
     *  more and more. A signal at the pitch of the string adds up in it, all the
     *  more with a long decay, so turn it down before the input.
     *
     *  **Memory.** The constructor allocates the lines for ``LOWEST_FREQUENCY`` at
     *  the highest sample rate it supports. Nothing allocates after that. At a
     *  higher rate the lowest note is higher.
     *
     *  Each call processes at most ``STANDARD_BUFFERSIZE`` samples. Use it from one
     *  thread at a time.
     */
    class API stringModel {
    public:
      /** @brief The sample rate the default constructor sizes the lines for. */
      static constexpr UInt HIGHEST_SAMPLERATE = 192000;

      /** @brief The lowest frequency, in Hz. */
      static constexpr Flt LOWEST_FREQUENCY = 20.f;

      /** @brief The shortest and the longest decay, in seconds. */
      static constexpr Flt SHORTEST_DECAY = 0.02f;
      static constexpr Flt LONGEST_DECAY = 60.f;

      /** @brief The largest detune, in cents. */
      static constexpr Flt LARGEST_DETUNE = 50.f;

      /** @brief No sample of the output is larger than this. */
      static constexpr Flt LOUDEST = 4.f;

      /** @brief A quiet string of 220 Hz that decays in 4 seconds.
       *
       *  Allocates.
       *
       *  @param highestSampleRate  The highest rate the memory is sized for. */
      explicit stringModel(UInt highestSampleRate = HIGHEST_SAMPLERATE);

      /** @brief The pitch, in Hz: the frequency of the first partial, whatever the
       *         stiffness. From ``LOWEST_FREQUENCY`` to an eighth of the
       *         sample rate. */
      stringModel& frequency(Flt hz);

      /** @brief The seconds in which the first partial falls by 60 dB. */
      stringModel& decay(Flt seconds);

      /** @brief How long the high partials ring, from 0 (dull) to 1 (bright).
       *
       *  Partial ``n`` dies ``1 + t (n * n - 1)`` times as fast as the first, with
       *  ``t`` = ``10 ^ (-4 * brightness) * frequency / 220``, and at most 0.9. */
      stringModel& brightness(Flt amount);

      /** @brief How stiff the string is, from 0 to 1. The partials of a stiff
       *         string are higher than whole multiples of the first, like those of
       *         a piano. See ``inharmonicity()``. */
      stringModel& stiffness(Flt amount);

      /** @brief Where the string is played, as a part of its length: 0.5 is the
       *         middle, and close to 0 is next to the end. A pluck at ``1 / n``
       *         leaves out partial ``n`` and its multiples. Counts from the next
       *         pluck or strike. */
      stringModel& position(Flt part);

      /** @brief What the string is played with, from 0 (a thumb, a felt hammer) to
       *         1 (a hard pick, a metal hammer). Counts from the next pluck or
       *         strike. */
      stringModel& hardness(Flt amount);

      /** @brief A hand on the string, from 0 (it rings) to 1 (it stops in about
       *         60 ms). */
      stringModel& damping(Flt amount);

      /** @brief How much higher the second polarization of the string is tuned, in
       *         cents.
       *
       *  A real string swings in two directions, which differ a little. The second
       *  one is softer here and rings longer, and the first one dies sooner, so that
       *  the sound beats and falls fast at first and then slowly. At 0 there is only
       *  one, which takes half the time to compute. */
      stringModel& detune(Flt cents);

      /** @brief Pluck the string: pull it aside and let go. @p velocity is from 0
       *         (nothing) to 1; a harder pluck is louder and a little brighter. */
      stringModel& pluck(Flt velocity = 1.f);

      /** @brief Strike the string with a hammer. As ``pluck()``, but it has more of
       *         the high partials, unless the hammer is soft. */
      stringModel& strike(Flt velocity = 1.f);

      /** @brief Silence the string at once. The settings stay. */
      stringModel& clear();

      /** @brief The settings, as last given and held to their range. */
      Flt frequency() const {
        return hertz;
      }
      Flt decay() const {
        return seconds;
      }
      Flt brightness() const {
        return bright;
      }
      Flt stiffness() const {
        return stiff;
      }
      Flt position() const {
        return place;
      }
      Flt hardness() const {
        return hard;
      }
      Flt damping() const {
        return damp;
      }
      Flt detune() const {
        return cents;
      }

      /** @brief Whether nothing sounds any more: the string is more than 90 dB below
       *         a full pluck, and nothing is about to play it. */
      bool quiet() const {
        return resting;
      }

      /** @brief The coefficient ``B`` of the stiff string for a @p stiffness:
       *         ``0.001 * stiffness ^ 3``.
       *
       *  Partial ``n`` is at ``frequency * n * sqrt((1 + B n n) / (1 + B))``. The
       *  filter follows that to the tenth partial within 8 cents up to C6, and within
       *  18 cents up to C7. The strings of a guitar have a ``B`` of about 0.0001,
       *  which is a stiffness of 0.45. */
      static Flt inharmonicity(Flt stiffness);

      /** @brief One block of ``STANDARD_BUFFERSIZE`` samples without an input. */
      buffer& operator()();

      /** @brief One block with a signal that plays the string. */
      buffer& operator()(buffer& in);

      /** @brief One block with the frequency (Hz) and the damping from signals, read
       *         every 32 samples. Each is at least as long as @p in; they also set
       *         the getters. */
      buffer& operator()(buffer& in, buffer& frequencySignal, buffer& dampingSignal);

    private:
      // The coefficients of one line. They move in a straight line from one step
      // of STEP samples to the next.
      enum {
        DELAY, // of the line, in samples
        LOSS_GAIN, // y = LOSS_GAIN * x + LOSS_POLE * y
        LOSS_POLE,
        FIRST_K, // the allpass filters are ladders: K is a sine, C its cosine
        FIRST_C,
        SECOND_K,
        SECOND_C,
        COEFFICIENTS
      };
      using coefficients = std::array<Dbl, COEFFICIENTS>;

      // What one line has to sound like.
      struct goal {
        Dbl period; // in samples
        Dbl loss; // of the first partial, in nepers per sample
        Dbl tilt; // the part of it that grows with the frequency
        Dbl inharmonicity;
      };

      // One polarization of the string.
      struct line {
        std::vector<Flt> memory; // `size` samples, and the first three again
        std::size_t size = 0;
        std::size_t next = 0; // where the next sample goes
        coefficients now{};
        coefficients to{}; // at the end of the next samples, when `moves`
        Dbl tuning = 0.0; // the part of a sample that the allpass filters take over
        bool moves = false;
        Dbl low = 0.0; // the loss filter
        std::array<std::array<Dbl, 2>, 2> spread{}; // the allpass filters

        void clear();
        // Go to `target` in `count` samples; at once when `jump`. True when it is
        // there after that.
        bool aim(const goal& target, UInt count, bool jump);
        // Adds `count` samples to what `in` puts in the string. Returns the peak.
        Flt run(const Flt* in, Flt* out, UInt count);
        template <bool MOVES> Flt render(const Flt* in, Flt* out, UInt count);
      };

      // A push against the string, and the same one back from its nearest end.
      struct push {
        Dbl at = 0.0; // samples since it began
        Dbl width = 0.0;
        Dbl back = 0.0;
        Dbl size = 0.0;
        bool plucked = false;
        bool active = false;
      };

      void set(Flt& setting, Flt value, Flt lowest, Flt highest);
      void play(Flt velocity, bool plucked);
      Dbl wantedPeriod() const;
      void followRate();
      // The settings move on by `count` samples, and the lines after them.
      void move(UInt count);
      // What plays the string in the next `count` samples, in `excitation`.
      bool excite(const Flt* in, UInt count);
      buffer& run(buffer* in, buffer* frequencySignal, buffer* dampingSignal, UInt length);

      static constexpr UInt STEP = 32;

      Flt hertz = 220.f;
      Flt seconds = 4.f;
      Flt bright = 0.5f;
      Flt stiff = 0.f;
      Flt place = 0.13f;
      Flt hard = 0.5f;
      Flt damp = 0.f;
      Flt cents = 0.f;

      UInt rate = 0; // the sample rate that the values below are for
      Dbl glide = 1.0; // how far a setting goes to its value in a step
      Dbl period = 0.0; // the settings where they are now
      Dbl lossRate = 0.0;
      Dbl tilt = 0.0;
      Dbl stiffNow = 0.0;
      Dbl centsNow = 0.0;
      Dbl mix = 0.0; // of the second line
      Dbl mixTo = 0.0; // at the end of the next samples
      bool changed = true; // a setting has not arrived

      std::array<line, 2> lines;
      std::array<push, 4> pushes;
      Dbl pulled = 0.0; // how far a pluck holds the string aside
      Dbl letGo = 0.0;
      Dbl offset = 0.0; // of the input signal
      bool secondRuns = false;
      bool resting = true;
      bool jumps = true; // nothing sounds, so the settings need not be smooth
      UInt silentFor = 0; // samples

      std::array<Flt, STEP> excitation{};
      std::array<Flt, STEP> second{};
      buffer output;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_PHYSICAL_STRINGMODEL_HPP
