#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <type_traits>
#include <vector>
#include <string>
#include <map>
#include "inlet.h"
#include "messageCause.h"
#include "outlet.h"
#include "pEnums.h"
#include "../headers/enums.hpp"
#include "../headers/defines.hpp"
#include "../dsp/buffer.hpp"
#include "pObjectList.hpp"
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-literal-operator"
#pragma clang diagnostic ignored "-Wtautological-overlap-compare"
#endif
#include "../utils/json.hpp"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#include "../utils/vector.hpp"
#include "parameters.h"
#include "patcher.hpp"
#include "startWrites.h"

namespace YSE {
  namespace DSP {
    class nameHolder;
  }

  namespace PATCHER {

    struct GraphState;
    class patcherImplementation;
    class messageScheduler;
    struct deferredMessage;
    class fileScheduler;
    struct fileResult;
    class clockBridge;
    class objectTurns;
    class polyVoice;
    struct voiceEvent;

    typedef std::function<void(int, int)> intCallbackFunc;
    typedef std::function<void(int, float)> floatCallbackFunc;

    /**
     *  @brief The store guard a DumpState takes: the objects' try-lock, but
     *  retried for a bounded time instead of given up on at the first miss.
     *
     *  Every stateful object guards its store with an ``exchange(true)`` flag
     *  that a message on the audio thread, a timer thread or the control
     *  thread takes without waiting and drops its work when it loses. A save
     *  cannot drop its work — that is a file with the object's contents
     *  missing (issue #940) — so this side yields and retries while the
     *  holder, a short message handler, finishes. Only the saver waits: the
     *  holders' guards are untouched, so the audio thread still never waits on
     *  anything here.
     *
     *  Bounded, because DumpJSON calls this under the patcher's mtx and a
     *  holder may be on the far side of that lock (a `.preset` recall looking
     *  an object up). ``Held()`` false after the budget is not "empty": the
     *  caller reports it, and DumpJSON releases mtx and retries the dump.
     *  Control thread only. An object with an ``askGuard`` takes that one's
     *  ``hold`` with ``forSave`` instead, which waits in the same way.
     */
    class saveGuard {
    public:
      explicit saveGuard(std::atomic<bool>& flag) : flag_(flag), held_(Acquire(flag)) {}
      ~saveGuard() {
        if (held_) flag_.store(false, std::memory_order_release);
      }
      saveGuard(const saveGuard&) = delete;
      saveGuard& operator=(const saveGuard&) = delete;
      saveGuard(saveGuard&&) = delete;
      saveGuard& operator=(saveGuard&&) = delete;

      bool Held() const {
        return held_;
      }

      static bool Acquire(std::atomic<bool>& flag) {
        if (!flag.exchange(true, std::memory_order_acquire)) return true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
        do {
          std::this_thread::yield();
          if (!flag.exchange(true, std::memory_order_acquire)) return true;
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
      }

    private:
      std::atomic<bool>& flag_;
      bool held_;
    };

    class API pObject {
    public:
      pObject(bool isDSPObject, pObject* parent = nullptr);
      virtual ~pObject() {}

      // Outlets and inlets resolve topology through a graphReadScope
      // (graphState.h, issues #226, #963), which hops to the owning patcher
      // through Parent().

      // The owning patcher's deferred-message scheduler (issue #628), or null
      // for a standalone object / the patcher itself. RT-safe on any thread —
      // one pointer hop to the owning patcher — so a message handler may call
      // it mid-dispatch to arm a deferral.
      messageScheduler* Scheduler() const;

      // The owning patcher's domain-clock bridge (issue #688), or null for a
      // standalone object / the patcher itself. RT-safe on any thread — one
      // pointer hop, like Scheduler() — so a message handler may bind a clock
      // by name mid-dispatch. Binding is wait-free; the name is resolved
      // against CLOCK::Manager() on the background pool, because that lookup
      // takes the manager's mutex.
      clockBridge* Clocks() const;

      // Deferred-message delivery (issue #628). Called by the scheduler on the
      // patcher's dispatch thread, inside a fresh messageEventScope, when a
      // message this object armed comes due. Default: ignore — only objects
      // that schedule ever receive one. Everything RT-applicable applies: no
      // allocation, no locks, no I/O.
      virtual void DeliverDeferred(const deferredMessage& msg, THREAD thread);

      // The owning patcher's file-I/O scheduler (issue #683), or null for a
      // standalone object, for the patcher itself, or for a patcher no
      // file-capable object has joined. RT-safe on any thread — one pointer hop
      // and one acquire load, like Scheduler() — so a message handler may call
      // it mid-dispatch to ask for a file.
      fileScheduler* FileIO() const;

      // Ask the owning patcher to build its file scheduler. Control thread
      // only: an object that has tasks run on the background pool calls this
      // once, from its SetParent override, which is where the patcher becomes
      // known and where allocating is affordable. No-op for a standalone object.
      // See fileScheduler's header for the full recipe.
      void EnableFileIO();
      // The same, for an object that reads or writes a whole file through it
      // (RequestRead, RequestWrite), or has tasks over fileScheduler::SMALL_CAPACITY:
      // that takes half a megabyte more (issue #1482).
      void EnableLargeFileIO();

      // Who holds the process-wide names this object uses: sample buffers,
      // buffer sets and cue lists (issue #1459). Its patcher's holder, or the
      // host's for an object made outside one. An object looks every such name
      // up here and never in the public registry, so the patcher can let go of
      // all of them at once; a background task carries the pointer, which the
      // patcher outlives (it joins its tasks as it goes). RT-safe on any
      // thread: the pointer alone. Everything the holder does locks.
      DSP::nameHolder& SharedNames() const;

      // Control thread, before SetParams: a name argument is looked up there.
      void SetSharedNames(DSP::nameHolder& names) {
        sharedNames = &names;
      }

      // This object is part of the copy of a patch that a synth voice plays
      // (issue #1479, docs/design/patcher_voice.md). Control thread, before
      // SetParams and SetParent. An object that takes hold of something outside
      // the patch in its constructor, such as a timer, gives it back here; the
      // others ask InVoiceCopy where they would reach out.
      virtual void EnterVoiceCopy() {
        voiceCopy = true;
      }
      bool InVoiceCopy() const {
        return voiceCopy;
      }

      // Whether a change to the contents of @p store is not for this object to
      // make (issue #1574): the store has a name, so the patch itself has it too,
      // and what is being handled is a message that the patch has handled already
      // and passed on to its copies, or what a `.loadbang` or `.param` sends and
      // the patch or another copy has sent before (issue #1577). A note in a
      // voice does change the store. Every object that writes into a
      // `storeBinding` from a message asks this first, also for a change that can
      // be made twice, because later ones may have been made in between. Any
      // thread. The answer can depend on what another sound did in this block, so in
      // an offline render it waits for its turn, as the change itself does.
      template <class Binding> bool LeavesToSource(const Binding& store) const {
        if (!store.Shared()) return false;
        store.AwaitTurn();
        return LeavesToSource(store->starts);
      }

