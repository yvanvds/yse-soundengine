/*
  ==============================================================================

    clipManager.cpp
    Created for issue #250 — clip transport.

  ==============================================================================
*/

#include <iterator>

#include "../internalHeaders.h"

YSE::CLIP::managerObject& YSE::CLIP::Manager() {
  static managerObject m;
  return m;
}

YSE::CLIP::managerObject::managerObject() : mgrDelete(this), runDelete(false) {}

YSE::CLIP::managerObject::~managerObject() noexcept {
  try {
    mgrDelete.join();
    transport* drained;
    while (toLoadInbox.try_pop(drained)) {
      (void)drained;
    }
    inUse.clear();
    implementations.clear();
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "CLIP::Manager destructor swallowed exception");
  }
}

YSE::CLIP::transport* YSE::CLIP::managerObject::addImplementation(clip* head) {
  transport* impl = nullptr;
  {
    std::scoped_lock lk(implementationsMutex);
    implementations.emplace_front(head);
    impl = &implementations.front();
  }
  // Hand the impl to the audio thread via the lock-free inbox — the audio
  // thread owns `inUse` and decides when the transport starts advancing.
  toLoadInbox.push(impl);
  return impl;
}

void YSE::CLIP::managerObject::update() {
  ///////////////////////////////////////////
  // drain the control->audio inbox of newly-created transports
  ///////////////////////////////////////////
  {
    transport* p;
    while (toLoadInbox.try_pop(p))
      inUse.emplace_front(p);
  }

  ///////////////////////////////////////////
  // enqueue the slow-pool delete job for transports retired last tick. The
  // one-tick defer guarantees the orphan is out of `inUse` before the slow pool
  // can free it — no audio-thread free, no dangling `inUse` entry.
  //
  // The request is cleared only once a job has actually been enqueued for it
  // (issue #992). isQueued() stays true while the previous delete job is still
  // *running*, and that job may already have walked past a transport retired
  // on the last tick; clearing the flag regardless stranded it in
  // `implementations`. Same fix as CHANNEL (#990) and SOUND (#817).
  ///////////////////////////////////////////
  if (runDelete && !mgrDelete.isQueued()) {
    INTERNAL::Global().addSlowJob(&mgrDelete);
    runDelete = false;
  }

  ///////////////////////////////////////////
  // advance each transport in two passes over the whole list: first every
  // transport's note-offs, then the note-ons, so a clip stopping on a beat
  // releases a pitch before a clip starting there plays it, whatever their
  // order in the list (issue #1428). The first pass retires orphans (interface
  // destroyed) from the working list. An orphan first releases the notes it is
  // still sounding (issue #975) — the same RT-safe sink pushes a stop() makes —
  // then is flagged OBJECT_DELETE and left in `implementations` for the
  // slow-pool deleteJob to reap.
  ///////////////////////////////////////////
  auto previous = inUse.before_begin();
  for (auto i = inUse.begin(); i != inUse.end();) {
    if (!(*i)->hasInterface()) {
      transport* ptr = *i;
      ptr->retire();
      i = inUse.erase_after(previous);
      ptr->setStatus(OBJECT_DELETE);
      runDelete = true;
      continue;
    }
    (*i)->advanceReleases();
    // A port the clip let go of has its note-offs queued: the delete pass
    // gives its reference back (issue #1443).
    if ((*i)->takeReclaimRequest()) runDelete = true;
    previous = i;
    ++i;
  }
  for (transport* t : inUse)
    t->advanceNotes();
}

void YSE::CLIP::managerObject::clear() {
  try {
    mgrDelete.join();
    transport* drained;
    while (toLoadInbox.try_pop(drained)) {
      (void)drained;
    }
    inUse.clear();
    std::scoped_lock lk(implementationsMutex);
    // Only orphans (interface already destroyed) are freed. A transport whose
    // YSE::clip is still alive must outlive the session: the clip's pimpl points
    // at it, and its destructor or any later call would otherwise touch freed
    // memory (issue #974). The survivor is handed back to the (now idle) inbox
    // so the next session's audio thread picks it up — it keeps working after a
    // re-init, and once its interface goes it is retired and reaped through the
    // normal update() / slow-pool path. The transport's clock share (#707) keeps
    // the clock it points at alive past CLOCK::Manager().clear(); that clock no
    // longer advances, so the transport idles until rebound.
    //
    // An orphan the audio thread never retired (its clip went with no block
    // before the close) still owes the note-offs of what it sounds, and holds
    // the synth references its release queue took (issues #1450, #1453). Its
    // last block runs here: retire() pushes the note-offs onto the synth
    // implementations and the MIDI-out sender, then drops the references. The
    // audio thread is stopped and both pools are joined, so this thread takes
    // over as the producer it was; the synth manager and those implementations
    // are still up, and Global().close() stops the sender after this, which
    // flushes the port note-offs. Not in ~transport: at static destruction the
    // synth manager may be gone.
    for (auto& t : implementations) {
      if (!t.hasInterface() && t.getStatus() != OBJECT_DELETE) t.retire();
    }
    implementations.remove_if([](const transport& t) { return !t.hasInterface(); });
    for (auto& t : implementations)
      toLoadInbox.push(&t);
  } catch (...) {
    INTERNAL::LogImpl().emit(E_ERROR, "CLIP::Manager clear swallowed exception");
  }
}

std::size_t YSE::CLIP::managerObject::implementationCountForTest() {
  std::scoped_lock lk(implementationsMutex);
  return static_cast<std::size_t>(std::distance(implementations.begin(), implementations.end()));
}
