#pragma once

#include "../messageTurns.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief What `.flush`, `.sustain`, `.poly` and `.borax` do with a message that
     *         meets another one on another thread (issue #1702): it waits in a queue,
     *         and a note-off is never lost.
     *
     *  A full queue drops a note-on, which is then a note that nobody hears. A
     *  note-off is counted for its key instead and sent when the queue is empty, so
     *  after the note-on that it ends. What empties the whole object is remembered as
     *  one bit. As long as something is owed like that nothing goes into the queue, so
     *  that no message passes an earlier one of its own thread.
     */
    struct noteMessage {
      enum class KIND : std::uint8_t {
        PLAY, ///< a pitch, with the velocity it had when it came in
        RELEASE, ///< a bang, `flush` or `stop`
        CLEAR,
        PEDAL, ///< `velocity` is 1 for down and 0 for up
      };
      KIND kind;
      int pitch;
      int velocity;
    };

    using noteTurns = messageTurns<noteMessage>;

    /** @brief How many messages can wait in one of these objects. */
    constexpr std::size_t NOTE_TURNS = 128;

    /** @brief What ``noteTurns::Owe`` gets here. */
    namespace noteOwed {
      constexpr unsigned OFFS = 1u << 0; ///< note-offs, counted per key
      constexpr unsigned RELEASE = 1u << 1; ///< everything the object holds
      constexpr unsigned PEDAL = 1u << 2; ///< another position of the pedal
    } // namespace noteOwed

    /** @brief The note-offs that found the queue full, per key of the MIDI range. */
    class owedOffs {
    public:
      static constexpr int KEYS = 128;

      /** @brief False for a pitch outside the MIDI range, which has no counter. */
      bool Add(int pitch) {
        if (pitch < 0 || pitch >= KEYS) return false;
        counts_[(std::size_t)pitch].fetch_add(1, std::memory_order_acq_rel);
        return true;
      }

      /** @brief Calls @p emit with every pitch that is owed one. From ``CatchUp``. */
      template <typename Message, typename Emit>
      void Send(messageTurns<Message>& turns, unsigned bit, Emit&& emit) {
        for (int pitch = 0; pitch < KEYS; pitch++) {
          std::atomic<std::uint32_t>& count = counts_[(std::size_t)pitch];
          if (count.load(std::memory_order_relaxed) == 0) continue;
          std::uint32_t owed = count.exchange(0, std::memory_order_acq_rel);
          if (!turns.Drained()) {
            // The note-on it ends can be in the queue again. That one first.
            count.fetch_add(owed, std::memory_order_acq_rel);
            turns.Owe(bit);
            return;
          }
          for (; owed > 0; owed--)
            emit(pitch);
        }
      }

    private:
      std::array<std::atomic<std::uint32_t>, KEYS> counts_{};
    };

  } // namespace PATCHER
} // namespace YSE
