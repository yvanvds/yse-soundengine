// Regression tests for the swappable GraphState + atomic publish rework of the
// patcher (issue #226). These drive patcherImplementation::Calculate directly
// (the audio-thread entry point) and read the rendered `output`, so they
// exercise the snapshot path — the topology the audio thread walks comes from
// the published GraphState, not the live object wiring.
//
// A ~noise -> ~dac graph is the simplest DSP flow: ~noise is a start point with
// no inlets and emits a non-silent buffer every block; ~dac sums its buffer
// input into the patcher output. Connecting/disconnecting/deleting between
// Calculate calls must change what the next block renders, proving the
// build-and-swap actually reaches the audio thread.
//
// No audio device required.

#include <doctest/doctest.h>
#include "patcher/patcherImplementation.h"
#include "patcher/namedStore.h"
#include "patcher/genericObjects/gColl.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObject.h"
#include "patcher/pObjectList.hpp"
#include "dsp/buffer.hpp"
#include "rendered_patcher.hpp"
#include "sinks.hpp"
#include "support/timer_pacing.hpp"
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

using YSE::PATCHER::patcherImplementation;

namespace {

  // The smallest possible sender: one control outlet and nothing else. Used by
  // the destructor cases below, which are about the outlet/inlet edge lists
  // rather than about any object's behaviour.
  struct OneOutlet : TestHelpers::SinkBase {
    OneOutlet() : SinkBase(false) {
      outputs.emplace_back(this, YSE::OUT_TYPE::INT);
    }
    const char* Type() const override {
      return "teardown_source";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}
  };

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("graphstate: Calculate takes no lock and renders silence when empty") {
    patcherImplementation p(1, nullptr);
    p.Calculate(YSE::T_DSP); // no active snapshot yet — must be safe
    CHECK(p.output[0].isSilent());
  }

  TEST_CASE("graphstate: Connect through the swap changes what the block renders") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    REQUIRE(noise != nullptr);
    REQUIRE(dac != nullptr);

    // Unconnected: the DAC has no buffer input, so the output stays silent.
    p.Calculate(YSE::T_DSP);
    CHECK(p.output[0].isSilent());

    // Connect noise -> dac and render: the swap must take effect immediately.
    p.Connect(noise, 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    CHECK_FALSE(p.output[0].isSilent());
  }

