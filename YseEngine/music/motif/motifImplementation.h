/*
  ==============================================================================

    motifImplementation.h
    Created: 14 Apr 2015 6:19:01pm
    Author:  yvan

  ==============================================================================
*/

#ifndef MOTIFIMPLEMENTATION_H_INCLUDED
#define MOTIFIMPLEMENTATION_H_INCLUDED

#include "../../classes.hpp"
#include "../../headers/enums.hpp"
#include "../../headers/types.hpp"
#include "../../utils/intrusiveForwardList.hpp"
#include "../../utils/lfQueue.hpp"
#include "../../utils/snapshotHandoff.hpp"
#include "../pNote.hpp"
#include "motif.hpp"
#include "motifMessage.h"
#include <atomic>
#include <utility>
#include <vector>

namespace YSE {
  namespace MOTIF {

    // The audio thread's side of a motif. The interface edits the notes on the
    // host's thread and hands them over as a whole, so nothing is allocated or
    // freed here on the audio thread (issue #1566).
    class implementationObject {
    public:
      explicit implementationObject(motif* head);
      ~implementationObject();

      /** Host's thread: the notes from now on, in the order of their position. */
      void publish(std::vector<MUSIC::pNote> value) {
        notes.publish(std::move(value));
      }

      inline void sendMessage(const messageObject& message) {
        messages.push(message);
      }

      /** Host's thread: the interface is being destroyed. */
      void removeInterface();

      /** Audio thread, once per engine update. False once the interface is gone and
          no player uses the motif: the manager then lets go of it. */
      bool update();

      /** Audio thread: take the notes published last, and the messages. A player
          also calls this when it is given the motif, so it has them before the next
          engine update. */
      void sync();
      void parseMessage(const messageObject& message);

      /** Host's thread, with the interface still there: a player is given this
          motif. It stays until the player calls release(), whatever happens to the
          interface (issue #1566). */
      void retain() {
        users.fetch_add(1, std::memory_order_relaxed);
      }

      /** Audio thread: that player does not use the motif any more. */
      void release() {
        users.fetch_sub(1, std::memory_order_release);
      }

      void setStatus(OBJECT_IMPLEMENTATION_STATE value) {
        objectStatus.store(value);
      }

      /** Predicate for the delete job: the audio thread has let go of it. */
      static bool canBeDeleted(const implementationObject& impl) {
        return impl.objectStatus.load() == OBJECT_DELETE;
      }

      // What a player reads, on the audio thread.
      SCALE::implementationObject* getValidPitches();
      UInt size() const {
        return static_cast<UInt>(notes.get().size());
      }
      Flt getLength() const {
        return length;
      }
      const MUSIC::pNote& getNote(UInt pos) const;

    private:
      std::atomic<motif*> head;
      Flt length;
      snapshotHandoff<std::vector<MUSIC::pNote>> notes;
      SCALE::implementationObject* validPitches; // holds a reference on it
      std::atomic<int> users{0};
      std::atomic<OBJECT_IMPLEMENTATION_STATE> objectStatus{OBJECT_READY};

      lfQueue<messageObject> messages;

      // Link for the manager's audio-thread list (issue #194).
      implementationObject* _mgrNext = nullptr;

      friend class MOTIF::managerObject;
    };

  } // namespace MOTIF
} // namespace YSE

#endif // MOTIFIMPLEMENTATION_H_INCLUDED
