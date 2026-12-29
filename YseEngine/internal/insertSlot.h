/*
  ==============================================================================

    insertSlot.h
    The insert chain of a sound or channel, as its owner set it (issue #1632).

  ==============================================================================
*/

#ifndef INSERTSLOT_H_INCLUDED
#define INSERTSLOT_H_INCLUDED

#include "../headers/types.hpp"

namespace YSE {
  namespace DSP {
    class dspObject;
  }

  namespace INTERNAL {

    /**
      Prepares the insert chain of a sound or channel, so that its first block
      on the audio thread finds everything it needs.

      The chain and the number of channels come in any order and from different
      threads: setDSP() gives the chain, and the setup job of a sound or a new
      output layout the number of channels. Whichever is last prepares.

      Not for the audio thread, which has a pointer to the chain of its own: it
      gets that by message, after attach(). This one follows the owner's calls
      at once.
    */
    class insertSlot {
    public:
      insertSlot() = default;
      ~insertSlot();
      insertSlot(const insertSlot&) = delete;
      insertSlot& operator=(const insertSlot&) = delete;

      /** This chain is about to be sent to the audio thread, or null: none is.
          Prepares it if the number of channels is known. */
      void attach(DSP::dspObject* head);

      /** Blocks with this many channels can come from now on. Prepares the
          chain if there is one. The most channels there were count: a change to
          fewer does not have to be known here. */
      void channels(UInt count);

    private:
      friend class DSP::dspObject; // its destructor empties the slot it is in

      // Both under dspObject::setupMutex().
      DSP::dspObject* chain = nullptr;
      UInt width = 0; // 0 until it is known
    };

  } // namespace INTERNAL
} // namespace YSE

#endif // INSERTSLOT_H_INCLUDED