      // Which object this is for a `startWrites` (issue #1577): itself, or the one
      // it is a copy of or took over from. Set before it sends anything.
      std::uint64_t StartsAs() const {
        return startsAs_ != 0 ? startsAs_ : instanceTag_;
      }
      void StartAs(std::uint64_t original) {
        startsAs_ = original;
      }
      // What this object sends to start the patch comes from @p cause and from
      // this object. In a copy only while the copy is loaded, because it may send
      // again for a note.
      messageCause Starting(messageCause cause) const;
      // For an object that sends on the bus, such as a `.s`: who did that for a load
      // (issues #1581, #1584). The patch and its copies have one
      // between them, which a copy gets from the original with StartAs().
      // Default: none.
      virtual std::shared_ptr<startWrites> LoadSends() const {
        return nullptr;
      }
      virtual void ShareLoadSends(const std::shared_ptr<startWrites>& sends) {
        (void)sends;
      }

      // Whether the object does nothing at all in such a copy, for the log line
      // that names them.
      virtual bool IdleInVoiceCopy() const {
        return false;
      }

      // A message to write a file was dropped, because this is a copy. One line
      // in the log for the whole patch and all its voices. Any thread.
      void ReportRefusedWrite() const;

      // What this object shares by name with the copies (issue #1479): a sample
      // buffer, a buffer set, a cue list or a store (issue #1577). A copy made
      // after the patch itself has gone still finds it, because somebody holds
      // this. Default: nothing.
      virtual std::shared_ptr<const void> SharedContent() const {
        return nullptr;
      }

      // File-request completion (issue #683). Called by the file scheduler on
      // the patcher's dispatch thread, inside a fresh messageEventScope, when a
      // read or write this object asked for has finished. Default: ignore —
      // only objects that request files ever receive one. Everything
      // RT-applicable applies: no allocation, no locks, no I/O, and
      // `result.bytes` is only valid for the duration of the call.
      virtual void DeliverFileResult(const fileResult& result, THREAD thread);

      // "The patch you are in has finished loading" (issue #547). Called by the
      // owning patcher on every object a `ParseJSON` created, once, after the
      // whole parsed graph has been compiled and published — never during the
      // build. `.loadbang` sends its bang here and `.loadmess` its stored
      // message; default: nothing, so only the objects that need it pay for it.
      //
      // This is `Teardown`'s mirror image and is deliberately shaped like it:
      // control thread, dispatched with T_GUI, outside the patcher's mutex, and
      // as one pass over a snapshot of the objects rather than a call woven into
      // the build loop. See patcherImplementation::LoadbangObjects for why each
      // of those is load-bearing.
      //
      // **Only a load fires it.** An object created live through
      // `CreateObject` never receives this — see the same place for the
      // reasoning, and gLoadbang.h for what it means to a patch.
      virtual void Loadbang(THREAD thread);

      // "You are about to go away" (issue #758). Called by the owning patcher
      // on every object it is about to unwire — from Clear(), and on the one
      // object DeleteObject() removes — while every cord in the patch is still
      // connected, so an object that has left something sounding *outside* the
      // patch can release it through its own outlets while there is still an
      // outlet to release it through. `.midiflush` sends its note-offs here,
      // `.makenote` its pending releases, `.metro` stops its timer. Default:
      // nothing, so only the objects that need it pay for it.
      //
      // Control thread, dispatched with T_GUI and deliberately *not* under the
      // patcher's mutex — see patcherImplementation::TeardownObjects for both,
      // and for why the whole pass has to finish before anything is unwired.
      //
      // Called at most once per object and never again afterwards: whatever
      // this sends is the last thing the object ever sends.
      virtual void Teardown(THREAD thread);

      // Stop this object's millisecond timer for good, if it has one, without
      // waiting for a tick that is running (issue #1525): the tick holds a pin on
      // the patcher (timerBridge::Close). Called on an object that has left the
      // patch, before the patcher frees anything the timer could still reach. A
      // send that is still running through an old snapshot can't start the timer
      // again (issue #1526). Any thread but the audio callback.
      virtual void StopTimer();

      // Detach this object from every peer it is wired to, without freeing it,
      // so the next GraphState holds no reference to it (issue #226).
      void UnwireFromPeers();

      virtual const char* Type() const = 0;
      virtual void Calculate(THREAD thread) = 0;

      // Whether this object must be visited once per audio block even though
      // nothing in the patch drives it (issue #529).
      //
      // The render traversal is a *push* from the DSP start points, and a
      // control object is only ever reached because a message arrived at one of
      // its inlets. That leaves no home at all for an object whose input comes
      // from outside the patch — the MIDI-input family, whose events arrive on
      // RtMidi's own thread and wait in a lock-free queue until someone drains
      // them. Such an object has no inlets to be pushed through and is not a
      // DSP object, so without this it would simply never run.
      //
      // An object that answers true is listed in the GraphState's `pollers` and
      // has `Calculate()` called at the top of the block, alongside the value,
      // deferred-message and file-completion drains and before the DSP
      // traversal — so an event that arrives between two blocks reaches the
      // patch in the block that follows it, and anything it triggers is
      // rendered by that same block. Everything RT-applicable applies to that
      // Calculate: no allocation, no locks, no I/O.
      //
      // Deliberately *not* the same question as IsDSPObject(): a poller is
      // control-rate and must stay so, or it would report itself as an
      // audio-rate object to every palette and binding that reads the metadata,
      // and its inlets would start refusing GUI-dispatched values.
      virtual bool WantsBlockPoll() const {
        return false;
      }

      // Whether, of such an object, the result has to arrive while nothing renders
      // the patch too (issue #1576), as a message of the host does. The patcher
      // then calls Calculate() for it on the next System::update(), or before the
      // next message, on a control thread that has the patch to itself. A property
      // of the type: constant.
      virtual bool WantsIdlePoll() const {
        return false;
      }
      // For such an object: there is something for Calculate() to take. Any
      // thread; no lock.
      virtual bool HasResult() {
        return false;
      }
      // For such an object: do what the background pool has not done yet, and wait
      // for what it is doing. The patch goes, and its synth voices need the result.
      // Control thread, or the pool's own.
      virtual void FinishResult() {}

