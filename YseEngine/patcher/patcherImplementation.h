#pragma once
#include "../headers/defines.hpp"
#include "pObject.h"
#include "pHandle.hpp"
#include "../dsp/buffer.hpp"
#include "patcher.hpp"
#include "voiceNote.h"
#include "voiceSource.h"
#include "graphState.h"
#include "time/messageScheduler.h"
#include "io/fileScheduler.h"
#include "../utils/mpmcQueue.hpp"
#include "../internal/namedBus.h"
#include "../internal/threadPool.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace YSE {
  namespace PATCHER {
    class pOutput;
    class parameterCell;
    class parameterObject;
    class voiceSource;
    struct voiceDefinition;
    struct voiceMessage;
    struct voiceNote;

    class patcherImplementation : public pObject {
    public:
      patcherImplementation(int mainOutputs, patcher* head);
      // A copy for a synth voice (issue #1479, docs/design/patcher_voice.md):
      // empty until LoadDefinition. Its objects are told that they are in one
      // (pObject::InVoiceCopy). It has the name and the bus origin of the
      // source, but takes nothing from the named bus.
      patcherImplementation(std::shared_ptr<voiceSource> source, const voiceDefinition& from);
      ~patcherImplementation() override;

      // ---- Synth voices (issue #1479) ----

      // What this patcher shares with the voices made from it; for a copy, with
      // its source. Never null.
      const std::shared_ptr<voiceSource>& Voices() const {
        return voices_;
      }
      // For a copy: the note it plays. Null in any other patcher.
      voiceNote* Note() const {
        return note_.get();
      }
      bool IsVoiceCopy() const {
        return note_ != nullptr;
      }
      // Who this is for a startWrites (issue #1577).
      std::uint64_t StartsBy() const {
        return IsVoiceCopy() ? copyNumber_ : startWrites::PATCH;
      }
      // Where what the host does to this patcher goes on to the synth voices made
      // from it (issue #1480). Null when there never were any, and in a copy. A
      // share, because a message can end in a host's callback that destroys the
      // patcher. Any thread but the audio thread's.
      std::shared_ptr<voiceSource> Forward() const;
      // For voiceSource: this patch as text with the current parameter values,
      // and what it shares by name. Control thread; both take mtx.
      void TakeDefinition(voiceDefinition& to);
      void CollectSharedContent(std::vector<std::shared_ptr<const void>>& to);
      // Build this copy. Once, before it renders; throws what ParseJSON does.
      void LoadDefinition(const voiceDefinition& from);
      // A patcherVoice is made from this patcher (issue #1480): from here on it
      // passes on what it gets. For good. Control thread.
      void ServeVoices();
      // For a copy: what the host sent to the source (issue #1480), by the code
      // that does it for any patcher. An object this copy does not have is
      // skipped. False when a renderer has not emptied the queue yet: nothing was
      // done, and the same message can come again. One thread at a time, holding
      // an objectPin and no lock.
      bool TakeFromSource(const voiceMessage& message);
      // Deliver what is queued now, on this thread, unless a renderer is in a run
      // (issue #1480): then its next block does, or its EndRun. Nothing may render
      // a patcher for a long time, and its queues would fill up (issue #1573).
      // Any thread but the audio thread's, never under mtx.
      void Settle();
      // While this lives, Settle() leaves it to a renderer or to the end of this:
      // for the passes that visit every object (loadbang, teardown), whose values
      // arrive after the whole pass, as when a renderer is in a run. Same terms.
      class settlesLater {
      public:
        explicit settlesLater(patcherImplementation& patcher);
        ~settlesLater();
        settlesLater(const settlesLater&) = delete;
        settlesLater& operator=(const settlesLater&) = delete;
        settlesLater(settlesLater&&) = delete;
        settlesLater& operator=(settlesLater&&) = delete;

      private:
        patcherImplementation& patcher_;
        const bool holds_;
      };
      // Settle() has something to take that the background pool finished: a parsed
      // document (issue #1576), or with `files` a file while nothing renders the
      // patcher (issue #1480). Or a message that waits for a store (issue #1717).
      // With synth voices also a parameter that was set (issue #1577): they leave a
      // store with a name to this patcher. Any thread, holding an objectPin.
      bool HasResults(bool files) const;
      // A message in one of the objects waits until the store it needs is free
      // (textTurns::Again, issue #1717): the next block tries it again, or the next
      // System::update() while nothing renders this patcher. Any thread, in a send.
      void ResumeSoon() {
        resumes_.store(true, std::memory_order_release);
      }
      // It is worth a pin to ask. The caller sees to it that the patcher exists;
      // any thread.
      bool MayHaveResults(bool files) const;
      // Write the start value of each .voicectl that has one into 128 `values`.
      void StartControllers(float* values);
      // Render one block of the note into `output`. False, with nothing done,
      // when a control thread holds the render claim. Audio thread.
      bool RenderNote();
      // Free a copy that nothing renders any more: here, or at the last pin of a
      // thread that is still inside it (LeaveToLastPin).
      static void Discard(patcherImplementation* copy);
      // The patch is about to go: the voices made from it keep what they need.
      // False when there are none. Control thread; again: nothing.
      bool DetachVoices();
      // The bus of a ~send or ~receive called `name`. A voice has its own.
      std::string SignalAddress(const std::string& name) const;

      // Patcher name used as the bus prefix for inner gSend / gReceive
      // routing (issue #122). Default is an auto-generated "patcher_<N>"
      // identifier (process-wide counter). SetName() re-subscribes every
      // gReceive in the patcher so that a rename is transparent.
      const std::string& Name() const {
        return patcherName;
      }
      // Refuses — logs and keeps the current name — a name longer than
      // MAX_PATCHER_NAME_LENGTH, so every scoped address stays within
      // MAX_SCOPED_ADDRESS_LENGTH (issue #921). An empty name restores the
      // auto-generated "patcher_<N>" name (issue #896) rather than producing
      // a "patcher..<slot>" address. Control thread only. Safe while the
      // patcher renders: each object swaps to the store and the cached address
      // of the new name between two messages, and the old ones go through the
      // reclaimer (storeBinding and addressBinding in namedStore.h, issues
      // #1427 and #1435).
      void SetName(const std::string& requested);

      // Take over a shared store or address an object no longer points at, and free it
      // once no block or control-side pin can reach it (issue #1427). Control
      // thread; RetireStore in namedStore.h is the objects' way in.
      void RetireStoreMemory(std::shared_ptr<const void> memory);

      // Address budget (issue #921). NamedBus copies a T_DSP publish's name
      // into a fixed kNameCapacity-byte slot and truncates anything longer,
      // while the in-patcher PassData path never truncates — so an address
      // that does not fit would name one receiver locally and another on the
      // bus. The limit that matters is the *whole* "patcher.<name>.<slot>"
      // address, so it is split here into a patcher-name bound (enforced by
      // SetName) and a slot-name bound (enforced by .forward / .bag / .table
      // on their runtime names), and patcherImplementation.cpp asserts the sum
      // fits the bus. The new check is SetName's, on the control thread; the
      // slot bound stays the same constant compare it always was, independent
      // of the patcher's name, so a rename can never invalidate a name an
      // object already accepted.
      static constexpr std::size_t SCOPED_ADDRESS_PREFIX_OVERHEAD = sizeof("patcher.") - 1 + 1;
      static constexpr std::size_t MAX_PATCHER_NAME_LENGTH = 55;
      static constexpr std::size_t MAX_SLOT_NAME_LENGTH = 63;
      static constexpr std::size_t MAX_SCOPED_ADDRESS_LENGTH =
          SCOPED_ADDRESS_PREFIX_OVERHEAD + MAX_PATCHER_NAME_LENGTH + MAX_SLOT_NAME_LENGTH;

      // Give up the process-wide names this patcher's objects hold: sample
      // buffers, buffer sets and cue lists (issue #1459). The objects keep
      // what they hold and their tasks still find it by name; everybody else
      // finds a name only this patcher held free. For good, and at once: no
      // render is needed. Never the audio thread: it locks and allocates.
      void ReleaseSharedNames() {
        voices_->Names().letGo();
      }

      // The one place a name-scoped object's address is spelled (issue #893).
      // Every bus / shared-store address an object inside this patcher uses is
      // ScopedAddress(name); objects that append a runtime name on the audio
      // thread (gBag, gForward, gTable) cache ScopedAddressPrefix() instead and
      // append into room for MAX_SCOPED_ADDRESS_LENGTH, so that never allocates.
      // What a message reads is cached in an addressBinding. Both allocate, so they are control
      // thread only — reached from SetParams / SetParent / OnPatcherRenamed, never from Calculate.
      // Form: "patcher.<patcherName>.<name>" (issue #894). Patchers with the
      // same name share one scope; the auto-name keeps anonymous ones apart.
      std::string ScopedAddressPrefix() const;
      std::string ScopedAddress(const std::string& name) const;

      // This patcher's bus origin (issue #943): a process-unique, non-zero tag
      // its .s / .forward / .bag / .table put on every bus publish,
      // and its .r subscribes with as the origin to ignore. The in-patcher path
      // already delivered the value to those .r objects, so the bus echo would be
      // a second copy; a .r in another patcher with the same name has a different
      // origin and still takes it.
      // Never reused, so a publish still queued from a destroyed patcher cannot
      // be mistaken for a newer one's.
      std::uint64_t BusOrigin() const {
        return busOrigin_;
      }

      // A `.s`, `.forward`, `.bag` or `.table` with these `sends` (its LoadSends())
      // is about to send on the bus. False when it should not, in the copy of a
      // synth voice: a message causes it that the patch has passed on, and the patch
      // sends it (issues #1583, #1584); or a load does, and the patch or another copy
      // did that before (issues #1581, #1584). Any thread; no lock and no allocation.
      bool SendsOnBus(startWrites& sends) const;
      // The same for a `.s <to> 1` or `.forward <to> 1`, which sends `value` nowhere
      // else. In a copy the `.r`s have what a load sends from here, and not from the
      // bus. `physical` is CallingThread()'s answer. Any thread; no lock and no
      // allocation on the audio thread.
      bool SendsOnBus(startWrites& sends, const INTERNAL::BusValue& value, const std::string& to,
                      THREAD physical);
      // The origin that goes out with.
      std::uint64_t GlobalOrigin() const;

      // What this patcher's .r objects subscribe to the named bus with (issue
      // #1491): a delivery holds a control-side pin (objectPins_, issue #961)
      // from before its callback until after it. So a .r removed meanwhile on
      // another thread stays allocated until the delivery is done, and the
      // destructor waits for it.
      INTERNAL::BusDeliveryHold* BusHold() {
        return &busHold_;
      }

      // Named signal buses (issue #1136). A `set` on a ~send / ~receive may
      // arrive on the audio thread, but rebinding looks a bus up (it allocates)
      // and the new name changes which objects the graph must order. So the
      // object stores the name and asks for a sync: a background job that takes
      // mtx, applies every waiting `set` (dSend / dReceive::ApplySet) and, when
      // a name changed, rebuilds and publishes the graph. Any thread, wait-free;
      // coalesced, so a burst of sets costs one job. A ~poly's `voices`
      // message (issue #1294) asks for the same job: a voice count that
      // differs from the voices it has is a rebuild too.
      void RequestSignalBusSync();
      // Wait until no requested sync is still queued or running. Control
      // thread; tests, and anything that must see a `set` applied.
      void SettleSignalBus();

      const char* Type() const override;
      void ResetDSP() override;
      void Calculate(THREAD thread) override;

      // Run the patcher as an in-place insert effect over a host buffer
      // (issue #167): feed the incoming audio to the graph's ~adc objects,
      // render, and copy the summed ~dac output back. Audio thread only.
      // See the definition for the host/graph channel-count contract.
      void ProcessAsInsert(MULTICHANNELBUFFER& io);

      // The renderer that calls Calculate did not render this block (issue
      // #1414): its sound is stopped, paused or virtual. Ends the render run
      // the blocks before it held, so a live SetParams or PassData lands at
      // once again instead of waiting for a block that may never come;
      // what the run left queued lands here first. Audio thread, the
      // renderer's own: no lock, no allocation, no wait. A no-op outside a
      // run, so a stopped sound calls it every block. An insert's run is
      // ended by EndIdleInsertRuns instead, between the engine's blocks.
      void EndRun();

      // EndRun for the patchers a DSP::patcherInsert renders (issue #1415).
      // An insert cannot tell when its host stops processing it (the sound is
      // stopped, paused or virtual, a channel skips its insert chain, the
      // insert is bypassed or detached), and no host says so. The engine
      // calls this instead, on its audio thread between blocks: after every
      // block it renders, and on every callback that renders none. It ends
      // the run of every patcher with an insert built on it that no insert
      // processed since the last call, so what a sound's run does on the
      // first block the sound does not render, an insert's does on the
      // first block the engine renders without it. Never waits and allocates
      // nothing: a call that finds a control thread adding a patcher to the
      // list it walks, or taking one out, does nothing, and the next one
      // ends those runs.
      static void EndIdleInsertRuns();

      // The patcher's DSP switch (issue #1043): `start` / `stop` on a ~dac,
      // ~adc, ~ezdac or ~ezadc. While it is off, Calculate still delivers
      // messages, polls and deferred work but renders no signal object, and
      // the output is silence. On by default, and again after Clear(); not
      // saved. Any thread: one atomic store / load, read by the audio thread
      // at the top of each block.
      void SetDspOn(bool on) {
        dspOn_.store(on, std::memory_order_release);
      }
      bool DspOn() const {
        return dspOn_.load(std::memory_order_acquire);
      }

      // Milliseconds of audio this patcher has rendered since its DSP was last
      // turned on, or since it was built (issue #1172, ~dsptime). Each block
      // rendered with the DSP on adds its length at the sample rate of that
      // block; the count restarts at the first block after the switch goes
      // from off to on. Any thread: one atomic load. The audio thread is the
      // only writer.
      double DspTimeMs() const {
        return dspTimeMs_.load(std::memory_order_acquire);
      }

      // The time the last measured block took to process, as a fraction of
      // that block's duration at the sample rate (1 is 100%; more means the
      // patch cannot keep up), or 0 before any measurement (issue #1172,
      // ~dspstress). The whole Calculate is timed: the drains, the polls, the
      // render and the ~dac mix. Measured only while the patch holds a
      // ~dspstress (GraphState::measureLoad), so a patch without one pays
      // nothing. Any thread: one atomic load.
      float RenderLoad() const {
        return renderLoad_.load(std::memory_order_relaxed);
      }

      // Inlets and outlets resolve topology through a graphReadScope
      // (graphState.h): the block's pinned snapshot on the thread rendering
      // it (issues #226, #962), the pinned published snapshot on any other
      // thread (issue #963). It reads the members below directly.
      friend class graphReadScope;

      void SetMessage(const std::string&, float) override {}

      pHandle* CreateObject(const std::string& type, const std::string& args);
      void DeleteObject(pHandle* obj);
      void Clear();

      // Live SetParams re-parse on an object this patcher owns (issue #234).
      // Never mutates an object a block may be reading: scalar params are
      // pre-parsed into a ParamMsg and applied by the audio thread at the top
      // of the next block while a renderer is in a run, and at once otherwise
      // (issues #1409, #1414); pin-count / string re-parses build a
      // replacement object off the live path and publish it with the usual
      // GraphState swap. Control thread.
      void SetObjectParams(YSE::pHandle* handle, const std::string& args);

      // Both refuse, with a log and without publishing, a null handle or one
      // whose object another patcher owns (issue #934). Connect says what it
      // did with the cord (issue #1410).
      YSE::CONNECT_RESULT Connect(pHandle* from, int outlet, pHandle* to, int inlet);
      void Disconnect(pHandle* from, int outlet, pHandle* to, int inlet);

      // ---- Subpatchers (issue #545) ----
      //
      // Nesting is storage-flat and address-nested: every object a patcher owns
      // lives in `objects`, takes a graph id from the one id space and is
      // compiled into the one GraphState, whatever subpatcher it is written
      // inside. The whole of "nesting" is the `pObject::Container()` annotation
      // these four maintain and read. Nothing here is reachable from the audio
      // thread — see gSubpatcher.h for why that is the design rather than an
      // accident of it.

      // Put `obj` inside the subpatcher `container`, or at the top level when
      // `container` is null. Control thread.
      //
      // Rejects, with a log and no change: a container that is not a `patcher`
      // object, moving a subpatcher into itself or into one of its own
      // descendants (which would make the containment graph cyclic and
      // `DeleteObject`'s subtree walk non-terminating), and either handle not
      // belonging to this patcher.
      //
      // Deliberately does **not** rebuild the graph: membership changes no
      // edge, no pin and no id, so there is nothing for a new GraphState to
      // say. What it does change is how a *later* Connect resolves a subpatcher
      // façade, which is control-thread work either way.
      void SetObjectContainer(YSE::pHandle* obj, YSE::pHandle* container);

      // The subpatcher `obj` lives in, or null when it is at the top level.
      YSE::pHandle* GetObjectContainer(YSE::pHandle* obj);

      // How many inlets / outlets a subpatcher presents to its parent: one past
      // the highest index claimed by a `.inlet` / `.outlet` object among its
      // contents, or 0 when it has none. Sparse numbering therefore reports the
      // shape the parent can address rather than the count of boundary objects
      // — a subpatcher whose only `.inlet` is index 2 has three inlets, two of
      // which go nowhere, which is what `Connect` will also tell you.
      //
      // These exist because a `patcher` object owns no pins of its own, so
      // `NumInputs()` / `NumOutputs()` answer 0 for it. gSubpatcher.h has the
      // reason that is a correctness requirement rather than an omission.
      // 0 for a handle that is not a subpatcher.
      int SubpatcherInlets(YSE::pHandle* container);
      int SubpatcherOutlets(YSE::pHandle* container);

      // The inlet a value addressed to `obj`'s inlet `pin` has to be delivered
      // to: the object's own inlet, or — when `obj` is a subpatcher, which owns
      // no pins — the inlet of the `.inlet` object standing for that pin. Null
      // when there is no such pin at all.
      //
      // This is `pHandle::SetBang` / `SetIntData` / ... reaching the same
      // answer `Connect` does, so that pushing a value into a subpatcher from
      // the host and sending one down a cord into it mean the same thing. It
      // returns the inlet rather than delivering into it because delivery must
      // happen outside mtx: an ordinary send runs the whole subgraph behind the
      // object, which may reach a `.forward` or a `.s` and take mtx on the
      // control thread — the deadlock LoadbangObjects and TeardownObjects are
      // shaped around. Only the lookup is locked, so a caller holds an
      // objectPin (below) across the lookup and the delivery (issue #961).
      PATCHER::inlet* ResolveInlet(pObject* obj, int pin);

      // The outlet-side twin, for `pHandle::OutputDataType` (issue #942): the
      // type `obj`'s outlet `pin` produces, resolved through a subpatcher's
      // boundary the way `Connect` resolves a cord leaving it — the type of
      // the `.outlet` / `~outlet` claiming that index. INVALID when no
      // boundary object claims it. It returns a value rather than a pointer,
      // so unlike ResolveInlet the whole read stays under mtx.
      YSE::OUT_TYPE ResolveOutputType(pObject* obj, int pin);

      // `pHandle::GetConnections` / `GetConnectionTarget` /
      // `GetConnectionTargetInlet` for an object this patcher owns (issue
      // #966). They read the outlet's live wiring, which Connect, Disconnect,
      // DeleteObject and a structural SetParams rewrite under mtx, so they
      // read it under mtx too — the #937 answer for the object-set enumeration.
      // Not the published snapshot a send walks (#963): a send needs the pin
      // because it cannot hold mtx across a fan-out that may take it again,
      // while a query calls nothing that takes mtx, so it can simply hold the
      // lock and answer from the wiring every edit writes — no ownership check,
      // no fallback. Each returns a value, never a pointer into the wiring, so
      // nothing outlives the lock. Control-thread only and never from under
      // mtx (it is not recursive). `handle` must be one this patcher owns;
      // its object is read under the lock, since a structural SetParams
      // swaps it.
      unsigned int OutletConnections(YSE::pHandle* handle, unsigned int outlet);
      unsigned int OutletTarget(YSE::pHandle* handle, unsigned int outlet, unsigned int connection);
      unsigned int OutletTargetInlet(YSE::pHandle* handle, unsigned int outlet,
                                     unsigned int connection);

      // `pHandle::GetGuiProperty` / `SetGuiProperty` / `GetParams` for an
      // object this patcher owns (issue #968). GUI properties and the
      // parameter string are plain strings that SetGuiProperty, a scalar
      // SetParams and a structural SetParams's CopyStorageIdentity touch under
      // mtx, so these read and write them under mtx, with the handle's object
      // read under it as well. Same contract as the cord queries above.
      std::string ObjectGuiProperty(YSE::pHandle* handle, const std::string& key);
      void SetObjectGuiProperty(YSE::pHandle* handle, const std::string& key,
                                const std::string& value);
      std::string ObjectParams(YSE::pHandle* handle);

      // `pHandle::GetState` / `SetState` for an object this patcher owns
      // (issue #1350): one object's "state" record without the whole dump or
      // load. Control thread, never from under mtx.
      //
      // ObjectState reads under mtx, retrying with mtx released the way
      // DumpJSON does (issue #940), and returns false — `state` empty — when
      // the object's store stayed busy through every pass. `.preset` names
      // its slot objects by storage ID here rather than by dump rank (see
      // StateIdsByRankUnlocked).
      //
      // SetObjectState never restores into the live object: RestoreState is
      // only safe on an object the audio thread cannot see. It rebuilds the
      // object through ReplaceObjectUnlocked with its current parameters and
      // restores `state` into the replacement before the publish. Empty or
      // `null` restores nothing and changes nothing. Throws on malformed JSON
      // or a RestoreState that throws, with the object left in place; false
      // when the object could not be rebuilt.
      bool ObjectState(YSE::pHandle* handle, std::string& state);
      bool SetObjectState(YSE::pHandle* handle, const std::string& state);

      // How an object's DumpState names other objects of this patcher — only
      // `.preset` does. True (the default, and every whole-patch dump): by
      // rank among the live objects, which a load turns back into the fresh
      // storage IDs it hands out. False while ObjectState reads one object:
      // by storage ID, which is what a host holds. Caller holds mtx.
      bool StateIdsByRankUnlocked() const {
        return stateIdsByRank_;
      }

      // With `forVoices`, the definition a copy is built from: other objects by
      // their own storage ID, and nothing that is only the host's. The rest of
      // the definition is filled in under the same lock.
      std::string DumpJSON(voiceDefinition* forVoices = nullptr);
      // Returns how many saved cords did not come back (issue #1410).
      unsigned int ParseJSON(const std::string& content);

      // Take mtx (issue #937), so control-thread only and never from under mtx.
      unsigned int Objects();
      YSE::pHandle* GetHandleFromList(unsigned int obj);
      YSE::pHandle* GetHandleFromID(unsigned int objID);
      // The same reads for a caller that already holds mtx — an object's
      // DumpState, which DumpJSON runs under the lock.
      unsigned int ObjectsUnlocked() const;
      YSE::pHandle* GetHandleFromListUnlocked(unsigned int obj) const;
      YSE::pHandle* GetHandleFromIDUnlocked(unsigned int objID) const;

      // ---- Control-side object pins (issue #961) ----
      //
      // A control thread that looks an object up under mtx and uses it after
      // mtx is released — `.preset`'s store and recall, a host `Set*` into a
      // subpatcher's boundary — must not have the object freed under it by a
      // DeleteObject / Clear / structural SetParams on another control thread.
      // mtx cannot be held across the use: the use is an ordinary send that
      // may reach PassData and take mtx again. So the caller holds an
      // objectPin across lookup *and* use, taking it before the lookup. While
      // any pin is held the reclaimer frees nothing retired, so an object
      // found live under mtx stays allocated until the pin is dropped; the
      // last pin to go asks for the pass that frees it (issue #1426).
      //
      // The same counter is the control-side pin every control-thread send
      // holds (graphReadScope, issue #963), which is why graphs are held back
      // too: such a send walks a published snapshot, and the objects it
      // names, for as long as its fan-out runs. The lock-free pHandle getters
      // hold one too, taken before they load the handle's object, so an
      // object a structural SetParams has just swapped out stays allocated
      // under them (issue #968). A timer's tick holds one from start to end
      // (timerBridge, issue #1525).
      //
      // The last pin to go also has a patcher nobody owns any more deleted
      // (issue #1513, see ReleaseFromSound).
      //
      // Lock-free — an atomic add, and two more on the way out (ReleasePin) —
      // and it never waits. The
      // audio thread never pins while rendering its own patcher and is never
      // made to wait by a pin. Handles are not covered: DeleteObject frees a
      // pHandle at once, so a pinned caller keeps the pObject*, never the
      // pHandle*.
      class objectPin {
      public:
        explicit objectPin(patcherImplementation& owner) : owner_(owner) {
          owner_.objectPins_.fetch_add(1, std::memory_order_seq_cst);
        }
        ~objectPin() {
          // Every use made under the pin happens-before the reclaimer's load
          // that lets the object go.
          //
          // S836 ("called object pointer is uninitialized") is a false positive
          // (issue #1314): the path it reports is the payload destructor of
          // pHandle::pinnedRead's std::optional<objectPin>, which runs only for
          // an engaged optional, and emplace() always binds owner_. The
          // analyzer models the disengaged case as reaching it.
          owner_.ReleasePin(); // NOSONAR S836
        }
        objectPin(const objectPin&) = delete;
        objectPin& operator=(const objectPin&) = delete;
        objectPin(objectPin&&) = delete;
        objectPin& operator=(objectPin&&) = delete;

      private:
        patcherImplementation& owner_;
      };

      // The live object with storage ID `objID`, or null. Takes mtx, so
      // control-thread only and never from under mtx; the result is only
      // safe to use while an objectPin taken *before* this call is held.
      pObject* GetObjectFromID(unsigned int objID);
      // Every live object, appended to `out` (cleared first). Same contract
      // as GetObjectFromID.
      void CollectObjects(std::vector<pObject*>& out);

      // Number of retired GraphStates + objects + shared stores still awaiting
      // background reclamation (issue #227). Diagnostics / tests only: takes
      // reclaimMtx_, so control-thread only. A value that stays small across
      // many edits shows the background pool is draining retired state rather
      // than letting it pile up until teardown.
      std::size_t PendingRetired();

      // Current outlet / inlet graph-id high-water marks — exactly the sizes
      // BuildGraph gives every new GraphState's id-indexed tables (outletTargets
      // / inletDspSources). Recompacted to 0 whenever the patcher goes empty, so
      // across Clear()/delete-all cycles they track the peak simultaneous object
      // count rather than the lifetime creation count (issue #355). Diagnostics /
      // tests only: takes mtx, so control-thread only.
      std::size_t OutletIdSpace();
      std::size_t InletIdSpace();

      // Number of retired inlet + outlet graph ids currently parked on the
      // free-list awaiting reuse (issue #364). A non-zero value after a
      // create/delete churn (with the patcher never going empty) shows the
      // reclaimer is returning ids for AssignGraphIds to recycle rather than
      // letting the id space grow. Diagnostics / tests only: takes reclaimMtx_,
      // so control-thread only.
      std::size_t FreeIdCount();

      std::vector<YSE::DSP::buffer> output;

      // Who owns the graph (issue #1359). The host's patcher owns it from
      // create(), and a sound that mounts it shares it until the sound's
      // implementation lets go. Each side hands its share back with one
      // exchange on owner_, so when both let go at once exactly one of them
      // finds the other gone and deletes the graph. Two separate flags, read
      // and written apart, let an interleaving leave it to neither side.
      //
      // Mount(): a sound takes the graph. False when a sound already owns it
      // (one patcher per sound, issue #287). Control thread. Takes mtx, so a
      // mount is ordered against SetObjectParams's check for a renderer
      // (issue #1409). The sound starts outside a render run (issue #1414):
      // until it plays, a live SetParams lands at once.
      bool Mount();
      // True between Mount() and ReleaseFromSound(). Acquire: once it reads
      // false the sound side's last touch of the graph happened before.
      bool IsMounted() const;
      // The host's patcher lets go. True when no sound shares the graph, and
      // the caller deletes it; false when the sound side will. Control thread.
      bool ReleaseFromHost();
      // The sound's implementation lets go, the last thing it does with the
      // graph. True when the host has already let go, and the caller deletes
      // it. False when the host still owns it, or when a send is still inside it
      // (a control-side pin is held), a timer's tick included. In that case it is
      // torn down here, so that no new send can start, and the last pin to go has
      // the pool delete it (issues #1513, #1525). Slow pool, which must not wait
      // for a send: a host callback that send has reached can itself be waiting
      // for the pool.
      bool ReleaseFromSound();

      // Deletes the patchers whose last pin went after ReleaseFromSound. A job on
      // the background pool, and system::close(), for what a pool shut down
      // meanwhile did not get to.
      static void DeleteUnpinned();

      // A new session has a new bus (issue #1645): put the .r objects and the
      // parameters of every patcher on it, those made before init() too.
      // system::init() calls this once the engine is active. A synth voice's copy
      // takes nothing from the bus. Control thread; takes each patcher's mtx.
      static void JoinSession();

      // The other renderer (issue #1409): a DSP::patcherInsert built on this
      // patcher counts from its construction to its destruction, whether it
      // is attached to a sound or channel yet or not. AttachInserts adds
      // `count` (a patcher::create hands over the inserts built before it),
      // DetachInsert takes one away. Control thread; both take mtx, which
      // orders them against SetObjectParams's check for a renderer. An
      // insert's run starts at the first block it processes (issue #1414)
      // and ends at the first block the engine renders without it
      // (EndIdleInsertRuns, issue #1415), whose list the patcher is on while
      // an insert is built on it.
      void AttachInserts(unsigned int count);
      void DetachInsert();

      // patcherImplementations constructed and not yet destroyed, process wide.
      // Diagnostics / tests only (issue #1359): a leaked graph shows up here.
      static std::size_t LiveCount();

      std::atomic<patcher*> head;

      // for external data input. These run on the control/GUI thread: they no
      // longer poke inlets directly (that raced the audio thread's Calculate and
      // was a genuine UAF through Parameters::Set — issue #225). Instead a value
      // message is enqueued on a lock-free queue and delivered to the inlet on
      // the audio thread at the top of the next Calculate. The bool return still
      // means "a matching gReceive exists in this patcher (message enqueued)";
      // when none exists the call falls back to the OSC handler as before. On
      // the audio thread (a .s firing while the patch renders) a match is
      // delivered at once, and an unmatched message is queued for the handler,
      // which the background pool calls (issue #1353).
      bool PassBang(const std::string& to, THREAD thread);
      bool PassData(int value, const std::string& to, THREAD thread);
      bool PassData(float value, const std::string& to, THREAD thread);
      bool PassData(const std::string& value, const std::string& to, THREAD thread);

      // Which thread the caller is physically on, which is not always what its
      // dispatch tag says (issue #690).
      //
      // `THREAD` answers "what should this delivery mean" — T_DSP is "we are
      // mid-traversal, render it now", T_GUI is "set the state and let the
      // block's own traversal render what you caused". A handler runs on
      // whichever thread dispatched it and has no other way to tell the two
      // apart, so it forwards the tag it was given. That is correct for
      // *semantics* and wrong for *thread identity*: the three drains at the
      // top of Calculate — the #225 value queue, the #628 deferred-message
      // scheduler and the #683 file scheduler — all dispatch T_GUI **from the
      // audio callback**. A T_GUI-tagged handler is therefore not necessarily
      // on the control thread, and anything that reads the tag as a thread
      // identity (a mutex, an allocation, a log string, a socket) breaks the
      // audio thread when it is wrong.
      //
      // This is the missing predicate. It returns T_DSP when the calling
      // thread is inside *this* patcher's Calculate(), whatever the tag says,
      // and never downgrades a tag that already says T_DSP. Callers use it to
      // pick a mechanism (lock-free vs. control-thread) while still forwarding
      // the original tag for semantics. Wait-free: one thread_local load.
      THREAD CallingThread(THREAD tag) const;

      // ---- Parameters (issue #1495) ----
      //
      // The current value of each parameter is in a parameterCell (gParam.h),
      // one per name, shared by the .param and ~param objects of that name.

      // What patcher::Parameters and the calls after it answer. All take mtx:
      // control thread, never from under it.
      unsigned int Parameters();
      bool GetParameterInfo(unsigned int index, patcherParameter& info);
      bool SetParameter(const std::string& name, float value);
      bool GetParameter(const std::string& name, float& value);

      // The cell of `name`, made if there is none yet. Called from the objects'
      // SetParent, so under mtx.
      std::shared_ptr<parameterCell> ParameterCell(const std::string& name);

      // `cell` was written on this thread. When that is the thread rendering
      // this patcher, have every object of the cell send it, in this block, and
      // return true. False on any other thread: the next block sends it.
      bool SendParameter(const parameterCell& cell, THREAD thread);

      // Install (or clear, with nullptr) the outgoing-message handler. Returns
      // once no other thread is still inside the handler it replaced (issue
      // #907). Never call from the audio callback: it may wait.
      void SetHandler(oscHandler* handler);
      // Whether there is a queue for what a block sends to the handler (issue
      // #1482): from the first handler on. Diagnostics / tests; any thread.
      bool HasOutgoingQueue() const {
        return outgoingQueue_.load(std::memory_order_acquire) != nullptr;
      }

      // Install (or clear, with nullptr) the host's path resolver (issue
      // #1255) on the file scheduler, or keep it for the scheduler
      // EnsureFileIO builds later. Returns once no other thread is still
      // inside the resolver it replaced. Control thread; never the audio
      // callback, since it may wait.
      void SetPathResolver(pathResolver* resolver, unsigned int timeoutMs);

      // The patcher's deferred-message scheduler (issue #628). Objects reach it
      // through pObject::Scheduler() to arm "send this, but later" from a
      // message handler on any thread; Calculate drains what has come due at
      // the top of every block, right after the #225 value queue.
      messageScheduler* Scheduler() {
        return &scheduler_;
      }

      // The patcher's bridge to the engine's named domain clocks (issue #688).
      // Objects reach it through pObject::Clocks() to bind a clock by name from
      // a message handler on any thread, and the scheduler reads beat positions
      // through it when a deadline was armed on a clock rather than on the
      // block counter. Built with the patcher — the table is a few hundred
      // bytes, so there is nothing to defer. Non-const for the reason
      // Scheduler() is: it is
      // pObject::Clocks()'s destination, not an override of it.
      clockBridge* Clocks() {
        return &clocks_;
      }

      // The patcher's file-I/O scheduler (issue #683), or null until an object
      // that can read or write files has joined. Objects reach it through
      // pObject::FileIO() to ask for a file from a message handler on any
      // thread; Calculate hands out what has finished at the top of every
      // block, right after the deferred-message drain.
      //
      // Non-const to keep it out of pObject::FileIO()'s signature, exactly as
      // Scheduler() sits beside pObject::Scheduler(): the two are a forwarder
      // and its destination, not an override, and letting them collide would
      // put this in clang-tidy's derived-method-shadowing bucket (issue #573).
      fileScheduler* FileIO() {
        return fileIO_.load(std::memory_order_acquire);
      }

      // Build the file scheduler if this patcher does not have one yet, and with
      // `large` its places for whole files (issue #1482).
      // Control thread only, and in practice always under mtx: every
      // pObject::SetParent call site (CreateObjectUnlocked, ParseJSON,
      // ReplaceObjectUnlocked) holds it, which is what makes the check-then-set
      // below safe without one of its own. Built on demand rather than with the
      // patcher, because a patch that uses neither should not pay for them.
      //
      // Named apart from pObject::EnableFileIO (the forwarder objects call) for
      // the same reason FileIO() is non-const: same-name, same-signature would
      // read as an override of something that is not virtual.
      void EnsureFileIO(bool large);

    private:
      // The three owner states (issue #1359). HOST: only the host's patcher
      // holds the graph. SHARED: a sound has it mounted too. SOUND: the host's
      // patcher is gone and the sound will delete the graph.
      enum class Owner : std::uint8_t { HOST, SHARED, SOUND };
      std::atomic<Owner> owner_{Owner::HOST};
      // Live DSP::patcherInsert objects built on this patcher (issue #1409).
      // Guarded by mtx; see AttachInserts and HasRendererUnlocked.
      unsigned int inserts_ = 0;

      // The patchers EndIdleInsertRuns walks (issue #1415): every one with an
      // insert built on it, linked through insertPrev_ / insertNext_, so
      // joining and leaving allocate nothing. AttachInserts adds a patcher
      // when its first insert arrives, and DetachInsert takes it out when the
      // last one goes (the destructor too, for a patcher destroyed before its
      // inserts). insertListBusy_ guards the list as a lock that the audio
      // thread only tries: a control thread spins for it, yielding, for at
      // most one walk; the walk skips a block when it finds it taken.
      static std::atomic<bool> insertListBusy_;
      static patcherImplementation* insertListHead_;
      patcherImplementation* insertPrev_ = nullptr;
      patcherImplementation* insertNext_ = nullptr;
      // Whether an insert processed this patcher since the last walk: every
      // ProcessAsInsert sets it during a block, and EndIdleInsertRuns reads
      // and clears it after the block, on the thread that waited for the
      // block's render workers. That wait orders the two: relaxed is enough.
      std::atomic<bool> insertProcessed_{false};
      // Control thread, under mtx (or in the destructor): join or leave the
      // list, taking insertListBusy_ for it.
      void JoinInsertList();
      void LeaveInsertList();

      // The render claim (issue #1414): who may touch the objects' parameter
      // fields right now, the renderer's blocks or a control thread's
      // SetParams. A renderer (a sound, or a DSP::patcherInsert) is in a *run*
      // from the first block it renders to the first it does not render (the
      // sound is stopped, paused or virtual; the engine rendered a block
      // without processing the insert, issue #1415), and holds kClaimRun for
      // all of it, between blocks too: a block can start at any moment of a
      // run, so a control thread may not write then. It always queues, parameter
      // plans and values alike, and then calls Settle: outside a run that takes
      // kClaimControl and delivers what is queued at once. A block that finds
      // kClaimControl does not wait for it: it renders silence and tries again
      // next block, which can only happen at the very start of a run.
      // kClaimPending, beside kClaimRun, marks something queued during the run:
      // EnterRun clears it before the block's drain, and EndRun drains once more
      // for it, so what is queued as the run ends still lands before the claim is
      // free. A queued value may run any part of the patch, so Settle holds
      // kClaimControl without mtx (issue #1480), and another control thread that
      // finds it marks that pending too: whoever holds the claim looks again
      // before it lets go.
      //
      //   renderer: FREE -> RUN (EnterRun), RUN -> FREE (EndRun), clears PENDING
      //   control:  FREE -> CONTROL -> FREE, clears PENDING;
      //             RUN or CONTROL -> the same|PENDING (no lock)
      //
      // An insert's EndRun comes from EndIdleInsertRuns, on the thread that
      // drives the engine's blocks, between two of them (issue #1415).
      //
      // Mount and AttachInserts reset it to FREE when the patcher had no
      // renderer (LeaveStaleRunUnlocked), so a renderer that went away mid-run
      // (a sound deleted while playing, an insert destroyed before a block
      // ended its run) does not leave the next one in a run it never started.
      static constexpr std::uint8_t kClaimFree = 0;
      static constexpr std::uint8_t kClaimControl = 1;
      static constexpr std::uint8_t kClaimRun = 2;
      static constexpr std::uint8_t kClaimPending = 4;
      std::atomic<std::uint8_t> claim_{kClaimFree};

      // Control thread, under mtx, when a renderer appears on a patcher that
      // had none (Mount, AttachInserts), or Settle finds the run of one that is
      // gone: land the parameters that run still has queued, and free the claim.
      // Nothing outside a run.
      void LeaveStaleRunUnlocked();
      // The same when nothing renders this patcher, and nothing otherwise. Takes
      // mtx, only while the claim is in a run.
      void LeaveStaleRun();

      // Whoever holds the render claim: queued parameter plans, messages that wait for a
      // store, parameters that were set, and queued values, in that order. The first
      // thing in a block.
      void DeliverQueued(const GraphState* g);
      // The second of these.
      void ResumeWaiting(const GraphState& g);
      // Take what the background pool finished for the objects of `g`, outside a
      // block (issue #1576). A block has them all calculate.
      static void TakeResults(const GraphState* g);
      bool HasIdleFiles() const;
      // Whether synth voices may be waiting for what a parameter of this patcher
      // does, and nothing renders it. And whether one was set since it was sent.
      bool ServesIdle() const;
      bool HasNewParameters() const;
      // The same and the finished files, outside a block: on the audio thread for
      // EndRun, on a control thread for Settle.
      void LandOnAudioThread();
      void LandOnControlThread();
      // For whoever took kClaimControl without mtx: land, and give it back.
      void LandAndRelease();

      // Audio thread, at the top of a block, before anything in it reads an
      // object. True when the renderer is (now) in a run and may render;
      // false when a control thread is writing a plan, and the block must
      // render nothing. Never waits.
      bool EnterRun();

      // Kinds of deferred value message carried on the command queue
      // (issue #225). One per PassBang / PassData overload.
      enum class ValueKind : std::uint8_t { Bang, Int, Float, List };

      // Longest target (gReceive) name and list payload that ride the queue
      // inline. Names/values longer than this can't be delivered through the
      // RT-safe path; the control thread logs and drops rather than truncating
      // silently or allocating. Chosen well above any realistic identifier /
      // space-separated value list.
      static constexpr std::size_t kValueNameCap = 64;
      static constexpr std::size_t kValueListCap = 256;
      // Fixed queue depth (messages buffered between two audio blocks). Bounded
      // and allocated once; a queue that is full while a renderer is in a run
      // drops-with-log, never blocks the control thread and never allocates on
      // the audio thread. Outside a run Settle empties it (issue #1573).
      static constexpr std::size_t kValueQueueCapacity = 256;

      // A deferred value delivery. Trivially copyable (POD) so it can ride the
      // lock-free mpmcQueue by value — no heap, so nothing to reclaim. The
      // target receiver is carried by name and re-resolved against the pinned
      // GraphState on the audio thread, which makes delivery inherently safe
      // across a concurrent DeleteObject: a removed receiver is simply absent
      // from the snapshot and the message is dropped.
      struct ValueMsg {
        ValueKind kind;
        bool receiversOnly; // not for a parameter
        messageCause cause; // voiceSource::Cause() of the sender
        int intVal;
        float floatVal;
        char target[kValueNameCap]; // null-terminated gReceive DataName()
        char listVal[kValueListCap]; // null-terminated; List kind only
      };

      // Deliver every queued value message against the pinned snapshot. Audio
      // thread, called after currentBlockGraph_ is stored so value propagation
      // resolves through the snapshot, or a control thread for Settle. Dispatches
      // with T_GUI semantics (set the parameter; the block's own traversal
      // renders it).
      void DeliverPendingValues(const GraphState* g);

      // Find every gReceive named `to` in snapshot g and deliver the value to
      // each one's inlet 0 (issue #1239). Audio thread only (no allocation: `to` is a C-string and
      // the list value is a caller-owned reference). Returns true iff a matching receiver exists.
      // Shared by the deferred drain and the synchronous audio-thread path (gSend fan-out during
      // traversal). `receiversOnly` leaves out a parameter called `to`.
      bool DispatchToReceiver(const GraphState* g, ValueKind kind, const char* to, int intVal,
                              float floatVal, const std::string& listVal, THREAD thread,
                              bool receiversOnly = false);

      // A value that reached the name of `cell` some other way than through an
      // object's inlet: a number (a list of one is one) sets it, a bang has it
      // sent again, any other list is ignored. Any thread; no allocation, no
      // lock.
      static void ApplyToParameter(parameterCell& cell, const voiceMessage& message);
      static void ApplyToParameter(parameterCell& cell, ValueKind kind, int intVal, float floatVal,
                                   const char* listVal, std::size_t listLength);

      // DispatchToReceiver's half for the parameters: set the one called `to`
      // and have its objects send. True iff the patch declares it. Audio thread
      // only.
      bool DispatchToParameter(const GraphState* g, ValueKind kind, const char* to, int intVal,
                               float floatVal, const std::string& listVal, THREAD thread);

      // Control thread. Copies `to` into msg.target, checks whether a matching
      // gReceive exists in this patcher, and if so enqueues msg. A parameter is
      // set at once instead (issue #1495): its cell holds the last value, so
      // nothing has to wait for a block. Returns true iff a matching receiver
      // or parameter exists (so the caller only falls back to OSC when there is
      // genuinely no in-patcher target).
      bool EnqueueValue(ValueMsg& msg, const std::string& to);
      // The same without the log line for a full queue, which it reports.
      enum class Queued : std::uint8_t { NoTarget, Taken, Full };
      Queued QueueValue(ValueMsg& msg, const std::string& to);
      // Whether what this thread sends now comes from the load of the patch.
      bool SendsLoad() const;

      // ---- Live SetParams (issue #234) ----

      // Scalar param writes staged per SetParams call. POD so it rides the
      // lock-free queue by value — nothing to reclaim. `target` is compared
      // (never dereferenced) against the pinned snapshot's object list, its
      // instance tag against the tag of the object found there, before
      // the ops are applied, which makes delivery safe across a concurrent
      // DeleteObject, exactly like the by-name value messages.
      static constexpr std::size_t kParamOpsCap = 8;
      static constexpr std::size_t kParamQueueCapacity = 64;
      struct ParamMsg {
        pObject* target;
        // pObject::InstanceTag() of the target: a plan can outlive it in the
        // queue, and the address may by then be another object's (issue #1426).
        std::uint64_t targetTag;
        int count;
        ParamOp ops[kParamOpsCap];
      };

      // Audio thread, top of Calculate (before the value drain): apply every
      // queued scalar plan whose target is still in the pinned snapshot.
      // Plain/atomic stores only — no allocation, no locks. Also called by
      // EndRun on the audio thread as a run ends, by Settle, and by
      // LeaveStaleRunUnlocked on the control thread, under mtx, to land what a
      // renderer left queued.
      void ApplyPendingParams(const GraphState* g);

      // The stores of one scalar plan. Called by ApplyPendingParams, and by
      // SetObjectParams on the control thread for an object whose parameters
      // are control-side (issue #941). No allocation, no locks.
      static void ApplyParamOps(const ParamOp* ops, int count);

      // SetObjectParams under mtx, for a handle of this patcher. Rebuilt: a new
      // object was published. Applied: only numbers, and they are in place.
      // Queued and Full: the plan is in paramQueue_ and the caller calls Settle()
      // without mtx, or it is not, because there is no room.
      enum class ParamsDone : std::uint8_t { Rebuilt, Applied, Queued, Full };
      ParamsDone SetParamsUnlocked(YSE::pHandle* handle, const std::string& args);

      // Whether anything can render this patcher (issue #1409): a sound has
      // mounted it, or a DSP::patcherInsert is built on it. While neither
      // holds, no Calculate can run, so a run in claim_ is one a renderer left
      // behind. Caller holds mtx, which Mount, AttachInserts and DetachInsert
      // take: a renderer cannot appear between this check and the stores that
      // follow it. The acquire load of owner_ also orders the
      // stores after a sound's last block, which ReleaseFromSound follows.
      bool HasRendererUnlocked() const;

      // Structural re-parse: build a replacement object with the new params
      // off the live path, transfer identity (storage ID, GUI properties, the
      // pHandle), rewire surviving pin indices, publish, and retire the old
      // object through the epoch reclaimer. Caller holds mtx.
      //
      // With `state`, the replacement is also given that saved state, after
      // its parent and graph ids and before any cord or publish — where a load
      // restores it (issue #1350). A RestoreState that throws retires the
      // replacement and rethrows, with the old object untouched. False when
      // the type cannot be rebuilt at all (logged; nothing changed).
      bool ReplaceObjectUnlocked(YSE::pHandle* handle, const std::string& args,
                                 const nlohmann::json* state = nullptr);

      // The last pass of a load (issue #547): tell every object this ParseJSON
      // created that the patch it is in has finished loading. Called by
      // ParseJSON after the parsed graph has been published and after mtx has
      // been released. See the definition for why it is the last thing a load
      // does, why it is outside the lock, and why `CreateObject` has no
      // counterpart.
      void LoadbangObjects(const std::vector<pObject*>& loaded);

      // Undo a ParseJSON that threw part-way through its build (issue #938):
      // remove every object in `created` from the patcher again, unpublished,
      // so the patcher is left exactly as it was before the load. Caller holds
      // mtx and has not published any of them.
      void DiscardLoadedUnlocked(const std::vector<pHandle*>& created);

      // ParseJSON's build: create, nest and wire every record of `j` under
      // mtx, then publish once. Appends each object it created to `loaded`
      // for the loadbang pass. On a throw it has already rolled the objects
      // back (DiscardLoadedUnlocked) and left `loaded` empty. Adds every saved
      // cord that did not come back to `droppedCords`. `from` is what `j` was
      // parsed from in the copy of a synth voice, else null.
      void BuildParsedGraph(nlohmann::json& j, std::vector<pObject*>& loaded,
                            unsigned int& droppedCords, const voiceDefinition* from = nullptr);

      // Pass one of teardown (issue #758): tell every object in this patcher
      // that it is about to go away, while the patch is still whole. Called by
      // Clear() before it takes mtx and starts unwiring. See the definition for
      // the three orderings that make it correct — before any unwiring, outside
      // mtx, and with a T_GUI tag.
      void TeardownObjects();

      // Unlocked cores of CreateObject / Connect: do the structural mutation
      // assuming mtx is already held and publish nothing. The public wrappers
      // lock and publish once; ParseJSON drives these directly so an entire
      // parsed graph is built under one lock and swapped in with a single
      // publish (this is why no per-op re-entrancy flag is needed — issue #228).
      // `storageID` is the number to give it, or -1 for a free one.
      pHandle* CreateObjectUnlocked(const std::string& type, const std::string& args,
                                    int storageID = -1);
      // A new, unparented object of `type`, or null for an unknown type. The
      // audio I/O objects (~dac, ~adc, ~ezdac, ~ezadc) are built with the
      // patcher's channel count; every other type comes from the registry.
      // Shared by CreateObjectUnlocked and ReplaceObjectUnlocked, so a live
      // re-parse of a ~dac keeps that count (issue #1043). Caller holds mtx.
      pObject* NewObjectUnlocked(const std::string& type);
      // CR_OK when the cord is drawn, else the reason it was refused (also
      // logged).
      YSE::CONNECT_RESULT ConnectUnlocked(pHandle* from, int outlet, pHandle* to, int inlet);

      // The signal-loop check (issue #1038), caller holds mtx. Fills `path`
      // with a chain of signal cords from `from` to `to` (both ends included)
      // and returns true when one exists, so a new cord to -> from would close
      // a loop. Only sample-carrying cords count: link cords and control
      // cords are not dependencies.
      static bool SignalPathUnlocked(pObject* from, pObject* to, std::vector<pObject*>& path);

      // Connect / Disconnect guard (issue #934), caller holds mtx: CR_OK, or,
      // with a log naming `what`, CR_INVALID_HANDLE when a handle is null and
      // CR_FOREIGN_HANDLE when its object belongs to another patcher.
      YSE::CONNECT_RESULT AcceptsHandlesUnlocked(pHandle* from, pHandle* to,
                                                 const char* what) const;

      // ---- Subpatcher boundary resolution (issues #545, #764), caller holds mtx ----
      //
      // A subpatcher object carries no pins, so an edge to or from one is
      // always really an edge to or from the boundary object that stands for
      // the pin — `.inlet` / `.outlet` for a message pin, `~inlet` / `~outlet`
      // for a signal one. Connect and Disconnect resolve the façade *before*
      // touching any wiring, so everything downstream of them — the graph
      // compiler, DumpJSON, UnwireFromPeers, the reclaimer — only ever sees
      // ordinary edges between ordinary objects and needs to know nothing about
      // subpatchers.
      //
      // Adding the audio-rate pair changed nothing below the resolution: a
      // signal boundary cord compiles to a plain DSP edge, `IsDSPStartPoint`
      // and `HasActiveDSPConnection` place the boundary objects in the
      // traversal with no help, and BuildGraph needed no change at all.

      static bool IsSubpatcher(pObject* obj);
      // A `~pfft` (issue #1041): a container whose contents it renders itself,
      // once per spectral frame, on buffers of bins.
      static bool IsSpectralHost(const pObject* obj);
      // A `~poly` (issue #1040): a container whose contents are the
      // definition of its voices. They do not run; the copies the patcher
      // makes of them (SyncPolyVoicesUnlocked) do.
      static bool IsPolyHost(const pObject* obj);
      // The root of one voice of a ~poly (a polyVoice): what a copy's
      // containment ends at.
      static bool IsVoiceRoot(const pObject* obj);
      // What SetContainer accepts as a container: a `patcher`, a `~pfft` or a
      // `~poly`.
      static bool IsContainer(pObject* obj);
      // The ~poly whose contents (at any depth) hold `obj`, or null: `obj` is
      // part of a voice definition and does not run (issue #1040). Null for a
      // voice's copies, whose containment ends at their voice root. Control
      // thread, under mtx.
      static pObject* PolyTemplateOf(const pObject* obj);
      // The domain `obj` renders in (issues #1041, #1040): the nearest
      // enclosing ~pfft, ~poly or voice root, or null for the top level's
      // blocks. Under mtx.
      static pObject* DomainOf(const pObject* obj);
      // Whether putting `obj` inside `container` would nest a ~poly inside a
      // ~poly or a ~pfft, which is refused: a voice is copied with
      // everything in it, and a copy's own voices are not made. Under mtx.
      bool PolyNestingRefused(pObject* obj, pObject* container) const;
      // The nearest `~pfft` enclosing `obj`, or null when it runs in the top
      // level's blocks (issue #1041). Control thread, under mtx (it walks the
      // containment annotation).
      static pObject* SpectralDomainOf(const pObject* obj);
      // Whether putting `obj` inside `container` would make the containment
      // graph cyclic — i.e. whether `obj` is `container` or one of its
      // ancestors. Both the live edit and the loader ask, because both can be
      // handed a bad pairing and the consequence is the same: CollectSubtree's
      // walk would never terminate. Caller holds mtx.
      static bool ContainmentWouldCycle(pObject* obj, pObject* container);
      // Which end of a subpatcher's boundary a lookup is about. Deliberately a
      // *side* rather than an object type, because since issue #764 each side
      // has two object types — the control-rate `.inlet` / `.outlet` and the
      // audio-rate `~inlet` / `~outlet` — sharing one index space. They have to
      // share it: a subpatcher has one set of inlet pins, numbered by the
      // parent, and "inlet 2" is a single pin whose *rate* is a property of
      // what sits behind it, not a second numbering. Two index spaces would
      // leave `Connect(source, 0, sub, 2)` ambiguous and `SubpatcherInlets`
      // unanswerable.
      enum class BoundarySide { INLETS, OUTLETS };
      // The index a boundary object claims, or -1 when `obj` is not a boundary
      // object of that side. The one place the four boundary types are mapped
      // to their `Index()`, so the two lookups below cannot come to disagree
      // about which types belong to which side.
      static int BoundaryIndexOf(pObject* obj, BoundarySide side);
      // The boundary object claiming `index` on that side among the direct
      // contents of `container`, or null. Linear over the object set, which is
      // the right cost here: it runs on the control thread beside a full graph
      // rebuild that is linear anyway, and re-deriving the boundary from the
      // objects each time is what makes it impossible for a cached boundary
      // table to go stale behind a create, a delete or a re-parse.
      pObject* BoundaryChild(pObject* container, BoundarySide side, int index) const;
      // One past the highest index claimed on that side among `container`'s
      // contents; 0 when it has none.
      int BoundaryPinCount(pObject* container, BoundarySide side) const;
      // Rewrite (obj, pin) from a subpatcher façade to the boundary object that
      // carries the pin, leaving anything else alone. False means the façade
      // has no such boundary object, and the caller must not wire anything.
      bool ResolveInletPin(pObject*& obj, int& pin) const;
      bool ResolveOutletPin(pObject*& obj, int& pin) const;
      // Every handle in the containment subtree rooted at `root`, `root`
      // included, deepest-last. Iterative rather than recursive: the depth is
      // whatever a patch author wrote, and SetObjectContainer's cycle check is
      // what keeps this terminating.
      void CollectSubtree(YSE::pHandle* root, std::vector<YSE::pHandle*>& out) const;

      // Compile the current object wiring into a fresh immutable GraphState.
      // Control-thread only (allocates). See graphState.h.
      GraphState* BuildGraph();
      // Fill g.renderOrder from g.startPoints and the live signal wiring
      // (issue #1185), and each ~pfft's g.spectral render from the start
      // points and cords of its subpatch (issue #1041). `domains` maps every
      // object to SpectralDomainOf(). Part of BuildGraph; control-thread only
      // (allocates).
      static void BuildRenderOrder(GraphState& g,
                                   const std::unordered_map<const pObject*, pObject*>& domains);
      // Cut a ~pfft subpatch's compiled render into stages around its
      // frame-wide objects and carry the cords that skip a stage (issue
      // #1280); see GraphState::spectralDomain. `follows` is the walk's cord
      // test. Part of BuildRenderOrder; control-thread only (allocates).
      static void BuildSpectralStages(
          GraphState& g, GraphState::spectralDomain& d,
          const std::function<bool(const pObject*, const PATCHER::inlet*)>& follows);
      // Fill the render steps' and ~dacs' slices of GraphState::muteChain
      // (issue #1137). Under mtx.
      static void BuildMuteChains(GraphState& g);
      // Every object in `host`'s containment subtree, `host` excluded,
      // breadth-first and in storage-ID order within each container. Under
      // mtx.
      void CollectTemplate(pObject* host, std::vector<pObject*>& out) const;
      // Every voice copy of every ~poly, voice by voice, appended to `out`.
      // Under mtx.
      void CollectVoiceObjects(std::vector<pObject*>& out) const;
      // Stamp lifetime-stable graph ids on a newly added object's inlets/outlets.
      // Pulls a recycled id from the free-list before bumping the counter so a
      // continuously edited patcher reuses the ids of its deleted objects (issue
      // #364). Caller holds mtx; takes reclaimMtx_ for the free-list access.
      void AssignGraphIds(pObject* obj);
      // Return a freed object's inlet/outlet graph ids to the free-list, but only
      // if they belong to the current id generation — ids from a compacted-away
      // numbering (issue #355) are dropped (issue #364). Caller holds reclaimMtx_.
      void RecycleObjectIds(pObject* obj, std::uint64_t idGen);
      // Recompact the inlet/outlet id space when no live object remains. A
      // graph id is fixed for a live object's lifetime (the audio thread reads
      // it unsynchronised to index the pinned snapshot), so ids can only be
      // reclaimed when there is nothing live to re-stamp — an empty object set
      // is exactly that case. Restarting the counters at 0 then bounds each
      // GraphState's id-indexed tables by the peak simultaneous object count
      // instead of the lifetime creation count (issue #355). Also bumps the id
      // generation and drops the free-list, so ids from the old numbering are not
      // recycled into the reset space (issue #364). Caller holds mtx.
      void CompactGraphIdsIfEmpty();
      // The storage ID a newly created object should carry (issue #730): the
      // smallest non-negative number no live object in this patcher holds.
      //
      // Not a counter. A counter is what #730 left behind, and it only ever
      // advanced, because the storage ID was also the impersonation guard the
      // message and file schedulers compared and reusing it would have let a
      // dead object's deferred message land on a live one. #733 moved that job
      // to pObject::InstanceTag, which frees this number to be nothing but a
      // storage key — and a storage key only has to be unique among the objects
      // that are actually stored. Recomputing it from the live set keeps a
      // patcher's numbering as small as the patch (a patcher that churns
      // objects for hours still writes single digits) *and* keeps it
      // deterministic, which a free-list could not: this patcher's free-list is
      // refilled by the background reclaimer, so whether a freed number were
      // available at the next create would depend on thread timing, and two
      // identically-built patchers could serialise differently — the exact
      // regression #730 was filed for.
      //
      // O(live objects) per create, on the control thread, next to a `new` and
      // a full graph rebuild. Caller holds mtx.
      int ClaimStorageID() const;
      // Build the next GraphState, publish it with one atomic swap, retire the
      // previous one, and schedule background reclamation. Brings every
      // ~poly's voices in line with its contents first (issue #1040), then the
      // parameters with their objects (issue #1495), and puts every new .r and
      // parameter on the named bus after the swap (issue #1512). `edit`: the host
      // changed the structure, so the voices made from this patcher want new
      // copies (issue #1480). A message that asked for the rebuild reaches the
      // copies itself.
      void RebuildAndPublish(bool edit = true);

      // ---- Parameters (issue #1495), all under mtx ----
      struct parameterEntry {
        std::shared_ptr<parameterCell> cell;
        // The place of the name on the bus; 0 before the publish that first
        // holds an object of it.
        INTERNAL::SubHandle bus = 0;
        // An object in the patch has the name.
        bool used = false;
      };
      // By name.
      std::map<std::string, parameterEntry> parameters_;
      // What the host lists: the declared ones, in storage-ID order.
      std::vector<patcherParameter> parameterList_;
      // Bring the cells and the list in line with the objects: the first object
      // in storage-ID order that declares a name decides. Part of
      // RebuildAndPublish, before the graph is published, so a block never finds
      // an object whose cell is behind it.
      void SyncParameters();
      // After the publish, for the reason a .r joins then (issue #1512): put
      // every new name on the named bus, and take the names nobody has any more
      // off it and forget them. A delivery only writes the cell, and the
      // subscription holds a share of that, so it needs no pin.
      void SyncParameterBus();
      void SubscribeParameter(const std::string& name, parameterEntry& entry);
      static void UnsubscribeParameter(parameterEntry& entry);
      // JoinSession for this patcher.
      void RejoinBus();

      // ---- Epoch reclamation on the background pool (issue #227) ----
      //
      // A retired GraphState (or object removed by Delete/Clear, or shared store
      // left by a rename, issue #1427) can still be referenced by an audio block
      // in flight, so it must be freed neither on the audio thread nor on the
      // control thread the instant it is retired. Instead it is parked, tagged
      // with the block count at retirement, and freed on the background pool
      // once no block can still hold it: either none is in flight (renderScope,
      // issue #1426), or the audio thread has advanced two blocks past that
      // epoch. Both are proven in the .cpp. The audio thread never allocates,
      // frees, or waits for this.
      //
      // A pass that has to leave something behind, because a block is in flight
      // or a control-side pin is held, does not poll for it. It sets
      // reclaimWaiting_, and the end of that block or of the last pin asks for
      // the next pass (WakeReclaim). So what the last edit retired goes shortly
      // after it, whether or not anything renders the patcher, with no further
      // edit: a deleted `.midiout` gives its port back (issue #1426).
      struct reclaimJob : INTERNAL::threadPoolJob {
        patcherImplementation* owner = nullptr;
        void run() override {
          owner->RunReclaimPass();
        }
      };

      // Brackets every read the audio thread makes of a published snapshot: a
      // block (Process, Calculate) and the drain in EndRun. Open it before
      // loading active_, with a seq_cst load. Counted, because Process wraps
      // Calculate. Wait-free: two atomic operations and a load.
      class renderScope {
      public:
        explicit renderScope(patcherImplementation& owner) : owner_(owner) {
          owner_.rendering_.fetch_add(1, std::memory_order_seq_cst);
        }
        ~renderScope() {
          if (owner_.rendering_.fetch_sub(1, std::memory_order_seq_cst) == 1) owner_.WakeReclaim();
        }
        renderScope(const renderScope&) = delete;
        renderScope& operator=(const renderScope&) = delete;
        renderScope(renderScope&&) = delete;
        renderScope& operator=(renderScope&&) = delete;

      private:
        patcherImplementation& owner_;
      };

      // Free every retired item no block or pin can still reach; returns true
      // if any retired items are still pending. Frees graphs
      // before objects — a graph holds inlet* into the objects, and an object is
      // always tagged at an epoch >= the graph that last referenced it, so any
      // graph still pointing into an object freed here is freed in the same pass.
      // Caller holds reclaimMtx_.
      bool ReclaimElapsed();
      // Background-pool body: free what is safe now, and leave reclaimWaiting_
      // set when something remains.
      void RunReclaimPass();
      // Any thread, the audio callback included: ask for a reclaim pass on the
      // background pool, unless one is already queued or the patcher is being
      // torn down. Wait-free.
      void ScheduleReclaim();
      // The end of a block or of the last pin: ask for a pass if the previous
      // one left something behind. Any thread; wait-free.
      void WakeReclaim();
      // Drop one control-side pin, and wake the reclaimer if it was the last.
      // The last one out of a patcher ReleaseFromSound left to it queues that
      // patcher for DeleteUnpinned. Any thread; lock-free.
      void ReleasePin();
      // The first half of the destructor, which ReleaseFromSound runs early: off
      // the engine's lists, no more background passes, the patch emptied and off
      // the buses, its timers stopped for good. No send and no tick can start in
      // the patcher after it, so once no pin is held, none will be. False when
      // emptying it threw; the destructor then tries again.
      bool BeginTeardown();
      // Leave the delete to the last pin; false when none is held. True: the
      // caller no longer has the patcher.
      bool LeaveToLastPin();
      // Any thread, lock-free: this patcher goes to the pool. It may be deleted
      // before this returns.
      void QueueDelete();
      // Unconditionally free everything retired plus the active graph. Called
      // from the destructor, where the audio thread is already stopped.
      void FreeAllRetired();

      std::mutex mtx;
      std::map<pHandle*, pObject*> objects;
      // See StateIdsByRankUnlocked. Read and written under mtx only.
      bool stateIdsByRank_ = true;
      // Outgoing-message handler (issue #907). Atomic because it is read on
      // whichever non-audio thread emits an unmatched send — the host's, or the
      // `.metro` timer worker's, the background pool draining render-path
      // sends — while the host may install or clear it from another. Each
      // dispatch loads it once, inside SendToHandler. The audio thread loads it
      // too, never to call it: only to tell whether a render-path send is worth
      // queueing (issue #1353).
      std::atomic<oscHandler*> oscHandle{nullptr};
      // Dispatches currently between their load of oscHandle and the return of
      // the handler call — what SetHandler's grace period waits on.
      std::atomic<unsigned int> oscInFlight_{0};
      // Deliver an unmatched message to oscHandle, if one is installed; false
      // when none is. Control / timer threads and the background pool, never
      // the audio callback.
      template <typename F> bool SendToHandler(F&& send);

      // Published topology snapshot the audio thread reads (issue #226), and
      // control-thread sends read under a pin (issue #963). Only the control
      // thread writes it, under mtx.
      std::atomic<const GraphState*> active_{nullptr};
      // It has resultPollers (issue #1576).
      std::atomic<bool> takesResults_{false};
      // See ResumeSoon().
      std::atomic<bool> resumes_{false};
      // See SetDspOn().
      std::atomic<bool> dspOn_{true};
      // The switch as the previous block read it; the audio thread only.
      // DspTimeMs restarts when it goes from off to on (issue #1172).
      bool dspWasOn_ = true;
      // See DspTimeMs() and RenderLoad(). The audio thread writes both.
      std::atomic<double> dspTimeMs_{0.0};
      std::atomic<float> renderLoad_{0.f};
      // Snapshot pinned for the duration of the block being rendered. Written
      // by the audio thread at the start/end of Calculate, and read only from
      // inside that frame (graphReadScope and the T_DSP dispatch in
      // PassBang/PassData both check the thread first — issue #962).
      std::atomic<const GraphState*> currentBlockGraph_{nullptr};
      // Monotonic count of rendered blocks; the reclaimer reads it (acquire) to
      // tell when the audio thread has advanced past a retired snapshot.
      std::atomic<std::uint64_t> audioBlock_{0};
      // Open renderScopes. Zero means the audio thread is reading no snapshot.
      std::atomic<unsigned int> rendering_{0};

      // Domain-clock bindings (issue #688). Declared before the scheduler on
      // purpose, for the same reason audioBlock_ is: the scheduler holds a
      // pointer to it and must be constructed after and destroyed before it.
      clockBridge clocks_;

      // Deferred-message pending set (issue #628). Declared after audioBlock_
      // on purpose: the scheduler holds a reference to it as its block clock,
      // so it must be constructed after and destroyed before the counter.
      messageScheduler scheduler_{audioBlock_, &clocks_};

      // File-request table (issue #683), built on demand by EnableFileIO and
      // owned until the patcher dies. Published atomically because Calculate
      // reads it on the audio thread while the control thread may be adding the
      // first file-capable object; once non-null it never changes again.
      std::atomic<fileScheduler*> fileIO_{nullptr};
      // The host's path resolver and its timeout (issue #1255), kept here so a
      // scheduler EnsureFileIO builds after SetPathResolver still gets them.
      // Under mtx, like EnsureFileIO itself.
      pathResolver* pathResolver_ = nullptr;
      unsigned int resolveTimeoutMs_ = 0;

      // A deleted object awaiting reclamation. `epoch` is the block count at
      // retirement (the +2 grace is measured from it). `idGen` is the id-space
      // generation the object's inlet/outlet graph ids belong to (issue #364):
      // the reclaimer returns those ids to the free-list only when it still
      // matches the current generation, so ids from a numbering that was
      // compacted away (issue #355) are dropped rather than reused.
      struct RetiredObject {
        pObject* object;
        std::uint64_t epoch;
        std::uint64_t idGen;
      };

      // Retired snapshots / deleted objects awaiting reclamation, tagged with
      // the block count at retirement. Produced by the control thread and drained
      // by the background pool, so guarded by reclaimMtx_ (never taken on the
      // audio thread). reclaimMtx_ is an inner lock: an edit already holding mtx
      // may take it, but the background reclaimer takes only reclaimMtx_.
      std::mutex reclaimMtx_;
      std::vector<std::pair<const GraphState*, std::uint64_t>> retiredGraphs_;
      std::vector<RetiredObject> retiredObjects_;
      // Shared stores an object was re-anchored away from (issue #1427). The
      // last reference need not be this one: another object may share it.
      // Pushed with the block count read under reclaimMtx_, so in the order of
      // that count: ReclaimElapsed stops at the first that has to stay.
      std::vector<std::pair<std::shared_ptr<const void>, std::uint64_t>> retiredStores_;

      // ---- Voices of the ~poly objects (issue #1040) ----
      //
      // A ~poly's voices are copies of the objects inside it: made here, owned
      // here, in no handle and no save. They join the one id space and the one
      // GraphState like any object, as domains of their own
      // (GraphState::polyDomain), so an edit stays one atomic publish and a
      // removed voice goes through the same reclaimer as a deleted object.
      struct polyInstance {
        // The dPoly.
        pObject* host = nullptr;
        // What the voices were copied from: the template's types, parameters,
        // containment and cords. Rebuilt when it changes; a new voice count
        // only adds or removes voices at the end (issue #1294).
        std::string fingerprint;
        // The id generation the copies' graph ids belong to (issue #364).
        std::uint64_t idGen = 0;
        // Per voice: its polyVoice root, and its copies in template order.
        std::vector<pObject*> roots;
        std::vector<std::vector<pObject*>> copies;
      };
      std::vector<polyInstance> polyInstances_;
      // The copies the last sync made: their .r objects join the named bus after
      // the publish, and ParseJSON's loadbang pass runs over them.
      std::vector<pObject*> createdVoiceObjects_;
      // Make, keep or retire voices so every ~poly has a copy of its current
      // contents per voice. Retired copies are unwired and appended to
      // `retiring` (epoch unset): RebuildAndPublish tags them after the
      // publish that drops them. Caller holds mtx.
      void SyncPolyVoicesUnlocked(std::vector<RetiredObject>& retiring);
      // The voices of one ~poly, copied from `tmpl`, after the ones `inst`
      // has, up to `voices`. Caller holds mtx.
      void BuildPolyInstanceUnlocked(polyInstance& inst, const std::vector<pObject*>& tmpl,
                                     int voices);
      static void RetirePolyInstance(polyInstance& inst, std::vector<RetiredObject>& retiring);
      // Retires the voices of `inst` from `voices` on (issue #1294).
      static void TrimPolyInstance(polyInstance& inst, std::size_t voices,
                                   std::vector<RetiredObject>& retiring);

      // The reclaim pass. reclaimRequested_ is set by a request and cleared as
      // a pass starts, so a request that lands while one runs queues another
      // rather than being lost. reclaimWaiting_ is set by a pass that left
      // something behind and taken by WakeReclaim.
      reclaimJob reclaimJob_;
      std::atomic<bool> reclaimRequested_{false};
      std::atomic<bool> reclaimWaiting_{false};

      // The signal-bus sync (issue #1136, see RequestSignalBusSync). The flag is
      // set by a request and cleared by the job before it takes mtx, so a
      // request that lands while the job runs queues it again rather than being
      // lost; joined by the destructor with the reclaim job.
      struct signalBusJob : INTERNAL::threadPoolJob {
        patcherImplementation* owner = nullptr;
        void run() override {
          owner->RunSignalBusSync();
        }
      };
      void RunSignalBusSync();
      signalBusJob signalBusJob_;
      std::atomic<bool> signalBusSyncRequested_{false};

      // ---- Render-path sends to the host (issue #1353) ----
      //
      // A .s that fires while the patch renders and finds no .r cannot call
      // the send handler there: the handler allocates, and so does the C
      // bridge. It is put in this fixed-size queue instead and handed to the
      // handler on the background pool, in order, shortly after the block.
      // Audio thread: QueueOutgoing, a lock-free push and a coalesced
      // wait-free job request. A full queue, an over-long name or list drops
      // the message and counts it; the drain logs the count.
      static constexpr std::size_t kOutgoingQueueCapacity = 256;
      struct outgoingJob : INTERNAL::threadPoolJob {
        patcherImplementation* owner = nullptr;
        void run() override {
          owner->RunOutgoingDrain();
        }
      };
      // Audio thread. True when the message was queued for the handler; false
      // when none is installed, or the message was dropped.
      bool QueueOutgoing(ValueKind kind, const char* to, std::size_t toLength, int intVal,
                         float floatVal, const std::string& listVal);
      // Background pool. Hands every queued message to the handler, then logs
      // the messages dropped since the last drain.
      void RunOutgoingDrain();
      // Made with the first handler, so a patcher without one, such as the copy
      // of a synth voice, does not have it (issue #1482). It stays until the
      // patcher goes.
      std::atomic<YSE::mpmcQueue<ValueMsg>*> outgoingQueue_{nullptr};
      outgoingJob outgoingJob_;
      std::atomic<bool> outgoingRequested_{false};
      // Dropped by QueueOutgoing, all time. The drain reads it and reports the
      // difference from outgoingReported_ (background pool only).
      std::atomic<std::uint64_t> outgoingDropped_{0};
      std::uint64_t outgoingReported_ = 0;
      // Set once at teardown to stop scheduling reclaim passes so the
      // destructor's joins terminate. Read on any thread.
      std::atomic<bool> shuttingDown_{false};
      // BeginTeardown has run. Only the thread that is to delete the patcher
      // reads or writes it.
      bool tornDown_ = false;
      // The low half counts held objectPins (issue #961) and control-thread
      // graphReadScopes (issue #963). Non-zero there keeps ReclaimElapsed from
      // freeing anything retired; read on the background pool. The high half
      // counts threads still inside ReleasePin, which touch the patcher after
      // their pin is gone: the destructor waits for both halves. The top bit is
      // ReleaseFromSound's mark that nobody owns the patcher any more (issue
      // #1513). The ReleasePin that leaves only the mark takes it off in the same
      // step and queues the delete, so that happens once.
      static constexpr std::uint64_t kPinMask = 0xffffffffu;
      static constexpr std::uint64_t kPinLeaving = kPinMask + 1;
      static constexpr std::uint64_t kPinLastDeletes = std::uint64_t{1} << 63;
      std::atomic<std::uint64_t> objectPins_{0};
      // The patchers waiting for DeleteUnpinned, linked through nextUnpinned_ so
      // that joining allocates nothing.
      static std::atomic<patcherImplementation*> unpinnedHead_;
      patcherImplementation* nextUnpinned_ = nullptr;
      // See BusHold(). acquire() is an objectPin's constructor, release() its
      // destructor: neither waits.
      struct busHold final : INTERNAL::BusDeliveryHold {
        patcherImplementation* owner = nullptr;
        void acquire() override {
          owner->objectPins_.fetch_add(1, std::memory_order_seq_cst);
        }
        void release() override {
          owner->ReleasePin();
        }
      };
      busHold busHold_;
      // Per-patcher dense id counters for inlets / outlets. An id is fixed for a
      // live object's lifetime (the audio thread reads it unsynchronised to
      // index the pinned snapshot), so ids are never re-stamped while an object
      // is live. The counters are recompacted to 0 only when the patcher holds
      // no live object (Clear / delete-all), which bounds each GraphState's
      // id-indexed tables by the peak simultaneous object count rather than the
      // lifetime creation count (issue #355).
      int nextInletId_ = 0;
      int nextOutletId_ = 0;

      // Free-list of retired inlet / outlet graph ids (issue #364). The
      // background reclaimer pushes a deleted object's ids here at the moment it
      // frees the object — the point no live or retired snapshot can still index
      // them — and AssignGraphIds pulls from here before bumping the counters. A
      // continuously edited patcher that never goes empty (so #355's compaction
      // never fires) thus reuses the id range of its deleted objects instead of
      // growing it with the lifetime create count. Guarded by reclaimMtx_ and
      // never touched on the audio thread; consumed under mtx -> reclaimMtx_.
      std::vector<int> freeInletIds_;
      std::vector<int> freeOutletIds_;
      // Generation of the current id numbering. Bumped by CompactGraphIdsIfEmpty
      // every time the counters reset, so ids stamped before a reset carry a
      // stale generation and are dropped rather than recycled (see RetiredObject
      // and RecycleObjectIds). Guarded by reclaimMtx_.
      std::uint64_t idGeneration_ = 0;

      // Lock-free command queue for deferred value delivery (issue #225).
      // Producers: control/GUI threads (PassBang / PassData). Consumer: whoever
      // holds the render claim, the audio thread in Calculate or a control
      // thread in Settle. mpmcQueue is a superset of SPSC, so
      // concurrent producers are safe too.
      YSE::mpmcQueue<ValueMsg> valueQueue_{kValueQueueCapacity};
      // Deferred scalar param plans (issue #234). Producers: control threads
      // in SetObjectParams. Consumer: as above, in ApplyPendingParams.
      YSE::mpmcQueue<ParamMsg> paramQueue_{kParamQueueCapacity};
      // Scratch buffer of whoever holds the render claim, for delivering List
      // payloads. Reserved to kValueListCap in the ctor so assigning any inline
      // list value reuses this buffer instead of allocating on the audio thread,
      // while still handing inlet::SetList the const std::string& it expects.
      std::string listScratch_;

      // The "patcher_<N>" identifier this patcher was born with. Kept so that
      // SetName("") can hand it back (issue #896); declared before patcherName,
      // which is initialised from it.
      const std::string autoName_;
      // Bus-prefix for inner gSend/gReceive routing (issue #122). Defaulted
      // to autoName_ in the ctor; mutated by SetName().
      std::string patcherName;
      // See BusOrigin(). Set once in the ctor.
      const std::uint64_t busOrigin_;
      // See Voices(). It has the holder of the process-wide names every object
      // here uses (issue #1459), so it outlives the objects and the file tasks:
      // the destructor frees both.
      const std::shared_ptr<voiceSource> voices_;
      // Only in a copy: see Note(). And a number no other copy has.
      const std::unique_ptr<voiceNote> note_;
      const std::uint64_t copyNumber_ = 0;
      // Only in a copy: its objects by the InstanceTag() of the original (issue
      // #1480). Under mtx. The host cannot edit a copy, so only Clear() takes a
      // handle away.
      std::unordered_map<std::uint64_t, pHandle*> byInstance_;

      // Audio thread, at the top of a block: hand the note to every .voicectl
      // and .voice.
      void DeliverNote(const GraphState& g);

      std::string GetRecieveObjectsAsString();
      void LogNoTarget(const std::string& to);
    };

  } // namespace PATCHER
} // namespace YSE
