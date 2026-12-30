/*
  ==============================================================================

    channelManager.h
    Created: 1 Feb 2014 2:43:30pm
    Author:  yvan

  ==============================================================================
*/

#ifndef CHANNELMANAGER_H_INCLUDED
#define CHANNELMANAGER_H_INCLUDED

#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "channelImplementation.h"
#include "../headers/enums.hpp"
#include "../classes.hpp"
#include "../internalHeaders.h"
#include "../internal/threadPool.h"
#include "../internal/managerJobs.hpp"
#include "../utils/lfQueue.hpp"
#include "../utils/intrusiveForwardList.hpp"

namespace YSE {
  namespace CHANNEL {

    class managerObject {
    public:
      using ImplementationType = implementationObject;

      managerObject();
      ~managerObject() noexcept;

      void update();

      /** Tear down all per-session channel state so the manager can be
          re-created by a subsequent System::init(). Called from system::close()
          after both thread pools are joined and the audio device is closed,
          with Global().active already false. Clearing `implementations` runs
          each impl's destructor, which nulls its interface's pimpl — including
          the persistent master/ambient/fx/music/gui/voice channels — so
          channel::create()/createGlobal() do not trip their
          assert(pimpl == nullptr) on the next init (issue #132).
      */
      void destroy();

      implementationObject* addImplementation(channel* head);
      void setup(implementationObject* impl);

      // The tree of the host: every create(), makeReturn(), moveTo() and destructor
      // counts at once, while the audio thread can still have to read them (issue
      // #1658). Not for the audio thread.
      /** Note that @p impl goes to @p parent. Returns false, and changes nothing,
          when that is @p impl itself or a channel below it: the two would be a loop
          outside the mix. */
      bool trySetHostParent(implementationObject* impl, implementationObject* parent);
      /** Note that @p impl is destroyed: the channels under it go on to its parent.
          Call it while @p impl still has its interface. */
      void releaseHostParent(implementationObject* impl);

      // Audio-thread-only: reports whether there is anything to render. Reads
      // the audio-thread-owned toLoad/inUse lists, never the mutex-guarded
      // `implementations` list — reading that from the callback without the
      // lock would race the slow-pool delete job (the class of bug fixed for
      // SOUND in issue #200). Currently has no engine callers; kept aligned
      // with SOUND::managerObject::empty() so a future caller inherits the
      // safe read set. (issue #842)
      Bool empty();

      /** Diagnostic: how many implementationObjects the canonical
          `implementations` list currently holds. Takes implementationsMutex,
          so it is a control-thread / test call only — never the audio thread.
          Exists so the reclamation of retired impls is observable, mirroring
          SOUND (issue #817; here issue #842). */
      std::size_t implementationCount();

      /** Zero the published peaks of the master and every live channel (issue
          #1349). The device manager calls it on a callback that renders no
          block because no sound is left, so the meters fall to 0 instead of
          holding the last rendered block. Audio thread; walks the
          audio-thread-owned `inUse` list, atomic stores only. */
      void clearMeters();

      /** Set the output layout, which the audio thread takes in its next callback.
          All that this needs is made here, before the audio thread can see the
          layout: it allocates nothing for it (issue #1634). Any thread but the
          audio thread. */
      void setChannelConf(CHANNEL_TYPE type, Int outputs = 2);

      // How many of a device's `deviceOutputs` a stream opened for layout
      // `type` uses (issue #1214). A named layout (CT_MONO to CT_71) takes its
      // own speaker count, clamped to the device. CT_AUTO takes every output
      // when the count has a layout of its own (1, 2, 4, 6, 7, 8) and stereo
      // otherwise, which is what setAuto() places on it. CT_CUSTOM takes every
      // output: it is how a host asks for all of them. 0 for a device with no
      // outputs.
      static Int outputsForLayout(CHANNEL_TYPE type, Int deviceOutputs);

      /** Whether changeChannelConf() has something to do. Audio thread. */
      bool layoutIsNew() const {
        return layoutWaits.load();
      }

      /** Take the layout that setChannelConf() set last: the global reverb, every
          channel, every sound and every synth, together. Audio thread, between
          blocks; and init(), which has no master yet. Does nothing while
          setChannelConf() is busy with a next one, so call it again as long as
          layoutIsNew(). */
      void changeChannelConf(implementationObject* master = nullptr);

      /** The layout that was set last. It is valid until destroy(). */
      const outputLayout& getLayout() const {
        return *layout.load();
      }

      /** The layout that the channels and sounds in use have, which is the one
          before that until changeChannelConf(). Audio thread. */
      const outputLayout& getRenderedLayout() const {
        return *rendered;
      }

      /** Held by setChannelConf() while it prepares channels, sounds and synths,
          and by their setup() while that sizes them, so that none misses a layout;
          and while a synth is made, which has a size from the start. Not for the
          audio thread. Take it before an implementationsMutex. */
      std::mutex layoutMutex;

      /** The number of outputs of getLayout(). */
      UInt getNumberOfOutputs();
      Flt getOutputAngle(UInt nr);

