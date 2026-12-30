/*
  ==============================================================================

    drum.hpp
    What the synthesized drums have in common (issue #1599).

    The drums are our own design. No code was taken over.

  ==============================================================================
*/

#ifndef YSE_DSP_DRUMS_DRUM_HPP
#define YSE_DSP_DRUMS_DRUM_HPP

#include <array>
#include <cstdint>

#include "../../headers/constants.hpp"
#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../buffer.hpp"

namespace YSE {
  namespace DSP {

    /** @brief One setting of a ``drum``. */
    struct drumSetting {
      const char* name; ///< In lower case, such as ``drop_time``.
      const char* unit; ///< ``Hz``, ``s``, ``semitones``, or empty.
      Flt lowest;
      Flt highest;
      Flt initial;
      bool whole = false; ///< Only whole numbers.
    };

    /**
     *  @brief The base of the drums: ``kickDrum``, ``snareDrum``, ``tomDrum``,
     *         ``hiHat`` and ``handClap``.
     *
     *  @code
     *  DSP::kickDrum kick;
     *  kick.pitch(45.f).decay(0.8f).drive(0.5f);
     *  kick.trigger(0.9f);                    // once
     *  DSP::buffer& out = kick.process();     // each block
     *  @endcode
     *
     *  **Playing.** ``trigger()`` starts a hit, which ends by itself. If the last one
     *  still sounds, that one fades out in ``FADE`` seconds below the new one, so
     *  nothing clicks. ``choke()`` does the same without a new hit. Both work from the
     *  start of the next block.
     *
     *  **Velocity.** The level goes with the square of it, so a velocity of a half is 12
     *  dB softer. A soft hit is also darker, and has less click, snap or noise.
     *  ``dynamics()`` says how much. The settings are those of a hit at full velocity.
     *
     *  **Settings.** All of them can change while it sounds. A value outside its range is
     *  brought into it, and one that is not a finite number is ignored. ``setting()``
     *  describes them, and ``set()`` and ``get()`` reach them by their number, for a
     *  host that makes controls of them.
     *
     *  **Decay** is in seconds, to 60 dB below the start. The hit ends at 100 dB below it.
     *
     *  **Random.** The noise and the differences between hits have a sequence of their
     *  own for each drum. ``seed()`` restarts it, and ``YSE::RandomSeed()`` before the
     *  drums are built repeats them all.
     *
     *  **Level.** A full hit peaks at about 1, or up to 1.5 with extreme settings.
     *
     *  The class allocates in its constructor only. Use it from one thread at a time.
     */
    class API drum {
    public:
      /** @brief The seconds in which a choke, or a new hit, silences the last one. */
      static constexpr Flt FADE = 0.006f;

      /** @brief The numbers of the settings that every drum has. Those of its own follow
       *         from ``FIRST_OWN``. */
      enum : UInt { PITCH, DECAY, DYNAMICS, VARIATION, FIRST_OWN };

      /** @brief No drum has more settings than this. */
      static constexpr UInt MOST_SETTINGS = 12;

      virtual ~drum();

      /** @brief Start a hit. @p velocity is from 0 (nothing) to 1. */
      drum& trigger(Flt velocity = 1.f);

      /** @brief Stop what sounds, in ``FADE`` seconds. */
      drum& choke();

      /** @brief Silence it at once. The settings stay. */
      drum& clear();

      /** @brief The next @p length samples, at most ``STANDARD_BUFFERSIZE``. */
      buffer& process(UInt length = STANDARD_BUFFERSIZE);

      /** @brief Whether something sounds. When it is false, ``process()`` gives exact
       *         silence. */
      bool isActive() const {
        return sounding || tailLeft > 0;
      }

      /** @brief How much darker a soft hit is, from 0 (only the level changes) to 1. */
      drum& dynamics(Flt amount);
      Flt dynamics() const {
        return get(DYNAMICS);
      }

      /** @brief How much the hits differ, from 0 to 1. At 1 the pitch is up to a semitone
       *         off, the decay up to a quarter longer or a fifth shorter, and the level
       *         up to 4 dB lower. */
      drum& variation(Flt amount);
      Flt variation() const {
        return get(VARIATION);
      }

      /** @brief Restart the random sequence from @p value: two drums with the same seed,
       *         settings and hits give the same samples. */
      drum& seed(std::uint32_t value);

      /** @brief How many settings it has. */
      UInt settings() const {
        return count;
      }

      /** @brief What setting @p index is, from 0. An index that is too high gives the last
       *         one. */
      const drumSetting& setting(UInt index) const;

      /** @brief Change setting @p index. One that does not exist is ignored. */
      drum& set(UInt index, Flt value);

      /** @brief Setting @p index as it is, or 0 when it does not exist. */
      Flt get(UInt index) const {
        return index < count ? values[index] : 0.f;
      }

    protected:
      // `table` stays in use, so it is a static one.
      template <std::size_t SIZE>
      explicit drum(const std::array<drumSetting, SIZE>& table) : drum(table.data(), SIZE) {
        static_assert(SIZE >= FIRST_OWN && SIZE <= MOST_SETTINGS, "the number of settings");
      }
      drum(const drum&) = default;
      drum& operator=(const drum&) = default;

      // A new hit: the state goes to that of its first sample.
      virtual void start() = 0;
      // Writes at most detail::DRUM_STEP samples of the hit, without its level. Returns
      // false when it is over.
      virtual bool render(Flt* out, UInt length) = 0;

      // The next number from -1 to 1.
      Flt white();

      // Of the hit that sounds.
      Dbl rate = 44100.0; // the sample rate, for this step
      Dbl hertz() const; // the pitch
      Dbl seconds(UInt index = DECAY) const; // the decay, or another one
      Flt hard = 1.f; // 1 for a full hit, and less for one that has to be darker

    private:
      drum(const drumSetting* table, UInt count);
      void hit(Flt* out, UInt length); // `length` samples, with its level
      void retire(); // what sounds becomes a tail that fades out

      static constexpr UInt LONGEST_TAIL = 1152; // samples: FADE at 192 kHz

      const drumSetting* table;
      UInt count;
      std::array<Flt, MOST_SETTINGS> values{};

      std::uint32_t random;
      bool sounding = false;
      bool heard = false; // some of the hit went out
      Flt level = 0.f;
      Dbl tuning = 1.0; // from the variation
      Dbl longer = 1.0;

      std::array<Flt, LONGEST_TAIL> tail{};
      UInt tailAt = 0;
      UInt tailLeft = 0;
      buffer output;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_DRUMS_DRUM_HPP