  TEST_CASE("graphstate: Disconnect through the swap silences the next block") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise, 0, dac, 0);

    p.Calculate(YSE::T_DSP);
    REQUIRE_FALSE(p.output[0].isSilent());

    p.Disconnect(noise, 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    CHECK(p.output[0].isSilent());
  }

  TEST_CASE("graphstate: deleting a connected source is safe and silences output") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise, 0, dac, 0);

    p.Calculate(YSE::T_DSP);
    REQUIRE_FALSE(p.output[0].isSilent());

    // The deleted object must not be freed while a block could still walk the
    // retired snapshot; the next Calculate must not touch it.
    p.DeleteObject(noise);
    p.Calculate(YSE::T_DSP);
    CHECK(p.output[0].isSilent());
  }

  TEST_CASE("graphstate: repeated live edits interleaved with rendering stay stable") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");

    // Toggle the connection many times, rendering blocks in between, so the
    // retire/reclaim path runs repeatedly. Output must track the current wiring
    // every time, and nothing may be freed early (an ASan build would trip).
    for (int i = 0; i < 64; ++i) {
      p.Connect(noise, 0, dac, 0);
      p.Calculate(YSE::T_DSP);
      CHECK_FALSE(p.output[0].isSilent());

      p.Disconnect(noise, 0, dac, 0);
      p.Calculate(YSE::T_DSP);
      p.Calculate(YSE::T_DSP);
      CHECK(p.output[0].isSilent());
    }
  }

  // ---- Background reclamation of retired GraphState/objects (issue #227) ----

  TEST_CASE("reclaim: deleting a source leaves its former sink usable") {
    // The retired source's inlet/outlet destructors call Disconnect on their
    // peers; UnwireFromPeers must have cleared that wiring at delete time so the
    // deferred teardown touches only the retired object, never the live dac. If
    // it didn't, the dac's inlet would be left dangling and reusing it would
    // corrupt the graph.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise, 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    REQUIRE_FALSE(p.output[0].isSilent());

    p.DeleteObject(noise);
    p.Calculate(YSE::T_DSP);
    CHECK(p.output[0].isSilent());

    // Wire a fresh source into the surviving dac and render: the dac's inlet
    // must still be clean.
    YSE::pHandle* noise2 = p.CreateObject(YSE::OBJ::D_NOISE, "");
    p.Connect(noise2, 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    CHECK_FALSE(p.output[0].isSilent());
  }

  TEST_CASE("reclaim: the background pool drains retired snapshots, not the dtor") {
    // Every connect/disconnect retires a GraphState. If reclamation were broken
    // the retire lists would grow with the edit count (only the destructor would
    // ever free them). With the background pool draining once the audio epoch has
    // advanced two blocks past retirement, the pending count stays small no
    // matter how many edits churn through. Each Calculate advances the epoch.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");

    for (int i = 0; i < 200; ++i) {
      p.Connect(noise, 0, dac, 0);
      p.Calculate(YSE::T_DSP);
      p.Disconnect(noise, 0, dac, 0);
      p.Calculate(YSE::T_DSP);
      p.Calculate(YSE::T_DSP);
    }

    // Let the background worker catch up. Re-arm with a light edit each spin so a
    // reclaimer that gave up on a momentarily-stalled epoch is retriggered; the
    // rendered blocks keep the epoch moving so it can cross the +2 grace. The
    // budget is counted in deliveries of the suite's reference timer rather than
    // in milliseconds (issue #753), so it stretches with machine load exactly as
    // the background pool does.
    TestHelpers::pacedPump(
        2000, [&] { return p.PendingRetired() <= 4; },
        [&] {
          p.Connect(noise, 0, dac, 0);
          p.Calculate(YSE::T_DSP);
          p.Disconnect(noise, 0, dac, 0);
          p.Calculate(YSE::T_DSP);
          p.Calculate(YSE::T_DSP);
        });

    // A handful of just-retired snapshots may still be inside the +2 grace, but
    // the 400+ retired over the churn must be gone — reclaimed by the pool, not
    // waiting for teardown.
    CHECK(p.PendingRetired() <= 4);
  }

  // ---- The last edit's leftovers are freed without another edit (#1426) ----

  TEST_CASE("reclaim: a patcher nothing renders frees a deleted object (#1426)") {
    // The block count never moves here, and the two-block grace used to be the
    // only way out of the retire lists: the object, and whatever device it
    // held, stayed until the patcher was destroyed.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* keep = p.CreateObject(YSE::OBJ::G_INT, "");
    YSE::pHandle* gone = p.CreateObject(YSE::OBJ::G_INT, "");
    REQUIRE(keep != nullptr);
    REQUIRE(gone != nullptr);

    p.DeleteObject(gone);
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    CHECK(p.FreeIdCount() > 0);

    p.Clear();
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
  }

  TEST_CASE("reclaim: a rendering patcher frees a deleted object without another edit (#1426)") {
    // The passes used to run back to back, far quicker than a block, and stop
    // at the first that saw no new block.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise, 0, dac, 0);
    REQUIRE(p.Mount());
    const auto block = [&] { p.Calculate(YSE::T_DSP); };
    block();

    p.DeleteObject(noise);
    CHECK(TestHelpers::pacedPump(2000, [&] { return p.PendingRetired() == 0; }, block));
    CHECK(p.FreeIdCount() > 0);

    p.Clear();
    CHECK(TestHelpers::pacedPump(2000, [&] { return p.PendingRetired() == 0; }, block));
  }

  TEST_CASE("reclaim: a block in flight holds a deleted object until it ends (#1426)") {
    // The block delivers a queued value into `.r`, whose outlet parks it in the
    // gate, so it is inside the snapshot that still names the deleted objects.
    TestHelpers::GateSink gate; // before the patcher: outlives it
    YSE::pHandle gateHandle(&gate);
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* receive = p.CreateObject(YSE::OBJ::G_RECEIVE, "in");
    YSE::pHandle* keep = p.CreateObject(YSE::OBJ::G_INT, "");
    REQUIRE(receive != nullptr);
    REQUIRE(keep != nullptr);
    p.Connect(receive, 0, &gateHandle, 0);
    REQUIRE(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    REQUIRE(p.PassData(1, "in", YSE::T_GUI));

    std::thread renderer([&] { p.Calculate(YSE::T_DSP); });
    REQUIRE(gate.WaitEntered());
    p.DeleteObject(receive);
    for (int i = 0; i < 50; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(p.PendingRetired() >= 2);
    CHECK(p.FreeIdCount() == 0);

    gate.Release();
    renderer.join();
    // No other block and no other edit: the end of that one frees them.
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    CHECK(p.FreeIdCount() > 0);
  }

  TEST_CASE("reclaim: the last control-side pin to go frees what it held back (#1426)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* keep = p.CreateObject(YSE::OBJ::G_INT, "");
    YSE::pHandle* gone = p.CreateObject(YSE::OBJ::G_INT, "");
    REQUIRE(keep != nullptr);
    REQUIRE(gone != nullptr);
    {
      const patcherImplementation::objectPin pin(p);
      p.DeleteObject(gone);
      for (int i = 0; i < 50; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      CHECK(p.PendingRetired() >= 2);
      CHECK(p.FreeIdCount() == 0);
    }
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    CHECK(p.FreeIdCount() > 0);
  }

  // ---- A rename leaves the old shared store to the reclaimer (#1427) ----

  TEST_CASE("reclaim: a rename holds the old store until the block in flight ends (#1427)") {
    // A block parked in the gate may have read the .coll's store already; the
    // rename used to free it on the spot.
    TestHelpers::GateSink gate; // before the patcher: outlives it
    YSE::pHandle gateHandle(&gate);
    TestHelpers::RenderedPatcher p(1);
    p.SetName("ren1427a");
    YSE::pHandle* receive = p.CreateObject(YSE::OBJ::G_RECEIVE, "in");
    YSE::pHandle* coll = p.CreateObject(YSE::OBJ::G_COLL, "notes");
    REQUIRE(receive != nullptr);
    REQUIRE(coll != nullptr);
    coll->SetListData(0, "1 60 100");
    p.Connect(receive, 0, &gateHandle, 0);
    REQUIRE(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    REQUIRE(p.PassData(1, "in", YSE::T_GUI));

    std::thread renderer([&] { p.Calculate(YSE::T_DSP); });
    REQUIRE(gate.WaitEntered());
    p.SetName("ren1427b");
    for (int i = 0; i < 50; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(p.PendingRetired() == 1);

    // Held in memory, but the old name is free at once: a patcher that takes
    // the name now starts with a store of its own.
    {
      bool created = false;
      const std::shared_ptr<YSE::PATCHER::collStore> next =
          YSE::PATCHER::AcquireNamedStore<YSE::PATCHER::collStore>("patcher.ren1427a.notes",
                                                                   created);
      CHECK(created);
      CHECK(next->count == 0);
    }

    gate.Release();
    renderer.join();
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
  }

  TEST_CASE("reclaim: a rename holds the old addresses until the block in flight ends (#1435)") {
    // A block parked in the gate may be reading the address text of any of
    // these; the rename used to overwrite it on the spot.
    TestHelpers::GateSink gate; // before the patcher: outlives it
    YSE::pHandle gateHandle(&gate);
    TestHelpers::RenderedPatcher p(1);
    p.SetName("ren1435a");
    YSE::pHandle* receive = p.CreateObject(YSE::OBJ::G_RECEIVE, "in");
    REQUIRE(receive != nullptr);
    REQUIRE(p.CreateObject(YSE::OBJ::G_SEND, "out") != nullptr);
    REQUIRE(p.CreateObject(YSE::OBJ::G_FORWARD, "out") != nullptr);
    REQUIRE(p.CreateObject(YSE::OBJ::G_BAG, "") != nullptr);
    REQUIRE(p.CreateObject(YSE::OBJ::G_TABLE, "") != nullptr);
    REQUIRE(p.CreateObject(YSE::OBJ::D_STRETCH, "") != nullptr);
    p.Connect(receive, 0, &gateHandle, 0);
    REQUIRE(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
    REQUIRE(p.PassData(1, "in", YSE::T_GUI));

    std::thread renderer([&] { p.Calculate(YSE::T_DSP); });
    REQUIRE(gate.WaitEntered());
    p.SetName("ren1435b");
    for (int i = 0; i < 50; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(p.PendingRetired() == 5);

    gate.Release();
    renderer.join();
    CHECK(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
  }

  TEST_CASE("reclaim: a rename waits out the message using the old store (#1427)") {
    patcherImplementation p(1, nullptr);
    p.SetName("ren1427c");
    REQUIRE(p.CreateObject(YSE::OBJ::G_COLL, "notes") != nullptr);

    // Holding the store's guard is a message in the middle of using it.
    bool created = true;
    const std::shared_ptr<YSE::PATCHER::collStore> store =
        YSE::PATCHER::AcquireNamedStore<YSE::PATCHER::collStore>("patcher.ren1427c.notes", created);
    REQUIRE_FALSE(created);
    REQUIRE_FALSE(store->busy.exchange(true));

    std::atomic<bool> renamed{false};
    std::thread renamer([&] {
      p.SetName("ren1427d");
      renamed.store(true);
    });
    for (int i = 0; i < 50; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK_FALSE(renamed.load());

    store->busy.store(false);
    renamer.join();
    CHECK(renamed.load());
    CHECK_FALSE(store->busy.load());
  }

  TEST_CASE("graphstate: ParseJSON publishes a renderable graph in one swap") {
    patcherImplementation src(1, nullptr);
    YSE::pHandle* noise = src.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = src.CreateObject(YSE::OBJ::D_DAC, "");
    src.Connect(noise, 0, dac, 0);
    std::string dump = src.DumpJSON();

    patcherImplementation dst(1, nullptr);
    dst.ParseJSON(dump);
    dst.Calculate(YSE::T_DSP);
    CHECK_FALSE(dst.output[0].isSilent());
  }

  // ---- Off-thread file handlers / retired fileHandlerActive (issue #228) ----

  TEST_CASE("filehandlers: ParseJSON publishes exactly one graph for the whole file") {
    // The parse builds every object + connection under one lock and swaps once.
    // On a fresh patcher active_ starts null, so a correct single publish retires
    // nothing. If the per-edit publish had crept back (the old fileHandlerActive
    // batching lost), each CreateObject/Connect would retire an intermediate
    // graph and PendingRetired() would climb with the object/edge count.
    patcherImplementation src(1, nullptr);
    src.Connect(src.CreateObject(YSE::OBJ::D_NOISE, ""), 0, src.CreateObject(YSE::OBJ::D_DAC, ""),
                0);
    std::string dump = src.DumpJSON();

    patcherImplementation dst(1, nullptr);
    {
      // Pinned, so a graph the parse did retire is still there to be counted.
      const patcherImplementation::objectPin pin(dst);
      dst.ParseJSON(dump);
      CHECK(dst.PendingRetired() == 0);
    }
    dst.Calculate(YSE::T_DSP);
    CHECK_FALSE(dst.output[0].isSilent());
  }

  // ---- One-sided edges from refused connections (issue #237) ----

  TEST_CASE("connect: a refused buffer connection leaves no one-sided outlet edge") {
    // A buffer cord the inlet already has is refused on the inlet side (since
    // #1036 a *different* source is accepted and summed, so the duplicate is
    // what is left to refuse). The outlet must not record the edge then: a
    // one-sided outlet->inlet edge is invisible to Disconnect and
    // UnwireFromPeers (both clean up from the inlet's records), so it gets
    // compiled into every GraphState built after the target object is deleted
    // and the audio thread walks a freed inlet through the *live* snapshot —
    // the #237 use-after-free.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noiseA = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* noiseB = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* sw = p.CreateObject(YSE::OBJ::G_SWITCH, "3");

    p.Connect(noiseA, 0, sw, 0);
    CHECK(noiseA->GetConnections(0) == 1);

    // The same cord again: refused by the inlet, so the outlet side must not
    // gain a second edge to it.
    p.Connect(noiseA, 0, sw, 0);
    CHECK(noiseA->GetConnections(0) == 1);

    // A second source is a fan-in, accepted on both sides.
    p.Connect(noiseB, 0, sw, 0);
    CHECK(noiseB->GetConnections(0) == 1);
  }

  TEST_CASE("teardown: an outlet's destructor detaches every peer, not every second one (#537)") {
    // `outlet::~outlet` used to walk `connections` in place while the
    // `inlet::Disconnect` it called erased from that same vector, shifting the
    // rest down. The loop's `i++` then stepped over whatever moved into the
    // freed slot, so an outlet with two peers detached only one — and the other
    // was left holding a pointer to storage the destructor was about to free.
    // The next inlet destroyed called `Disconnect` on it: the #537
    // heap-use-after-free, which ASan caught the first time a standalone rig
    // gave one outlet two peers.
    //
    // Two sinks on one outlet is the smallest shape that shows it, and the
    // check needs no sanitizer: a peer that was skipped still names the outlet.
    TestHelpers::IntSink a;
    TestHelpers::IntSink b;
    {
      // Standalone, deliberately: every deletion path in a real patcher calls
      // pObject::UnwireFromPeers first (which always took the list away before
      // walking it), so the destructor is reached with the lists already empty.
      // A unit rig is what reaches the destructor with edges still on it.
      OneOutlet src;
      TestHelpers::Wire(src, 0, a, 0);
      TestHelpers::Wire(src, 0, b, 0);
      REQUIRE(src.GetOutlet(0)->GetConnections() == 2u);
      REQUIRE(a.GetInlet(0)->Sources().size() == 1u);
      REQUIRE(b.GetInlet(0)->Sources().size() == 1u);
    }

    CHECK(a.GetInlet(0)->Sources().empty());
    CHECK(b.GetInlet(0)->Sources().empty());
  }

  TEST_CASE("teardown: an inlet's destructor detaches every source (#537)") {
    // The mirror invariant. It is deliberately *not* a regression test: this
    // end was already correct, because `outlet::Disconnect` erases only from
    // the outlet's own list and never calls back into the inlet's, so nothing
    // mutated the vector under that loop. Pinned anyway — the two ends read
    // alike, one of them was unsound, and the pair should be held to one
    // standard rather than left for the next reader to tell apart.
    OneOutlet a;
    OneOutlet b;
    {
      TestHelpers::IntSink sink;
      TestHelpers::Wire(a, 0, sink, 0);
      TestHelpers::Wire(b, 0, sink, 0);
      REQUIRE(sink.GetInlet(0)->Sources().size() == 2u);
    }

    CHECK(a.GetOutlet(0)->GetConnections() == 0u);
    CHECK(b.GetOutlet(0)->GetConnections() == 0u);
  }

  TEST_CASE("connect: deleting the target of a refused connection leaves no dangling edge") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noiseA = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* noiseB = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* sw = p.CreateObject(YSE::OBJ::G_SWITCH, "3");
    p.Connect(noiseA, 0, sw, 0);
    p.Connect(noiseB, 0, sw, 0); // refused: inlet 0 already has a buffer source

    p.DeleteObject(sw);
    CHECK(noiseA->GetConnections(0) == 0);
    CHECK(noiseB->GetConnections(0) == 0);

    // Keep rendering while the background pool reclaims the deleted gSwitch.
    // Both noises are start points, so every block resolves their outlet
    // targets from the pinned snapshot; a leftover one-sided edge would make
    // these blocks read the freed inlet (an ASan/TSan build trips here).
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    TestHelpers::pacedPump(
        2000, [&] { return p.PendingRetired() <= 4; },
        [&] {
          p.Connect(noiseA, 0, dac, 0);
          p.Calculate(YSE::T_DSP);
          p.Disconnect(noiseA, 0, dac, 0);
          p.Calculate(YSE::T_DSP);
          p.Calculate(YSE::T_DSP);
        });
    p.Calculate(YSE::T_DSP);
    CHECK(p.output[0].isSilent());
  }

  TEST_CASE("filehandlers: Clear silences the next block and is reclaim-safe") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise, 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    REQUIRE_FALSE(p.output[0].isSilent());

    // Clearing a rendering patcher publishes an empty graph and retires the old
    // objects; a block that ran the retired snapshot must not touch freed memory
    // (an ASan build would trip). The next block renders silence.
    p.Clear();
    p.Calculate(YSE::T_DSP);
    CHECK(p.output[0].isSilent());

    // The patcher is reusable after a clear: re-parse a fresh graph into it.
    patcherImplementation src(1, nullptr);
    src.Connect(src.CreateObject(YSE::OBJ::D_NOISE, ""), 0, src.CreateObject(YSE::OBJ::D_DAC, ""),
                0);
    p.ParseJSON(src.DumpJSON());
    p.Calculate(YSE::T_DSP);
    CHECK_FALSE(p.output[0].isSilent());
  }

  // ---- Graph-id recompaction on an empty patcher (issue #355) ----

  TEST_CASE("graphids: repeated Clear + rebuild reuses the id space") {
    // graphId is a per-patcher monotonic counter that sizes every new
    // GraphState's id-indexed tables (outletTargets / inletDspSources). Without
    // recompaction the counters — and thus each snapshot's tables and per-edit
    // rebuild cost — grow with the *total* objects ever created, unbounded over a
    // long live-coding / preset-reload session. Recompacting when the patcher
    // goes empty restarts the ids, so a fresh noise->dac always lands in the same
    // small id range no matter how many Clear cycles preceded it.
    patcherImplementation p(1, nullptr);
    std::size_t baseOut = 0;
    std::size_t baseIn = 0;
    for (int i = 0; i < 50; ++i) {
      YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
      YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
      REQUIRE(noise != nullptr);
      REQUIRE(dac != nullptr);
      p.Connect(noise, 0, dac, 0);
      p.Calculate(YSE::T_DSP);
      CHECK_FALSE(p.output[0].isSilent());

      if (i == 0) {
        baseOut = p.OutletIdSpace();
        baseIn = p.InletIdSpace();
      }
      // The id high-water mark must not grow with the iteration count: every
      // rebuild starts from a compacted id space. Before the fix these climbed
      // linearly and this would fail within a few iterations.
      CHECK(p.OutletIdSpace() == baseOut);
      CHECK(p.InletIdSpace() == baseIn);

      p.Clear();
      p.Calculate(YSE::T_DSP);
      CHECK(p.output[0].isSilent());
      // Clear empties the patcher, so the id counters reset to 0.
      CHECK(p.OutletIdSpace() == 0);
      CHECK(p.InletIdSpace() == 0);
    }
    // Sanity: the graph really did consume outlet ids, so the invariant above is
    // meaningful (not vacuously satisfied by an all-zero id space).
    CHECK(baseOut > 0);
  }

  TEST_CASE("graphids: deleting every object recompacts the id space") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise, 0, dac, 0);
    const std::size_t firstOut = p.OutletIdSpace();
    const std::size_t firstIn = p.InletIdSpace();
    REQUIRE(firstOut > 0);

    // Deleting objects one by one down to empty must recompact just like Clear.
    p.DeleteObject(noise);
    p.DeleteObject(dac);
    p.Calculate(YSE::T_DSP);
    CHECK(p.OutletIdSpace() == 0);
    CHECK(p.InletIdSpace() == 0);

    // Rebuilding the same graph reuses the same id range instead of extending it.
    YSE::pHandle* noise2 = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac2 = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(noise2, 0, dac2, 0);
    CHECK(p.OutletIdSpace() == firstOut);
    CHECK(p.InletIdSpace() == firstIn);
    p.Calculate(YSE::T_DSP);
    CHECK_FALSE(p.output[0].isSilent());
  }

  // ---- Free-list recycling of retired graph ids during churn (issue #364) ----

  TEST_CASE("graphids: continuous create/delete churn recycles ids via the free-list") {
    // #355's recompaction only fires when the patcher goes empty. A patcher that
    // is continuously edited while at least one object always survives never
    // empties, so the counters — and every snapshot's id-indexed tables — would
    // climb with the lifetime create count. The free-list (issue #364) bounds
    // that: the reclaimer returns a deleted object's ids once no snapshot can
    // still index them, and AssignGraphIds pulls them before extending the
    // counter, so the id space tracks the peak *simultaneous* object count.
    patcherImplementation p(1, nullptr);
    // A persistent noise->dac keeps one object live for the whole test, so the
    // patcher never empties and compaction never runs — recycling is then the
    // only mechanism that can keep the id space from growing. Toggling this edge
    // also re-arms the background reclaimer each drain spin (a stalled epoch
    // otherwise ends the reclaim chain until the next structural edit).
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    REQUIRE(noise != nullptr);
    REQUIRE(dac != nullptr);
    p.Connect(noise, 0, dac, 0);
    p.Calculate(YSE::T_DSP);

    const std::size_t baseOut = p.OutletIdSpace();
    const std::size_t baseIn = p.InletIdSpace();

    // The first temp (a ~+ has two inlets and one outlet) finds an empty
    // free-list, so it stamps fresh ids and lifts the high-water mark by exactly
    // one temp's worth of pins. That peak is the bound every later temp must
    // respect.
    YSE::pHandle* first = p.CreateObject(YSE::OBJ::D_ADD, "");
    REQUIRE(first != nullptr);
    const std::size_t peakOut = p.OutletIdSpace();
    const std::size_t peakIn = p.InletIdSpace();
    REQUIRE(peakOut > baseOut); // the temp really consumed an outlet id
    REQUIRE(peakIn > baseIn); // ... and inlet ids
    p.DeleteObject(first);

    for (int i = 0; i < 40; ++i) {
      // Drain the reclaimer so the previous temp's ids are back on the free-list
      // before the next create. Each spin toggles the persistent edge (re-arming
      // the reclaimer) and renders blocks (advancing the audio epoch across the
      // +2 grace); the background pool then frees the temp and recycles its ids
      // (RecycleObjectIds pushes all of a temp's inlet + outlet ids under one
      // reclaimMtx_ hold, so FreeIdCount jumps from 0 to the full count at once).
      TestHelpers::pacedPump(
          3000, [&] { return p.FreeIdCount() > 0; },
          [&] {
            p.Disconnect(noise, 0, dac, 0);
            p.Calculate(YSE::T_DSP);
            p.Connect(noise, 0, dac, 0);
            p.Calculate(YSE::T_DSP);
            p.Calculate(YSE::T_DSP);
          });
      REQUIRE(p.FreeIdCount() > 0); // the deleted temp's ids are recyclable now

      YSE::pHandle* temp = p.CreateObject(YSE::OBJ::D_ADD, "");
      REQUIRE(temp != nullptr);
      // The create must have pulled recycled ids instead of extending the
      // counters: the high-water mark never climbs past the single-temp peak,
      // no matter how many temps churned through. Before the free-list these
      // grew by one temp's pins every iteration.
      CHECK(p.OutletIdSpace() == peakOut);
      CHECK(p.InletIdSpace() == peakIn);
      p.DeleteObject(temp);
    }
  }

  TEST_CASE("graphids: churning a source into a live sink stays correct with recycling") {
    // Reusing an id must not corrupt what the audio thread renders: an outlet
    // whose id was recycled from a deleted object must resolve *its own* targets
    // in the pinned snapshot, never a stale entry. Repeatedly wire a fresh source
    // into the surviving dac, render, then delete it. Each create-after-delete
    // recycles the previous source's ids (the edits re-arm the reclaimer and the
    // renders advance the epoch), so the recycled outlet is exercised in the
    // signal path every iteration. An ASan/TSan build additionally trips on any
    // dangling reuse.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    REQUIRE(dac != nullptr);

    for (int i = 0; i < 30; ++i) {
      YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
      REQUIRE(noise != nullptr);
      p.Connect(noise, 0, dac, 0);
      p.Calculate(YSE::T_DSP);
      CHECK_FALSE(p.output[0].isSilent()); // the (recycled) outlet resolves its target

      p.Disconnect(noise, 0, dac, 0);
      p.DeleteObject(noise);
      p.Calculate(YSE::T_DSP);
      p.Calculate(YSE::T_DSP);
      CHECK(p.output[0].isSilent()); // source gone -> silence, no stale target
    }
  }

  TEST_CASE(
      "graphstate: a control-thread send during a block follows the published wiring (#962)") {
    // Only the thread rendering a block may resolve through the snapshot it
    // pinned: the reclaimer's two-block grace counts that thread's blocks and
    // nobody else's. Before #962 the pin was visible to every thread for the
    // whole block, so a host send made mid-block walked the renderer's
    // snapshot — which the reclaimer could free under it, and which is also
    // the wrong topology once an edit has been published since the block
    // started.
    //
    // The second symptom is the deterministic observable. The audio thread is
    // parked mid-block inside a GateSink (fed from a queued value delivered by
    // the block's own drain), so its snapshot stays pinned. The test thread
    // then wires slider -> sink, which publishes a snapshot the parked block
    // does not have, and sends into the slider. The published snapshot (which
    // control-thread sends read since #963) has the new edge, the block's
    // does not: the sink hears the value only if the send did not use the
    // renderer's snapshot.
    TestHelpers::GateSink gate; // before the patcher: outlives it
    TestHelpers::FloatSink sink;
    YSE::pHandle gateHandle(&gate);
    YSE::pHandle sinkHandle(&sink);
    TestHelpers::RenderedPatcher p(1);
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "park962");
    YSE::pHandle* slider = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(recv != nullptr);
    REQUIRE(slider != nullptr);
    p.Connect(recv, 0, &gateHandle, 0);
    p.Calculate(YSE::T_DSP);

    REQUIRE(p.PassData(1.f, "park962", YSE::T_GUI));
    std::thread audio([&] { p.Calculate(YSE::T_DSP); });
    REQUIRE(gate.WaitEntered());

    p.Connect(slider, 0, &sinkHandle, 0);
    slider->SetFloatData(0, 0.25f);
    CHECK(sink.gotFloat);
    CHECK(sink.received == doctest::Approx(0.25f));

    gate.Release();
    audio.join();
  }

  TEST_CASE("graphstate: a deleted object's send never takes the cords of the object that reused "
            "its id (#963)") {
    // Control-thread sends resolve through the published snapshot (issue
    // #963), indexed by graph id. A control thread can still hold an object
    // deleted since — a `.preset` recall does, under an objectPin — and a
    // Clear recompacts the id space (issue #355), so a new object can carry
    // the very ids the deleted one had. The snapshot records which pin owns
    // each id, and a pin no snapshot owns falls back to its own wiring, which
    // the delete emptied. Without that, the deleted slider's send below would
    // come out of the new slider's cord.
    TestHelpers::FloatSink oldSink; // before the patcher: outlive it
    TestHelpers::FloatSink newSink;
    YSE::pHandle oldSinkHandle(&oldSink);
    YSE::pHandle newSinkHandle(&newSink);
    patcherImplementation p(1, nullptr);
    YSE::pHandle* first = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(first != nullptr);
    p.Connect(first, 0, &oldSinkHandle, 0);
    // Before the lookup: it keeps the deleted slider allocated.
    const patcherImplementation::objectPin pin(p);
    YSE::PATCHER::pObject* deleted = p.GetObjectFromID(first->GetID());
    REQUIRE(deleted != nullptr);

    p.Clear();
    YSE::pHandle* second = p.CreateObject(YSE::OBJ::G_SLIDER, "");
    REQUIRE(second != nullptr);
    p.Connect(second, 0, &newSinkHandle, 0);
    YSE::PATCHER::pObject* live = p.GetObjectFromID(second->GetID());
    REQUIRE(live != nullptr);
    REQUIRE(live != deleted);
    REQUIRE(live->GetOutlet(0)->GraphId() == deleted->GetOutlet(0)->GraphId());

    deleted->GetOutlet(0)->SendFloat(0.5f, YSE::T_GUI);
    CHECK_FALSE(newSink.gotFloat);
    CHECK_FALSE(oldSink.gotFloat); // its own cord went with the delete

    // The live object's cord still carries.
    second->SetFloatData(0, 0.25f);
    CHECK(newSink.gotFloat);
    CHECK(newSink.received == doctest::Approx(0.25f));
  }

  // A serial signal chain renders whatever its length (issue #1185). The push
  // traversal used to recurse one SendBuffer -> SetBuffer -> CalculateIfReady
  // frame per object, through the same depth cap (64) that breaks message
  // feedback loops, so everything past the 64th object was dropped without a
  // word and the ~dac went silent. The render now walks an order compiled into
  // the GraphState, so the depth of the chain costs no stack at all.
  namespace {
    YSE::pHandle* BuildSerialChain(patcherImplementation& p, YSE::pHandle* from, int length) {
      YSE::pHandle* prev = from;
      for (int i = 0; i < length; i++) {
        YSE::pHandle* m = p.CreateObject(YSE::OBJ::D_MULTIPLY, "1");
        REQUIRE(m != nullptr);
        p.Connect(prev, 0, m, 0);
        prev = m;
      }
      return prev;
    }

    float FirstSample(patcherImplementation& p) {
      return p.output[0].getPtr()[0];
    }
  } // namespace

  TEST_CASE("graphstate: a serial ~ chain past the send-depth cap still renders (#1185)") {
    for (int length : {60, 70, 1000}) {
      CAPTURE(length);
      patcherImplementation p(1, nullptr);
      YSE::pHandle* src = p.CreateObject(YSE::OBJ::D_ADD, "0.5");
      YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
      REQUIRE(src != nullptr);
      REQUIRE(dac != nullptr);
      p.Connect(BuildSerialChain(p, src, length), 0, dac, 0);
      p.Calculate(YSE::T_DSP);
      CHECK(FirstSample(p) == doctest::Approx(0.5f));
      // And again: the order is compiled once and walked every block.
      p.Calculate(YSE::T_DSP);
      CHECK(FirstSample(p) == doctest::Approx(0.5f));
    }
  }

  TEST_CASE("graphstate: two deep chains summed on one inlet both arrive (#1185)") {
    // The fan-in sum waits for its last source; with both sources past the old
    // cap, neither used to arrive, and the sum must still see both.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* a = p.CreateObject(YSE::OBJ::D_ADD, "0.25");
    YSE::pHandle* b = p.CreateObject(YSE::OBJ::D_ADD, "0.5");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    REQUIRE(dac != nullptr);
    p.Connect(BuildSerialChain(p, a, 100), 0, dac, 0);
    p.Connect(BuildSerialChain(p, b, 80), 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    CHECK(FirstSample(p) == doctest::Approx(0.75f));
  }

  TEST_CASE("graphstate: a chain edited live keeps rendering through the new order (#1185)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* src = p.CreateObject(YSE::OBJ::D_ADD, "0.5");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    REQUIRE(src != nullptr);
    REQUIRE(dac != nullptr);
    YSE::pHandle* tail = BuildSerialChain(p, src, 70);
    p.Connect(tail, 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    REQUIRE(FirstSample(p) == doctest::Approx(0.5f));

    // Lengthen it past the end: the new objects join the compiled order.
    p.Disconnect(tail, 0, dac, 0);
    YSE::pHandle* half = p.CreateObject(YSE::OBJ::D_MULTIPLY, "0.5");
    REQUIRE(half != nullptr);
    p.Connect(tail, 0, half, 0);
    p.Connect(BuildSerialChain(p, half, 10), 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    CHECK(FirstSample(p) == doctest::Approx(0.25f));
  }

} // TEST_SUITE("patcher")
