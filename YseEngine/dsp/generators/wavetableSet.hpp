/*
  ==============================================================================

    wavetableSet.hpp
    The frames of a wavetable, each in a version for every octave (issue #1597).

    No code was taken over. See wavetableSet.cpp for what was studied.

  ==============================================================================
*/

#ifndef YSE_DSP_GENERATORS_WAVETABLESET_HPP
#define YSE_DSP_GENERATORS_WAVETABLESET_HPP

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "../../headers/defines.hpp"
#include "../../headers/types.hpp"
#include "../interpolate4.hpp"

namespace YSE {
  namespace DSP {

    /**
     *  @brief A wavetable: 1 to 256 waveforms of one cycle, the frames, for a
     *         ``wavetableOscillator`` to move through.
     *
     *  @code
     *  std::string error;
     *  auto set = DSP::wavetableSet::load("bells.wav", 0, &error);  // reads and allocates
     *  if (set == nullptr) std::cerr << error;
     *  auto vowels = DSP::wavetableSet::builtIn(DSP::wavetableSet::VOWELS);
     *  @endcode
     *
     *  **Versions.** A frame is kept in ``VERSIONS`` versions, each with half the partials
     *  of the one before: up to 1023, 512, 256 and so on down to 1. An oscillator plays the
     *  one whose partials fit below half the sample rate. Nothing in a set depends on the
     *  sample rate.
     *
     *  **Level.** The constant offset of each frame is removed. Then one gain for the whole
     *  set brings its highest peak to 1, so the frames keep their balance.
     *
     *  **Sharing.** A set does not change once it is made. Any number of oscillators, on any
     *  threads, can share it. It takes about 60 kB for each frame.
     *
     *  Making a set allocates and calculates, and ``load()`` reads a file: do it off the
     *  audio thread, and let the last ``pointer`` to it go off the audio thread too. A
     *  ``wavetableOscillator`` takes care of that for the sets it plays.
     */
    class API wavetableSet {
    public:
      /** @brief How a set is held and shared. */
      using pointer = std::shared_ptr<const wavetableSet>;

      /** @brief The sets that need no file. */
      enum BUILT_IN : Int {
        SINE_TO_SAW = 0, ///< From a sine to a falling saw, partial by partial.
        PULSE_WIDTH = 1, ///< From a square to a pulse of 5 % of the cycle.
        VOWELS = 2, ///< a, e, i, o and u, at positions 0, 0.25, 0.5, 0.75 and 1.
      };

      static constexpr UInt HIGHEST_FRAMES = 256;
      /** @brief The length of a frame in a file that does not say it, in samples. */
      static constexpr UInt DEFAULT_LENGTH = 2048;
      /** @brief The longest file that is taken as one cycle, in samples. */
      static constexpr UInt LONGEST_CYCLE = 4096;
      static constexpr UInt SHORTEST_LENGTH = 4; ///< Of a frame that is given, in samples.
      static constexpr UInt LONGEST_LENGTH = 8192; ///< Of a frame that is given, in samples.
      static constexpr UInt VERSIONS = 11;

      /**
       *  @brief A set from samples in memory.
       *
       *  @param samples  The frames, one after the other.
       *  @param count    How many samples there are.
       *  @param length   The length of a frame, ``SHORTEST_LENGTH`` to ``LONGEST_LENGTH``.
       *                  With 0, up to ``LONGEST_CYCLE`` samples are one frame, and more
       *                  are cut in frames of ``DEFAULT_LENGTH``. Samples after the last
       *                  whole frame are left out.
       *  @param error    Gets the reason when there is no set. May be null.
       *  @return  Null without a whole frame, with more than ``HIGHEST_FRAMES``, or with a
       *           sample that is not a finite number.
       */
      static pointer create(const Flt* samples, std::size_t count, UInt length = 0,
                            std::string* error = nullptr);

      /**
       *  @brief A set from a sound file: WAV, FLAC or another format the engine reads.
       *
       *  The left channel is used. The sample rate of the file does not matter. A ``clm``
       *  chunk, which other synthesizers write, gives the length of a frame. Without one it
       *  is @p length, by the rules of ``create()``.
       *
       *  @param path    The file. The virtual file system of the host (``IO()``) is used
       *                 when it is active.
       *  @param length  See ``create()``.
       *  @param error   Gets the reason when there is no set. May be null.
       *  @return  Null for a file that cannot be read, that is cut off or empty, or that
       *           ``create()`` refuses.
       */
      static pointer load(const char* path, UInt length = 0, std::string* error = nullptr);

      /** @brief One of the built-in sets. It is made at the first call, which allocates, and
       *         shared after that. */
      static pointer builtIn(BUILT_IN which);

      /** @brief How many frames it has, 1 to ``HIGHEST_FRAMES``. */
      UInt frames() const {
        return frameCount;
      }

      /** @brief The highest partial that @p version can have. */
      static constexpr UInt partials(UInt version) {
        return version == 0 ? 1023U : version < VERSIONS ? 1024U >> version : 0U;
      }

      /** @brief The value of @p frame at @p phase, 0 up to but not including 1. A version
       *         from ``VERSIONS`` on is silent. The frame is not checked. Any thread. */
      Flt value(UInt frame, UInt version, Dbl phase) const {
        if (version >= VERSIONS) return 0.f;
        const Dbl at = phase * static_cast<Dbl>(TableLength(version));
        const auto index = static_cast<UInt>(at);
        const Flt* x = tables.data() + TableAt(frame, version) + index;
        return interpolate4::kernel(x[-1], x[0], x[1], x[2],
                                    static_cast<Flt>(at - static_cast<Dbl>(index)));
      }

    private:
      struct spectrum;

      explicit wavetableSet(const std::vector<spectrum>& frames);

      // Eight samples for a cycle of the highest partial, so that the interpolation is clean.
      // Four in version 0, which is for the lowest notes.
      static constexpr UInt TableLength(UInt version) {
        const UInt length = 8192U >> version;
        return length > 4096U ? 4096U : length < 512U ? 512U : length;
      }
      // For the interpolation: samples that a table repeats at each side.
      static constexpr UInt BEFORE = 1;
      static constexpr UInt AFTER = 2;

      std::size_t TableAt(UInt frame, UInt version) const {
        return starts[version] +
               static_cast<std::size_t>(frame) * (TableLength(version) + BEFORE + AFTER) + BEFORE;
      }

      UInt frameCount;
      std::array<std::size_t, VERSIONS> starts{}; // where the tables of a version begin
      std::vector<Flt> tables; // by version, then by frame
    };

  } // namespace DSP
} // namespace YSE

#endif // YSE_DSP_GENERATORS_WAVETABLESET_HPP
