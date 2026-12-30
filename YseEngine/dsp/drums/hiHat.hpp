/*
  ==============================================================================

    hiHat.hpp
    A hi-hat (issue #1599).

  ==============================================================================
*/

#ifndef YSE_DSP_DRUMS_HIHAT_HPP
#define YSE_DSP_DRUMS_HIHAT_HPP

#include <array>

#include "../generators/bandLimitedOscillators.hpp"
#include "drum.hpp"
#include "drumParts.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A hi-hat: six square waves that are out of tune with each other, and noise,
     *         through a high pass and a band pass.
     *
     *  A decay of about 0.08 seconds is a closed hat, and one of 0.5 or more an open hat. For
     *  both in one place use two of them, and ``choke()`` the open one when the closed one is
     *  hit.
     *
     *  The squares start each hit at other places in their cycle, so no two hits are the
     *  same. See ``drum`` for playing it and for the settings that all drums have.
     */
    class API hiHat : public drum {
    public:
      /** @brief The numbers of its own settings, for ``set()``. */
      enum : UInt { METAL = FIRST_OWN, BRIGHTNESS, SETTINGS };

      /** @brief A closed hat that decays in 0.08 seconds. Allocates. */
      hiHat();

      /** @brief The pitch of the lowest square, from 100 to 2000 Hz. It moves the sound of the
       *         metal, and has no note. */
      hiHat& pitch(Flt hz);
      Flt pitch() const {
        return get(PITCH);
      }

      /** @brief The seconds in which it falls by 60 dB, from 0.02 to 5. */
      hiHat& decay(Flt seconds);
      Flt decay() const {
        return get(DECAY);
      }

      /** @brief From 0 (only noise) to 1 (only the squares). */
      hiHat& metal(Flt amount);
      Flt metal() const {
        return get(METAL);
      }

      /** @brief Where the high pass is, from 0 (2.5 kHz) to 1 (8.7 kHz). */
      hiHat& brightness(Flt amount);
      Flt brightness() const {
        return get(BRIGHTNESS);
      }

    protected:
      void start() override;
      bool render(Flt* out, UInt length) override;

    private:
      std::array<blRect, 6> squares;
      detail::drumFall fall;
      detail::drumFilter high;
      detail::drumFilter band;
      detail::drumLevel squaresLevel;
      detail::drumLevel noiseLevel;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_DRUMS_HIHAT_HPP
