/*
  ==============================================================================

  channelImplementation.h
  Created: 30 Jan 2014 4:21:26pm
  Author:  yvan

  ==============================================================================
*/

#ifndef CHANNELIMPLEMENTATION_H_INCLUDED
#define CHANNELIMPLEMENTATION_H_INCLUDED

#include <array>
#include <atomic>
#include <memory>
#include <vector>
#include "../classes.hpp"
#include "../utils/lfQueue.hpp"
#include "../utils/intrusiveForwardList.hpp"
#include "../internal/insertSlot.h"
#include "../internal/renderScheduler.h"
// The `sounds` intrusive list forms a pointer-to-member into
// SOUND::implementationObject, which requires the complete type here (a bare
// forward declaration sufficed for the old std::forward_list<T*>). This is an
// acyclic dependency: soundImplementation.h refers to CHANNEL only through the
// forward declaration in classes.hpp. (issue #194)
#include "../sound/soundImplementation.h"

namespace YSE {
  namespace CHANNEL {
    class output;
    struct outputLayout;

    // One peak-meter cell. Cells only ever live inside a meterBlock, whose
    // vectors are sized at construction and never resized (issue #839), so no
    // copy machinery is needed.
    struct atomicPeak {
      std::atomic<float> v{0.f};
    };

    // Immutable per-output peak-meter storage (issue #839). A block's shape is
    // fixed at construction; when the device's output count changes, another
    // block is published through an atomic pointer instead of resizing vectors
    // in place. Control-thread readers therefore never observe
    // vector metadata (size/data pointer) mid-resize — the race TSan flagged
    // between setup()'s resize on the slow pool and getPeakLinearPre() on the
    // control thread.
    struct meterBlock {
      explicit meterBlock(UInt n) : count(n), pre(n), post(n) {}
      const UInt count; // number of valid cells in each vector below
      std::vector<atomicPeak> pre; // pre-fader peaks, one cell per output
      std::vector<atomicPeak> post; // post-fader peaks, one cell per output
    };

    // One aux-send slot on a channel (issue #165; design
    // docs/design/send_return_buses.md §6). A channel owns a fixed vector of
    // these, sized once at setup() on the slow pool and never resized on the
    // render path, so `&sends[i]` is a stable node address. A slot is active
    // when `target != nullptr`. `regNext` is the intrusive back-reference link:
    // the slot is threaded into `target`'s sendRegistry so a return teardown can
    // sever every slot pointing at it before the impl is freed.
    //
    // Since the task-graph scheduler (issue #859) source channels render in
    // parallel, so a send no longer adds into `target->out` directly — two
    // sources on two workers would race on it, and the sum order would depend
    // on who finished first. Instead the source writes its ramped, scaled copy
    // into the slot's own `tap` buffer and sets `tapped`; the return's task,
    // which depends on every source, sums the tapped slots of its registry in
    // registry order (gatherSends) and clears the flags. Every field is written
    // by exactly one task per block (the source's, then the return's), and the
    // task graph orders the two.
    struct sendSlot {
      implementationObject* target = nullptr; // a return, or nullptr = empty
      Flt newLevel = 0.f; // control-thread target level (via SEND_LEVEL)
      Flt lastLevel = 0.f; // audio-thread ramp state
      Bool preFader = false; // tap point for this slot
      Bool tapped = false; // `tap` holds this block's send, not yet gathered
      sendSlot* regNext = nullptr; // next slot in target's back-reference registry
      std::vector<DSP::buffer> tap; // this block's send, one buffer per output
    };

