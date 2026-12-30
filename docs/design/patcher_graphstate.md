# Patcher `GraphState`: swappable topology + atomic publish

Status: **design gate, pre-implementation**. Tracking issue:
[#226][gh-226]. Parent epic: [#189 — make the patcher graph wait-free on
the audio thread][gh-189].

This document is the settled decision for issue [#226][gh-226]. Per the
epic, the mechanism must be agreed *before* implementation code lands. It
fixes the record for the sub-issues that follow — [#225][gh-225] (SPSC
value-command queue), [#227][gh-227] (safe reclamation), [#228][gh-228]
(off-thread parse/dump/clear/rename), [#229][gh-229] (TSan/ASan stress
gate) — so they treat the graph-ownership model here as a fixed contract.

This follows the design-issue-first pattern proven by
[docs/design/synth_core.md][doc-synth] ([#151][gh-151]) and
[docs/design/live_coding_dsl.md][doc-dsl] ([#120][gh-120]).

> **User-facing pages.** The model as a host or object author meets it —
> which thread runs what, what the start of a block drains, what the host
> may call from where — is in the manual's
> [Real-time model][doc-realtime] page; the C API side is
> [Embedding through the C API][doc-capi]. This document stays the design
> record: why the mechanism is shaped the way it is.

## Table of contents

1. [The bug](#the-bug)
2. [Goal](#goal)
3. [Decision summary](#decision-summary)
4. [Mechanism: stable objects + swappable topology](#mechanism-stable-objects--swappable-topology)
5. [`GraphState` contents](#graphstate-contents)
6. [The send path: pinned graph + stable id](#the-send-path-pinned-graph--stable-id)
7. [Why not the alternatives](#why-not-the-alternatives)
8. [Memory ordering](#memory-ordering)
9. [Structural edits: build and swap](#structural-edits-build-and-swap)
10. [Reclamation handoff](#reclamation-handoff)
11. [Scope of #226](#scope-of-226)
12. [Open dependencies](#open-dependencies)

## The bug

Two contradictory synchronization regimes meet in
[`patcherImplementation.cpp`][src-patcher]. `Calculate` takes `mtx` on the
audio thread every block ([`patcherImplementation.cpp:65`][src-calc]),
while every structural edit — `CreateObject`, `DeleteObject`, `Connect`,
`Disconnect`, `ParseJSON` — mutates, under the same mutex, exactly the
state the callback walks. Live-editing a playing patcher blocks the audio
callback for the whole edit. That is the RT violation.

The reason the mutex is *needed* is that the connection topology lives
**inside the objects**:

- [`outlet::connections`][src-outlet-h] — `std::vector<inlet*>`, the
  fan-out targets an outlet pushes to.
- [`inlet::dspConnection` and `inlet::connections`][src-inlet-h] — the
  single DSP input and the reverse control-edge list.

`Connect`/`Disconnect` `push_back`/`erase` on those vectors in place
([`outlet.cpp:53-66`][src-outlet-connect], [`inlet.cpp:110-138`][src-inlet-connect]),
so a reallocation can move the very array the audio thread is iterating in
[`outlet::SendBuffer`][src-sendbuffer]. The mutex is papering over a
data-ownership problem.

## Goal

`Calculate` reads the graph through a single `std::atomic<GraphState*>`
load — **no mutex**. Structural edits build the next `GraphState`
off-thread and publish it with one atomic pointer swap. The audio thread
pins one coherent snapshot for the duration of a block.

## Decision summary

| Question | Decision |
| --- | --- |
| Mechanism | **Stable objects + swappable topology** (epic option 1). Objects allocated once, never rebuilt; DSP state preserved for free. |
| Send-path resolution | **Pinned graph + stable id.** Audio thread pins the active `GraphState` once per block; outlets resolve targets from it by a construction-time dense id. |
| Traversal model | **Unchanged** — the push/readiness scheduler is kept (see rationale below). Push-vs-pull is orthogonal to RT-safety; this issue moves *where topology is stored*, not *how the graph is walked*. |
| Memory ordering | Publish `store(release)`; audio thread `load(acquire)` once per block, then pin. |
| Reclamation | Retired `GraphState`/objects handed to a retire queue; freeing is [#227][gh-227]'s job — never on the audio thread. |

### Why the traversal model is not touched

The push/readiness scheme is not a legacy accident — it carries real
semantics that a topological pull traversal does not replicate:

1. **Readiness-gated fan-in.** [`CalculateIfReady`][src-calcifready] fires
   an object only once *all* its DSP inputs have arrived
   ([`WaitingForDSP`][src-waiting]). That is a data-driven topological
   schedule for free; a mixer with N buffer inputs calculates exactly
   when the last input lands.
2. **The graph is heterogeneous, not pure-DSP.** Inlets carry buffers
   **and** events — bang/int/float/list — and events also trigger
   `CalculateIfReady` ([`inlet.cpp:48-103`][src-inlet-set]). Event outlets
   fire *during* an object's `Calculate`; they are not latched buffers a
   pull walk could read afterward. A pull model would still need the push
   mechanism for event edges — i.e. both, which is worse.
3. **Feedback.** Patcher DSP graphs routinely contain cycles. The
   push + per-block `dspReady` scheme tolerates them; a strict
   topological pull requires a DAG or hand-coded cycle-breaking.

Decoupling topology into `GraphState` does **not** foreclose a future
pull traversal — it *enables* one, because the hard part (getting
topology out of the objects) is done here. If a pull walk ever proves
worthwhile it becomes a localized change to `Calculate` alone. It is out
of scope for this issue and the epic's stated decision.

## Mechanism: stable objects + swappable topology

Objects are allocated once and never rebuilt. All DSP history (filter
state, delay lines, phase accumulators) lives inside the object and is
therefore preserved across any edit for free — this is why the epic chose
this over per-object `Clone()`.

`GraphState` owns **only** the topology — the object set plus adjacency.
It owns no DSP state and no buffers. Editing the graph means building a
new `GraphState` that references the same stable objects with different
wiring, then swapping the pointer.

The in-object `outlet::connections`, `inlet::connections`, and
`inlet::dspConnection` stop being the live topology. `GraphState` becomes
the single source of truth; `DumpJSON` reads adjacency from the active
`GraphState` rather than from the objects. (`dspReady` stays in the inlet
— it is per-block state, written and read only on the audio thread.)

## `GraphState` contents

An immutable snapshot, built off-thread, read-only once published:

- **Object list** — the objects to process this snapshot (for iteration
  and to define lifetime membership).
- **DSP start-points** — precomputed list of DSP objects with no active
  DSP input. Replaces the per-block scan of every object testing
  [`IsDSPStartPoint`][src-startpoint] in `Calculate`.
- **Pollers** — precomputed list of objects that must run once per block
  whatever the patch does with them (`pObject::WantsBlockPoll()`, added
  by [#529][gh-529] for the MIDI-input family, whose events arrive on
  RtMidi's thread with no inlet or DSP edge to push them through).
  `Calculate` runs them after the value, param, clock and file drains and
  before the DSP traversal, so an event that arrived between two blocks is
  rendered by the next one. Pollers are the only change to what a
  `GraphState` schedules since v2.4.0; the other fields added since then,
  `outletOwner` / `inletOwner` ([#963], see the send path below), are
  bookkeeping for control-thread sends, not topology.
- **DAC list** — precomputed, for the output-summing loop.
- **Adjacency** — for each outlet, an immutable, resolved list of target
  `inlet*`. Pointers are stable because objects are never rebuilt.
  Indexed by the outlet's dense id (below), so lookup is O(1) with no
  hashing on the hot path.
- **Per-inlet has-DSP-input flags** — replaces the audio-thread reads of
  `dspConnection` used by start-point selection and `WaitingForDSP`.

Everything in `GraphState` is set at build time and never mutated after
publication. Its internal vectors do not reallocate during reads.

## The send path: pinned graph + stable id

At the top of `Calculate`, the audio thread performs exactly one atomic
load and pins the result for the whole block:

```cpp
void patcherImplementation::Calculate(THREAD thread) {
  currentBlockGraph = active.load(std::memory_order_acquire); // once per block
  // ... ResetDSP over currentBlockGraph->objects
  // ... for each currentBlockGraph->startPoints: obj->Calculate(thread)
  // ... sum currentBlockGraph->dacs into output
}
```

`currentBlockGraph` is a plain (non-atomic) member: written only here, at
the top of the block, and read only by the same audio thread during that
block. It never changes mid-block, so every send within the block sees
one coherent snapshot.

> **As built:** `currentBlockGraph_` is an atomic, and it is handed only
> to the thread inside that patcher's `Calculate` (the #690
> `tRenderingPatcher` frame marker). Issue #962: a control-thread send
> made mid-block used to read the pinned snapshot too, and the
> reclaimer's two-block grace does not cover it.
>
> **Control-thread sends ([#963]):** every other thread resolves through
> the *published* snapshot, never the live wiring. Each `outlet::Send*`
> and `inlet::WaitingForDSP` opens a `graphReadScope` (graphState.h).
> On the renderer it reads `currentBlockGraph_` (one TLS load, as
> before). On any other thread the outermost scope takes a control-side
> pin — the #961 `objectPins_` counter, one `seq_cst` add — then loads
> `active_` (`seq_cst`) and keeps it in a thread_local frame that nested
> scopes reuse, so a send's whole fan-out reads one snapshot under one
> pin. While any pin is held the reclaimer frees nothing retired, graph
> or object. The live vectors are then read only under `mtx` (by the
> edits and `BuildGraph`), which removes the race with a structural edit
> on another control thread: before #963 a send indexed
> `outlet::connections` while `DeleteObject`'s `UnwireFromPeers` swapped
> it out and freed it. A snapshot also records which pin owns each graph
> id (`outletOwner` / `inletOwner`). A pin the frame's snapshot does not
> own is looked up in the newest publish (an object created after the
> frame opened and reached through a lookup under `mtx`), and failing
> that reads its own live wiring: a standalone object, a test rig never
> added to its patcher, or an object deleted since — unwired under `mtx`
> before the publish that dropped it and never written again, so that
> read is not racy, and it keeps a deleted object whose id a Clear
> recompacted onto a new one from sending down the new one's cords.

Each outlet resolves its targets from the pinned graph:

```cpp
void outlet::SendBuffer(DSP::buffer* value, THREAD thread) {
  for (inlet* in : owner->parentPatcher()->currentBlockGraph->targetsOf(graphId))
    in->SetBuffer(value, thread);
}
```

- **`graphId`** is a dense integer assigned to the outlet **once, at
  construction**, and never rewritten. Because it never changes on a
  swap, the audio thread never observes a torn id, and no object is
  written during publication. `GraphState::targetsOf(id)` indexes a flat
  vector — O(1), allocation-free, no hashing.
- **Reaching the patcher** is via the owning object: an outlet is created
  by its object (the `ADD_OUT_*` macro passes `this`), and `pObject`
  already carries `parent` (the patcher, via `SetParent`). Two plain
  pointer hops on the audio thread.

This confines the implementation surface to `outlet`, `inlet`,
`patcherImplementation`, and the two `ADD_OUT_*` / `ADD_IN_*` macros
(to thread the owning-object pointer). **All ~40 object `Calculate`
bodies are untouched** — they still call `outputs[i].SendBuffer(&buf,
thread)` verbatim.

## Why not the alternatives

- **Thread `GraphState&` through the render.** Add a context parameter to
  `Calculate` and `SendBuffer`. Explicit, no back-pointers — but it
  touches every DSP object's `Calculate` signature and every send call
  site (~40 objects + the macros). That is precisely the large mechanical
  surface the epic chose stable-objects to avoid.
- **GraphState-driven pull traversal.** Cleanest end-state for a
  homogeneous DAG, but it reworks the execution model and does not fit
  YSE's heterogeneous event+DSP+feedback graph (see rationale above).
  Deferred, not foreclosed.

## Memory ordering

- **Publish** (control thread, after the new `GraphState` is fully
  built): `active.store(next, std::memory_order_release)`. The release
  fence guarantees every write that constructed `next` (its adjacency
  vectors, target spans, start-point/DAC lists) is visible before the
  pointer becomes visible.
- **Read** (audio thread, once per block):
  `active.load(std::memory_order_acquire)`. The acquire pairs with the
  release, so the audio thread sees a fully constructed snapshot. Pinning
  it in `currentBlockGraph` for the block guarantees coherence: no send
  can straddle two topologies.

A single `atomic<GraphState*>` (not per-outlet atomics) is required so a
multi-edge edit — e.g. a disconnect + connect, or a create-with-wiring —
publishes atomically and the audio thread never sees a half-applied
topology.

## Structural edits: build and swap

`Connect`, `Disconnect`, `CreateObject`, `DeleteObject` stop mutating
in-object vectors under `mtx`. Each instead, on the control thread:

1. Copies the current `GraphState`'s adjacency into a mutable builder.
2. Applies the edit:
   - **Create** — allocate the object (allocation on the control thread
     is fine), add it to the object list. No wiring yet.
   - **Delete** — remove the object from the object list and drop every
     edge touching it. The object is *not* freed here (see reclamation).
   - **Connect / Disconnect** — add/remove the resolved edge; recompute
     the affected start-point/has-DSP-input entries.
3. Finalizes an immutable `GraphState` (recompute start-points, DAC list,
   flat adjacency indexed by `graphId`).
4. `active.store(next, release)`.
5. Hands the retired `GraphState` (and, for Delete, the removed object) to
   the retire queue.

`Calculate` loses its `mtx.lock()`/`unlock()` entirely.

## Reclamation handoff

A retired `GraphState` (and any object removed by `Delete`) may still be
referenced by an audio block in flight, so it **must not** be freed on the
control thread immediately, and **never** on the audio thread. #226 only
*hands off* the retired pointer to a retire queue; the epoch/hazard-style
reclamation that frees it once the audio thread has provably advanced past
it is [#227][gh-227]'s deliverable.

Until #227 lands, #226 uses a conservative interim: retired snapshots
accumulate in the retire list and are reclaimed by a simple
deferred-by-one-block rule (a snapshot retired before block *N* is freed
no earlier than the start of block *N+2*, once the audio thread has
demonstrably loaded a newer pointer). This is correct but not optimal;
#227 replaces it. Removed *objects* are held in the same list and freed
under the same rule, so a deleted object outlives any block that could
still touch it.

> **Update ([#227][gh-227], landed):** the interim now runs on the
> background pool instead of the control thread. Each structural edit
> parks retired snapshots/objects (tagged with `audioBlock_`) under a
> dedicated `reclaimMtx_` and schedules a `reclaimJob` on
> `INTERNAL::threadPool` (`poolClass::background`). The job frees anything
> the audio thread has advanced two blocks past — the same `+2` epoch
> rule, now observed with an `acquire` load so the free happens-after the
> last render that could touch it — and, while the epoch keeps advancing
> and work remains, hands off to a sibling job (a `threadPoolJob` cannot
> re-enqueue itself from inside `run()`) so the final edit's items are
> reclaimed without waiting for another edit. A stalled epoch (paused
> engine) ends the chain; leftovers are freed at the next edit or at
> teardown (`FreeAllRetired`). The audio thread still only bumps
> `audioBlock_` — no allocation, free, or wait. Objects are tagged only
> *after* their covering graph is retired, so an object is never freed
> while a retired graph still points into it. A pass that sees a
> control-side pin held ([#961], [#963]) frees nothing and leaves the
> items for a later pass.

> **Update ([#1426], landed):** the hand-off chain is gone. Its passes ran
> back to back, far quicker than a block, so it nearly always stopped at
> the first pass that saw no new block, and what the last edit retired
> waited for the next edit; on a patcher nothing rendered it waited for the
> destructor. A deleted `.midiout` kept its port open that long. Now the
> audio thread brackets its reads of a snapshot with a `renderScope` (a
> `seq_cst` counter), and a pass that finds none open frees everything
> retired at once, by the ordering argument the control-side pin uses.
> While blocks are in flight the `+2` rule still applies. A pass that has
> to leave something sets `reclaimWaiting_`; the end of that block, or the
> last pin to go, then queues the next pass (wait-free). Since an object
> can now be freed while a `SetParams` plan for it is still queued, the
> plan carries the target's instance tag as well as its address.

> **Update ([#1513], landed):** the pins also decide when a patcher goes that
> the host has let go of. The sound manager frees it on the background pool,
> and the destructor waits for every pin. A send holds its pin until the host
> callback it reaches returns, and that callback may wait for the pool itself
> (it destroys another patcher, it creates a sound), so the two waited for
> each other. `ReleaseFromSound` now tears the patch down first, which takes
> its `.r` objects off the bus so that no send can start any more. If a pin is
> still held it leaves the delete to the last one, which queues it on the pool
> (`DeleteUnpinned`). Only a host thread destroying its own patcher still
> waits for the pins.

> **Update ([#1525], landed):** a tick of a millisecond timer (`.metro`,
> `.clocker`, a deferred `.preset` message) is a send too, and its callback can
> wait for the pool in the same way. The pool used to wait for it whenever it
> stopped such a timer: to apply a stop made while rendering, and to free a
> patcher. Now it only cancels the timer. A tick takes a pin before it touches
> its object, under the same lock as the cancel, so after a cancel "no pin" means
> "no tick". Before the pool frees a retired object it looks at the pins twice,
> with the timers cancelled in between; if the second look finds one, the last pin
> to go brings the job back, as above. Host threads that stop, delete or destroy
> still wait for the running tick.

> **Update ([#1526], [#1531], landed):** a host thread that destroyed a patcher
> waited for the pins and then freed the graph before the objects, while a
> millisecond timer only stopped in its object's destructor. A `.clocker`, which
> nothing had stopped, or a `.metro` that a send still running had started again,
> could tick in between and read the freed graph. The teardown of a patcher now
> ends with closing the timers of all its objects (`timerBridge::Close`): a closed
> timer cannot be started again. The patch is off the buses and empty by then, so
> every pin still held was taken before that, and one wait for them is enough. The
> same holds when the pool deletes a patcher: if a pin is still held after the
> teardown, the last one to go has the patcher deleted.

> **Update ([#1427], landed):** shared stores go through the same retire
> lists. `SetName` re-anchors every named store (`.coll`, `.value`, the
> `.dict` and `.array` families) of a patcher that may be rendering, and it
> used to assign each object's `shared_ptr` under the messages reading it.
> An object now holds a `storeBinding` (namedStore.h). The rename takes the
> old store's `busy` flag, swaps the pointer and gives the flag back, and a
> message checks the pointer again once it has the flag, so a store never
> changes under a guard; only the control thread waits. A message that loaded
> the old pointer still touches that store's flag, so its memory is retired
> like a graph. Its *name* is not: the registry hands out a lease on the
> name over a separate reference to the memory, so a new patcher that takes
> the old name at once starts with stores of its own.

> **Update ([#1435], landed):** so do the addresses. `.s`, `.forward`, `.bag`,
> `.table` and `~stretch` cache the patcher's scope as text, and `SetName`
> rewrote it under the messages reading it. The text is now an
> `addressBinding` (namedStore.h): immutable once published, swapped with one
> pointer store and retired, so a message uses the old address or the new one
> and nobody waits. The buffers a message fills are never touched by a rename.

> **Update ([#1663], landed):** a pass that finds a pin held leaves the lists
> alone, and retired stores are freed from the front, up to the first that has to
> stay. Each pass used to walk everything, under the `reclaimMtx_` a rename needs
> to retire its stores. A send waits for the patcher's `mtx` with its pin held
> (since [#1573], in `Settle`), so against renames in a row one pin could stay
> held through all of them. The lists only grew then, every block that ended
> asked for another walk, and the renames took minutes.

## Scope of #226

**In scope:**

- Introduce `GraphState` and `patcherImplementation::active`
  (`atomic<GraphState*>`).
- `Create` / `Delete` / `Connect` / `Disconnect` → build-and-swap.
- Remove `mtx` from `Calculate`; pin the snapshot once per block.
- Redirect `DumpJSON` and start-point/`WaitingForDSP` reads to the active
  `GraphState`.
- Interim deferred reclamation (placeholder for #227).
- Regression tests: an edit on a running patcher preserves audio
  continuity and the topology takes effect; a delete does not free an
  object still in use.

**Out of scope (other sub-issues):**

- Value/control message deferral via SPSC queue — [#225][gh-225].
- Real epoch/hazard reclamation — [#227][gh-227].
- Off-thread `ParseJSON` / `DumpJSON` / `Clear` / `SetName`, retiring the
  `fileHandlerActive` hack — [#228][gh-228].
- TSan/ASan concurrency stress gate — [#229][gh-229].

## Open dependencies

- **`fileHandlerActive`.** `ParseJSON` currently calls `CreateObject` /
  `Connect` in a loop under one held lock, using `fileHandlerActive` to
  skip per-call locking. Under build-and-swap this becomes one snapshot
  built from many edits then published once. #226 keeps `ParseJSON`
  functionally correct by building the full parsed graph into one builder
  and swapping once; the *threading* rework (parse fully off-thread) is
  #228. The `fileHandlerActive` flag is retired no later than #228.
- **Interim reclamation vs. #227.** The deferred-by-one-block rule above
  is the seam. If #227 lands concurrently, #226's interim is deleted in
  favour of it; the retire-queue handoff API is designed to be the same
  shape either way.
- **Value path still synchronous until #225.** `PassBang`/`PassData` and
  live param writes remain on their current path in #226; they read the
  same pinned `GraphState` for fan-out, so they are consistent, but their
  *deferral* is #225.

<!-- link references -->
[gh-189]: https://github.com/yvanvds/yse-soundengine/issues/189
[gh-225]: https://github.com/yvanvds/yse-soundengine/issues/225
[gh-226]: https://github.com/yvanvds/yse-soundengine/issues/226
[gh-227]: https://github.com/yvanvds/yse-soundengine/issues/227
[gh-228]: https://github.com/yvanvds/yse-soundengine/issues/228
[gh-229]: https://github.com/yvanvds/yse-soundengine/issues/229
[#961]: https://github.com/yvanvds/yse-soundengine/issues/961
[#963]: https://github.com/yvanvds/yse-soundengine/issues/963
[#1426]: https://github.com/yvanvds/yse-soundengine/issues/1426
[#1427]: https://github.com/yvanvds/yse-soundengine/issues/1427
[#1435]: https://github.com/yvanvds/yse-soundengine/issues/1435
[#1513]: https://github.com/yvanvds/yse-soundengine/issues/1513
[#1525]: https://github.com/yvanvds/yse-soundengine/issues/1525
[#1526]: https://github.com/yvanvds/yse-soundengine/issues/1526
[#1531]: https://github.com/yvanvds/yse-soundengine/issues/1531
[#1573]: https://github.com/yvanvds/yse-soundengine/issues/1573
[#1663]: https://github.com/yvanvds/yse-soundengine/issues/1663
[gh-151]: https://github.com/yvanvds/yse-soundengine/issues/151
[gh-120]: https://github.com/yvanvds/yse-soundengine/issues/120
[doc-synth]: synth_core.md
[doc-dsl]: live_coding_dsl.md
[gh-529]: https://github.com/yvanvds/yse-soundengine/issues/529
[doc-realtime]: ../../documentation/source/patcher/realtime.rst
[doc-capi]: ../../documentation/source/patcher/c_api.rst
[src-patcher]: ../../YseEngine/patcher/patcherImplementation.cpp
[src-calc]: ../../YseEngine/patcher/patcherImplementation.cpp#L65
[src-outlet-h]: ../../YseEngine/patcher/outlet.h#L53
[src-inlet-h]: ../../YseEngine/patcher/inlet.h#L84
[src-outlet-connect]: ../../YseEngine/patcher/outlet.cpp#L53
[src-inlet-connect]: ../../YseEngine/patcher/inlet.cpp#L110
[src-sendbuffer]: ../../YseEngine/patcher/outlet.cpp#L47
[src-calcifready]: ../../YseEngine/patcher/pObject.cpp#L34
[src-waiting]: ../../YseEngine/patcher/inlet.cpp#L105
[src-inlet-set]: ../../YseEngine/patcher/inlet.cpp#L48
[src-startpoint]: ../../YseEngine/patcher/pObject.cpp#L17
