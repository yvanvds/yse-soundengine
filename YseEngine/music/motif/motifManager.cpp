/*
  ==============================================================================

    motifManager.cpp
    Created: 14 Apr 2015 6:18:28pm
    Author:  yvan

  ==============================================================================
*/

#include "../../internalHeaders.h"
#include <iterator>

YSE::MOTIF::managerObject& YSE::MOTIF::Manager() {
  static managerObject m;
  return m;
}

YSE::MOTIF::managerObject::managerObject() : mgrDelete(this), runDelete(false) {}

YSE::MOTIF::managerObject::~managerObject() noexcept {
  try {
    // Wait for a delete job in flight before the list it walks goes.
    mgrDelete.join();
    inUse.clear();
    implementations.clear();
  } catch (...) {
    INTERNAL::EmitNoThrow(E_ERROR, "MOTIF::Manager destructor swallowed exception");
  }
}

void YSE::MOTIF::managerObject::update() {
  implementationObject* added;
  while (toLoadInbox.try_pop(added))
    inUse.push_front(added);

  // The request is cleared only when a job is really queued for it: one that is
  // still running can already have passed the implementation it is for (#992).
  if (runDelete && !mgrDelete.isQueued()) {
    INTERNAL::Global().addSlowJob(&mgrDelete);
    runDelete = false;
  }

  for (auto c = inUse.front(); c.valid();) {
    implementationObject* impl = c.get();
    if (impl->update()) {
      c.next();
      continue;
    }
    // Out of the list first: from OBJECT_DELETE on, the delete job may free it.
    c.erase();
    impl->setStatus(OBJECT_DELETE);
    runDelete = true;
  }
}

YSE::MOTIF::implementationObject* YSE::MOTIF::managerObject::addImplementation(motif* head) {
  std::scoped_lock lk(implementationsMutex);
  implementations.emplace_front(head);
  implementationObject* impl = &implementations.front();
  toLoadInbox.push(impl);
  return impl;
}

std::size_t YSE::MOTIF::managerObject::implementationCount() {
  std::scoped_lock lk(implementationsMutex);
  return static_cast<std::size_t>(std::distance(implementations.begin(), implementations.end()));
}