    // Voice-slice policy (issues #860, #861).
    //
    // Measured (#861): once any sound of the channel has been timed, a sound
    // joins the slice with the lowest measured cost, and a new slice opens
    // only when joining even that one would take it past sliceTargetCost() —
    // a slice cheaper than waking a worker is not worth being its own task.
    // Between control ticks the channel also re-shapes its slices by cost
    // (rebalanceSlices): it merges the last slice away when every sound fits
    // in fewer slices at half the target, splits the heaviest slice when it
    // costs more than twice the target, and otherwise moves sounds from the
    // heaviest slice to the lightest when they are far apart (leveling).
    //
    // Unmeasured (a channel whose sounds have not rendered yet): by count, as
    // #860 — the least-loaded slice, and a new one only when every active
    // slice already holds SLICE_CAPACITY sounds. Past MAX_SLICES the capacity
    // is soft either way: sounds keep joining the lightest slice.
    //
    // Offline (issue #1678): never by measured cost, which differs from run to
    // run, so the order of the sums does not depend on the speed of the
    // machine. By count again, but a new slice opens as soon as every slice
    // holds OFFLINE_SLICE_CAPACITY sounds: without a measurement a few heavy
    // synths on one channel must still render in parallel, and what a slice too
    // many costs a cheap channel does not matter there.
    //
    // Slice membership decides the order of the float sums, so it changes
    // only at connect/disconnect and control ticks — never inside a block, and
    // never with the worker count: the mix stays bit-identical at 0/1/2/N
    // workers.
    constexpr Int SLICE_CAPACITY = 32;
    constexpr Int OFFLINE_SLICE_CAPACITY = 1;
    constexpr Int MAX_SLICES = 16;

    enum class slicePolicy {
      automatic, // offline inside System().renderOffline(), else byCost
      byCost, // by measured cost, by count until there is one
      byCount, // by count, SLICE_CAPACITY
      offline, // by count, OFFLINE_SLICE_CAPACITY
    };

    // Bounds on the slice target cost, in nanoseconds (issue #861).
    constexpr float MIN_SLICE_TARGET_NS = 10000.f;
    constexpr float MAX_SLICE_TARGET_NS = 200000.f;

    /** The measured cost a voice slice is sized to (issue #861): the render
        scheduler's measured wake cost, clamped to [MIN_SLICE_TARGET_NS,
        MAX_SLICE_TARGET_NS]. Nanoseconds. */
    float sliceTargetCost();

    // One voice slice (issue #860): a stable, fixed-capacity group of a
    // channel's sounds, rendered as one leaf task of the render graph (#859).
    // Every slice accumulates into its own buffer set, so slices of one channel
    // render in parallel without sharing a buffer (single-writer discipline,
    // #165). Slice 0 accumulates straight into the channel's `out`; slices 1..n
    // into their private `buffers`, which the channel's mix task adds to `out`
    // in fixed slice order — the sum does not depend on which worker finished
    // first.
    //
    // A channel owns MAX_SLICES of these for its whole lifetime; `activeSlices`
    // of them are in the graph. Sound connect/disconnect moves a sound in or
    // out of a slice list without touching the graph; only a change in the
    // active slice count marks it dirty. Every field is audio-thread-owned and
    // mutated only between blocks.
    class voiceSlice final : public INTERNAL::renderTask {
    public:
      voiceSlice() = default;
      void execute(INTERNAL::renderScheduler& scheduler) override;

    private:
      friend class implementationObject;

      implementationObject* owner = nullptr;
      Int index = 0; // position in the owner's slice array
      Int count = 0; // sounds in `sounds`
      IntrusiveForwardList<SOUND::implementationObject, &SOUND::implementationObject::_channelNext>
          sounds;
      // Private accumulation buffers, one per output (slices 1..n only; sized
      // wherever the owner's `out` is).
      std::vector<DSP::buffer> buffers;
      // Where this slice's sounds accumulate: the owner's `out` for slice 0,
      // `buffers` otherwise. Set once in the owner's constructor.
      std::vector<DSP::buffer>* dest = nullptr;
    };

    class mixTask final : public INTERNAL::renderTask {
    public:
      explicit mixTask(implementationObject* owner) : owner(owner) {}
      void execute(INTERNAL::renderScheduler& scheduler) override;

    private:
      implementationObject* owner;
    };

    /**
      This is the implementation side of a channel. It should only be used internally.
    */
    class implementationObject {
    public:
      //////////////////////////////////////////////////
      // Setup and maintenance functions
      //////////////////////////////////////////////////

      /**
        Creates a channel implementation.

        @param head   A pointer to the interface of this channel.
      */
      implementationObject(channel* head);

      /**
      Moves all sounds and subchannels to its parent (if there is one).
      */
      ~implementationObject() noexcept;
      implementationObject(const implementationObject&) = delete;
      implementationObject& operator=(const implementationObject&) = delete;
      implementationObject(implementationObject&&) = delete;
      implementationObject& operator=(implementationObject&&) = delete;

