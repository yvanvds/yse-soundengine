/*
  ==============================================================================

    heldNotes.hpp
    The notes that a player holds, by key or by pedal (issue #1474).

  ==============================================================================
*/

#ifndef YSE_SYNTH_HELDNOTES_HPP
#define YSE_SYNTH_HELDNOTES_HPP

#include <array>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief Which notes of one instrument are held on one channel: their key is
     *         down, or a pedal keeps them.
     *
     *  This is what makes the next note legato. It follows the keys, not the
     *  voices, so a note whose sample ended or whose voice was stolen still
     *  counts. ``YSE::synth`` and ``DSP::sfzSampler`` share it, so legato means
     *  the same for both. One thread, no allocation.
     */
    class heldNotes {
    public:
      /** @brief Key @p note (0..127) went down. */
      void press(int note) {
        set(down, note);
      }
      /** @brief Key @p note went up, with the sustain pedal down or not. */
      void release(int note, bool sustain) {
        if (sustain && test(down, note)) set(sustained, note);
        clear(down, note);
      }
      /** @brief Every key went up, with the sustain pedal down or not. */
      void releaseAll(bool sustain) {
        if (sustain) {
          sustained[0] |= down[0];
          sustained[1] |= down[1];
        }
        down = {};
      }
      /** @brief The sustain pedal came up. */
      void sustainUp() {
        sustained = {};
      }
      /** @brief The sostenuto pedal went down: it holds the keys that are. */
      void sostenutoDown() {
        captured[0] |= down[0];
        captured[1] |= down[1];
      }
      /** @brief The sostenuto pedal holds key @p note, if it is down. */
      void capture(int note) {
        if (test(down, note)) set(captured, note);
      }
      /** @brief The sostenuto pedal came up. */
      void sostenutoUp() {
        captured = {};
      }
      /** @brief Nothing is held any more. */
      void reset() {
        down = sustained = captured = {};
      }
      /** @brief Whether a note other than @p note is held. */
      bool anyBut(int note) const {
        bits others{down[0] | sustained[0] | captured[0], down[1] | sustained[1] | captured[1]};
        clear(others, note);
        return (others[0] | others[1]) != 0;
      }

    private:
      using bits = std::array<std::uint64_t, 2>; // one per key
      static std::size_t word(int note) {
        return static_cast<std::size_t>((note >> 6) & 1);
      }
      static std::uint64_t mask(int note) {
        return std::uint64_t{1} << (note & 63);
      }
      static void set(bits& keys, int note) {
        keys[word(note)] |= mask(note);
      }
      static void clear(bits& keys, int note) {
        keys[word(note)] &= ~mask(note);
      }
      static bool test(const bits& keys, int note) {
        return (keys[word(note)] & mask(note)) != 0;
      }

      bits down{};
      bits sustained{}; // key up, held by the sustain pedal
      bits captured{}; // held by the sostenuto pedal, key up or down
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_HELDNOTES_HPP
