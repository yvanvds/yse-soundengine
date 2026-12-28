/*
  ==============================================================================

    unheardNotes.hpp
    The keys struck while the sound of a synth does not render (issue #1502).

  ==============================================================================
*/

#ifndef YSE_SYNTH_UNHEARDNOTES_HPP
#define YSE_SYNTH_UNHEARDNOTES_HPP

#include <array>
#include <cstddef>

#include "../headers/types.hpp"
#include "../utils/vector.hpp"

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief The notes that a synth got while its sound was paused, stopped or
     *         virtual, until it renders again.
     *
     *  A note that is still held then, by its key or by a pedal, starts; the
     *  others are not heard. Their keys stay listed all the same, since a key can
     *  be a switch of the instrument. Each key has one place, for the last time it
     *  was struck, so there is always room. A channel other than 1..16 shares the
     *  places of channel 0, and a note outside 0..127 has none: it is not heard.
     *
     *  Audio thread only, no allocation.
     */
    class unheardNotes {
    public:
      struct key {
        Int channel = 0;
        Int note = 0;
        Flt velocity = 0.f;
        bool down = false; // the key
        bool sustained = false; // held by the sustain pedal
        bool captured = false; // held by the sostenuto pedal, key up or down
        bool touched = false; // aftertouch of its own, after that of the channel
        bool placed = false;
        Flt aftertouch = 0.f;
        Pos position{0.f};

        bool held() const {
          return down || sustained || captured;
        }

      private:
        friend class unheardNotes;
        bool listed = false;
        int older = -1, newer = -1; // the keys struck before and after it
      };

      bool empty() const {
        return oldest < 0;
      }

      /** @brief Key @p note went down. What a pedal holds of it stays held. */
      void press(Int channel, Int note, Flt velocity) {
        const int place = placeOf(channel, note);
        if (place < 0) return;
        key& k = keys[static_cast<std::size_t>(place)];
        const bool again = k.listed && k.channel == channel;
        const bool sustained = again && k.sustained;
        const bool captured = again && k.captured;
        if (k.listed) unlink(k);
        k = key{};
        k.channel = channel;
        k.note = note;
        k.velocity = velocity;
        k.down = true;
        k.sustained = sustained;
        k.captured = captured;
        k.listed = true;
        k.older = newest;
        (newest < 0 ? oldest : keys[static_cast<std::size_t>(newest)].newer) = place;
        newest = place;
      }
      /** @brief Key @p note went up, with the sustain pedal down or not. */
      void release(Int channel, Int note, bool sustain) {
        if (key* k = find(channel, note)) {
          if (k->down && sustain) k->sustained = true;
          k->down = false;
        }
      }
      /** @brief Every key of @p channel went up, with the sustain pedal down or not. */
      void keysUp(Int channel, bool sustain) {
        each([channel, sustain](key& k) {
          if (k.channel != channel) return;
          if (k.down && sustain) k.sustained = true;
          k.down = false;
        });
      }
      /** @brief Nothing holds the notes of @p channel (0 = all) any more. */
      void releaseAll(Int channel) {
        each([channel](key& k) {
          if (channel == 0 || k.channel == channel) k.down = k.sustained = k.captured = false;
        });
      }
      void sustainUp(Int channel) {
        each([channel](key& k) {
          if (k.channel == channel) k.sustained = false;
        });
      }
      void sostenutoDown(Int channel) {
        each([channel](key& k) {
          if (k.channel == channel && k.down) k.captured = true;
        });
      }
      void sostenutoUp(Int channel) {
        each([channel](key& k) {
          if (k.channel == channel) k.captured = false;
        });
      }
      /** @brief Aftertouch for @p note, or for the whole channel when it is -1. */
      void touch(Int channel, Int note, Flt value) {
        if (note == -1) {
          each([channel](key& k) {
            if (k.channel == channel) k.touched = false; // it starts with the channel's
          });
        } else if (key* k = find(channel, note)) {
          k->touched = true;
          k->aftertouch = value;
        }
      }
      void place(Int channel, Int note, const Pos& position) {
        if (key* k = find(channel, note)) {
          k->placed = true;
          k->position = position;
        }
      }

      /** @brief Call @p start for every key, the one struck first first, and
       *         forget them. @p start must not add any. */
      template <typename Start> void take(Start&& start) {
        each([&start](key& k) {
          start(static_cast<const key&>(k));
          k.listed = false;
        });
        oldest = newest = -1;
      }

    private:
      static constexpr int kNotes = 128;
      static constexpr int kRows = 17; // channel 0, then 1..16

      static int placeOf(Int channel, Int note) {
        if (note < 0 || note >= kNotes) return -1;
        return (channel < 1 || channel >= kRows ? 0 : channel) * kNotes + note;
      }
      key* find(Int channel, Int note) {
        const int place = placeOf(channel, note);
        if (place < 0) return nullptr;
        key& k = keys[static_cast<std::size_t>(place)];
        return k.listed && k.channel == channel ? &k : nullptr;
      }
      void unlink(const key& k) {
        (k.older < 0 ? oldest : keys[static_cast<std::size_t>(k.older)].newer) = k.newer;
        (k.newer < 0 ? newest : keys[static_cast<std::size_t>(k.newer)].older) = k.older;
      }
      template <typename Fn> void each(Fn&& call) {
        for (int i = oldest; i >= 0;) {
          key& k = keys[static_cast<std::size_t>(i)];
          i = k.newer;
          call(k);
        }
      }

      std::array<key, static_cast<std::size_t>(kRows) * kNotes> keys{};
      int oldest = -1, newest = -1;
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_UNHEARDNOTES_HPP