      /** @brief True when output @p nr is the low-frequency-effects (.1) channel.
          The LFE output is excluded from azimuth panning; positional sounds are
          never panned into it. Returns false when @p nr is out of range or the
          current layout has no LFE. */
      Bool getOutputIsLFE(UInt nr);

      channel& master();
      channel& FX();
      channel& music();
      channel& ambient();
      channel& voice();
      channel& gui();

      void setMaster(implementationObject* impl);

      /** Cost-driven voice slices (issue #861) on (default) or off. Off, every
          channel keeps #860's count policy and update() does not re-shape
          slices: slice membership is then a pure function of connect order.
          Test hook for scenes that need a known slice layout. Any thread;
          read on the audio thread at connect and in update(). */
      void setCostBalancing(bool on) {
        costBalancing.store(on, std::memory_order_relaxed);
      }
      bool getCostBalancing() const {
        return costBalancing.load(std::memory_order_relaxed);
      }

      /////////////////////////////////////////////////////
      // Render graph (issue #859)
      /////////////////////////////////////////////////////
      /** Render one block of the mix tree under @p master on the render
          scheduler, rebuilding the task graph first if a structural change
          marked it dirty. Audio thread, after the managers' update(). */
      void render(implementationObject& master);

      /** Rebuild the task graph (D1-D4 on issue #859). Audio thread, between
          blocks; allocation-free. Every channel of the tree under @p master
          contributes one leaf per active voice slice (#860) and a mix task
          that waits for those leaves and for every child's mix task. Every
          return's mix task waits
          for every child of the master (so, transitively, every source
          channel) and every lower-generation return; the master's mix task
          also waits for every return. Leaves are dealt out round-robin in
          pre-order. */
      void buildRenderGraph(implementationObject& master, INTERNAL::renderScheduler& scheduler);

      /** Successor arrivals, from mix task bodies on any render thread (the
          lists they walk are immutable during a block). A child of the master
          has finished: every return may be waiting for it. */
      void arriveFromMasterChild(INTERNAL::renderScheduler& scheduler);
      /** Return @p r has finished: the higher-generation returns and the
          master may be waiting for it. */
      void arriveFromReturn(implementationObject& r, INTERNAL::renderScheduler& scheduler);
      /** Add every return's `out` into @p master's, in list order. From the
          master's mix task, once every return has finished. */
      void sumReturnsInto(implementationObject& master);

      /////////////////////////////////////////////////////
      // Send / return buses (issue #165)
      /////////////////////////////////////////////////////
      /** Link/unlink a return into the audio-thread `returns` render list. Called
          from the impl's doThisWhenReady() / detachSends(). */
      void linkReturn(implementationObject* r);
      void unlinkReturn(implementationObject* r);

      // Control-thread wiring-graph operations (issue #165 §10). These run on the
      // setup/control thread only (from the channel interface), never on the
      // audio thread. They validate acyclicity, maintain the return→return edge
      // graph, and post SET_GENERATION messages when a wiring change alters the
      // longest-path generation of any return. Guarded by returnGraphMutex.
      /** Register/unregister a return as a node in the wiring graph. */
      void registerReturnGraph(implementationObject* r);
      void unregisterReturnGraph(implementationObject* r);
      /** Add a return→return edge iff it keeps the graph acyclic. Returns its id
          for removeReturnEdge(), or 0 (edge NOT added) if it would create a cycle.
          Recomputes generations. */
      std::uint64_t tryAddReturnEdge(implementationObject* from, implementationObject* to);
      /** Remove the edge with this id. Does nothing when it went with its target,
          also when a new return has the address of that one (issue #1660).
          Recomputes generations. */
      void removeReturnEdge(implementationObject* from, std::uint64_t edge);
      /** The generation the wiring graph currently assigns to return @p r, or -1
          if it is not a registered return. Control-thread diagnostic (tests). */
      Int returnGenerationOf(implementationObject* r);

    private:
      // Recompute the longest-path generation of every return over the current
      // return→return DAG and post SET_GENERATION to any whose value changed.
      // Control thread, called under returnGraphMutex.
      void recomputeAndPostGenerations();
      // True if `to` can already reach `from` over return→return edges (so adding
      // from→to would close a cycle). Control thread, called under the mutex.
      bool returnReachable(implementationObject* from, implementationObject* to);

      // Once an object is ready for use, it is linked into this container. The
      // manager updates and syncs all these objects during the dsp callback.
      // Intrusive (link embedded via `_mgrNext`) — allocation-free (issue #194).
      IntrusiveForwardList<implementationObject, &implementationObject::_mgrNext> inUse;

      INTERNAL::managerSetupJob<managerObject> mgrSetup;
      INTERNAL::managerDeleteJob<managerObject> mgrDelete;

      // Lock-free SPSC inbox: main thread pushes here from setup(); audio
      // thread drains it into `toLoad` at the top of update().
      lfQueue<implementationObject*> toLoadInbox;