      // Whether, inside a ~pfft, this object needs every bin of a spectral
      // frame before it can put out any (issue #1280): a centred smoothing
      // along the frame, a bin or pitch shift down. The ~pfft then renders
      // what follows it in a later stage (GraphState::spectralDomain) and
      // runs the object twice per pass: once to consume the pass's input
      // (CurrentSpectralPass()->emitting false; it stores the bins and sends
      // nothing), once in the next stage to emit (emitting true; at the first
      // emit of a frame it computes the frame, then it sends the pass's
      // bins). spectralFrameStore (patcher/spectral) does the storing.
      // Outside a ~pfft it means nothing. A property of the type: constant.
      virtual bool SpectralFrameWide() const {
        return false;
      }

      // ─── Voices of a ~poly (issue #1040) ────────────────────────────────
      //
      // A ~poly's voices are copies of the objects inside it, made by the
      // patcher. JoinVoice tells a copy which voice it belongs to: called on
      // the control thread, under the patcher's mtx, once, before the copy is
      // published; never for the objects inside the ~poly themselves (the
      // template, which does not run). Default: nothing. The boundary objects
      // (.in, .out, ~in, ~out) and ~thispoly keep the voice to reach their
      // ~poly through it.
      virtual void JoinVoice(polyVoice* voice) {
        (void)voice;
      }
      // Whether this object takes events its ~poly sends a voice out of band,
      // without a cord (DeliverVoiceEvent). The patcher lists such objects
      // per voice in GraphState::polyDomain. ~thispoly is one (it reports a
      // voice's mute); `.polymidiin` (#756) is another (the voice's MIDI). A
      // property of the type: constant.
      virtual bool VoiceEventSink() const {
        return false;
      }
      // An event for the voice this object is in, delivered on whichever
      // thread runs the ~poly's message handler (the audio thread included):
      // everything RT-applicable applies. Default: ignore.
      virtual void DeliverVoiceEvent(const voiceEvent& event, YSE::THREAD thread) {
        (void)event;
        (void)thread;
      }

      virtual void SetMessage(const std::string& message, float value) = 0;

      // Whether SetMessage above does anything (issue #933). A message box's
      // text reaches an inlet through inlet::SetMessage, which delivers it as
      // the typed message it spells — bang, int, float or list — and keeps the
      // word-command channel for the objects that implement one: text that
      // starts with a word goes to SetMessage when this answers true, and so
      // does a typed message the inlet has no handler for. Every other object
      // gets the typed message or nothing, never a calculate on a message it
      // ignored. True exactly for the objects declared with _DO_MESSAGES.
      virtual bool HandlesMessages() const {
        return false;
      }

      // Not null for an object that takes one message at a time: its inlets then
      // hand every message to this, and none is lost when two threads meet in the
      // object (objectTurns.h, issue #1714). Any thread.
      virtual objectTurns* Turns() {
        return nullptr;
      }

      // For an object with a store that has a name (storeBinding), declared with
      // _USES_STORE: a message that found the store busy can wait in the object until the
      // next block (textTurns::Again, issue #1717).
      virtual bool UsesStore() const {
        return false;
      }
      // Carry out what waits so. Whoever has the patcher's render claim; no allocation, no
      // locks, no I/O.
      virtual void ResumeMessages(YSE::THREAD thread) {
        (void)thread;
      }

      void SetParams(const std::string& args);
      const std::string& GetParams();

      // Live-SetParams support (issue #234). A re-parse on a published object
      // must not mutate it in place; the owning patcher asks these to decide
      // and stage the RT-safe route instead.
      bool ParamsNeedRebuild() const {
        return parms.NeedsRebuild();
      }
      // `staged` is a fresh object of the same type that has already run
      // SetParams(args); see Parameters::BuildPlanFrom (issue #935).
      int BuildParamPlan(const pObject& staged, ParamOp* ops, int cap) {
        return parms.BuildPlanFrom(staged.parms, ops, cap);
      }
      // True when no reader of this object's parameters needs the block
      // boundary, so a live scalar re-parse is applied at once on the control
      // thread instead of being queued for the next rendered block (issue
      // #941). The subpatcher boundary objects answer true: their index is
      // read only by the control thread's boundary resolution, under the
      // patcher's mtx, and deferring it left Connect and SubpatcherInlets on
      // the old number until a block ran — or forever, on a patcher that is
      // not rendering. The timer-driven `.metro` and `.clocker` answer true as
      // well (issue #1218): every reader of their intervals loads the atomic per
      // use on whichever thread it runs, so a store landing mid-block is as good
      // as one at the block boundary, and the edit need not wait for one.
      // (A patcher with no renderer, or whose renderer is not in a render
      // run, applies every object's plan at once, control-side or not: issues
      // #1409, #1414.) An object that
      // answers true must register only atomic scalars, because the write
      // happens while the object is published, and must not need a plan's
      // stores to land together at a block boundary.
      virtual bool ParamsAreControlSide() const {
        return false;
      }
      // Take over the persistent identity of the object this one replaces:
      // the storage ID (DumpJSON references) and the GUI properties. Pin
      // layout, params, and DSP state are deliberately not copied — the
      // replacement was just built from the new param string.
      //
      // The instance tag is deliberately not copied either, and cannot be: a
      // #234 replacement is a *new instance* that inherits a storage slot, not
      // a continuation of the old object, and a message armed on the old one
      // must not be delivered to it (issue #733). `instanceTag_` being const is
      // what makes that unbreakable rather than merely intended.
      void CopyStorageIdentity(const pObject& from) {
        ID = from.ID;
        guiProperties = from.guiProperties;
        // Which subpatcher the object sits in is persistent identity too — it
        // is serialised, and a replacement that lost it would silently move the
        // object to the top level of the patch (issue #545).
        container = from.container;
      }

      // The `patcher` (subpatcher) object this one lives inside, or null when
      // it sits at the top level of its patcher (issue #545).
      //
      // Nesting is *only* this pointer. A subpatcher's contents are not a
      // second graph: every object in a patch lives in the one
      // `patcherImplementation::objects` map, takes a graph id from the one id
      // space and is compiled into the one GraphState, however deeply it is
      // nested. So this is a control-thread annotation and nothing more — it is
      // read by `Connect`/`Disconnect` (to resolve a subpatcher façade to the
      // `.inlet` / `.outlet` object that carries the pin), by `DeleteObject`
      // (to collect the containment subtree), by `DumpJson` / `ParseJSON`, and
      // by `BuildGraph`, which copies the enclosing subpatchers' mute words
      // into the snapshot (issue #1137). The audio thread never reads it,
      // which is why it needs no
      // synchronisation of its own beyond the patcher's mutex.
      //
      // Written only by `patcherImplementation::SetObjectContainer`, which
      // rejects a cycle, and by `ParseJSON` restoring one. See gSubpatcher.h.
      inline pObject* Container() const {
        return container;
      }
      inline void SetContainer(pObject* c) {
        container = c;
      }
      inline pObject* Parent() const {
        return parent;
      }

