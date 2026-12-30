/*
  ==============================================================================

    tomDrum.hpp
    A tom (issue #1599).

  ==============================================================================
*/

#ifndef YSE_DSP_DRUMS_TOMDRUM_HPP
#define YSE_DSP_DRUMS_TOMDRUM_HPP

#include <array>

#include "drum.hpp"
#include "drumParts.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A tom: a sine with a small fall in pitch, a second mode of the skin, and some
     *         noise of the stick.
     *
     *  The pitch starts ``drop()`` semitones too high and is on ``pitch()`` after a tenth of a
     *  second. The second mode is at 1.59 times the pitch, where a round skin has it, and
     *  decays sooner.
     *
     *  See ``drum`` for playing it and for the settings that all drums have.
     */
    class API tomDrum : public drum {
    public:
      /** @brief The numbers of its own settings, for ``set()``. */
      enum : UInt { DROP = FIRST_OWN, NOISE, SETTINGS };

      /** @brief A tom of 110 Hz that decays in 0.6 seconds. Allocates. */
      tomDrum();

      /** @brief The pitch after the drop, from 40 to 1000 Hz. */
      tomDrum& pitch(Flt hz);
      Flt pitch() const {
        return get(PITCH);
      }

      /** @brief The seconds in which it falls by 60 dB, from 0.05 to 5. */
      tomDrum& decay(Flt seconds);
      Flt decay() const {
        return get(DECAY);
      }

      /** @brief How much higher the pitch starts, from 0 to 24 semitones. */
      tomDrum& drop(Flt semitones);
      Flt drop() const {
        return get(DROP);
      }

      /** @brief How loud the stick is, from 0 to 1. */
      tomDrum& noise(Flt amount);
      Flt noise() const {
        return get(NOISE);
      }

    protected:
      void start() override;
      bool render(Flt* out, UInt length) override;

    private:
      Dbl fallen(Dbl at) const; // the pitch at `at` seconds, in Hz

      Dbl time = 0.0; // seconds since the hit
      std::array<detail::drumTone, 2> skin;
      detail::drumLevel upperLevel;
      detail::drumFall stick;
      detail::drumFilter band;
      detail::drumLevel stickLevel;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_DRUMS_TOMDRUM_HPP
