#pragma once

#include "../headers/types.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /**
     *  @brief The number on a cold inlet, for the message on the hot one that goes with
     *         it, also when two threads send to the object (issue #1705).
     *
     *  A note over two inlets is two messages: the velocity, which is stored, and then
     *  the pitch, which plays with what is stored. Another thread can store the velocity
     *  of its own note in between, and then a note-off goes out as a note-on.
     *
     *  What belongs together is one event (``CurrentMessageEvent``): one tick, one MIDI
     *  message, one list that is taken apart. So ``Get`` answers with what the calling
     *  thread stored earlier in the event it is in. If that is nothing, with what was
     *  stored last, by any thread: a slider sets the velocity, and a sequencer plays.
     *
     *  Not the last value of the thread. A thread that set the velocity once would keep
     *  it, whatever the slider does after it, and a patch does not stay on one render
     *  thread. Two calls from a host are two events, so for these the last value counts:
     *  a host that is not the only one to play an object sends the note as one list.
     *
     *  What a thread stored is kept with the thread (``thread_local``), so other threads
     *  cannot push it out and nothing is left of a thread that ends. A message that another
     *  thread carries out takes it along (``waitingInts``). Never waits, locks or allocates.
     */
    class coldInt {
    public:
      explicit coldInt(int value = 0) : last_(value) {}
      coldInt(const coldInt&) = delete;
      coldInt& operator=(const coldInt&) = delete;
      coldInt(coldInt&&) = delete;
      coldInt& operator=(coldInt&&) = delete;

      void Set(int value);
      int Get() const;

      /** @brief For ``ADD_PARAM``, when it is a creation argument as well. */
      aInt& Param() {
        return last_;
      }

    private:
      aInt last_;
    };

    /** @brief What was stored in cold inlets, the last ``COUNT`` of them. */
    struct storedInts {
      struct one {
        const coldInt* where; ///< only compared, never followed
        std::uint64_t event;
        int value;
        bool brought; ///< by the message that is carried out, and not changed since
      };

      /** @brief The cold inlets that one event can reach between a velocity and its pitch.
       *         With more than this the first ones have the last value of any thread. Enough
       *         for an `.unpack` that fills three `.sxformat`s with nine numbers each. */
      static constexpr std::size_t COUNT = 32;

      std::array<one, COUNT> all;
      std::size_t total; ///< how many were ever put here: the newest is in ``total - 1``
    };

    /**
     *  @brief What goes along with a message that waits for another thread
     *         (``messageTurns``): what its own thread stored so far in the event it is part
     *         of (issues #1705 and #1708).
     *
     *  A pitch can meet another one between its velocity and the object that plays it, for
     *  example in an `.iter`. The thread that is busy there then carries it out, and that
     *  one never stored the velocity.
     *
     *  The places are shared by the whole process, as those of ``waitingText``.
     */
    class waitingInts {
    public:
      /** @brief As many as there are texts that can wait. A message that finds no place goes
       *         without, and then the last value of any thread counts. */
      static constexpr std::size_t COUNT = 256;

      /** @brief A copy, in a place of its own until ``Release`` or ``carriedInts``. Null when
       *         nothing was stored in this event, or every place is taken. */
      static waitingInts* Keep();

      void Release();

    private:
      friend class carriedInts;

      storedInts ints_;
    };

    /**
     *  @brief Lives while a thread carries out a message that waited. The cold inlets then
     *         have what came along with that message and what it stores itself.
     *
     *  Nothing that the thread stored for its own message counts, and that is there again
     *  afterwards, however many messages were carried out in between.
     *
     *  A thread can also carry out a message that it left itself, when the other one is
     *  just gone. What that stores counts for the rest of the event, as if it never waited.
     */
    class carriedInts {
    public:
      /** @param waited What ``waitingInts::Keep`` gave. Its place is free after this.
       *  @param event The event of the message. The thread is not in it yet. */
      carriedInts(waitingInts* waited, std::uint64_t event);
      ~carriedInts();
      carriedInts(const carriedInts&) = delete;
      carriedInts& operator=(const carriedInts&) = delete;
      carriedInts(carriedInts&&) = delete;
      carriedInts& operator=(carriedInts&&) = delete;

    private:
      storedInts ints_;
      storedInts* outer_;
      bool own_; // the message is of this thread
    };

  } // namespace PATCHER
} // namespace YSE