      // Returns false when the inlet refuses the connection (it already has a
      // buffer source, or the edge is a duplicate). The caller must not record
      // the edge on the outlet side in that case: a one-sided outlet->inlet
      // edge is invisible to Disconnect/UnwireFromPeers and ends up as a
      // dangling inlet* in every GraphState built after the target object is
      // deleted (issue #237).
      bool ConnectInlet(outlet* from, int toPin);
      void DisconnectInlet(outlet* from, int toPin);

      virtual void ConnectOutlet(inlet* dest, int toPin);
      // outputs will be disconnected from the other side

      inline int NumInputs() const {
        return (int)inputs.size();
      }
      inline int NumOutputs() const {
        return (int)outputs.size();
      }

      OUT_TYPE GetOutputType(unsigned int output) const;
      inlet* GetInlet(int number);
      outlet* GetOutlet(int number);

      // Edge introspection. Control thread only — never called from the audio
      // callback, which walks the pinned GraphState instead.
      //
      // All three take an outlet number from outside and range-check it, the
      // way GetOutputType does: an object's outlet count changes under a
      // SetParams that re-parses its arguments, so a caller holding an outlet
      // number from before the re-parse can hand back one that no longer
      // exists, and outputs[] is a vector (issue #737).
      //
      // A query that cannot be answered — outlet past the object's outlet
      // count, or connection past that outlet's edge count — reports:
      //   GetConnections           0, the number of edges a nonexistent
      //                            outlet has.
      //   GetConnectionTarget      kNoObjectID. Not 0: object IDs start at 0
      //                            (issue #730) so 0 is a real target.
      //   GetConnectionTargetInlet kNoInletIndex. Not 0 either: 0 is the
      //                            leftmost inlet and the one most edges
      //                            arrive at (issue #736).
      unsigned int GetConnections(unsigned int outlet);
      unsigned int GetConnectionTarget(unsigned int outlet, unsigned int connection);
      unsigned int GetConnectionTargetInlet(unsigned int outlet, unsigned int connection);

      virtual void ResetDSP();
      void CalculateIfReady(THREAD thread);
      // What the render does instead of computing an object in a muted
      // subpatcher (issue #1137): silence on every signal outlet, so what it
      // feeds still runs and hears zeros. Audio thread; allocation-free.
      void SendSilence(THREAD thread);

      // ─── Signal-to-control output (issue #1037) ─────────────────────────
      //
      // A signal object sends control messages by arming its outlets in
      // CALC() (outlet::ArmFloat / ArmInt / ArmBang, see outlet.h), never by
      // calling Send* there. Sending runs the downstream handlers right away,
      // in the middle of the DSP traversal, and with T_DSP it makes a signal
      // object downstream compute again.
      //
      // The patcher calls FlushArmedOutlets on its *emitters* (the signal
      // objects with at least one control outlet, collected in
      // GraphState::emitters) once per block, after the DSP traversal and
      // before the block's output is summed:
      //
      //  - On the audio thread, with T_GUI, the same dispatch as the value
      //    and deferred-message drains at the top of the block. A control
      //    object downstream runs as it would for any message; a signal
      //    object downstream only stores the value and uses it next block.
      //  - In storage-ID order, which is fixed for a given patch.
      //    Within one object, outlets go right to left, as every
      //    multi-outlet object sends. One object's flush is one logical
      //    message event.
      //  - An object that armed nothing costs one flag test.
      //
      // Nothing on the path allocates, locks or does I/O beyond what the
      // downstream handlers do, and they already run on the audio thread
      // from the drains. The flag and slots are plain fields: CALC() and the
      // flush both run on the thread rendering the patcher.
      //
      // A standalone object outside a patcher is never flushed. A test rig
      // calls FlushArmedOutlets itself after Calculate.
      //
      // State that only a host draws (a meter level, a scope trace) is not a
      // message: keep it in atomics and report it through GetGuiValue(), per
      // the GUI value protocol below. Arm an outlet only for what the patch
      // itself receives.
      //
      // An object with more to send than one message per outlet per block
      // (``~seq``'s events, issue #1069) overrides FlushArmedMessages and
      // calls MarkOutletArmed() from CALC() itself. The hook runs after the
      // armed outlets, inside the same message event, under the same rules:
      // audio thread, no allocation, sends right to left.
      void FlushArmedOutlets(THREAD thread);
      virtual void FlushArmedMessages(THREAD thread) {
        (void)thread;
      }
      inline void MarkOutletArmed() {
        outletArmed = true;
      }
      bool IsDSPStartPoint();
      inline bool IsDSPObject() {
        return DSP;
      }

      // Editor decoration — geometry, colour, anything the host wants
      // persisted alongside the patch. Opaque to the engine, serialised under
      // the "gui" key by DumpJson, control thread only. Deliberately *not*
      // where live control state lives: see the GUI value protocol below.
      std::string GetGuiProperty(const std::string& key);
      void SetGuiProperty(const std::string& key, const std::string& value);

