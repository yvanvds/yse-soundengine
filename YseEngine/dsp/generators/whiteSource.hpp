/*
  ==============================================================================

    whiteSource.hpp
    The white-noise generator shared by the noise-based generators.

  ==============================================================================
*/

#ifndef YSE_DSP_GENERATORS_WHITESOURCE_HPP
#define YSE_DSP_GENERATORS_WHITESOURCE_HPP

#include <cstdint>
#include "../../headers/types.hpp"

namespace YSE {
  namespace DSP {
    namespace detail {

      /**
       *  @brief A seed of its own for a new generator, drawn from the engine's
       *         generator (issue #1493).
       *
       *  Called once, by the constructor, so two generators never play the
       *  same samples. ``YSE::RandomSeed()`` before the generators are built
       *  repeats their seeds. Every seed is a valid start for ``NextWhite``:
       *  they all lie on cycles of the same length (2^29 samples).
       */
      std::uint32_t NewWhiteSeed();

      /**
       *  @brief The seed of clone number @p index of a generator seeded with
       *         @p parent.
       *
       *  For the voices of a synth. They are cloned on the setup thread, whose
       *  random stream depends on which thread draws first, so
       *  ``YSE::RandomSeed()`` would not repeat a ``NewWhiteSeed()`` there (issue
       *  #1515).
       */
      std::uint32_t CloneSeed(std::uint32_t parent, std::uint32_t index);

      /**
       *  @brief The next white sample in [-1, 1) and advance @p state.
       *
       *  Same generator and mapping as ``DSP::noise`` (dsp/oscillators.cpp),
       *  in unsigned arithmetic so the wrap-around is defined: the low 31
       *  bits, centred. Used by ``DSP::pinkNoise`` and
       *  ``DSP::bandLimitedRandom``. Allocation-free; audio-thread safe.
       */
      inline Dbl NextWhite(std::uint32_t& state) {
        const auto bits = static_cast<std::int32_t>(state & 0x7fffffffu);
        const Dbl sample = static_cast<Dbl>(bits - 0x40000000) * (1.0 / 0x40000000);
        state = state * 435898247u + 382842987u;
        return sample;
      }

    } // namespace detail
  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_GENERATORS_WHITESOURCE_HPP
