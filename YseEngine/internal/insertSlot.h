/*
  ==============================================================================

    insertSlot.h
    The insert chain of a sound or channel (issues #1632, #1636).

  ==============================================================================
*/

#ifndef INSERTSLOT_H_INCLUDED
#define INSERTSLOT_H_INCLUDED

#include <atomic>
#include <vector>
#include "../headers/defines.hpp"
#include "../headers/types.hpp"

namespace YSE {
  namespace DSP {
    class buffer;
    class dspObject;
  } // namespace DSP

  namespace INTERNAL {

    /**
      Holds the insert chain of a sound or channel, for the owner that sets it and
      for the audio thread that runs it.

      It prepares the chain, so that its first block finds everything it needs
      (issue #1632). The chain and the number of channels come in any order and
      from different threads: setDSP() gives the chain, and the setup job of a
      sound or a new output layout the number of channels. Whichever is last
      prepares.

      The chain belongs to the caller, who may destroy it once attach() has taken
      it out (issue #1636). So the audio thread never gets the pointer in a
      message, which could arrive after that. It reads the pointer here for each
      block, between two steps of `uses`, which is odd while a block runs the
      chain. attach() writes the pointer first and reads `uses` after that; a block
      does it the other way round. So either attach() sees the block and waits for
      its end, or the block sees the new pointer. The audio thread never waits.
    */
    class insertSlot {
    public:
      insertSlot() = default;
      ~insertSlot();
      insertSlot(const insertSlot&) = delete;
      insertSlot& operator=(const insertSlot&) = delete;

      // For any thread but the audio thread.

      /** Put this chain in, or none for null, and prepare it if the number of
          channels is known. A chain that is in another slot moves. Once this
          returns, no block runs the chain that was here, or the new one in its old
          slot. Does nothing when the chain is here already. */
      void attach(DSP::dspObject* head);

      /** Blocks with this many channels can come from now on. Prepares the
          chain if there is one. The most channels there were count: a change to
          fewer does not have to be known here. */
      void channels(UInt count);

      /** The slot that has this chain, or null. For the tests. */
      static insertSlot* of(const DSP::dspObject& head);

      // For the audio thread.

      /** The sound or channel takes over its changes: a chain in an empty slot
          starts now, together with these. A chain that replaces another one does
          not wait for this, or there would be blocks without any. */
      void sync();

      /** Whether there was a chain at the last sync(). */
      bool active() const {
        return synced;
      }

      /** Run the chain over this block, if there is one and it has started. */
      void process(MULTICHANNELBUFFER& buffer);

    private:
      friend class DSP::dspObject; // its destructor empties the slot it is in

      // attach() without preparing, under dspObject::setupMutex().
      void set(DSP::dspObject* head);

      std::atomic<DSP::dspObject*> chain{nullptr}; // written under setupMutex()
      std::atomic<UInt> uses{0}; // written by the thread that renders the owner
      UInt width = 0; // 0 until it is known; under setupMutex()
      bool synced = false; // audio thread only
    };

  } // namespace INTERNAL
} // namespace YSE

#endif // INSERTSLOT_H_INCLUDED