      /** This function is called from channelManager::setup and creates the buffers
      needed for this channel.
      */
      void setup();

      /** Make all that takeLayout() needs for this layout, so that the audio
          thread allocates nothing for it (issue #1634). Does nothing for a channel
          that has the size already, or that setup() has not sized yet: setup()
          uses the last layout. CHANNEL::Manager() keeps the audio thread out of
          takeLayout() meanwhile.
      */
      void prepareLayout(const outputLayout& layout);

      /** Render for this layout from now on. Audio thread, between blocks; or
          setup(), for a channel that is not live yet. */
      void takeLayout(const outputLayout& layout);

      /** Precompute the per-speaker density-compensation weights
          (output::effective) from the current speaker geometry.

          effective[i] = Σ_j computeSpeakerOverlap(angle_i, angle_j) over every
          non-LFE output j. It depends only on the speaker angles / LFE flags,
          never on the source or the audio block, so it is computed once for a
          layout (CHANNEL::Manager().setChannelConf(), off the audio thread)
          rather than being recomputed per source channel per block inside
          toChannels() —
          the term is the entire O(N^2)-transcendental cost of the panner and is
          a no-op on symmetric layouts. LFE outputs are skipped in both the i and
          j sums, matching toChannels() (issue #203); their effective is left
          untouched and never read. Kept as a pure static so the weighting stays
          unit-testable in isolation. See issue #211.
      */
      static void computeEffectiveSpeakerWeights(std::vector<output>& outConf);

      /** This function is called by channelManager::update (from dsp callback) and verifies
      if the channel is ready to be played. It will then be moved from toCreate
      to inUse.
      */
      Bool readyCheck();

      /** Will move all current subchannels and sounds to the parent channel.
      This function is called from sync(), once the interface is gone. It is
      called again from the destructor, just in case, but children should already
      be moved by then.
      */
      void childrenToParent();

      void removeInterface();
      void doThisWhenReady();

      /** The channel that this one is created under. Before setup(). */
      void startIn(implementationObject* channel) {
        nextParent = channel;
        nextParent->expect();
      }

      /** Connect this channel to the one that it goes to, if there is one. That
          waits:
          - while the other is still below this one: each channel has its own queue,
            so the move that takes the other away can be read later (issue #1658). A
            loop would not be in the mix, and hang childrenToParent();
          - while the other is not in the mix yet, if this one is and has work: it
            would be silent until then (issue #1661).
          Returns whether it has moved. Audio thread, between blocks. */
      Bool goToNextParent();

      /** Whether this channel and all above it are connected, so that it is heard. Not
          so for a new one that is still prepared, or that is below one. A return
          counts as in the mix, with what is on it: that is silent, but waits for
          nothing. Audio thread, between blocks. */
      Bool isInMix() const;

      /** Whether goToNextParent() has to be called again. Audio thread. */
      Bool isWaitingForParent() const {
        return nextParent != nullptr;
      }

      /** A sound, channel or send is on its way here: the audio thread still has to
          read this pointer (issue #1652). This channel is not deleted before it has
          arrived(), also when its interface goes. Only for a channel that has its
          interface. */
      void expect() {
        expected.fetch_add(1);
      }

      /** What was expected is here, or is gone. The last use of the pointer. Any
          thread. */
      void arrived() {
        expected.fetch_sub(1);
      }

      OBJECT_IMPLEMENTATION_STATE getStatus();
      void setStatus(OBJECT_IMPLEMENTATION_STATE value);

      //////////////////////////////////////////////////////
      // Message system functions
      //////////////////////////////////////////////////////
      /**
      This function will be called when the system is instructed to do an update. It looks
      for messages in the interface message pipe and forwards them to the parseMessage
      function.
      */
      void sync();
      void parseMessage(const messageObject& message); // < Parse a message, called by sync

      /**
        Called by an interface object to send a message to the implementation.
      */
      inline void sendMessage(const messageObject& message) {
        messages.push(message);
      }

      //////////////////////////////////////////////////////
      // Connectors
      //////////////////////////////////////////////////////
      /**
        Attach a subchannel to this channel.
        @param subChannel   A pointer to the channel that should be linked
                  to this channel.
      */
      Bool connect(CHANNEL::implementationObject* channel);