      // ─── GUI value protocol (issue #551) ────────────────────────────────
      //
      // What a host polls to draw an object, and what `.preset` reads and
      // pushes back. Stated here, once, because every GUI object implements
      // it and because the structured controls (`.rslider`, `.multislider`,
      // `.matrixctrl`, `.function`) cannot be built until it is settled.
      //
      // SHAPE — GUI state is a list of string cells.
      //
      //   GetGuiValue()        The whole state as one string. For a scalar
      //                        control that is the value; for a structured
      //                        one it is every cell, space separated, in
      //                        index order. One call, one allocation — this
      //                        is the bulk read a host uses to refresh a
      //                        whole widget, and the form `.preset` stores.
      //   GetGuiValueCount()   How many cells the object has. 1 unless
      //                        overridden.
      //   GetGuiValueAt(i)     Cell i, and "" past the end. The default *is*
      //                        GetGuiValue() at index 0, so every object that
      //                        predates this protocol answers exactly what it
      //                        always answered — by construction, not by
      //                        copied code. This is the targeted read, so a
      //                        host repainting one cell of a 16x16 matrix
      //                        does not re-parse the whole state.
      //   GuiValueIsSettable() Whether the write half below holds.
      //
      // ONE READ-ONLY EXCEPTION to "GetGuiValue() is every cell": `.preset`
      // (issue #1229). Its bulk read was the active slot alone before it grew
      // cells, and hosts parse it as one number, so it stays that — cell 0 —
      // while cells 1..N carry slot occupancy for a host to read by index. It
      // is not settable, so no `.preset` snapshot or round trip ever reads its
      // bulk form; a host wanting the occupancy uses the per-cell reads.
      //
      // Cells are strings rather than a typed payload because the controls
      // that need this share no element type — `.rslider` a float pair,
      // `.multislider` floats, `.matrixctrl` cell states, `.function`
      // breakpoint pairs — and because it keeps the C ABI at one string-copy
      // call per read instead of a family of typed array accessors, each
      // with array-ownership rules of its own.
      //
      // Deliberately *not* guiProperties. That map is editor decoration
      // written by the host and serialised with the patch; it is a plain
      // std::map with no synchronisation of its own, so live control state —
      // which the audio thread writes — cannot live in it.
      //
      // WRITE — there is no GUI-value setter, and there will not be one.
      //
      // State goes *into* an object the way every other value does: as a
      // message through an inlet, on the control thread, via
      // pHandle::SetListData / SetFloatData / SetIntData / SetBang, or from
      // inside the patch down a cord. `.preset` restores a patch by sending
      // each object its stored string and never by reaching into another
      // object's fields — which would race the audio thread and skip every
      // clamp, side effect and outlet send the object's own inlet handler
      // performs.
      //
      // An object that answers true to GuiValueIsSettable() promises the
      // round trip that makes that usable:
      //
      //   * inlet 0 accepts, as a list, the exact string GetGuiValue()
      //     produced, and restores the state it described;
      //   * inlet 0 also accepts "set <index> <value>" to write one cell.
      //
      // The "set" keyword is what disambiguates the two, and it is why the
      // cell form is not the bare "<index> <value>" it would like to be: a
      // two-cell control such as `.rslider` cannot otherwise tell the whole
      // state "0 1" from "cell 0 := 1". A leading token no numeric cell can
      // ever hold settles it for every arity at once.
      //
      // ONE EXCEPTION, and it is the one the argument above names its own
      // premise for: **a one-cell control whose cell is free text** does not
      // offer the "set" form. "A leading token no numeric cell can ever hold"
      // is exactly what a *text* cell can hold, so honouring it would mean
      // `.textedit` (issue #560) could not contain the text "set 0 hello" —
      // a text field that silently swallows what was typed into it. Nothing is
      // given up in exchange: with one cell the whole-state write *is* the cell
      // write, with the same string, so the round trip below — which is the
      // half `.preset` needs — holds in full and GuiValueIsSettable() stays an
      // honest true. The carve-out is deliberately that narrow. A structured
      // control still needs "set" to address a cell, whatever its cells hold,
      // and a numeric scalar has no reason to want it.
      //
      // What the object does *besides* storing the value is its own
      // business — whether a restore also emits on its outlet is a
      // per-object decision, not part of this protocol.
      //
      // False by default, and false for most objects that predate this
      // protocol: their inlet 0 takes an int or a float rather than the
      // display string GetGuiValue() hands back, so claiming the round trip
      // would be a lie. Opting one in is a per-object migration and belongs
      // with the object that needs it — `.preset` was that object, and #846
      // migrated the scalar controls `.slider`, `.i`, `.f`, `.dial`,
      // `.incdec` and `.t`, each of which now takes its own display string
      // back as a list on inlet 0 (`.t` accepts the "on"/"off" it reports).
      // `.b` stays out on purpose: its GUI value reports and clears a pending
      // press — an event, not a state — so there is nothing a restore could
      // meaningfully write back, and writing "on" would replay the press.
      //
      // THREADS — the contract every implementation is bound by.
      //
      // All four are polled from the *host* thread while Calculate() runs on
      // the audio thread. Therefore:
      //
      //  - Every field they touch is written concurrently and must be atomic
      //    (or otherwise wait-free). None of them takes a lock: the host
      //    polls every frame and the audio thread must never wait on a
      //    repaint.
      //  - A read-modify-write is one step. gButton's poll clears the press
      //    it reports; written as a load and then a store it dropped a press
      //    that landed in between (issue #197) — hence exchange().
      //  - A poll may therefore be destructive, and reads are not
      //    idempotent. Poll a given object through one of the two forms per
      //    frame — the bulk read *or* the per-cell reads — never both, or a
      //    consume-on-read object reports its event to one and not the other.
      //  - A multi-cell read is not atomic across cells. The count and the
      //    cells are sampled one call at a time, so a host can see cell 3
      //    from before an edit and cell 4 from after it, and can see a count
      //    a live SetParams has already changed. A torn *frame* is fine for a
      //    repaint; a torn *access* is not, so an override of GetGuiValueAt
      //    range-checks against the count it reads now and answers "" rather
      //    than indexing. A host that needs a coherent snapshot uses the bulk
      //    read, which is one call.
      //
      // Tests/patcher/test_patcher_object_races.cpp exercises the thread
      // contract; Tests/patcher/test_patcher_gui_protocol.cpp pins the shape.
      virtual std::string GetGuiValue() {
        return "";
      }
      virtual unsigned int GetGuiValueCount() const {
        return 1;
      }
      virtual std::string GetGuiValueAt(unsigned int index) {
        return index == 0 ? GetGuiValue() : std::string();
      }
      virtual bool GuiValueIsSettable() const {
        return false;
      }

      // Storage ID — the number this object is written as by DumpJson, and the
      // number every outlet pointing *at* it writes as its connection target.
      //
      // Handed out by the owning patcher (issue #730). It used to come from a
      // process-wide counter, which made a saved patch's IDs a record of how
      // many patcher objects the process had already built rather than a
      // property of the patch. Per-patcher, the same patch built the same way
      // always serialises to the same bytes.
      //
      // Unique among the patcher's *live* objects, and no more than that: the
      // patcher hands out the smallest ID no live object holds
      // (patcherImplementation::ClaimStorageID), so a deleted object's number
      // goes to the next object created and the numbering stays as small as the
      // patch is (issue #733). It carried a second job until #733 — the
      // impersonation guard the message and file schedulers use to tell a live
      // target from a recycled allocation at the same address — and could not
      // be reused while it did. That job now belongs to the instance tag below,
      // which is why this one is free to shrink.
      //
      // The flip side of reuse: an ID names an object only for as long as that
      // object lives. Code holding an ID across a delete (GetHandleFromID, the
      // C ABI's yse_patcher_get_handle_from_id) can be handed the object that
      // inherited the number rather than nothing at all.
      //
      // kNoStorageID is what an object outside a patcher carries — a standalone
      // object in a unit-test rig, or the patcher itself. Such an object is
      // never serialised and never reachable from a GraphState, so the sentinel
      // is only ever observed through GetID() by code that built the object
      // itself. GetID() returns it as UINT_MAX, which matches no real ID.
      static constexpr int kNoStorageID = -1;

