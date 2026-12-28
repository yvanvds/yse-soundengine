/*
  ==============================================================================

    lostReleases.hpp
    What ends a note, for when the inbox of a synth is full (issue #1502).

  ==============================================================================
*/

#ifndef YSE_SYNTH_LOSTRELEASES_HPP
#define YSE_SYNTH_LOSTRELEASES_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "../headers/types.hpp"
#include "../midi/midiSynthRouting.hpp"
#include "synthMessage.h"

namespace YSE {
  namespace SYNTH {

    /**
     *  @brief Keeps the messages that let a note go when the inbox of a synth has
     *         no room for them: note-offs, all notes off, all sound off and the
     *         pedals. Of a reset of all controllers it keeps that the pedals came up.
     *
     *  Without them a note that is dropped would never end. Only the state
     *  counts, so there is always room: a bit for each key, the last value of each
     *  pedal and whether it came up.
     *
     *  From the first message that it keeps until the audio thread takes them,
     *  every later message goes here too, or is dropped. So all that is in the
     *  inbox was sent before what is here.
     *
     *  One sender, one audio thread. Lock-free, no allocation.
     */
    class lostReleases {
    public:
      /** @brief Sender: whether something is kept here, so that the inbox may not
       *         be used. Audio thread: whether to empty the inbox and take(). */
      bool pending() const {
        return any.load(std::memory_order_acquire);
      }

      /** @brief Sender: keep @p message. False when it lets no note go. */
      bool keep(const messageObject& message) {
        switch (message.ID) {
        case NOTE_OFF: {
          const int row = rowOf(message.noteOff.channel);
          const Int note = message.noteOff.note;
          if (row < 0 || note < 0 || note > 127) {
            add(channelsOff, 0); // no place for it: rather every note than one that stays
          } else {
            keys[static_cast<std::size_t>(row)][static_cast<std::size_t>(note >> 6)].fetch_or(
                std::uint64_t{1} << (note & 63), std::memory_order_relaxed);
          }
          break;
        }
        case ALL_NOTES_OFF: {
          const int row = rowOf(message.allOff.channel);
          add(channelsOff, row < 0 ? 0 : row);
          break;
        }
        case SUSTAIN:
          keepPedal(0, message.pedal.channel, message.pedal.down ? 1.f : 0.f);
          break;
        case SOSTENUTO:
          keepPedal(1, message.pedal.channel, message.pedal.down ? 1.f : 0.f);
          break;
        case SOFTPEDAL:
          keepPedal(2, message.pedal.channel, message.pedal.down ? 1.f : 0.f);
          break;
        case CONTROLLER: {
          if (message.cc.number >= MIDI::CC_ALL_SOUND_OFF &&
              message.cc.number <= MIDI::CC_POLY_MODE_ON) {
            if (!keepMode(message.cc.channel, message.cc.number)) return false;
            break;
          }
          int pedal = 0;
          while (pedal < kPedals && kNumbers[pedal] != message.cc.number)
            ++pedal;
          if (pedal == kPedals) return false;
          keepPedal(pedal, message.cc.channel, message.cc.value);
          break;
        }
        default:
          return false;
        }
        // Last, and again when it was set: the audio thread clears it before it
        // reads the rest.
        any.store(true, std::memory_order_release);
        return true;
      }