      /**
        Attach a sound to this channel.
        @param sound      A pointer to the sound that should be linked
                to this channel.
      */
      Bool connect(SOUND::implementationObject* sound);

      /**
        Remove a subchannel from this channel.
        @param channel    A pointer to the channel to disconnect
      */
      Bool disconnect(CHANNEL::implementationObject* channel);

      /**
        Remove a sound from this channel.
        @param sound      A pointer to the sound to disconnect
      */
      Bool disconnect(SOUND::implementationObject* sound);

      /////////////////////////////////////////////////////
      // DSP calculations — render-graph task bodies (issue #859)
      /////////////////////////////////////////////////////
      /**
        Voice-slice leaf body (issue #860): render the slice's sounds into its
        buffers. Slice 0 clears and fills `out`: a channel with neither sounds
        nor subchannels is skipped, exactly like the old dsp() (its buffer is
        left as is and never summed), and the master is always cleared, since
        returns fold into it. A slice 1..n with no sounds is skipped and not
        summed.
      */
      void renderSlice(voiceSlice& slice);

      /**
        Mix task body, run once every active voice slice and every child
        channel's mix task have finished. Mixer bus order (D3 on issue #859):
        sum slices 1..n in slice order (#860), then the children in list order,
        then insert chain, reverb and pre-fader meter,
        pre-fader send taps, the channel fader, post-fader meter and post-fader
        send taps. The parent's mix task later sums this channel's `out` in.
        The master also sums every return before its insert chain and has no
        send taps. A return runs renderReturn() instead. mixTask::execute()
        then arrives at the successors.
      */
      void renderMix();

      /**
        A return's mix task body: gather the sends tapped into it this block
        (gatherSends), run its insert chain and reverb (processReturnInsert),
        then its fader and its own send taps (finalizeReturn). The master's mix
        task sums the result in.
      */
      void renderReturn();

      /** True when this channel has sounds or subchannels, i.e. renders into
          `out` this block. Stable for the duration of a block: both lists are
          mutated only on the audio thread, between blocks. */
      bool hasWork() const {
        return !(children.empty() && soundCount == 0);
      }

      /** Voice slices currently in the render graph (issue #860), >= 1.
          Audio thread (or a test driving the impl directly). */
      Int getActiveSlices() const {
        return activeSlices;
      }

      /** Sounds connected to this channel, over every slice. Audio thread. */
      Int getSoundCount() const {
        return soundCount;
      }

      /** Sounds in slice @p index, or -1 when out of range. Audio thread. */
      Int getSliceLoad(Int index) const {
        if (index < 0 || index >= MAX_SLICES) return -1;
        return slices[(std::size_t)index].count;
      }

      /** Slice @p index's render task, whose cost() is the slice's measured
          (or membership-adjusted) cost. Test hook: a test may setCost() it to
          drive the cost policy. @p index must be in [0, MAX_SLICES). */
      INTERNAL::renderTask& getSliceTask(Int index) {
        return slices[(std::size_t)index];
      }

      /** The measured cost of one of this channel's sounds, in nanoseconds:
          the summed cost of the slices holding sounds over their sound
          count; 0 while none of them has been measured (the count policy
          then applies). Audio thread. */
      float soundCost() const;

      /** Re-shape the voice slices by measured cost against @p target (issue
          #861): merge the last slice into the others when every sound fits in
          one slice fewer at half the target, else split the heaviest slice
          when it costs more than twice the target, else level the heaviest
          and the lightest slice when they differ by more than a quarter of
          the heavy one. At most one step per call. No-op while the channel is unmeasured. Audio
         thread, between blocks — from CHANNEL::managerObject::update(). */
      void rebalanceSlices(float target);

      /** dsp utility function to set all output buffers to zero before filling again
       */
      void clearBuffers();

      /** Creates a ramp to the new volume if needed, to avoid pops. Called by the dsp function.
       */
      void adjustVolume();

      inline std::vector<DSP::buffer>& GetBuffers() {
        return out;
      }

      /**
        The pre-fader insert chain. channel::setDSP() sets it, sync() lets a
        first one start, and the mix task runs it. CHANNEL::Manager prepares it
        for a wider output layout before it publishes that (issue #1632).
      */
      INTERNAL::insertSlot insert;

