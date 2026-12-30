/*
  ==============================================================================

    reverbManager.h
    Created: 1 Feb 2014 7:02:37pm
    Author:  yvan

  ==============================================================================
*/

#ifndef REVERBMANAGER_H_INCLUDED
#define REVERBMANAGER_H_INCLUDED

#include <cstddef>
#include <mutex>
#include "reverb.hpp"
#include "reverbInterface.hpp"
#include "reverbImplementation.h"
#include "../internal/reverbDSP.h"
#include "reverbMessage.h"
#include "../internal/threadPool.h"
#include "../internal/managerJobs.hpp"
#include "../utils/lfQueue.hpp"
#include "../utils/intrusiveForwardList.hpp"

namespace YSE {
  namespace REVERB {

    /** The global, listener-proximity-driven reverb path. This in-place blend
        is legacy-bound (project vision / send_return_buses.md §12b): bug fixes
        yes, new features no. Proximity here is the *default driver* of the
        engine's reverb core; for a user-drivable morph between presets — as a
        channel or return insert — use DSP::MODULES::morphingReverb, which
        exposes the same preset interpolation as a control input (issue #326).
    */
    class managerObject {
    public:
      using ImplementationType = implementationObject;

      managerObject();
      ~managerObject() noexcept;

      /** reverbManager needs extra setup because we cannot create the needed reverb objects
          in the constructor because the forward_list reverbs might not be ready at that
          instant.
      */
      void create();

      /** Tear down all per-session reverb state so the manager can be
          re-created by a subsequent System::init(). Called from
          INTERNAL::global::close() after the slow-pool and audio threads have
          been shut down, so the implementation lists are cleared synchronously
          without racing either thread. Clears the persistent global/calculated
          reverbs' implementation handles so reverb::create() does not trip its
          assert(pimpl == nullptr) on the next init (issue #132).
      */
      void destroy();

      /** Request a new implementationObject. This should be called from the interfaceObject.
      It creates an implementationObject that will be linked to the interfaceObject.

      &param head   The interface to connect the new implementation to

      @return       A pointer to a new object implementation
      */
      implementationObject* addImplementation(reverb* head);

      /** This function instructs the manager to put the implementation
      in a list of objects to load. It is called from the interfaceObject
      create function, preferably at the end when all custom work is done.

      &param impl   The implementation to setup
      */
      void setup(implementationObject* impl);

      /** Audio-thread-only: reports whether there is anything to render.
          Reads the audio-thread-owned toLoad/inUse lists, never the
          mutex-guarded `implementations` list — reading that from the
          callback without the lock would race the slow-pool delete job (the
          class of bug fixed for SOUND in issue #200). Currently has no engine
          callers; kept aligned with SOUND::managerObject::empty() so a future
          caller inherits the safe read set. (issue #842) */
      Bool empty();

      /** Diagnostic: how many implementationObjects the canonical
          `implementations` list currently holds. Takes implementationsMutex,
          so it is a control-thread / test call only — never the audio thread.
          Exists so the reclamation of retired impls is observable, mirroring
          SOUND (issue #817; here issue #842). */
      std::size_t implementationCount();

      /** This function calculates the effective reverb from all active reverbs within
          distance of the listener
      */
      void update();

      /** This attaches the reverb to a channel. Reverb will be applied to this channel only.
          Because applying reverb needs a lot of cpu time, this is the default way to work
          with reverb. If you really want to use more than one reverb, it can be added
          as a post-DSPobject to a sound or a channel.
      */
      void attachToChannel(CHANNEL::implementationObject* ptr);

      /** Called by CHANNEL::Manager::update() for a channel at its
          OBJECT_RELEASE transition, before the slow pool can free it. If the
          reverb is attached to that channel it is detached, so the pointer
          never outlives the channel: a channel created later at the same
          address would otherwise inherit the reverb (issue #1341). Runs on the
          control tick of the audio callback, the same phase as
          attachToChannel(), so it needs no lock and allocates nothing.
      */
      void channelReleased(const CHANNEL::implementationObject* ptr);

      /** Diagnostic: the channel the reverb is attached to, or nullptr. The
          pointer is owned by the audio thread's control tick, so read it only
          while no audio callback runs (an offline session, or a paused device
          driven from the calling thread) — a test call, never the audio
          thread's (issue #1341).
      */
      const CHANNEL::implementationObject* attachedChannel() const;

      /** Diagnostic: the effective reverb that the last update() calculated. Like
          attachedChannel(), a test call: read it only while no audio callback
          runs (issue #1647).
      */
      reverb& effectiveReverb();

      /** If the reverb is attached to a channel, it will be applied here
       */
      void process(CHANNEL::implementationObject* ptr);

      /** This function is called by the system if the number of channels changes, because
          it needs to change the reverb output channels to reflect this. Audio thread, or
          init(): it allocates nothing after prepareOutputChannels().
      */
      void setOutputChannels(Int value);

      /** Make what setOutputChannels() needs for this many channels (issue #1634). Not for
          the audio thread, which can render meanwhile but not call setOutputChannels().
      */
      void prepareOutputChannels(UInt count);

      /** Tune the reverb to SAMPLERATE, which allocates (issue #1648). For whoever settles
          the rate of a session, before anything renders: a backend between opening and
          starting its stream, and init() for an offline session.
      */
      void prepareSampleRate();

      /** Returns a reference to the global reverb interface. These are the settings that will
          become active if no combination of local reverbs is fully active at the current location.
      */
      reverb& getGlobalReverb();

    private:
      INTERNAL::reverbDSP
          reverbDSPObject; // this is the actual reverb object (there can be only one)
      // The channel on which to apply this reverb. Written and cleared on the
      // audio callback's control tick only (attachToChannel / channelReleased),
      // read by that channel's render in the same callback.
      CHANNEL::implementationObject* reverbChannel = nullptr;

      reverb globalReverb;
      reverb calculatedValues;

      INTERNAL::managerDeleteJob<managerObject> mgrDelete;

      // Once an object is ready for use, it is linked into this container. The
      // manager updates and syncs all these objects during the dsp callback.
      // Intrusive (link embedded via `_mgrNext`) — allocation-free (issue #194).
      IntrusiveForwardList<implementationObject, &implementationObject::_mgrNext> inUse;

      // Lock-free SPSC inbox: main thread pushes here from setup(); audio
      // thread drains it into `toLoad` at the top of update(). Reverb impls
      // skip the slow-pool setup stage (status is set directly to
      // OBJECT_SETUP in setup()) — the inbox is purely a main→audio handoff.
      lfQueue<implementationObject*> toLoadInbox;

      // Audio-thread-owned working list of impls awaiting OBJECT_READY. Shares
      // the `_mgrNext` link with `inUse` (an impl is only ever in one of them).
      IntrusiveForwardList<implementationObject, &implementationObject::_mgrNext> toLoad;

      // Canonical list of all implementationObjects. Touched by main thread
      // (addImplementation emplace_front) and the slow-pool worker
      // (deleteJob remove_ifs). Guarded by implementationsMutex.
      std::forward_list<implementationObject> implementations;

      // Guards `implementations` between main thread and slow-pool worker.
      std::mutex implementationsMutex;

      // This flag will be set when the audio thread detects that one or more objects
      // should be released. It will result in the deleteJob to be added to the threadpool.
      aBool runDelete;

      friend class INTERNAL::managerDeleteJob<managerObject>;
    };

    managerObject& Manager();
  } // namespace REVERB
} // namespace YSE

#endif // REVERBMANAGER_H_INCLUDED