      // kNoStorageID as GetID() hands it back: the ID that belongs to no
      // object. Also what GetConnectionTarget answers when it cannot name a
      // target, and the value the C ABI publishes as YSE_PATCHER_ID_NONE
      // (issue #732) — yse_patcher.cpp static_asserts the two are the same
      // number so they cannot drift apart.
      //
      // That static_assert pins the *value*; what keeps the value meaning "no
      // object" is that no real ID ever reaches it. Storage IDs are allocated
      // as the smallest number no live object holds, so the largest one a
      // patcher can issue is its live object count — bounded by how many
      // objects fit in memory, which is nowhere near 2^32 (issue #733). Under
      // the pre-#733 monotonic counter the same guarantee rested on the counter
      // never being advanced 2^32 times; reuse makes it structural instead.
      static constexpr unsigned int kNoObjectID = static_cast<unsigned int>(kNoStorageID);

      // The inlet index that names no inlet: what GetConnectionTargetInlet
      // answers when it cannot name one. Not 0 — inlet 0 is the leftmost inlet
      // and the one most edges in a patch arrive at, so 0 as a failure marker
      // is indistinguishable from the commonest real answer (issue #736).
      //
      // Deliberately a separate name from kNoObjectID even though the two hold
      // the same number: an inlet index and an object ID are different
      // quantities, and a comparison written against the wrong one should read
      // wrong. They agree on UINT_MAX because it is the one value unreachable
      // in either domain — an object would need 2^32 inlets — and because a
      // binding that stores either in a signed 32-bit integer then sees the
      // same -1. The C ABI publishes this as YSE_PATCHER_INLET_NONE, which
      // yse_patcher.cpp static_asserts against this constant so the two cannot
      // drift apart.
      static constexpr unsigned int kNoInletIndex = static_cast<unsigned int>(-1);

      inline unsigned int GetID() {
        return ID;
      }
      // Control thread only, and only from the owning patcher: called once when
      // the object joins it, before the object is published to any GraphState.
      inline void SetStorageID(int id) {
        ID = id;
      }

      // Instance tag — the identity half of what the storage ID used to carry
      // alone (issue #733).
      //
      // messageScheduler and fileScheduler hold a raw pObject* armed possibly
      // long before it is due, far outside the two-block grace the #227
      // reclaimer proves for in-flight snapshots, so the pointer is never
      // trusted by itself: a delivery is accepted only when the pinned
      // GraphState holds an object whose pointer *and* instance tag both match
      // what was armed. The tag is what stops a fresh object allocated at a
      // reclaimed address from impersonating the dead one it replaced.
      //
      // Three properties make it fit for that and unfit for anything else:
      //
      //  - It is stamped in the pObject constructor from a process-wide atomic
      //    counter, so every object ever built in this process has a different
      //    one — including objects that never join a patcher, which is what
      //    lets a standalone test rig exercise the guard honestly.
      //  - It is never reused and never reset. 64 bits at one object per
      //    nanosecond is 584 years, so "monotonic forever" is not an
      //    approximation.
      //  - It is never serialised, never copied, and never exposed past the
      //    engine. That is why it may grow without bound where the storage ID
      //    may not: nothing outside the two schedulers ever reads it, so a
      //    large number costs nothing and a dump does not depend on it.
      //
      // kNoInstanceTag (0) is issued to no object; it is the initial value of a
      // scheduler slot's armed tag, so an unarmed slot matches nothing.
      static constexpr std::uint64_t kNoInstanceTag = 0;
      inline std::uint64_t InstanceTag() const {
        return instanceTag_;
      }
      // False when DumpState could not read the object's state (issue #940);
      // the record is then incomplete and DumpJSON must not keep it.
      bool DumpJson(nlohmann::json::value_type& json);

      // Persistent state an object has beyond its creation parameters (issue
      // #494). Default: none — nothing is written and the serialised object is
      // byte for byte what it was, so only an object that overrides these pays
      // for them.
      //
      // The parameter string cannot carry this: a parameter is what the object
      // was *created* with, not what it has since been told, and rewriting it
      // from run-time state would make loading and re-saving a patch quietly
      // change the arguments the author typed. `.coll` is the first object
      // whose contents are the thing worth saving.
      //
      // Both are control thread only. DumpState runs under the patcher's mtx,
      // inside patcherImplementation::DumpJSON or a host's one-object
      // ObjectState. RestoreState only ever runs on a freshly built object the
      // audio thread cannot see yet: inside ParseJSON, and in a host's
      // one-object SetObjectState (issue #1350), which rebuilds the object and
      // restores into the replacement before publishing it.
      //
      // DumpState returns false when it could not read the state at all — its
      // store guard stayed held by a message for the whole of saveGuard's
      // budget — and true otherwise, including when there was nothing to
      // write. False never means "nothing to save": DumpJSON retries the whole
      // dump with mtx released, and logs an error if it still cannot complete,
      // rather than writing a file with the object's contents silently missing
      // (issue #940).
      virtual bool DumpState(nlohmann::json::value_type&) {
        return true;
      }
      virtual void RestoreState(const nlohmann::json::value_type&) {}

      virtual void SetParent(pObject* parent);

      // Called by patcherImplementation::SetName on every object in the
      // renamed patcher, after the new name is in place (issue #893). An object
      // that addresses a bus or shared store through
      // patcherImplementation::ScopedAddress / ScopedAddressPrefix overrides
      // this to re-derive its address, so a store follows the rename. Default:
      // nothing, for every object whose identity does not depend on the
      // patcher's name. Control thread only, under the patcher's mtx.
      virtual void OnPatcherRenamed() {}

      inline const std::string& DataName() {
        return dataName;
      }

      // Documentation surface. The fields are populated in derived-class
      // constructors via the ADD_DESCRIPTION / ADD_CATEGORY macros; consumed
      // by the test_doc_coverage doctest and (later) by binding-side
      // metadata generators. RT-cold.
      const std::string& GetDescription() const {
        return description;
      }
      pCategory GetCategory() const {
        return category;
      }
      const std::vector<ParamDoc>& GetParamDocs() const {
        return parms.GetDocs();
      }
      // How many parameters the constructor registered with ADD_PARAM. The
      // doc-coverage test holds it equal to GetParamDocs().size() (#954).
      std::size_t GetParamCount() const {
        return parms.Count();
      }
      // Whether the last ADD_PARAM is a list, which takes every word past the
      // other parameters. The doc-coverage test holds it against the
      // PARAM_DOC_REST marks (#1372).
      bool LastParamIsList() const {
        return parms.LastIsList();
      }
      // The YSE::DSP classes the object runs, fully qualified, in the order
      // ADD_DSP_CLASS named them; empty for an object that runs none. The
      // documentation links each object to these classes and back (#1174).
      const std::vector<std::string>& GetDspClasses() const {
        return dspClasses;
      }