      /**
        Run the attached insert chain over `out` in place. Called from the mix
        task pre-fader (before reverb); public so the pre-fader insert
        behaviour can be driven directly in tests after populating `out`.
      */
      void processInsertDSP();

      /////////////////////////////////////////////////////
      // Send / return buses (issue #165)
      /////////////////////////////////////////////////////
      /**
        Write a ramped, scaled copy of this channel's `out` into the `tap`
        buffer of every active send slot whose tap point matches
        @p preFaderPhase, and mark the slot tapped. Runs inside this channel's
        mix task (a return's, for return->return sends), on whichever thread
        runs it; it writes only this channel's own slots, so parallel sources
        never share a buffer. The target return sums the taps later
        (gatherSends). The ramp is fused into the multiply exactly like
        adjustVolume(), so live send-level moves are click-free. Public so
        tests can drive it after populating `out`.
      */
      void runSendTaps(bool preFaderPhase);

      /**
        Add every tapped slot of this return's send registry into `out`, in
        registry order, and clear the tapped flags. Runs in the return's mix
        task, which depends on every source (issue #859), so each tap it reads
        is complete. Public so tests can drive it after runSendTaps().
      */
      void gatherSends();

      /**
        A return bus's own DSP: runs its insert chain and optional reverb in
        place over the gathered `out`, then publishes the pre-fader peak.
        Single-writer over this return's own `out`.
      */
      void processReturnInsert();

      /**
        The tail of a return's mix task: pre-fader send taps, the return
        fader, the post-fader peak and post-fader send taps (targets are always
        a strictly higher generation, which depends on this return). The
        master's mix task folds the return in. See design §7.
      */
      void finalizeReturn();

      /**
        Audio-thread teardown of every send this impl participates in, run by
        sync() once the interface is gone, before the impl becomes eligible for
        the slow-pool delete.
        Unlinks this channel's own active slots from their targets' registries,
        and — if this is a return — severs every slot pointing at it and unlinks
        it from the manager's returns list. Guarantees no live send slot
        dereferences a freed return (design §9).
      */
      void detachSends();

      /** @brief True when this channel is a send/return bus (issue #165). */
      bool getIsReturn() const {
        return isReturn;
      }

      /////////////////////////////////////////////////////
      // Output peak metering (control-thread readers)
      /////////////////////////////////////////////////////
      /** @brief Number of output channels currently allocated for this implementation. */
      int getNumOutputs() const;

      /** @brief Latest pre-volume peak for the given output. Returns 0 when idx is out of range. */
      float getPeakLinearPre(int outputIdx) const;

      /** @brief Latest post-volume peak for the given output. Returns 0 when idx is out of range.
       */
      float getPeakLinearPost(int outputIdx) const;

      /** @brief Latest pre-volume peak combined across all outputs (max). */
      float getPeakLinearPreCombined() const;

      /** @brief Latest post-volume peak combined across all outputs (max). */
      float getPeakLinearPostCombined() const;

      /** Zero the published pre- and post-volume peaks (issue #1349), so a
          channel that renders nothing reads 0 instead of the last block it did
          render. Audio thread; atomic stores only, no allocation. */
      void clearMeters();

      /////////////////////////////////////////////////////
      // static functions for remove_if
      /////////////////////////////////////////////////////
      /**
      This function is used by the forward_list remove_if function
      */
      static bool canBeDeleted(const implementationObject& impl) {
        return impl.objectStatus == OBJECT_DELETE;
      }

      /**
      This function is used by the forward_list remove_if function on the
      audio-thread-owned `toLoad` list. OBJECT_SETTING_UP is treated as
      "keep" so an impl currently being prepared by the slow-pool stays in
      `toLoad` until setup completes.
      */
      static bool canBeRemovedFromLoading(const implementationObject* impl) {
        if (impl->objectStatus == OBJECT_READY || impl->objectStatus == OBJECT_RELEASE ||
            impl->objectStatus == OBJECT_DELETE) {
          return true;
        }

        return false;
      }

      /** Atomically claim this impl for setup. Returns true if the caller now
      owns the right to run setup() on it. Used by the slow-pool's setupJob. */
      bool tryClaimForSetup() {
        OBJECT_IMPLEMENTATION_STATE expected = OBJECT_CREATED;
        return objectStatus.compare_exchange_strong(expected, OBJECT_SETTING_UP);
      }

