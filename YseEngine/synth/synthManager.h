/*
  ==============================================================================

    synthManager.h
    Singleton manager for the YSE::synth subsystem.

    Mirrors the sound manager's modern, job-based idiom (managerSetupJob /
    managerDeleteJob + the OBJECT_* state machine) — voice cloning happens on
    the setup pool, deletion on the delete pool, and the audio-thread tick only
    drives lifecycle. Implements §8 of docs/design/synth_core.md.

  ==============================================================================
*/

#ifndef YSE_SYNTH_SYNTHMANAGER_H
#define YSE_SYNTH_SYNTHMANAGER_H

#include <cstddef>
#include <forward_list>
#include <mutex>

#include "../internal/managerJobs.hpp"
#include "../internal/threadPool.h"
#include "../utils/intrusiveForwardList.hpp"
#include "../utils/lfQueue.hpp"
#include "synth.hpp"
#include "synthImplementation.h"
#include "synthInterface.hpp"
#include "synthMessage.h"

namespace YSE {
  namespace SYNTH {

    /**
      Owns every synth implementationObject and drives their lifecycle. There is
      one process-wide instance, reached through Manager().
    */
    class managerObject {
    public:
      using ImplementationType = implementationObject;

      managerObject();
      ~managerObject() noexcept;

      /** Create and register a new implementation for `head`. Hold
          CHANNEL::Manager().layoutMutex from here to the end of setup(): a new
          layout is for the synths that the audio thread can find. */
      implementationObject* addImplementation(interfaceObject* head);

      /** Move `impl` (freshly configured) into the setup pipeline: mark it
          OBJECT_CREATED and hand it to the audio thread via the lock-free
          inbox, which schedules the setup-pool clone job. */
      void setup(implementationObject* impl);

      /** Audio-thread lifecycle tick — called once per callback. Never renders
          audio (that happens inside each impl's outputSource); this only drains
          the inbox, schedules setup/delete jobs, promotes ready impls, and
          releases teardown impls. */
      void update();

      /** The next output layout is about to be this one: prepare every synth for
          it (issue #1646). Called by CHANNEL::Manager(), which keeps the audio
          thread out of takeLayout() meanwhile. */
      void prepareLayout(const CHANNEL::outputLayout& layout);

      /** The channels have this layout from now on. Audio thread, between
          blocks. */
      void takeLayout(const CHANNEL::outputLayout& layout);

      /** Audio thread, once per rendered block, after the channels: tell every
          ready synth that the block is over. One that was not rendered in it
          reads its inbox now, for the state of its keys only (issue #1502). */
      void endBlock();

      /** Control thread: the engine was paused, so that no synth renders and
          endBlock() does not run either (issue #1502). */
      void enginePaused() {
        pauses.fetch_add(1, std::memory_order_release);
      }
      /** How often it was. */
      unsigned enginePauses() const {
        return pauses.load(std::memory_order_acquire);
      }

      /** Audio thread: ask for another delete pass. A player that drops the
          last reference to a retired synth impl calls this, since the pass
          that first saw the impl may have skipped it (issue #1181). Only
          sets a flag; update() queues the job. */
      void requestDeletePass() {
        runDelete = true;
      }

      /** Audio-thread-only "nothing alive" signal. */
      Bool empty();

      /** Diagnostic: how many impls the canonical `implementations` list
          currently holds. Takes implementationsMutex, so it is a
          control-thread / test call only — never the audio thread. Exists so
          the reclamation of retired impls is observable, mirroring MIDI and
          REVERB (issue #992). */
      std::size_t implementationCount();

    private:
      void drainInbox();
      bool scrubToLoad();
      void promoteReadyImpls();
      void syncAndReleaseInUse();

      INTERNAL::managerSetupJob<managerObject> mgrSetup;
      INTERNAL::managerDeleteJob<managerObject> mgrDelete;

      // Audio-thread-owned lists (intrusive, allocation-free — issue #194).
      IntrusiveForwardList<implementationObject, &implementationObject::_mgrNext> inUse;
      IntrusiveForwardList<implementationObject, &implementationObject::_mgrNext> toLoad;

      // Lock-free main->audio handoff of newly registered impls.
      lfQueue<implementationObject*> toLoadInbox;

      // Canonical owner of every impl. Touched by the main thread
      // (addImplementation) and the delete pool (deleteJob); guarded by
      // implementationsMutex. The audio thread never iterates it.
      std::forward_list<implementationObject> implementations;
      std::mutex implementationsMutex;

      aBool runDelete;
      std::atomic<unsigned> pauses{0};

      friend class INTERNAL::managerSetupJob<managerObject>;
      friend class INTERNAL::managerDeleteJob<managerObject>;
    };

    managerObject& Manager();

  } // namespace SYNTH
} // namespace YSE

#endif // YSE_SYNTH_SYNTHMANAGER_H
