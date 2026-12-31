#pragma once

#include "../messageTurns.h"
#include "pMidiByteList.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief What `.midiparse` and `.mpeparse` do with MIDI bytes that come in while
     *         another thread is busy in them (issue #1704): they wait in a queue.
     *
     *  Bytes that find no place there are lost, and counted. Two things keep that from
     *  lasting. What they would have left the decoder in is kept (``lostBytes``), so that
     *  it reads the bytes after them for what they are, also with a running status. And
     *  when a note-off can be among them, every note that sounds is ended (``heldNotes``):
     *  a note cut short is better than one that hangs, as in `.midiflush`.
     */
    struct midiBytes {
      std::uint16_t count = 0;
      unsigned char bytes[MIDI_BYTE_LIST_MAX];

      /** @brief False when it is full. */
      bool Add(unsigned char byte) {
        if (count == MIDI_BYTE_LIST_MAX) return false;
        bytes[count++] = byte;
        return true;
      }
    };

    using byteTurns = messageTurns<midiBytes>;

    /** @brief How many messages can wait in one of these objects. */
    constexpr std::size_t BYTE_TURNS = 64;

    /** @brief What ``byteTurns::Owe`` gets here. */
    namespace byteOwed {
      constexpr unsigned LOST = 1u << 0; ///< the decoder has to skip ``lostBytes``
      constexpr unsigned RELEASE = 1u << 1; ///< a note-off may be among them
    } // namespace byteOwed

    /** @brief What a decoder has to know of bytes that it did not get. */
    struct alignas(8) byteGap {
      unsigned char status = 0; ///< the last status byte, 0 for none
      unsigned char last = 0; ///< the last data byte after it
      bool data = false; ///< whether there was one
      bool odd = false; ///< whether their number was odd
      std::uint32_t serial = 0; ///< of ``lostBytes``

      void Add(unsigned char byte) {
        if (byte >= 0xF8) return; // real time, which changes nothing
        if (byte >= 0x80) {
          status = byte;
          last = 0;
          data = false;
          odd = false;
        } else {
          last = byte;
          data = true;
          odd = !odd;
        }
      }

      /** @brief @p later comes after this one. */
      void Add(const byteGap& later) {
        if (later.status != 0) {
          *this = later;
        } else if (later.data) {
          last = later.last;
          data = true;
          odd = odd != later.odd;
        }
      }

      bool Empty() const {
        return status == 0 && !data;
      }
    };

    /** @brief The bytes that found no place, of every thread together. */
    class lostBytes {
      static_assert(std::atomic<byteGap>::is_always_lock_free);

    public:
      void Add(const byteGap& gap) {
        byteGap before = gap_.load(std::memory_order_relaxed);
        byteGap after;
        do {
          after = before;
          after.Add(gap);
          after.serial = before.serial + 1;
        } while (!gap_.compare_exchange_weak(before, after, std::memory_order_acq_rel,
                                             std::memory_order_relaxed));
      }

      /** @brief As long as this holds nothing goes into the queue: it would be read
       *         before what was lost. */
      bool Any() const {
        return !gap_.load(std::memory_order_acquire).Empty();
      }

      /** @brief What was lost up to now. From ``CatchUp``. */
      byteGap Take(byteTurns& turns) {
        byteGap gap = gap_.load(std::memory_order_acquire);
        byteGap none;
        do {
          if (gap.Empty()) return gap;
          if (!turns.Drained()) {
            // Bytes from before it are in the queue. Those first.
            turns.Owe(byteOwed::LOST);
            return byteGap();
          }
          none.serial = gap.serial;
          // The serial tells whether more was lost since the queue was seen empty.
        } while (!gap_.compare_exchange_weak(gap, none, std::memory_order_acq_rel,
                                             std::memory_order_acquire));
        return gap;
      }

    private:
      std::atomic<byteGap> gap_{byteGap()};
    };

    /**
     *  @brief Leaves the bytes of one message for the thread that is busy. False when
     *         they are lost. After it always ``byteTurns::Settle``.
     *
     *  @p each calls what it gets with every byte of the message, in order.
     */
    template <typename Bytes>
    bool LeaveBytes(byteTurns& turns, lostBytes& lost, const Bytes& each) {
      midiBytes message;
      bool fits = true;
      each([&](unsigned char byte) { fits = message.Add(byte) && fits; });
      if (fits && !lost.Any() && turns.Push(message)) return true;

      byteGap gap;
      bool noteOff = false;
      each([&](unsigned char byte) {
        // Data bytes in front are of a status that came before.
        noteOff = noteOff || (byte >= 0x80 && byte < 0xA0) || (byte < 0x80 && gap.status == 0);
        gap.Add(byte);
      });
      if (gap.Empty()) return false;
      lost.Add(gap);
      turns.Owe(noteOff ? byteOwed::LOST | byteOwed::RELEASE : byteOwed::LOST);
      return false;
    }

    /** @brief The notes that a stream has left sounding, on each channel. Guard held. */
    class heldNotes {
    public:
      static constexpr int CHANNELS = 16;
      static constexpr int PITCHES = 128;

      /** @brief A note began or ended. @p channel is from 0. */
      void Mark(int channel, int pitch, bool on) {
        std::uint32_t& word = held_[channel][pitch / 32];
        const std::uint32_t bit = 1u << (pitch % 32);
        word = on ? word | bit : word & ~bit;
      }

      /** @brief Calls @p end with the channel and the pitch of each. */
      template <typename End> void Release(End&& end) {
        for (int channel = 0; channel < CHANNELS; channel++) {
          for (int pitch = 0; pitch < PITCHES; pitch++) {
            if ((held_[channel][pitch / 32] & (1u << (pitch % 32))) == 0) continue;
            Mark(channel, pitch, false);
            end(channel, pitch);
          }
        }
      }

    private:
      std::uint32_t held_[CHANNELS][PITCHES / 32] = {};
    };

  } // namespace PATCHER
} // namespace YSE
