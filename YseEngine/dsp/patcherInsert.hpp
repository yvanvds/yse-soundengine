#ifndef PATCHERINSERT_H_INCLUDED
#define PATCHERINSERT_H_INCLUDED

#include "dspObject.hpp"
#include "../headers/defines.hpp"

namespace YSE {
  class patcher;

  namespace DSP {

    /**
     *  @brief Runs a ``YSE::patcher`` graph as an insert effect.
     *
     *  A ``patcherInsert`` wraps a patcher so it can be attached anywhere a
     *  ``DSP::dspObject`` chain goes — ``YSE::sound::setDSP`` or
     *  ``YSE::channel::setDSP`` (issue #167). Each ``process`` call feeds the
     *  host's incoming audio to the graph's ``~adc`` objects, renders the
     *  graph, and copies the summed ``~dac`` output back over the host buffer
     *  in place. This turns a hand-patched network (a filter-delay, a custom
     *  EQ, ...) into a channel or per-sound insert.
     *
     *  Build the patcher (with at least one ``~adc`` and one ``~dac``) before
     *  attaching the insert, and keep it alive for as long as the insert is
     *  attached — the insert borrows the patcher, it does not own it.
     *
     *  ### Channel-count behaviour
     *
     *  The graph is created with a fixed channel count (``patcher::create``).
     *  When the host buffer has a different channel count than the graph:
     *  - fewer host channels than graph inputs: the extra ``~adc`` channels get
     *    no input (silent);
     *  - fewer graph outputs than host channels: the extra host channels pass
     *    through unchanged (dry) — only the channels the graph produces are
     *    replaced.
     */
    class API patcherInsert : public dspObject {
    public:
      /** @brief Wrap ``patch`` as an insert. ``patch`` must outlive this object.
       *
       *  From here until the insert is destroyed, the insert is the
       *  patcher's renderer (issue #1409). A ``pHandle::SetParams`` that
       *  changes numbers still lands at once until the insert processes its
       *  first block (issue #1414), attached to a sound or channel yet or
       *  not. From that block on it waits for the next block the insert
       *  renders, as long as its host keeps processing it. The first block
       *  the engine renders without processing the insert (its sound is
       *  stopped, paused or virtual, its channel skips its inserts, it is
       *  bypassed or detached) ends that, and edits land at once again,
       *  until the insert is processed again (issue #1415).
       *
       *  ``process`` is the engine's to call while a session renders
       *  blocks: between them the engine ends the run of an insert it did
       *  not process. Call it yourself only while no session renders, or
       *  from the thread that renders an offline session.
       */
      explicit patcherInsert(YSE::patcher& patch);

      /** @brief Stop counting as the patcher's renderer. Destroy the insert
       *  only once it is no longer processed, as for any ``dspObject``. */
      ~patcherInsert() override;

      /** @brief No-op: the wrapped patcher owns its own graph and buffers. */
      void create() override;

      /** @brief Render the patcher over ``buffer`` in place. Audio thread. */
      void process(MULTICHANNELBUFFER& buffer) override;

    private:
      // Borrowed, not owned. Null is tolerated (process is a no-op).
      YSE::patcher* patch;
    };

  } // namespace DSP
} // namespace YSE

#endif // PATCHERINSERT_H_INCLUDED
