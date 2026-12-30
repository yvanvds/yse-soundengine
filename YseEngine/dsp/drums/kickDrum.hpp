/*
  ==============================================================================

    kickDrum.hpp
    A kick drum (issue #1599).

  ==============================================================================
*/

#ifndef YSE_DSP_DRUMS_KICKDRUM_HPP
#define YSE_DSP_DRUMS_KICKDRUM_HPP

#include <array>

#include "drum.hpp"
#include "drumParts.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A kick drum: a sine that falls in pitch, with a click at the start and a soft
     *         clip.
     *
     *  The pitch starts ``drop()`` semitones too high and is on ``pitch()`` after
     *  ``dropTime()`` seconds. It falls fast at first: half of the way takes a sixth of
     *  that time.
     *
     *  The clip makes the body fuller, not louder, and it cleans up as the drum decays, so
     *  the decay is that of the setting at any ``drive()``. It gives way for high pitches,
     *  where its partials would fold back.
     *
     *  Two hits with the same velocity are the same while ``variation()`` is 0. See
     *  ``drum`` for playing it and for the settings that all drums have.
     */
    class API kickDrum : public drum {
    public:
      /** @brief The numbers of its own settings, for ``set()``. */
      enum : UInt { DROP = FIRST_OWN, DROP_TIME, CLICK, DRIVE, SETTINGS };

      /** @brief A kick of 50 Hz that decays in half a second. Allocates. */
      kickDrum();

      /** @brief The pitch after the drop, from 20 to 400 Hz. */
      kickDrum& pitch(Flt hz);
      Flt pitch() const {
        return get(PITCH);
      }

      /** @brief The seconds in which it falls by 60 dB, from 0.05 to 5. */
      kickDrum& decay(Flt seconds);
      Flt decay() const {
        return get(DECAY);
      }

      /** @brief How much higher the pitch starts, from 0 to 60 semitones. */
      kickDrum& drop(Flt semitones);
      Flt drop() const {
        return get(DROP);
      }

      /** @brief The seconds that the pitch falls, from 0.005 to 0.5. */
      kickDrum& dropTime(Flt seconds);
      Flt dropTime() const {
        return get(DROP_TIME);
      }

      /** @brief How loud the click of the beater is, from 0 to 1. */
      kickDrum& click(Flt amount);
      Flt click() const {
        return get(CLICK);
      }

      /** @brief The soft clip, from 0 (a sine) to 1. */
      kickDrum& drive(Flt amount);
      Flt drive() const {
        return get(DRIVE);
      }

    protected:
      void start() override;
      bool render(Flt* out, UInt length) override;

    private:
      Dbl fallen(Dbl at) const; // the pitch at `at` seconds, in Hz

      Dbl time = 0.0; // seconds since the hit
      Dbl phase = 0.0;
      detail::drumFall fall;
      detail::drumLevel driven;
      std::array<detail::drumTone, 2> beater; // the click
      std::array<detail::drumLevel, 2> beaterLevel;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_DRUMS_KICKDRUM_HPP