    protected:
      std::vector<inlet> inputs;
      std::vector<outlet> outputs;
      std::map<std::string, std::string> guiProperties;

      Parameters parms;
      pObject* parent;
      DSP::nameHolder* sharedNames = nullptr; // see SharedNames(); null: the host's
      // The enclosing subpatcher, or null at the top level — see Container()
      // above (issue #545). Deliberately separate from `parent`, which is the
      // owning patcherImplementation and is what every RT hop goes through:
      // conflating the two would put a subpatcher on the path from an object to
      // its patcher's pinned GraphState, scheduler and clocks, and make that
      // path's cost depend on nesting depth.
      pObject* container = nullptr;
      bool DSP;
      bool voiceCopy = false; // see InVoiceCopy()

      bool LeavesToSource(startWrites& starts) const;
      // Some outlet holds an armed message (issue #1037). Render thread only.
      bool outletArmed = false;

      // for storage — see GetID() / kNoStorageID above
      int ID = kNoStorageID;

      // Scheduler identity — see InstanceTag() above. const on purpose: it is
      // the one thing about an object no live edit may transfer, and
      // CopyStorageIdentity would otherwise be one line away from handing a
      // #234 replacement its predecessor's pending messages.
      const std::uint64_t instanceTag_;
      std::uint64_t startsAs_ = 0; // see StartsAs(); 0: this object

      // for incoming data
      std::string dataName;

      // Documentation metadata — see GetDescription() / GetCategory().
      std::string description;
      pCategory category = pCategory::UNSET;
      std::vector<std::string> dspClasses;