    private:
      // Intrusive forward-list links (issue #194). `_mgrNext` threads this impl
      // through the CHANNEL manager's audio-thread toLoad/inUse lists (mutually
      // exclusive membership). `_childNext` threads it through its parent
      // channel's `children` list. Both are touched only on the audio thread,
      // replacing the std::forward_list<T*> nodes without per-tick heap churn.
      implementationObject* _mgrNext = nullptr;
      implementationObject* _childNext = nullptr;
      // Threads a return bus through the CHANNEL manager's audio-thread `returns`
      // list (issue #165). Only returns use it; a return is in `returns` (render
      // phase) in addition to `inUse` (lifecycle/sync), so it needs a link
      // distinct from `_mgrNext`. nullptr for ordinary channels.
      implementationObject* _returnNext = nullptr;

      std::atomic<channel*> head; // < The interface connected to this object
      std::atomic<OBJECT_IMPLEMENTATION_STATE> objectStatus; // < the status of this object
      lfQueue<messageObject> messages;

      Flt newVolume;
      Flt lastVolume;

      // The channel that create() or the last moveTo() got, which expects this one
      // until goToNextParent() connects it (issue #1657). Null after that, and for
      // the master and a return.
      CHANNEL::implementationObject* nextParent;
      // The channel that this one is connected to. Null before that, and for the
      // master. The main mix for a return, which is not connected to it.
      CHANNEL::implementationObject* parent;
      // True once the audio thread has called parent->connect(this) (i.e.
      // setMaster or a user-created subchannel made it into parent->children).
      // Cleared by the audio thread in CHANNEL::Manager::update before
      // OBJECT_DELETE, so the slow-pool destructor skips parent->children
      // and parent->sounds traversal.
      std::atomic<bool> connectedToParent{false};

      // How many expect() calls still wait for their arrived().
      std::atomic<UInt> expected{0};

      // Intrusive lists keyed on the per-impl link fields — zero heap churn on
      // the audio-thread connect()/disconnect() paths (issue #194).
      IntrusiveForwardList<CHANNEL::implementationObject,
                           &CHANNEL::implementationObject::_childNext>
          children;

      std::vector<output> outConf;
      std::vector<DSP::buffer> out;

      // The layout that this channel renders for.
      const outputLayout* layoutTaken = nullptr;

      // What has a size that follows the layout, for the next one (issue #1634).
      // takeLayout() exchanges it with what is in use, so after that it is what
      // the layout before had, and the audio thread frees nothing either.
      struct layoutBuffers {
        std::vector<output> outConf;
        std::vector<DSP::buffer> out;
        std::array<std::vector<DSP::buffer>, MAX_SLICES> slices; // the first is not used
        std::vector<std::vector<DSP::buffer>> taps; // one set for each send
        meterBlock* meters = nullptr;
      };
      layoutBuffers next;

      // Voice slices (issue #860). The sounds of this channel live in the
      // slices' intrusive lists; `activeSlices` of them are in the render
      // graph. See voiceSlice. Audio-thread-owned, mutated between blocks.
      std::array<voiceSlice, MAX_SLICES> slices;
      Int activeSlices = 1;
      Int soundCount = 0;

      /** The slice a newly connected sound joins (see the policy above),
          opening one when the policy calls for it. @p perSound is
          soundCost(): 0 selects the count policy, with @p capacity sounds in
          a slice before a new one opens. */
      voiceSlice& pickSlice(float perSound, Int capacity);
      /** Move @p s from slice @p from to slice @p to, carrying its share of
          the measured cost. */
      void moveSound(SOUND::implementationObject* s, voiceSlice& from, voiceSlice& to);
      /** Open slices[activeSlices] (empty, no cost) and mark the graph dirty. */
      voiceSlice& openSlice();
      /** Drop trailing empty slices once the sounds fit comfortably in fewer
          (hysteresis: half a slice of slack, so a count hovering at a
          boundary does not open and close a slice every block). */
      void shrinkSlices();
      /** Add slices 1..n into `out`, in slice order. Mix task. */
      void sumSlices();

