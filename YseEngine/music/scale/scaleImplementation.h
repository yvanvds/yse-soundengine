/*
  ==============================================================================

    scaleImplementation.h
    Created: 14 Apr 2015 2:54:18pm
    Author:  yvan

  ==============================================================================
*/

#ifndef SCALEIMPLEMENTATION_H_INCLUDED
#define SCALEIMPLEMENTATION_H_INCLUDED

#include "../../classes.hpp"
#include "../../headers/enums.hpp"
#include "../../headers/types.hpp"
#include "../../utils/intrusiveForwardList.hpp"
#include "../../utils/snapshotHandoff.hpp"
#include "scale.hpp"
#include <atomic>
#include <vector>

namespace YSE {
  namespace SCALE {

    // The audio thread's side of a scale. The interface edits the pitches on the
    // host's thread and hands them over as a whole, so nothing is allocated or
    // freed here on the audio thread (issue #1566).
    class implementationObject {
    public:
      explicit implementationObject(scale* head);
      ~implementationObject();

      /** Host's thread: the pitches from now on, sorted and without doubles. */
      void publish(const std::vector<Flt>& value) {
        pitches.publish(value);
      }

      /** Host's thread: the interface is being destroyed. */
      void removeInterface();

      /** Audio thread, once per engine update. False once the interface is gone and
          no player or motif uses the scale: the manager then lets go of it. */
      bool update();

      /** Audio thread: take the pitches published last. A player or motif also calls
          this when it is given the scale, so it has them before the next engine
          update. */
      void sync() {
        pitches.take();
      }

      /** Host's thread, with the interface still there: a player or motif is given
          this scale. It stays until that user calls release(), whatever happens to
          the interface (issue #1566). */
      void retain() {
        users.fetch_add(1, std::memory_order_relaxed);
      }

      /** Audio thread: that player or motif does not use the scale any more. */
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

      /** Audio thread: the nearest match for this pitch. */
      Flt getNearest(Flt pitch) const;

      /** Audio thread: the number of pitches. */
      UInt size() const;

    private:
      std::atomic<scale*> head;
      snapshotHandoff<std::vector<Flt>> pitches;
      std::atomic<int> users{0};
      std::atomic<OBJECT_IMPLEMENTATION_STATE> objectStatus{OBJECT_READY};

      // Link for the manager's audio-thread list (issue #194).
      implementationObject* _mgrNext = nullptr;

      friend class SCALE::managerObject;
    };

  } // namespace SCALE
} // namespace YSE

#endif // SCALEIMPLEMENTATION_H_INCLUDED