      // ADD_DSP_CLASS's body. Taking the type keeps the name honest: a class
      // that is renamed or removed stops the wrapper from compiling. RT-cold.
      template <class T> void AddDspClass(const char* name) {
        static_assert(std::is_class<T>::value, "ADD_DSP_CLASS names a YSE::DSP class");
        dspClasses.emplace_back(name);
      }
    };

  }
}

// these macro's should make creating patcher objects a bit easier
//
// The members these macros emit all override pure virtuals on pObject --
// PATCHER_CLASS always opens `class X : public pObject` -- so they are marked
// `override`. clang-tidy's modernize-use-override cannot rewrite inside a macro
// body, which is why they were the one group the #573 sweep did not reach; left
// unmarked they also made every patcher object that marks anything else
// `override` trip -Winconsistent-missing-override.
#define PATCHER_CLASS(className, name)                                                             \
  class className : public pObject {                                                               \
  public:                                                                                          \
    className();                                                                                   \
    const char* Type() const override {                                                            \
      return name;                                                                                 \
    }                                                                                              \
    CREATE(className)
#define CREATE(className)                                                                          \
  static pObject* Create() {                                                                       \
    return new className();                                                                        \
  }

#define _DO_MESSAGES                                                                               \
  void SetMessage(const std::string& message, float value) override;                               \
  bool HandlesMessages() const override {                                                          \
    return true;                                                                                   \
  }
#define _NO_MESSAGES                                                                               \
  void SetMessage(const std::string&, float) override {}
#define MESSAGES() void className::SetMessage(const std::string& message, float value)

#define _DO_CALCULATE void Calculate(YSE::THREAD thread) override;
#define _NO_CALCULATE                                                                              \
  void Calculate(YSE::THREAD) override {}
#define CALC() void className::Calculate(YSE::THREAD thread)

// For an object with a storeBinding, and its objectTurns or textTurns in `turns`.
#define _USES_STORE                                                                                \
  bool UsesStore() const override {                                                                \
    return true;                                                                                   \
  }                                                                                                \
  void ResumeMessages(YSE::THREAD thread) override {                                               \
    turns.Resume(*this, thread);                                                                   \
  }

#define _DO_RESET void ResetDSP() override;
#define RESET()                                                                                    \
  void className::ResetDSP() {                                                                     \
    pObject::ResetDSP();

#define _BUFFER_IN(funcName) void funcName(YSE::DSP::buffer* buffer, int inlet, YSE::THREAD thread);
#define _FLOAT_IN(funcName) void funcName(float value, int inlet, YSE::THREAD thread);
#define _INT_IN(funcName) void funcName(int value, int inlet, YSE::THREAD thread);
#define _BANG_IN(funcName) void funcName(int inlet, YSE::THREAD thread);
#define _LIST_IN(funcName) void funcName(const std::string& value, int inlet, YSE::THREAD thread);

#define BUFFER_IN(funcName)                                                                        \
  void className::funcName(YSE::DSP::buffer* buffer, int inlet, YSE::THREAD thread)
#define FLOAT_IN(funcName) void className::funcName(float value, int inlet, YSE::THREAD thread)
#define INT_IN(funcName) void className::funcName(int value, int inlet, YSE::THREAD thread)
#define BANG_IN(funcName) void className::funcName(int inlet, YSE::THREAD thread)
#define LIST_IN(funcName)                                                                          \
  void className::funcName(const std::string& value, int inlet, YSE::THREAD thread)

#define ADD_IN_0 inputs.emplace_back(this, true, 0)
#define ADD_IN_1 inputs.emplace_back(this, false, 1)
#define ADD_IN_2 inputs.emplace_back(this, false, 2)
#define ADD_IN_3 inputs.emplace_back(this, false, 3)
#define ADD_IN_4 inputs.emplace_back(this, false, 4)
#define ADD_IN_5 inputs.emplace_back(this, false, 5)

#define REG_BUFFER_IN(funcName)                                                                    \
  inputs.back().RegisterBuffer(std::bind(&className::funcName, this, std::placeholders::_1,        \
                                         std::placeholders::_2, std::placeholders::_3))
// A signal inlet the object reads with inputs[n].Signal(fallback) in CALC()
// rather than through a buffer handler (issue #1036).
#define REG_SIGNAL_IN inputs.back().RegisterSignal()
#define REG_FLOAT_IN(funcName)                                                                     \
  inputs.back().RegisterFloat(std::bind(&className::funcName, this, std::placeholders::_1,         \
                                        std::placeholders::_2, std::placeholders::_3))
#define REG_INT_IN(funcName)                                                                       \
  inputs.back().RegisterInt(std::bind(&className::funcName, this, std::placeholders::_1,           \
                                      std::placeholders::_2, std::placeholders::_3))
#define REG_LIST_IN(funcName)                                                                      \
  inputs.back().RegisterList(std::bind(&className::funcName, this, std::placeholders::_1,          \
                                       std::placeholders::_2, std::placeholders::_3))
// The inlet the last ADD_IN_* added takes the object's messages, its lists
// included, and says so (issue #1357): it reports LIST, so a host that gates
// cords on the reported types lets one be drawn into it. Like
// REG_MESSAGE_WORDS_IN it registers no handler (issue #1382), so a list is
// delivered as it is with none: inlet::SetList reads it as a message box's
// text, a lone number reaching the inlet's float or int handler and anything
// else SetMessage. A list handler that passed the text straight to SetMessage
// sent a one-number list ("0.9" into ~thresh's high inlet) to MESSAGES()
// instead. Only for an object with _DO_MESSAGES.
#define REG_MESSAGE_LIST_IN inputs.back().RegisterMessageWords()
// The inlet the last ADD_IN_* added takes the object's word messages, and
// reports LIST because a word message arrives as a list from `.pack` or a
// host (issue #1370). It registers no handler, so delivery does not change: a
// list reaches SetMessage through inlet::SetList and is read as a message
// box's text, a lone number still reaching the inlet's float or int handler.
// The same registration as REG_MESSAGE_LIST_IN, which names an inlet whose
// messages are lists of numbers. Only for an object with _DO_MESSAGES.
#define REG_MESSAGE_WORDS_IN inputs.back().RegisterMessageWords()
#define REG_BANG_IN(funcName)                                                                      \
  inputs.back().RegisterBang(                                                                      \
      std::bind(&className::funcName, this, std::placeholders::_1, std::placeholders::_2))

#define ADD_OUT_BUFFER outputs.emplace_back(this, OUT_TYPE::BUFFER)
// A link outlet (issue #1038): see outlet::IsLink. Reported as BUFFER, the
// cord a host draws as a signal cord, as Max draws tapin~ -> tapout~.
#define ADD_OUT_LINK                                                                               \
  outputs.emplace_back(this, OUT_TYPE::BUFFER);                                                    \
  outputs.back().MarkLink()
// The inlet the last ADD_IN_* added takes a link cord (inlet::RegisterLink).
#define REG_LINK_IN inputs.back().RegisterLink()
#define ADD_OUT_FLOAT outputs.emplace_back(this, OUT_TYPE::FLOAT)
#define ADD_OUT_INT outputs.emplace_back(this, OUT_TYPE::INT)
#define ADD_OUT_BANG outputs.emplace_back(this, OUT_TYPE::BANG)
#define ADD_OUT_LIST outputs.emplace_back(this, OUT_TYPE::LIST)
#define ADD_OUT_ANY outputs.emplace_back(this, OUT_TYPE::ANY)

#define ADD_PARAM(var) parms.Register(var)

// Documentation macros — populate the metadata fields read by the
// test_doc_coverage doctest. RT-cold: all of these only run during
// pObject construction. ``range`` is a free-form string (e.g. "0-127",
// "0.0-1.0", "20-20000 Hz", or "" when not applicable).
#define ADD_DESCRIPTION(text) description = (text)
#define ADD_CATEGORY(cat) category = (cat)
#define INLET_DOC(idx, label, doc, range) inputs[(idx)].SetDoc((label), (doc), (range))
#define OUTLET_DOC(idx, label, doc, range) outputs[(idx)].SetDoc((label), (doc), (range))
#define PARAM_DOC(name, defaultVal, doc, range) parms.SetDoc((name), (defaultVal), (doc), (range))
// PARAM_DOC for a last parameter that takes every remaining word of the
// argument line (`.pack 0 0 0`, `.prepend set 1`). Its ADD_PARAM must be a
// std::vector<std::string>, registered last; the metadata reports it as
// variadic (#1372).
#define PARAM_DOC_REST(name, defaultVal, doc, range)                                               \
  parms.SetDoc((name), (defaultVal), (doc), (range), true)
// The YSE::DSP class the object runs, relative to YSE (``ADD_DSP_CLASS(DSP::comb)``).
// Once per class, the main one first. The documentation links the object's
// reference entry to the class and lists the object under the class (#1174).
#define ADD_DSP_CLASS(cls) AddDspClass<YSE::cls>("YSE::" #cls)

#define _HAS_GUI std::string GetGuiValue() override;
#define GUI_VALUE() std::string className::GetGuiValue()

// Structured GUI state (issue #551) — the multi-cell form of _HAS_GUI. Declares
// the whole-state read, the cell count and the per-cell read, and asserts the
// write half of the protocol, so an object that uses this macro *must* register
// a list handler on inlet 0 that accepts both the string GetGuiValue() produced
// and "set <index> <value>" for one cell. Read the GUI value protocol block above
// before writing one; the thread contract there is not optional.
#define _HAS_GUI_CELLS                                                                             \
  std::string GetGuiValue() override;                                                              \
  unsigned int GetGuiValueCount() const override;                                                  \
  std::string GetGuiValueAt(unsigned int index) override;                                          \
  bool GuiValueIsSettable() const override {                                                       \
    return true;                                                                                   \
  }
#define GUI_VALUE_COUNT() unsigned int className::GetGuiValueCount() const
#define GUI_VALUE_AT() std::string className::GetGuiValueAt(unsigned int index)

// The *scalar* settable control (issue #551) — _HAS_GUI plus the write half of
// the protocol, and nothing else. A one-cell object needs none of
// _HAS_GUI_CELLS' machinery: the base already answers 1 to GetGuiValueCount()
// and answers GetGuiValue() to GetGuiValueAt(0), by construction rather than by
// copied code. What it still has to do is register a list handler on inlet 0
// that accepts both the string GetGuiValue() produced and "set 0 <value>" —
// which is the whole of the promise this macro makes on the object's behalf, so
// do not reach for it because a control happens to be simple. Read the GUI value
// protocol block above first; the thread contract there is not optional, and it
// carries the one carve-out from the "set" half: a one-cell control holding free
// text (`.textedit`) drops it, because a text cell can hold the keyword. The
// pre-protocol scalar controls were migrated onto this macro by #846 —
// `.slider`, `.i`, `.f`, `.dial`, `.incdec` and `.t` each grew the inlet-0
// list handler the promise requires (`.t` accepts the "on" / "off" its read
// produces). `.b` deliberately stays off it: its GUI value is a
// consume-on-read press report, an event no restore could meaningfully write
// back, so neither half of the promise is its to make.
#define _HAS_GUI_SETTABLE                                                                          \
  std::string GetGuiValue() override;                                                              \
  bool GuiValueIsSettable() const override {                                                       \
    return true;                                                                                   \
  }

#define CONSTRUCT_DSP() className::className() : pObject(true)
#define CONSTRUCT() className::className() : pObject(false)

#define _PARM_CLEAR void ClearParams();
#define _PARM_PARSE void ParseParams();
#define PARM_CLEAR() void className::ClearParams()
#define PARM_PARSE() void className::ParseParams()
#define REG_PARM_CLEAR parms.RegisterClear(std::bind(&className::ClearParams, this))
#define REG_PARM_PARSE parms.RegisterParse(std::bind(&className::ParseParams, this))