      /** @brief Audio thread: call @p apply with messages that have the effect of
       *         the kept ones. */
      template <typename Apply> void take(Apply&& apply) {
        any.exchange(false, std::memory_order_acq_rel);
        // A pedal that came up lets go first, also when it is down again now.
        for (int p = 0; p < kPedals; ++p) {
          eachRow(cameUp[static_cast<std::size_t>(p)],
                  [&](int channel) { apply(pedalMessage(p, channel, 0.f)); });
        }
        for (int row = 0; row < kRows; ++row) {
          for (int word = 0; word < 2; ++word) {
            std::uint64_t bits =
                keys[static_cast<std::size_t>(row)][static_cast<std::size_t>(word)].exchange(
                    0, std::memory_order_acquire);
            for (int note = word * 64; bits != 0; ++note, bits >>= 1) {
              if ((bits & 1U) == 0) continue;
              messageObject m;
              m.ID = NOTE_OFF;
              m.noteOff.channel = row;
              m.noteOff.note = note;
              m.noteOff.velocity = 0.f;
              apply(m);
            }
          }
        }
        eachRow(channelsOff, [&](int channel) {
          messageObject m;
          m.ID = ALL_NOTES_OFF;
          m.allOff.channel = channel;
          apply(m);
        });
        eachRow(keysOff, [&](int channel) {
          apply(controllerMessage(MIDI::CC_ALL_NOTES_OFF, channel, 0.f));
        });
        eachRow(soundOff, [&](int channel) {
          apply(controllerMessage(MIDI::CC_ALL_SOUND_OFF, channel, 0.f));
        });
        for (int p = 0; p < kPedals; ++p) {
          const std::size_t pedal = static_cast<std::size_t>(p);
          eachRow(moved[pedal], [&](int channel) {
            apply(pedalMessage(
                p, channel,
                value[pedal][static_cast<std::size_t>(channel)].load(std::memory_order_relaxed)));
          });
        }
      }

    private:
      static constexpr int kRows = 17; // channel 0, then 1..16
      static constexpr int kPedals = 3;
      static constexpr int kNumbers[kPedals] = {64, 66, 67};
      using channelBits = std::atomic<std::uint32_t>;

      // A channel is its own row; -1 for one that is no MIDI channel.
      static int rowOf(Int channel) {
        return channel >= 0 && channel < kRows ? channel : -1;
      }
      static void add(channelBits& to, int row) {
        to.fetch_or(std::uint32_t{1} << row, std::memory_order_release);
      }
      template <typename Fn> static void eachRow(channelBits& from, Fn&& call) {
        std::uint32_t bits = from.exchange(0, std::memory_order_acquire);
        for (int row = 0; bits != 0; ++row, bits >>= 1)
          if ((bits & 1U) != 0) call(row);
      }
      // The channel mode messages. False for one that lets no note go.
      bool keepMode(Int channel, Int number) {
        if (number == MIDI::CC_LOCAL_CONTROL) return false;
        const int row = rowOf(channel);
        if (row < 0) {
          add(channelsOff, 0);
        } else if (number == MIDI::CC_RESET_ALL_CONTROLLERS) {
          for (int p = 0; p < kPedals; ++p)
            keepPedal(p, channel, 0.f);
        } else {
          add(number == MIDI::CC_ALL_SOUND_OFF ? soundOff : keysOff, row);
        }
        return true;
      }
      void keepPedal(int pedal, Int channel, Flt to) {
        const std::size_t p = static_cast<std::size_t>(pedal);
        const int row = rowOf(channel);
        if (row < 0) {
          if (to < kPedalThreshold) add(channelsOff, 0);
          return;
        }
        value[p][static_cast<std::size_t>(row)].store(to, std::memory_order_relaxed);
        if (to < kPedalThreshold) add(cameUp[p], row);
        add(moved[p], row);
      }
      static messageObject pedalMessage(int pedal, int channel, Flt to) {
        return controllerMessage(kNumbers[pedal], channel, to);
      }
      static messageObject controllerMessage(int number, int channel, Flt to) {
        messageObject m;
        m.ID = CONTROLLER;
        m.cc.channel = channel;
        m.cc.number = number;
        m.cc.value = to;
        return m;
      }

      std::atomic<bool> any{false};
      std::array<std::array<std::atomic<std::uint64_t>, 2>, kRows> keys{};
      channelBits channelsOff{0}; // bit 0 = all channels
      channelBits keysOff{0}; // all notes off as a controller, which leaves the pedals
      channelBits soundOff{0};
      std::array<channelBits, kPedals> cameUp{};
      std::array<channelBits, kPedals> moved{};
      std::array<std::array<std::atomic<Flt>, kRows>, kPedals> value{};
    };

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_LOSTRELEASES_HPP
