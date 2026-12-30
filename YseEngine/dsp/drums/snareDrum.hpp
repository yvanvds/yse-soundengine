/*
  ==============================================================================

    snareDrum.hpp
    A snare drum (issue #1599).

  ==============================================================================
*/

#ifndef YSE_DSP_DRUMS_SNAREDRUM_HPP
#define YSE_DSP_DRUMS_SNAREDRUM_HPP

#include <array>

#include "drum.hpp"
#include "drumParts.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A snare drum: two modes of the skin, and noise for the snares below it.
     *
     *  The noise goes through a band pass and has an envelope of its own, so a dry skin with
     *  long snares is possible, and the other way round.
     *
     *  See ``drum`` for playing it and for the settings that all drums have.
     */
    class API snareDrum : public drum {
    public:
      /** @brief The numbers of its own settings, for ``set()``. */
      enum : UInt { TONE = FIRST_OWN, SNAP, SNAP_DECAY, BRIGHTNESS, SETTINGS };

      /** @brief A snare of 185 Hz that decays in 0.18 seconds. Allocates. */
      snareDrum();

      /** @brief The pitch of the low mode, from 80 to 600 Hz. */
      snareDrum& pitch(Flt hz);
      Flt pitch() const {
        return get(PITCH);
      }

      /** @brief The seconds in which the skin falls by 60 dB, from 0.03 to 3. */
      snareDrum& decay(Flt seconds);
      Flt decay() const {
        return get(DECAY);
      }

      /** @brief Which mode of the skin is heard, from 0 (the low one) to 1 (the high one). */
      snareDrum& tone(Flt amount);
      Flt tone() const {
        return get(TONE);
      }

      /** @brief How loud the snares are, from 0 to 1. */
      snareDrum& snap(Flt amount);
      Flt snap() const {
        return get(SNAP);
      }

      /** @brief The seconds in which the snares fall by 60 dB, from 0.03 to 3. */
      snareDrum& snapDecay(Flt seconds);
      Flt snapDecay() const {
        return get(SNAP_DECAY);
      }

      /** @brief The band of the snares, from 0 (1.2 kHz) to 1 (9.6 kHz). */
      snareDrum& brightness(Flt amount);
      Flt brightness() const {
        return get(BRIGHTNESS);
      }

    protected:
      void start() override;
      bool render(Flt* out, UInt length) override;

    private:
      std::array<detail::drumTone, 2> skin;
      std::array<detail::drumLevel, 2> skinLevel;
      detail::drumFall rattle; // the snares
      detail::drumFilter band;
      detail::drumLevel rattleLevel;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_DRUMS_SNAREDRUM_HPP
