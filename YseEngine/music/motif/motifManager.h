/*
  ==============================================================================

    motifManager.h
    Created: 14 Apr 2015 6:18:28pm
    Author:  yvan

  ==============================================================================
*/

#ifndef MOTIFMANAGER_H_INCLUDED
#define MOTIFMANAGER_H_INCLUDED

#include "motif.hpp"
#include "motifImplementation.h"
#include "../../internal/managerJobs.hpp"
#include "../../internal/threadPool.h"
#include "../../utils/intrusiveForwardList.hpp"
#include "../../utils/lfQueue.hpp"
#include <cstddef>
#include <forward_list>
#include <mutex>

namespace YSE {
  namespace MOTIF {

    // Owns every motif implementation. Works like the other managers (see
    // PLAYER::managerObject) since issue #1566: the host's thread adds to
    // `implementations`, the audio thread walks a list of its own, and only the
    // background pool frees.
    class managerObject {
    public:
      using ImplementationType = implementationObject;

      managerObject();
      ~managerObject() noexcept;

      /** Audio thread, once per engine update: takes in the new implementations,
          updates all of them and lets go of the ones nothing uses any more. */
      void update();

      /** Host's thread: a new implementation for `head`. */
      implementationObject* addImplementation(motif* head);

      /** Diagnostic: how many implementations `implementations` holds. Takes the
          mutex, so not for the audio thread. */
      std::size_t implementationCount();

    private:
      // Every implementation. The host's thread adds, the delete job removes, both
      // under the mutex. The audio thread never touches it.
      std::forward_list<implementationObject> implementations;
      std::mutex implementationsMutex;

      // New implementations, on their way to the audio thread.
      lfQueue<implementationObject*> toLoadInbox;

      // The audio thread's own list.
      IntrusiveForwardList<implementationObject, &implementationObject::_mgrNext> inUse;

      // Frees what the audio thread has let go of, on the background pool.
      INTERNAL::managerDeleteJob<managerObject> mgrDelete;

      // The audio thread let go of something since the last delete job.
      aBool runDelete;

      friend class INTERNAL::managerDeleteJob<managerObject>;
    };

    managerObject& Manager();

  } // namespace MOTIF
} // namespace YSE

#endif // MOTIFMANAGER_H_INCLUDED
