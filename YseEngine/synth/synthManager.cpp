/*
  ==============================================================================

    synthManager.cpp
    Synth subsystem manager singleton. See synthManager.h and
    docs/design/synth_core.md §8.

  ==============================================================================
*/

#include "synthManager.h"
#include <iterator>
#include "../internalHeaders.h"
#include "sampleStream.h"

YSE::SYNTH::managerObject& YSE::SYNTH::Manager() {
  static managerObject m;
  return m;
}

YSE::SYNTH::managerObject::managerObject() : mgrSetup(this), mgrDelete(this) {}

YSE::SYNTH::managerObject::~managerObject() noexcept {
  try {
    mgrSetup.join();
    mgrDelete.join();

    // Drain any pointers still queued by the main thread; they reference impls
    // owned by `implementations` and are freed when that list is cleared.
    implementationObject* drained;
    while (toLoadInbox.try_pop(drained)) {
      (void)drained;
    }

    toLoad.clear();
    inUse.clear();
    {
      std::scoped_lock lk(implementationsMutex);
      implementations.clear();
    }
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "SYNTH::Manager destructor swallowed exception");
  }
}

YSE::SYNTH::implementationObject*
YSE::SYNTH::managerObject::addImplementation(YSE::SYNTH::interfaceObject* head) {
  std::scoped_lock lk(implementationsMutex);
  implementations.emplace_front(head);
  return &implementations.front();
}

void YSE::SYNTH::managerObject::setup(YSE::SYNTH::implementationObject* impl) {
  impl->setStatus(OBJECT_CREATED);
  // Hand off to the audio thread via the lock-free inbox; update() drains it
  // into `toLoad` and schedules the setup-pool clone job.
  toLoadInbox.push(impl);
}

void YSE::SYNTH::managerObject::drainInbox() {
  implementationObject* p;
  while (toLoadInbox.try_pop(p))
    toLoad.push_front(p);
}

bool YSE::SYNTH::managerObject::scrubToLoad() {
  // One audio-thread walk of the loading list: drop impls that no longer
  // belong in it, retire never-attached impls whose interface is gone (they
  // are never set up, so nothing else would ever release them — issue #1177),
  // and report whether any impl is waiting for a setup pass.
  bool wantSetup = false;
  for (auto c = toLoad.front(); c.valid();) {
    implementationObject* ptr = c.get();
    if (implementationObject::canBeRemovedFromLoading(ptr)) {
      c.erase();
      continue;
    }
    if (ptr->tryRetireUnattached()) {
      c.erase();
      runDelete = true;
      continue;
    }
    if (ptr->awaitsSetup()) wantSetup = true;
    c.next();
  }
  return wantSetup;
}

void YSE::SYNTH::managerObject::promoteReadyImpls() {
  // Move OBJECT_SETUP impls into inUse, erasing from toLoad in the same step so
  // no freed pointer lingers in the audio-thread-iterated list (same
  // use-after-free rationale as the SOUND/REVERB managers). toLoad and inUse
  // share the impl's single `_mgrNext` link, so unlink before relink.
  for (auto c = toLoad.front(); c.valid();) {
    implementationObject* ptr = c.get();
    if (ptr->readyCheck()) {
      c.erase();
      inUse.push_front(ptr);
    } else {
      c.next();
    }
  }
}

void YSE::SYNTH::managerObject::syncAndReleaseInUse() {
  for (auto c = inUse.front(); c.valid();) {
    implementationObject* ptr = c.get();
    ptr->sync();
    if (ptr->getStatus() == OBJECT_RELEASE) {
      // The synth impl's only audio-visible reference is its outputSource,
      // held by the owning sound. Per the §9 lifetime contract the synth
      // outlives its sound, so by the time the interface is gone no sound
      // still points at us. Move straight to OBJECT_DELETE for the delete pool.
      c.erase();
      ptr->setStatus(OBJECT_DELETE);
      runDelete = true;
      continue; // c already refers to the successor after erase()
    }
    c.next();
  }
}

void YSE::SYNTH::managerObject::update() {
  drainInbox();

  // Queue a setup pass only for an impl that can actually be claimed: created
  // and attached to a sound (issue #1177). An impl already OBJECT_SETUP but
  // not yet promoted, or one still waiting for its sound, used to queue a
  // spare pass that ran on the slow pool later and could claim a synth whose
  // voices were still being added.
  //
  // An offline render waits for the setup, as in SOUND::managerObject::update()
  // (issue #1680).
  const bool offline = sampleStreamer::rendersOffline();
  if (scrubToLoad() && (offline || !mgrSetup.isQueued())) {
    INTERNAL::Global().addSlowJob(&mgrSetup);
    if (offline) mgrSetup.join();
  }

  // The job takes the request back when it runs, see managerJobs.hpp.
  if (runDelete && !mgrDelete.isQueued()) INTERNAL::Global().addSlowJob(&mgrDelete);

  promoteReadyImpls();
  syncAndReleaseInUse();
}

void YSE::SYNTH::managerObject::prepareLayout(const CHANNEL::outputLayout& layout) {
  std::scoped_lock lk(implementationsMutex);
  for (auto& impl : implementations)
    impl.prepareLayout(layout);
}

void YSE::SYNTH::managerObject::takeLayout(const CHANNEL::outputLayout& layout) {
  // Also those that are not set up: a sound can play one already, in silence.
  drainInbox();
  for (auto c = toLoad.front(); c.valid(); c.next())
    c.get()->takeLayout(layout);
  for (auto c = inUse.front(); c.valid(); c.next())
    c.get()->takeLayout(layout);
}

void YSE::SYNTH::managerObject::endBlock() {
  for (auto c = inUse.front(); c.valid(); c.next())
    c.get()->endBlock();
}

Bool YSE::SYNTH::managerObject::empty() {
  return toLoad.empty() && inUse.empty();
}

std::size_t YSE::SYNTH::managerObject::implementationCount() {
  std::scoped_lock lk(implementationsMutex);
  return static_cast<std::size_t>(std::distance(implementations.begin(), implementations.end()));
}
