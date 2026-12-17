#include "patcherInsert.hpp"
#include "../patcher/patcher.hpp"
#include "../patcher/patcherImplementation.h"

using namespace YSE::DSP;

patcherInsert::patcherInsert(YSE::patcher& p) : patch(&p) {
  // Count as a renderer from now on (issue #1409), so a live SetParams goes
  // through the render claim, and queues its numbers for this insert's blocks
  // once the first of them has started a run (issue #1414) rather than write
  // them into objects a block may be reading. The engine ends the run on the
  // first block it renders without this insert (issue #1415). A patcher not
  // created yet keeps the count until create() hands it to the graph it
  // builds.
  if (p.pimpl != nullptr) {
    p.pimpl->AttachInserts(1);
  } else {
    ++p.pendingInserts;
  }
}

patcherInsert::~patcherInsert() {
  if (patch == nullptr) return;
  if (patch->pimpl != nullptr) {
    patch->pimpl->DetachInsert();
  } else if (patch->pendingInserts > 0) {
    --patch->pendingInserts;
  }
}

void patcherInsert::create() {
  // Nothing to allocate here: the wrapped patcher already owns its graph and
  // output buffers, built by the caller before this insert was attached.
}

void patcherInsert::process(MULTICHANNELBUFFER& buffer) {
  createIfNeeded();
  if (patch == nullptr) return;
  // Reach through to the implementation to render the graph in place. patcher's
  // pimpl is private; patcherInsert is a friend (patcher.hpp).
  PATCHER::patcherImplementation* impl = patch->pimpl;
  if (impl == nullptr) return; // patcher::create() was never called
  impl->ProcessAsInsert(buffer);
}