      // Per-output peak (absolute sample value), refreshed once per DSP block.
      // Held in an immutable meterBlock published through `meters` (issue
      // #839): takeLayout() publishes the one that prepareLayout() found or made,
      // instead of resizing in place. Render phases load `meters` (acquire) once
      // per publish site and store cells with release; control-thread readers
      // load `meters` (acquire) and cells (acquire). Every block stays alive in
      // `meterBlockOwner` until the impl is destroyed, so a reader holding an
      // older block never touches freed memory; there is one for each number of
      // outputs the channel has had.
      std::atomic<meterBlock*> meters{nullptr};
      std::vector<std::unique_ptr<meterBlock>> meterBlockOwner;

      /** The meterBlock for this number of outputs, made if there is none. For
          prepareLayout(). */
      meterBlock* meterBlockFor(UInt numOutputs);

      Bool userChannel = true; // channel is created by user and not crucial for the system
      Bool allowVirtual;

      // ─── Send / return bus state (issue #165) ───
      // `isReturn`, `sendSlotCount` are control-thread writes applied before the
      // impl is handed to the slow/audio threads (mirrors `parent`), then treated
      // as immutable — published once via the setup/ready handshake, read after.
      // `generation` and `sends` are mutated only on the audio thread.
      Bool isReturn = false; // this channel is a return bus (excluded from the dsp tree)
      Int generation = 0; // return processing-order layer (SET_GENERATION); audio thread only
      Int sendSlotCount = 4; // number of send slots; sized once in setup()
      Bool sendsSized = false; // guards the one-time setup() sizing of `sends`

      // Fixed vector of send slots, sized once at setup() and never resized on
      // the render path (so slot addresses stay stable as registry nodes).
      std::vector<sendSlot> sends;

      // Back-reference registry: the send slots currently targeting THIS return.
      // Mutated only on the audio thread (ADD_SEND / REMOVE_SEND / detachSends).
      // Empty for non-return channels.
      IntrusiveForwardList<sendSlot, &sendSlot::regNext> sendRegistry;

      /** Write one active slot's ramped, scaled `out` into the slot's `tap`.
          Render path; no allocation or locking. */
      void accumulateSend(sendSlot& slot);

      /** Mix-task helpers (issue #859). */
      void sumChildren(); // add every working child's `out`, in list order
      void postMixProcess(); // insert chain, reverb, pre-fader peak
      void publishPostPeak(); // post-fader peak

      // Render-graph task (issue #859). Declared after every member its body
      // touches; its address is stable for the impl's lifetime. The leaves are
      // the voice slices above.
      mixTask mix{this};

      friend class voiceSlice;
      friend class mixTask;
      friend class SOUND::implementationObject;
      friend class YSE::channel;
      friend class YSE::REVERB::managerObject;
      friend class DEVICE::managerObject;
      friend class DEVICE::deviceManager;
      friend class CHANNEL::managerObject;
    };

    /**
    This is a helper class for calculating the channel and sound volume. Don't use it
    anywhere else.
    */
    class output {
    public:
      Flt angle;
      // Speaker-density normalisation term, precomputed on layout change in
      // computeEffectiveSpeakerWeights() (issue #211). Read by the sound
      // panner's computeFinalGains().
      Flt effective;
      // True for the low-frequency-effects (.1) output. Such an output is kept
      // out of azimuth panning: positional sounds are never panned into it
      // (issue #203).
      Bool isLFE;

      // NB: the per-source pan scratch (initPan/initGain/ratio/finalGain) that
      // used to live here was removed in issue #212. It was shared per-channel
      // state written as per-sound scratch, which is exactly what forbade
      // caching a sound's gain vector; each sound now owns its own scratch and
      // cache (SOUND::implementationObject::finalGainCache / initGainScratch).
      output() : angle(0.f), effective(1.f), isLFE(false) {}
    };

    // The outputs of one speaker layout. Never changes once CHANNEL::Manager() has
    // published it.
    struct outputLayout {
      outputLayout(CHANNEL_TYPE type, UInt count) : type(type), outputs(count) {}
      const CHANNEL_TYPE type;
      std::vector<output> outputs;
    };

  } // namespace CHANNEL
} // namespace YSE

#endif // CHANNELIMPLEMENTATION_H_INCLUDED
