/*
  ==============================================================================

    handClap.hpp
    A hand clap (issue #1599).

  ==============================================================================
*/

#ifndef YSE_DSP_DRUMS_HANDCLAP_HPP
#define YSE_DSP_DRUMS_HANDCLAP_HPP

#include "drum.hpp"
#include "drumParts.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A hand clap: a few bursts of noise close together, as of hands that are not
     *         quite in time, of which the last one decays. All of it goes through a band pass.
     *
     *  See ``drum`` for playing it and for the settings that all drums have.
     */
    class API handClap : public drum {
    public:
      /** @brief The numbers of its own settings, for ``set()``. */
      enum : UInt { SPREAD = FIRST_OWN, BURSTS, SETTINGS };

      /** @brief Four claps of 1100 Hz, of which the last decays in 0.3 seconds. Allocates. */
      handClap();

      /** @brief The middle of the band pass, from 300 to 5000 Hz. */
      handClap& pitch(Flt hz);
      Flt pitch() const {
        return get(PITCH);
      }

      /** @brief The seconds in which the last burst falls by 60 dB, from 0.03 to 3. */
      handClap& decay(Flt seconds);
      Flt decay() const {
        return get(DECAY);
      }

      /** @brief The seconds from one burst to the next, from 0.002 to 0.04. */
      handClap& spread(Flt seconds);
      Flt spread() const {
        return get(SPREAD);
      }

      /** @brief How many bursts there are, from 1 to 8, with the last one. It counts from
       *         the next hit. */
      handClap& bursts(Flt count);
      Flt bursts() const {
        return get(BURSTS);
      }

    protected:
      void start() override;
      bool render(Flt* out, UInt length) override;

    private:
      UInt burst = 0; // which one sounds, from 1
      UInt last = 1;
      Dbl since = 0.0; // samples since it began
      detail::drumFall fall;
      detail::drumFilter band;
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_DRUMS_HANDCLAP_HPP
