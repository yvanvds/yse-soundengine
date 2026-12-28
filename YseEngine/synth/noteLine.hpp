/*
  ==============================================================================

    noteLine.hpp
    The line that the notes of one voice group make on one channel (issue #1588).

  ==============================================================================
*/

#ifndef YSE_SYNTH_NOTELINE_HPP
#define YSE_SYNTH_NOTELINE_HPP

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>

#include "../headers/types.hpp"
#include "heldNotes.hpp"
#include "synth.hpp"

namespace YSE {
  namespace SYNTH {

    /** @brief The pitch of a note: a straight line in semitones to that of its key,
     *         or just that. */
    struct pitchGlide {
      Flt from = 0.f, to = 0.f; // MIDI note numbers
      int pos = 0, length = 0; // samples; a length of 0 is no glide

      Flt at(int samples) const {
        if (samples >= length) return to;
        return from + (to - from) * (static_cast<Flt>(samples) / static_cast<Flt>(length));
      }
      Flt now() const {
        return at(pos);
      }
    };

    /**
     *  @brief The keys that the mono modes choose from, and what a glide has to know
     *         of the note before.
     *
     *  Only a key that is struck in a mono mode, and that sounds, is one of the keys
     *  here. A pedal does not count, but for the key it holds when the line gets
     *  there.
     *
     *  Audio thread only, no allocation. A key is 0..127.
     */
    class noteLine {
    public:
      static constexpr int kKeys = 128;

      // ---- the keys that are down ----------------------------------------

      void press(int key, Flt velocity) {
        const auto k = static_cast<std::size_t>(key);
        down.set(k);
        caught.reset(k);
        struck[k] = ++strokes;
        velocities[k] = velocity;
      }
      /** @brief Key @p key went up. False when it was not one of the keys here. */
      bool release(int key) {
        if (key < 0 || key >= kKeys) return false;
        const auto k = static_cast<std::size_t>(key);
        const bool was = down.test(k);
        down.reset(k);
        caught.reset(k);
        return was;
      }
      /** @brief Every key went up, with the sustain pedal down or not. What a pedal
       *         holds goes on. */
      void keysUp(bool sustain) {
        down.reset();
        caught.reset();
        held.releaseAll(sustain);
        note = -1;
      }
      /** @brief No key is down, and no pedal holds one. */
      void releaseAll() {
        down.reset();
        caught.reset();
        held.reset();
        note = -1;
      }
      /** @brief Nothing sounds any more: the next note is a first one. */
      void reset() {
        releaseAll();
        slot = lastSlot = lastNote = -1;
      }
      void sostenutoDown() {
        caught |= down;
      }
      /** @brief The sostenuto pedal holds key @p key, if it is down. */
      void capture(int key) {
        if (key < 0 || key >= kKeys) return;
        const auto k = static_cast<std::size_t>(key);
        if (down.test(k)) caught.set(k);
      }
      void sostenutoUp() {
        caught.reset();
      }
      /** @brief Whether the sostenuto pedal holds key @p key when it goes up. */
      bool isCaught(int key) const {
        return key >= 0 && key < kKeys && caught.test(static_cast<std::size_t>(key));
      }
      bool anyDownBut(int key) const {
        std::bitset<kKeys> others = down;
        others.reset(static_cast<std::size_t>(key));
        return others.any();
      }
      /** @brief The key with @p first among those that are down, or -1. */
      int pick(NOTE_PRIORITY first) const {
        int best = -1;
        for (int k = 0; k < kKeys; ++k) {
          if (down.test(static_cast<std::size_t>(k)) && (best < 0 || precedes(k, best, first)))
            best = k;
        }
        return best;
      }
      /** @brief Whether key @p key, struck now, would be that one. */
      bool takes(int key, NOTE_PRIORITY first) const {
        const int best = pick(first);
        return best < 0 || best == key || first == PRIORITY_LAST || precedes(key, best, first);
      }
      Flt velocity(int key) const {
        return velocities[static_cast<std::size_t>(key)];
      }

      // ---- the line of a mono mode ---------------------------------------

      // As of its last note: a new setting counts from the next one.
      MONO_MODE mode = MONO_OFF;
      NOTE_PRIORITY priority = PRIORITY_LAST;
      int slot = -1; // the voice that plays it, while that voice says so too
      int note = -1; // where it went last; -1 once that key is up

      // ---- glides --------------------------------------------------------

      heldNotes held; // every note of the group on the channel, mono or not
      // The note that started last: where, and its age there. A note of -1 is none.
      int lastSlot = -1;
      int lastNote = -1;
      std::uint64_t lastAge = 0;
      // While the keys struck in a silence start: the pitch from before it, or -1.
      Flt resumeFrom = -1.f;

    private:
      bool precedes(int a, int b, NOTE_PRIORITY first) const {
        if (first == PRIORITY_HIGHEST) return a > b;
        if (first == PRIORITY_LOWEST) return a < b;
        return struck[static_cast<std::size_t>(a)] > struck[static_cast<std::size_t>(b)];
      }

      std::bitset<kKeys> down;
      std::bitset<kKeys> caught; // by the sostenuto pedal
      std::array<std::uint32_t, kKeys> struck{}; // the order of the keys
      std::array<Flt, kKeys> velocities{};
      std::uint32_t strokes = 0;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_NOTELINE_HPP