      // Audio-thread-owned working list of impls awaiting OBJECT_READY. Shares
      // the `_mgrNext` link with `inUse` (an impl is only ever in one of them).
      IntrusiveForwardList<implementationObject, &implementationObject::_mgrNext> toLoad;

      // Audio-thread-owned list of return buses (issue #165). Threaded on the
      // impl's `_returnNext` link — distinct from `_mgrNext` because a return is
      // in BOTH `inUse` (lifecycle/sync) and `returns` (render phase). Walked
      // by the render graph (build on the audio thread; read-only by the mix
      // tasks during a block) and mutated only via linkReturn()/unlinkReturn()
      // on the audio callback thread, between blocks.
      IntrusiveForwardList<implementationObject, &implementationObject::_returnNext> returns;

      // The master the render graph was last built for (audio thread only).
      implementationObject* graphMaster = nullptr;

      std::atomic<bool> costBalancing{true}; // see setCostBalancing()

      // Pre-order leaf and dependency registration for one channel subtree.
      void addChannelToGraph(implementationObject& ch, INTERNAL::renderScheduler& scheduler);

      // ─── Control-thread return→return wiring graph (issue #165 §10) ───
      // Touched ONLY on the setup/control thread, never on the audio thread, so
      // its mutex never reaches the render path. `returnEdges[from]` has an
      // edge for each send slot that wires return `from` into another return: its
      // id, and that return. An id is never used again. `returnGenPosted` caches the last
      // generation posted to each return so recomputes only message the ones that
      // changed.
      std::mutex returnGraphMutex;
      std::unordered_set<implementationObject*> returnNodes;
      std::unordered_map<implementationObject*,
                         std::unordered_map<std::uint64_t, implementationObject*>>
          returnEdges;
      std::uint64_t lastReturnEdge = 0;
      std::unordered_map<implementationObject*, Int> returnGenPosted;

      // The parent of each channel in the tree of the host, see trySetHostParent().
      // The master has none. A mutex of its own: the delete job can hold
      // implementationsMutex for long, and a destructor should not wait for that.
      std::mutex hostParentsMutex;
      std::unordered_map<implementationObject*, implementationObject*> hostParents;

      // Canonical list of all implementationObjects. Touched by main thread
      // (addImplementation emplace_front) and the slow-pool worker (setupJob
      // iterates, deleteJob remove_ifs). Guarded by implementationsMutex.
      std::forward_list<implementationObject> implementations;

      // Guards `implementations` between main thread and slow-pool worker.
      std::mutex implementationsMutex;

      // This flag will be set when the audio thread detects that one or more objects
      // should be released. It will result in the deleteJob to be added to the threadpool.
      aBool runDelete;

      channel _master;
      channel _fx;
      channel _music;
      channel _ambient;
      channel _voice;
      channel _gui;

      // The output layout. setChannelConf() makes it, with the outputs in place,
      // and publishes it as one pointer: a reader never sees a number of outputs
      // that is more than the layout has (issue #1222). It is not freed before
      // destroy(), when no reader is left, and used again for the same type and
      // number of outputs, so only a few exist.
      const outputLayout noLayout{CT_AUTO, 0}; // outside a session
      std::atomic<const outputLayout*> layout{&noLayout};
      std::vector<std::unique_ptr<const outputLayout>> layouts; // under layoutMutex

      // The layout that is rendered. Audio thread.
      const outputLayout* rendered = &noLayout;

      // Set by setChannelConf() until the audio thread has taken the layout, also
      // when that is the one it renders already: a synth can have been made for
      // another one that was set in between (issue #1646).
      std::atomic<bool> layoutWaits{false};

      // Set while the audio thread changes the layout, or while setChannelConf()
      // prepares one. The audio thread never waits for it, but goes on with the
      // layout it has; setChannelConf() does, for the short time that a change
      // takes.
      std::atomic<bool> layoutBusy{false};

      // Find or make this layout. Under layoutMutex.
      const outputLayout& layoutFor(CHANNEL_TYPE type, UInt count);

      // Place the outputs of @p l by its type.
      void applyPreset(outputLayout& l, UInt count);

      // Bounds-checked writers used by the layout presets below, so a preset can
      // never write past the layout being configured even if it is applied to
      // a device with fewer channels than the layout expects.
      void setAngle(outputLayout& l, UInt count, UInt idx, Flt degrees);
      void setLFE(outputLayout& l, UInt count, UInt idx);

      void setMono(outputLayout& l, UInt count);
      void setStereo(outputLayout& l, UInt count);
      void setQuad(outputLayout& l, UInt count);
      void set51(outputLayout& l, UInt count);
      void set51Side(outputLayout& l, UInt count);
      void set61(outputLayout& l, UInt count);
      void set71(outputLayout& l, UInt count);
      void setAuto(outputLayout& l, UInt count);

      friend class INTERNAL::managerSetupJob<managerObject>;
      friend class INTERNAL::managerDeleteJob<managerObject>;
    };

    managerObject& Manager();

  } // namespace CHANNEL
} // namespace YSE

#endif // CHANNELMANAGER_H_INCLUDED
