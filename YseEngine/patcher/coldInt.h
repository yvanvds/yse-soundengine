#pragma once

#include "../headers/types.hpp"
#include <atomic>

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
     *  cannot push it out and nothing is left of a thread that ends. Never waits, locks
     *  or allocates.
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

  } // namespace PATCHER
} // namespace YSE
