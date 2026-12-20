// Regression tests for RT-safe live SetParams (issue #234).
//
// Before this change, pHandle::SetParams re-parsed a live object's params in
// place on the control thread — writing scalar fields through void* and
// letting PARM_PARSE grow/shrink the very inputs/outputs vectors the audio
// thread indexes while rendering the pinned snapshot (a reallocation UAF).
//
// Now (see docs/design/patcher_live_params.md):
//  - scalar params are pre-parsed into a POD plan and applied by the audio
//    thread at the top of the next Calculate (deferred, allocation-free);
//  - pin-count / string re-parses build a replacement object off the live
//    path and publish it with the usual GraphState swap, preserving handle
//    identity, storage ID, GUI properties, and surviving connections.
//
// These tests drive patcherImplementation directly (Calculate is the
// audio-thread entry point). No audio device required.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <climits>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "dsp/patcherInsert.hpp"
#include "patcher/parameters.h"
#include "patcher/patcher.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "sinks.hpp"
#include "support/timer_pacing.hpp"

using TestHelpers::MultiSink;
using YSE::PATCHER::patcherImplementation;

TEST_SUITE("patcher") {

  // ---- Scalar path: deferred apply on the audio thread ----

  TEST_CASE("setparams: scalar params defer to the next Calculate") {
    patcherImplementation p(1, nullptr);
    // A sound has the patcher and plays it: only a patcher in a render run
    // defers. One nothing renders, or whose sound is not playing, applies the
    // plan at once (issues #1409, #1414, below).
    REQUIRE(p.Mount());
    p.Calculate(YSE::T_DSP);
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "1.5");
    REQUIRE(f != nullptr);
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(1.5f));

    // The stored param string updates eagerly (GetParams/DumpJSON coherence),
    // but the live field must not move until the audio thread applies it.
    f->SetParams("42.5");
    CHECK(f->GetParams() == "42.5");
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(1.5f));

    p.Calculate(YSE::T_DSP);
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(42.5f));
  }

  TEST_CASE("setparams: a plan queued for a deleted object never lands on a newer one (#1426)") {
    // A deleted object can be freed with its plan still queued, when the run
    // it waits for renders no further block. An object allocated at the same
    // address is another one, and keeps its own value.
    patcherImplementation p(1, nullptr);
    REQUIRE(p.Mount());
    p.Calculate(YSE::T_DSP); // in a run: a plan waits for the next block
    for (int i = 0; i < 20; i++) {
      YSE::pHandle* doomed = p.CreateObject(YSE::OBJ::G_FLOAT, "1");
      REQUIRE(doomed != nullptr);
      doomed->SetParams("99");
      p.DeleteObject(doomed);
      REQUIRE(TestHelpers::pacedUntil(2000, [&] { return p.PendingRetired() == 0; }));
      YSE::pHandle* fresh = p.CreateObject(YSE::OBJ::G_FLOAT, "1");
      REQUIRE(fresh != nullptr);
      p.Calculate(YSE::T_DSP);
      CHECK(std::stof(fresh->GetGuiValue()) == doctest::Approx(1.f));
      p.DeleteObject(fresh);
    }
  }

  TEST_CASE("setparams: a scalar re-parse does not republish or retire anything") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* sine = p.CreateObject(YSE::OBJ::D_SINE, "440");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    p.Connect(sine, 0, dac, 0);
    p.Calculate(YSE::T_DSP);
    REQUIRE_FALSE(p.output[0].isSilent());

    // Scalar params ride the queue; no GraphState is rebuilt and no object is
    // replaced, so the retire lists must not grow — that is the observable
    // difference from the structural path (and it is why in-flight DSP state
    // survives a frequency tweak).
    // Pinned, so the background pool frees nothing between the two counts.
    const YSE::PATCHER::patcherImplementation::objectPin pin(p);
    const std::size_t retiredBefore = p.PendingRetired();
    const unsigned int idBefore = sine->GetID();
    sine->SetParams("880");
    CHECK(p.PendingRetired() == retiredBefore);
    CHECK(sine->GetID() == idBefore);
    CHECK(sine->GetParams() == "880");

    p.Calculate(YSE::T_DSP);
    CHECK_FALSE(p.output[0].isSilent());
  }

  TEST_CASE("setparams: a queued scalar plan for a deleted object is dropped safely") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "0");
    REQUIRE(f != nullptr);

    // Enqueue, then delete before the audio thread drains. The plan's target
    // is absent from the pinned snapshot, so the ops must be dropped without
    // touching the retired object (an ASan build trips otherwise).
    f->SetParams("7");
    p.DeleteObject(f);
    p.Calculate(YSE::T_DSP);
    p.Calculate(YSE::T_DSP);
  }

  TEST_CASE("setparams: empty args reset a scalar object to its defaults, like a rebuild (#935)") {
    // "" used to be a no-op here while it rebuilt a structural object with
    // its defaults. One rule now: the object becomes what CreateObject(type,
    // "") would build.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* bare = p.CreateObject(YSE::OBJ::G_FLOAT, "");
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "3");
    REQUIRE(std::stof(f->GetGuiValue()) == doctest::Approx(3.f));
    f->SetParams("");
    CHECK(f->GetParams().empty());
    p.Calculate(YSE::T_DSP);
    CHECK(f->GetGuiValue() == bare->GetGuiValue());
  }

  // ---- A patcher nothing renders (issue #1409) ----
  //
  // The queued plan is drained by the next block, and a patcher that is not
  // mounted on a sound and has no insert built on it renders none: the edit
  // never landed, GetParams() answered the new args while the object kept the
  // old ones, and after 64 edits further ones were dropped with "param queue
  // full". Such a patcher has no reader on another thread, so the plan is now
  // written at once, under the patcher's lock. #1218 had fixed `.metro` and
  // `.clocker` alone, by making their parameters control-side.

  namespace {
    // What the object sends for `input` on its hot inlet, as a number.
    float SendThrough(YSE::pHandle* object, MultiSink& sink, int input) {
      sink.reset();
      object->SetIntData(0, input);
      if (sink.gotFloat) return sink.floatValue;
      if (sink.gotInt) return static_cast<float>(sink.intValue);
      FAIL_CHECK("the object sent no number");
      return -1.f;
    }
  } // namespace

  TEST_CASE("setparams: a scalar edit lands at once on a patcher nothing renders (#1409)") {
    // The objects and numbers of the issue's table, through the host's
    // YSE::patcher as in its repro: created, never given to a sound or an
    // insert, no Calculate anywhere.
    struct Row {
      const char* type;
      const char* args;
      const char* edited;
      int input;
      float before;
      float after;
    };
    const Row rows[] = {
        {YSE::OBJ::G_ADD, "5", "100", 1, 6.f, 101.f},
        {YSE::OBJ::G_MULTIPLY, "2", "10", 3, 6.f, 30.f},
        {YSE::OBJ::G_CLIP, "0 10", "0 2", 7, 7.f, 2.f},
        {YSE::OBJ::G_SCALE, "0 10 0 100", "0 10 0 1000", 5, 50.f, 500.f},
        {YSE::OBJ::G_POW, "2", "3", 2, 4.f, 8.f},
    };
    for (const Row& row : rows) {
      CAPTURE(row.type);
      MultiSink sink;
      YSE::pHandle hSink(&sink);
      YSE::patcher patch;
      patch.create(1);
      YSE::pHandle* object = patch.CreateObject(row.type, row.args);
      REQUIRE(object != nullptr);
      patch.Connect(object, 0, &hSink, 0);
      CHECK_FALSE(patch.IsMounted());

      CHECK(SendThrough(object, sink, row.input) == doctest::Approx(row.before));
      object->SetParams(row.edited);
      CHECK(object->GetParams() == row.edited);
      CHECK(SendThrough(object, sink, row.input) == doctest::Approx(row.after));

      patch.Disconnect(object, 0, &hSink, 0);
    }
  }

  TEST_CASE("setparams: every edit to a patcher nothing renders lands, past the queue's 64 "
            "(#1409)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "0");
    REQUIRE(f != nullptr);
    int landed = 0;
    for (int i = 1; i <= 200; ++i) {
      f->SetParams(std::to_string(i));
      if (std::stof(f->GetGuiValue()) == static_cast<float>(i)) ++landed;
    }
    CHECK(landed == 200);
    CHECK(f->GetParams() == "200");
  }

  TEST_CASE("setparams: a patcher a sound let go of applies at once, after what was queued "
            "(#1409)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "1");
    YSE::pHandle* gone = p.CreateObject(YSE::OBJ::G_FLOAT, "0");
    REQUIRE(f != nullptr);
    REQUIRE(gone != nullptr);

    // Mounted and playing: a block has started the sound's render run, so
    // the edits wait for the next one.
    REQUIRE(p.Mount());
    p.Calculate(YSE::T_DSP);
    f->SetParams("2");
    gone->SetParams("5");
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(1.f));
    p.DeleteObject(gone); // its plan stays queued, for an object no longer in the graph

    // The sound lets go in the middle of its run (deleted while playing, so
    // no block ended the run), with both plans still queued. The next edit
    // lands at once, and lands last: the stale "2" goes first, and the
    // deleted object's plan is dropped.
    CHECK_FALSE(p.ReleaseFromSound());
    f->SetParams("3");
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(3.f));

    // A sound mounting it again starts outside a run, whatever run the last
    // one left behind (issue #1414): until it plays, an edit lands at once.
    REQUIRE(p.Mount());
    f->SetParams("4");
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(4.f));
    // And its first block finds nothing queued to bring the "2" back.
    p.Calculate(YSE::T_DSP);
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(4.f));
    CHECK(f->GetParams() == "4");
  }

  TEST_CASE("setparams: a patcher with an insert built on it defers once the insert renders, "
            "before create() too (#1409, #1414)") {
    MULTICHANNELBUFFER io(1);
    io[0].resize(128);

    SUBCASE("insert built after create()") {
      YSE::patcher patch;
      patch.create(1);
      YSE::pHandle* f = patch.CreateObject(YSE::OBJ::G_FLOAT, "1.5");
      REQUIRE(f != nullptr);
      {
        YSE::DSP::patcherInsert insert(patch);
        // Built, not processed yet (not attached, or its host is not
        // rendering): no block has started a run, so the edit lands at once
        // (issue #1414).
        f->SetParams("2.5");
        CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(2.5f));
        // From its first block on, the insert renders the graph whenever its
        // host does: the plan waits for its block, as it does for a sound's.
        insert.process(io);
        f->SetParams("42.5");
        CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(2.5f));
        insert.process(io);
        CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(42.5f));
      }
      // The insert is gone, and with it the last renderer.
      f->SetParams("7");
      CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(7.f));
    }

    SUBCASE("insert built before create()") {
      YSE::patcher patch;
      YSE::DSP::patcherInsert insert(patch);
      patch.create(1);
      YSE::pHandle* f = patch.CreateObject(YSE::OBJ::G_FLOAT, "1.5");
      REQUIRE(f != nullptr);
      f->SetParams("2.5");
      CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(2.5f));
      insert.process(io);
      f->SetParams("42.5");
      CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(2.5f));
      insert.process(io);
      CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(42.5f));
    }

    SUBCASE("a new insert on a patcher an insert rendered") {
      // The first insert rendered and went away in its run; the next one
      // starts outside a run, like a sound mounting the patcher.
      YSE::patcher patch;
      patch.create(1);
      YSE::pHandle* f = patch.CreateObject(YSE::OBJ::G_FLOAT, "1.5");
      REQUIRE(f != nullptr);
      {
        YSE::DSP::patcherInsert first(patch);
        first.process(io);
      }
      YSE::DSP::patcherInsert second(patch);
      f->SetParams("3.5");
      CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(3.5f));
    }
  }

  // ---- A mounted patcher whose sound is not playing (issue #1414) ----
  //
  // A sound renders its patcher only while it plays: stopped, paused or
  // virtual, its dsp() returns before Calculate. #1409 applied an edit at once
  // only on a patcher nothing has mounted, so a mounted, silent patcher still
  // queued it: the object kept its old arguments while GetParams() reported
  // the new ones, a host-side SetIntData computed with the old ones, and past
  // 64 edits the queue dropped them. The render claim tells the two apart: a
  // renderer holds it from its first rendered block to the first it does not
  // render (EndRun, which the sound calls), and outside that run a control
  // thread takes it for the stores.

  TEST_CASE("setparams: a mounted patcher whose sound is not playing applies at once (#1414)") {
    MultiSink sink;
    YSE::pHandle hSink(&sink);
    patcherImplementation p(1, nullptr);
    YSE::pHandle* add = p.CreateObject(YSE::OBJ::G_ADD, "5");
    REQUIRE(add != nullptr);
    p.Connect(add, 0, &hSink, 0);

    // The issue's repro: mounted, never played.
    REQUIRE(p.Mount());
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(6.f));
    add->SetParams("100");
    CHECK(add->GetParams() == "100");
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(101.f));

    // Playing: the edit waits for the next block.
    p.Calculate(YSE::T_DSP);
    add->SetParams("20");
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(101.f));
    p.Calculate(YSE::T_DSP);
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(21.f));

    // An edit queued in the last block of the run lands when the run ends,
    // not at the next play: the first block the sound does not render.
    add->SetParams("30");
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(21.f));
    p.EndRun();
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(31.f));
    p.EndRun(); // every silent block calls it: nothing more to do

    // Stopped: at once again, every edit, well past the queue's 64.
    for (int i = 1; i <= 200; ++i) {
      add->SetParams(std::to_string(i));
      CHECK(SendThrough(add, sink, 1) == doctest::Approx(static_cast<float>(i + 1)));
    }

    // Playing again: the run is back, and with it the wait for a block.
    p.Calculate(YSE::T_DSP);
    add->SetParams("50");
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(201.f));
    p.Calculate(YSE::T_DSP);
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(51.f));
    CHECK(add->GetParams() == "50");

    p.Disconnect(add, 0, &hSink, 0);
  }

  TEST_CASE("setparams: a sound's run ends with its plans landed in order (#1414)") {
    // Several plans for two objects queued during a run all land when it
    // ends, in order, so the newest edit of each object is the one that stays;
    // a plan for an object deleted meanwhile is dropped.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* a = p.CreateObject(YSE::OBJ::G_FLOAT, "0");
    YSE::pHandle* b = p.CreateObject(YSE::OBJ::G_FLOAT, "0");
    YSE::pHandle* gone = p.CreateObject(YSE::OBJ::G_FLOAT, "0");
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    REQUIRE(gone != nullptr);
    REQUIRE(p.Mount());
    p.Calculate(YSE::T_DSP);

    a->SetParams("1");
    b->SetParams("10");
    gone->SetParams("5");
    a->SetParams("2");
    b->SetParams("20");
    p.DeleteObject(gone);
    CHECK(std::stof(a->GetGuiValue()) == doctest::Approx(0.f));
    CHECK(std::stof(b->GetGuiValue()) == doctest::Approx(0.f));

    p.EndRun();
    CHECK(std::stof(a->GetGuiValue()) == doctest::Approx(2.f));
    CHECK(std::stof(b->GetGuiValue()) == doctest::Approx(20.f));

    // Nothing is left for the next run to bring back.
    a->SetParams("3");
    CHECK(std::stof(a->GetGuiValue()) == doctest::Approx(3.f));
    p.Calculate(YSE::T_DSP);
    CHECK(std::stof(a->GetGuiValue()) == doctest::Approx(3.f));
    CHECK(std::stof(b->GetGuiValue()) == doctest::Approx(20.f));
  }

  TEST_CASE("setparams: a sound mounting a patcher another left mid-run starts outside a run "
            "(#1414)") {
    // The first sound is deleted while it plays: no silent block ends its
    // run, and an edit is still queued for its next block. The next sound to
    // mount the patcher lands that edit and starts outside a run, so the
    // patcher takes edits at once until it plays.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* f = p.CreateObject(YSE::OBJ::G_FLOAT, "1");
    REQUIRE(f != nullptr);
    REQUIRE(p.Mount());
    p.Calculate(YSE::T_DSP);
    f->SetParams("2");
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(1.f));
    CHECK_FALSE(p.ReleaseFromSound());

    REQUIRE(p.Mount());
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(2.f));
    f->SetParams("3");
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(3.f));
    p.Calculate(YSE::T_DSP);
    f->SetParams("4");
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(3.f));
    p.EndRun();
    CHECK(std::stof(f->GetGuiValue()) == doctest::Approx(4.f));
  }

  // ---- An insert whose host stopped processing it (issue #1415) ----
  //
  // #1414 gives an insert a render run from the first block it processes, but
  // nothing ended it: when the host stops processing the insert (its sound is
  // stopped, paused or virtual, a channel skips its inserts, it is bypassed
  // or detached), process() is simply no longer called. The run went on, and
  // with it the queue: the object kept its old arguments while GetParams()
  // reported the new ones, a host-side SetIntData computed with the old ones,
  // and past 64 edits the queue dropped them. The engine now ends the run
  // between blocks, on the first block it renders without the insert
  // (EndIdleInsertRuns). These cases play the engine: a block processes the
  // insert or not, then the engine's walk runs.

  namespace {
    // One block of the engine: the host processes `insert` or skips it, and
    // the engine's walk follows, as deviceManager::renderOneBlock does.
    void EngineBlock(YSE::DSP::patcherInsert& insert, MULTICHANNELBUFFER& io, bool processed) {
      if (processed) insert.process(io);
      patcherImplementation::EndIdleInsertRuns();
    }
  } // namespace

  TEST_CASE("setparams: an insert's run ends on the first block its host does not process it "
            "(#1415)") {
    MultiSink sink;
    YSE::pHandle hSink(&sink);
    YSE::patcher patch;
    patch.create(1);
    YSE::pHandle* add = patch.CreateObject(YSE::OBJ::G_ADD, "5");
    REQUIRE(add != nullptr);
    patch.Connect(add, 0, &hSink, 0);
    MULTICHANNELBUFFER io(1);
    io[0].resize(128);
    YSE::DSP::patcherInsert insert(patch);

    // Processed: the edit waits for the next block, and the walk after a
    // block that processed the insert leaves the run alone.
    EngineBlock(insert, io, true);
    add->SetParams("100");
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(6.f));
    EngineBlock(insert, io, true);
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(101.f));

    // An edit queued after the last block the host processed lands when the
    // run ends: on the first block the engine renders without the insert.
    add->SetParams("20");
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(101.f));
    EngineBlock(insert, io, false);
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(21.f));

    // The issue's repro: no longer processed, so every edit lands at once,
    // well past the queue's 64, whether more blocks go by or not.
    for (int i = 1; i <= 200; ++i) {
      add->SetParams(std::to_string(i));
      CHECK(add->GetParams() == std::to_string(i));
      CHECK(SendThrough(add, sink, 1) == doctest::Approx(static_cast<float>(i + 1)));
      if (i % 50 == 0) EngineBlock(insert, io, false);
    }

    // Processed again: the run is back, and with it the wait for a block.
    EngineBlock(insert, io, true);
    add->SetParams("50");
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(201.f));
    EngineBlock(insert, io, true);
    CHECK(SendThrough(add, sink, 1) == doctest::Approx(51.f));

    patch.Disconnect(add, 0, &hSink, 0);
  }

  TEST_CASE("setparams: a patcher is on the engine's insert list while an insert is built on it "
            "(#1415)") {
    // Four patchers join the list the engine walks and leave it from its
    // middle, its head, its tail and as its only entry, and the walk still
    // ends the run of every patcher left on it. One that is gone must not be
    // reached: under ASan, a walk over a freed patcher is a use after free.
    MULTICHANNELBUFFER io(1);
    io[0].resize(128);
    struct Rig {
      YSE::patcher patch;
      YSE::pHandle* f = nullptr;
      std::unique_ptr<YSE::DSP::patcherInsert> insert;
      std::unique_ptr<YSE::DSP::patcherInsert> second;
    };
    std::vector<std::unique_ptr<Rig>> rigs;
    for (int i = 0; i < 4; ++i) {
      rigs.push_back(std::make_unique<Rig>());
      Rig& rig = *rigs.back();
      rig.patch.create(1);
      rig.f = rig.patch.CreateObject(YSE::OBJ::G_FLOAT, "0");
      REQUIRE(rig.f != nullptr);
      rig.insert = std::make_unique<YSE::DSP::patcherInsert>(rig.patch);
      rig.second = std::make_unique<YSE::DSP::patcherInsert>(rig.patch);
    }
    // One engine block that processes every insert left, then an edit to
    // each, which waits in its run; then a block that processes none, whose
    // walk ends every run and lands the edits.
    auto round = [&](float value) {
      for (auto& rig : rigs) {
        if (rig != nullptr) rig->insert->process(io);
      }
      patcherImplementation::EndIdleInsertRuns();
      for (auto& rig : rigs) {
        if (rig == nullptr) continue;
        rig->f->SetParams(std::to_string(value));
        CHECK(std::stof(rig->f->GetGuiValue()) != doctest::Approx(value));
      }
      patcherImplementation::EndIdleInsertRuns();
      for (auto& rig : rigs) {
        if (rig != nullptr) CHECK(std::stof(rig->f->GetGuiValue()) == doctest::Approx(value));
      }
    };

    // A second insert going leaves its patcher on the list: the first one
    // still renders it.
    for (auto& rig : rigs)
      rig->second.reset();
    round(1.f);

    // Joining puts a patcher at the head, so the list runs 3, 2, 1, 0. Take
    // out 2 (the middle), then 3 (the head), then 0 (the tail), then 1 (the
    // last one), a round after each.
    for (std::size_t gone : {2u, 3u, 0u, 1u}) {
      CAPTURE(gone);
      rigs[gone].reset();
      round(static_cast<float>(gone + 10));
    }
  }

  // ---- Structural path: replacement object + swap ----

  TEST_CASE("setparams: gGate pin growth keeps identity and surviving connections") {
    MultiSink sinkA, sinkB;
    patcherImplementation p(1, nullptr);
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "2");
    REQUIRE(gate != nullptr);
    REQUIRE(gate->GetOutputs() == 2);

    YSE::pHandle hA(&sinkA), hB(&sinkB);
    p.Connect(gate, 0, &hA, 0);
    p.Connect(gate, 1, &hB, 0);

    const unsigned int idBefore = gate->GetID();
    gate->SetParams("4");

    // The re-parse is structural: visible immediately, same handle, same
    // storage ID, params updated, both wired outlets preserved.
    CHECK(gate->GetOutputs() == 4);
    CHECK(gate->GetID() == idBefore);
    CHECK(gate->GetParams() == "4");
    CHECK(gate->GetConnections(0) == 1);
    CHECK(gate->GetConnections(1) == 1);

    // The replacement routes like a freshly created gGate: select outlet 1,
    // send a value, and the preserved edge must deliver it.
    gate->SetIntData(0, 1);
    gate->SetIntData(1, 99);
    CHECK(sinkA.gotInt);
    CHECK(sinkA.intValue == 99);
    CHECK_FALSE(sinkB.gotInt);

    gate->SetIntData(0, 2);
    gate->SetIntData(1, 55);
    CHECK(sinkB.gotInt);
    CHECK(sinkB.intValue == 55);
  }

  TEST_CASE("setparams: gGate pin shrink drops the removed outlets' edges") {
    MultiSink sinkKept, sinkDropped;
    patcherImplementation p(1, nullptr);
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "4");
    REQUIRE(gate->GetOutputs() == 4);

    YSE::pHandle hKept(&sinkKept), hDropped(&sinkDropped);
    p.Connect(gate, 0, &hKept, 0);
    p.Connect(gate, 3, &hDropped, 0);

    gate->SetParams("2");
    CHECK(gate->GetOutputs() == 2);
    CHECK(gate->GetConnections(0) == 1);

    gate->SetIntData(0, 1);
    gate->SetIntData(1, 12);
    CHECK(sinkKept.gotInt);
    CHECK_FALSE(sinkDropped.gotInt);
    p.Calculate(YSE::T_DSP);
  }

  // Regression for issue #737, on the route that actually reaches it: an
  // editor or binding that walked 0..GetOutputs() before the re-parse holds
  // outlet numbers the object no longer has. Asking about them used to index
  // outputs[] past the end (a heap-buffer-overflow under ASan); it now answers.
  TEST_CASE("setparams: an outlet number cached across a gGate shrink is answered, not read "
            "(issue #737)") {
    MultiSink sinkKept, sinkDropped;
    patcherImplementation p(1, nullptr);
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "4");
    REQUIRE(gate->GetOutputs() == 4);

    YSE::pHandle hKept(&sinkKept), hDropped(&sinkDropped);
    p.Connect(gate, 0, &hKept, 0);
    p.Connect(gate, 3, &hDropped, 0);
    REQUIRE(gate->GetConnections(3) == 1);

    gate->SetParams("2");
    REQUIRE(gate->GetOutputs() == 2);

    // Outlet 3 was real a moment ago and is gone now.
    CHECK(gate->GetConnections(3) == 0u);
    CHECK(gate->GetConnectionTarget(3, 0) == UINT_MAX);
    CHECK(gate->GetConnectionTargetInlet(3, 0) == UINT_MAX);
    // The surviving outlet is untouched.
    CHECK(gate->GetConnections(0) == 1u);
    p.Calculate(YSE::T_DSP);
  }

  TEST_CASE("setparams: gSwitch inlet growth preserves incoming edges") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* noise = p.CreateObject(YSE::OBJ::D_NOISE, "");
    YSE::pHandle* sw = p.CreateObject(YSE::OBJ::G_SWITCH, "2");
    REQUIRE(sw->GetInputs() == 3); // selector + 2 value inlets
    p.Connect(noise, 0, sw, 0);
    REQUIRE(noise->GetConnections(0) == 1);

    sw->SetParams("4");
    CHECK(sw->GetInputs() == 5);
    // The buffer edge into the surviving inlet was rewired onto the
    // replacement — the source outlet still has exactly one live target.
    CHECK(noise->GetConnections(0) == 1);
    p.Calculate(YSE::T_DSP);
  }

  TEST_CASE("setparams: gRoute list re-parse rebuilds the outlet set") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* route = p.CreateObject(YSE::OBJ::G_ROUTE, "a b");
    REQUIRE(route->GetOutputs() == 3); // one per token + fall-through

    route->SetParams("x y z");
    CHECK(route->GetOutputs() == 4);
    CHECK(route->GetParams() == "x y z");
  }

  TEST_CASE("setparams: gReceive dataName re-parse redirects value delivery") {
    MultiSink sink;
    patcherImplementation p(1, nullptr);
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "alpha");
    YSE::pHandle hSink(&sink);
    p.Connect(recv, 0, &hSink, 0);

    CHECK(p.PassData(1, "alpha", YSE::T_GUI));
    p.Calculate(YSE::T_DSP);
    CHECK(sink.intValue == 1);

    // Replacing the receiver re-registers it under the new name; the outlet
    // connection to the sink survives the swap.
    recv->SetParams("beta 0");
    CHECK_FALSE(p.PassData(2, "alpha", YSE::T_GUI));
    CHECK(p.PassData(3, "beta", YSE::T_GUI));
    p.Calculate(YSE::T_DSP);
    CHECK(sink.intValue == 3);
  }

  TEST_CASE("setparams: DumpJSON round-trips a live re-parse") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "2");
    YSE::pHandle* sine = p.CreateObject(YSE::OBJ::D_SINE, "440");
    gate->SetParams("4");
    sine->SetParams("880");

    patcherImplementation copy(1, nullptr);
    copy.ParseJSON(p.DumpJSON());
    REQUIRE(copy.Objects() == 2);
    for (unsigned int i = 0; i < copy.Objects(); i++) {
      YSE::pHandle* h = copy.GetHandleFromList(i);
      if (std::string(h->Type()) == YSE::OBJ::G_GATE) {
        CHECK(h->GetParams() == "4");
        CHECK(h->GetOutputs() == 4);
      } else {
        CHECK(h->GetParams() == "880");
      }
    }
  }

  TEST_CASE("setparams: replacements retire through the background pool") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "2");

    for (int i = 0; i < 50; ++i) {
      gate->SetParams(i % 2 == 0 ? "3" : "2");
      p.Calculate(YSE::T_DSP);
    }

    // Same drain pattern as the #227 reclaim test: keep the epoch moving so
    // the pool can cross the +2 grace for the retired objects and graphs. The
    // budget is counted in deliveries of the suite's reference timer rather than
    // in milliseconds (issue #753), so it stretches with machine load exactly as
    // the background pool does.
    int spins = 0;
    TestHelpers::pacedPump(
        2000, [&] { return p.PendingRetired() <= 4; },
        [&] {
          gate->SetParams(spins++ % 2 == 0 ? "3" : "2");
          p.Calculate(YSE::T_DSP);
          p.Calculate(YSE::T_DSP);
          p.Calculate(YSE::T_DSP);
        });
    CHECK(p.PendingRetired() <= 4);
  }

  // ---- Concurrency: live SetParams against a rendering patcher ----
  //
  // The #234 acceptance: concurrent pHandle::SetParams — including the
  // gGate/gSwitch pin re-parse — against a rendering patcher must be clean
  // under TSan and ASan. This is the seed for the #229 harness extension.

  TEST_CASE("setparams: concurrent re-parse against a rendering patcher") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* sine = p.CreateObject(YSE::OBJ::D_SINE, "440");
    YSE::pHandle* dac = p.CreateObject(YSE::OBJ::D_DAC, "");
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "2");
    YSE::pHandle* sw = p.CreateObject(YSE::OBJ::G_SWITCH, "2");
    // Two stable receivers hammer the gate through the RT-safe value path:
    // "sel" re-selects outlet 1 (a structural replacement resets the
    // selection) and "val" makes the gate index outputs[activeOutlet - 1] on
    // the audio thread — the exact read the old in-place re-parse raced with
    // its pop_back/emplace_back reallocation. A third receiver has its own
    // dataName churned to cover the string-param replacement.
    YSE::pHandle* recvSel = p.CreateObject(YSE::OBJ::G_RECEIVE, "sel");
    YSE::pHandle* recvVal = p.CreateObject(YSE::OBJ::G_RECEIVE, "val");
    YSE::pHandle* recvRep = p.CreateObject(YSE::OBJ::G_RECEIVE, "tgt");
    p.Connect(sine, 0, dac, 0);
    p.Connect(recvSel, 0, gate, 0);
    p.Connect(recvVal, 0, gate, 1);

    // The render thread stands in for a sound, so it mounts the patcher: a
    // patcher nothing renders takes a scalar plan at once (issue #1409), which
    // is only safe because nothing can be reading it.
    REQUIRE(p.Mount());
    std::atomic<bool> stop{false};
    std::thread render([&] {
      while (!stop.load(std::memory_order_acquire)) {
        p.Calculate(YSE::T_DSP);
      }
    });

    // Control thread: scalar re-parses on the DSP object interleaved with
    // structural re-parses (pin growth/shrink on gGate/gSwitch, dataName
    // re-parse on gReceive) and value traffic that fans out into the
    // just-replaced objects during the block.
    for (int i = 0; i < 400; ++i) {
      sine->SetParams(i % 2 == 0 ? "880" : "440");
      gate->SetParams(i % 2 == 0 ? "8" : "2");
      sw->SetParams(i % 2 == 0 ? "5" : "2");
      recvRep->SetParams(i % 2 == 0 ? "tgtB 0" : "tgt 0");
      p.PassData(1, "sel", YSE::T_GUI);
      p.PassData(i, "val", YSE::T_GUI);
      p.PassData(i, "tgt", YSE::T_GUI);
    }

    stop.store(true, std::memory_order_release);
    render.join();

    // The patcher is still coherent: the last re-parse won, and a final
    // block renders the sine through the preserved wiring.
    CHECK(gate->GetOutputs() == 2);
    CHECK(sw->GetInputs() == 3);
    p.Calculate(YSE::T_DSP);
    p.Calculate(YSE::T_DSP);
    CHECK_FALSE(p.output[0].isSilent());
  }

  // A sound that mounts the patcher while a SetParams finds it unrendered must
  // not start reading the object before that SetParams has written it (issue
  // #1409). Mount takes the patcher's lock for this: the stores happen under
  // it, so they come before the mount and before every block after it.
  //
  // Here a thread plays the sound. Before it lets go, it queues a value for
  // the `.+` (PassData takes the lock, so it does that while it still has the
  // patcher), and the first block after its next mount delivers that value,
  // which reads the field the control thread's edits write. Between the two,
  // the sound thread takes no lock but Mount's, so with an unlocked Mount an
  // edit landing while the patcher is unmounted is unordered with that read,
  // and TSan reports it.
  TEST_CASE("concurrency: setparams racing a sound that mounts and lets go of the patcher "
            "(#1409)") {
    MultiSink sink;
    YSE::pHandle hSink(&sink);
    patcherImplementation p(1, nullptr);
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* add = p.CreateObject(YSE::OBJ::G_ADD, "5");
    REQUIRE(recv != nullptr);
    REQUIRE(add != nullptr);
    p.Connect(recv, 0, add, 0);

    std::atomic<bool> stop{false};
    std::atomic<int> mounts{0};
    std::thread sound([&] {
      while (!stop.load(std::memory_order_acquire)) {
        if (!p.Mount()) continue;
        p.Calculate(YSE::T_DSP); // delivers the value queued last time round
        p.Calculate(YSE::T_DSP);
        p.PassData(1, "x", YSE::T_GUI);
        p.ReleaseFromSound();
        mounts.fetch_add(1, std::memory_order_relaxed);
        // Stay away a moment, so edits find the patcher unmounted. A sleep,
        // not a handshake: an atomic the control thread released would order
        // its edit before the next mount and hide the race this looks for.
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
    });

    for (int i = 0; i < 4000; ++i)
      add->SetParams(i % 2 == 0 ? "100" : "5");
    // Let the sound come and go a few times after the last edit too.
    const int seen = mounts.load(std::memory_order_relaxed);
    while (mounts.load(std::memory_order_relaxed) < seen + 4)
      std::this_thread::yield();
    stop.store(true, std::memory_order_release);
    sound.join();

    // Nothing renders now: the next edit is the live value at once.
    REQUIRE_FALSE(p.IsMounted());
    add->SetParams("7");
    p.Connect(add, 0, &hSink, 0);
    add->SetIntData(0, 1);
    CHECK(sink.floatValue == doctest::Approx(8.f));
  }

  // A mounted sound that starts and stops playing while a control thread edits
  // (issue #1414). Outside a run the control thread writes the `.+` field
  // itself; in one, the blocks read it, delivering the values the control
  // thread queues. The render claim orders the two without a block ever
  // waiting (one that meets a write in progress renders silence and tries
  // again), so a broken claim is a race TSan reports.
  TEST_CASE("concurrency: setparams racing a mounted sound that starts and stops (#1414)") {
    MultiSink sink;
    YSE::pHandle hSink(&sink);
    patcherImplementation p(1, nullptr);
    YSE::pHandle* recv = p.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* add = p.CreateObject(YSE::OBJ::G_ADD, "5");
    REQUIRE(recv != nullptr);
    REQUIRE(add != nullptr);
    p.Connect(recv, 0, add, 0);
    REQUIRE(p.Mount());

    std::atomic<bool> stop{false};
    std::atomic<int> runs{0};
    std::thread sound([&] {
      while (!stop.load(std::memory_order_acquire)) {
        // Playing: a few blocks, each delivering what was queued for it.
        for (int b = 0; b < 3; ++b)
          p.Calculate(YSE::T_DSP);
        // Stopped: the sound's dsp() returns before Calculate, every block.
        p.EndRun();
        runs.fetch_add(1, std::memory_order_relaxed);
        // Silent for a moment, so edits find the run over. A sleep, not a
        // handshake, for the reason the test above gives.
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        p.EndRun();
      }
    });

    for (int i = 0; i < 4000; ++i) {
      add->SetParams(i % 2 == 0 ? "100" : "5");
      if (i % 16 == 0) p.PassData(1, "x", YSE::T_GUI);
    }
    const int seen = runs.load(std::memory_order_relaxed);
    while (runs.load(std::memory_order_relaxed) < seen + 4)
      std::this_thread::yield();
    stop.store(true, std::memory_order_release);
    sound.join();

    // Still mounted, and stopped: the next edit is the live value at once.
    REQUIRE(p.IsMounted());
    add->SetParams("7");
    p.Connect(add, 0, &hSink, 0);
    add->SetIntData(0, 1);
    CHECK(sink.floatValue == doctest::Approx(8.f));
  }

  // An insert whose host starts and stops processing it while a control
  // thread edits (issue #1415). The engine thread processes the insert for a
  // few blocks and then skips it, walking the engine's insert list after
  // every block, so the walk ends the run that EnterRun started; the control
  // thread writes the `.+` field outside the run and queues for it in one.
  // Meanwhile a second patcher's insert comes and goes, joining and leaving
  // the list the walk reads. A broken claim or list is a race TSan reports.
  TEST_CASE("concurrency: setparams racing an insert whose host starts and stops processing it "
            "(#1415)") {
    MultiSink sink;
    YSE::pHandle hSink(&sink);
    YSE::patcher patch;
    patch.create(1);
    YSE::pHandle* recv = patch.CreateObject(YSE::OBJ::G_RECEIVE, "x");
    YSE::pHandle* add = patch.CreateObject(YSE::OBJ::G_ADD, "5");
    REQUIRE(recv != nullptr);
    REQUIRE(add != nullptr);
    patch.Connect(recv, 0, add, 0);
    YSE::DSP::patcherInsert insert(patch);

    std::atomic<bool> stop{false};
    std::atomic<int> runs{0};
    std::thread engine([&] {
      MULTICHANNELBUFFER io(1);
      io[0].resize(128);
      while (!stop.load(std::memory_order_acquire)) {
        // The host processes the insert: a few blocks, each delivering what
        // was queued for it.
        for (int b = 0; b < 3; ++b)
          EngineBlock(insert, io, true);
        // Then it stops: the first block without the insert ends the run.
        EngineBlock(insert, io, false);
        runs.fetch_add(1, std::memory_order_relaxed);
        // Silent for a moment, so edits find the run over. A sleep, not a
        // handshake, for the reason the #1409 case above gives.
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        EngineBlock(insert, io, false);
      }
    });

    for (int i = 0; i < 4000; ++i) {
      add->SetParams(i % 2 == 0 ? "100" : "5");
      if (i % 16 == 0) patch.PassData(1, "x");
      if (i % 64 == 0) {
        YSE::patcher other;
        other.create(1);
        YSE::DSP::patcherInsert transient(other);
      }
    }
    const int seen = runs.load(std::memory_order_relaxed);
    while (runs.load(std::memory_order_relaxed) < seen + 4)
      std::this_thread::yield();
    stop.store(true, std::memory_order_release);
    engine.join();

    // The engine's last block skipped the insert: the next edit is the live
    // value at once.
    add->SetParams("7");
    patch.Connect(add, 0, &hSink, 0);
    add->SetIntData(0, 1);
    CHECK(sink.floatValue == doctest::Approx(8.f));
    patch.Disconnect(add, 0, &hSink, 0);
  }

  // ---- Objects that register no parameters (issue #627) ----
  //
  // Parameters::Set read `parms.back()` to decide whether trailing arguments
  // should be appended to a list parameter, without first checking that any
  // parameter is registered at all. For an object with no ADD_PARAM the
  // tokenizer's `currentArg < parms.size()` guard is `0 < 0`, so the very first
  // token took that branch and `back()` dereferenced an empty vector — a
  // segfault on `.mean`, `.togedge`, the trigonometric family, `.abs`/`.sqrt`,
  // `.atodb`/`.dbtoa`, `.mtof`/`.ftom`, `~noise` and the GUI objects.
  //
  // The pinned behaviour: **surplus arguments are ignored**, exactly as they
  // already were for an object that registers *some* parameters and is handed
  // more than it can take. The argument string is still stored verbatim, so
  // GetParams()/DumpJSON round-trip a patch file unchanged rather than
  // silently rewriting it. This is what the parented path (BuildPlanFrom) has
  // always done; the two now agree.

  TEST_CASE("setparams: a parameter set with nothing registered ignores arguments (#627)") {
    // The defect at its narrowest: no Register() call at all, then a non-empty
    // argument string. This is what every no-ADD_PARAM object hands to
    // Parameters::Set from CreateObjectUnlocked.
    YSE::PATCHER::Parameters parms;
    REQUIRE(parms.Count() == 0);

    parms.Set("5");
    CHECK(parms.Get() == "5");

    // More than one token, and a trailing token — the list-append branch that
    // owned the bad read — must be just as harmless.
    parms.Set("5 6 7");
    CHECK(parms.Get() == "5 6 7");

    // A plan built for the same object is the parented equivalent: no scalar
    // writes, nothing applied, the string still stored.
    YSE::PATCHER::Parameters staged;
    staged.Set("8 9");
    YSE::PATCHER::ParamOp ops[4];
    CHECK(parms.BuildPlanFrom(staged, ops, 4) == 0);
    CHECK(parms.Get() == "8 9");
  }

  // Class-level failsafe rather than a list of the objects known to be
  // affected today: every registered type, created through the public
  // CreateObject entry point with an argument it may or may not want. A new
  // object that registers no parameters is covered the day it is added.
  TEST_CASE("setparams: every registered object survives a stray creation argument (#627)") {
    const auto names = YSE::PATCHER::Register().AllNames();
    REQUIRE(names.size() > 0);

    patcherImplementation p(1, nullptr);
    for (const auto& name : names) {
      CAPTURE(name);
      YSE::pHandle* h = p.CreateObject(name, "5");
      REQUIRE(h != nullptr);
      // Every type stores what it was handed, ~dac and ~adc included since
      // they take channel arguments (#1043).
      CHECK(h->GetParams() == "5");
    }
  }

  TEST_CASE("setparams: a no-parameter object round-trips a patch file carrying arguments (#627)") {
    // ParseJSON restores every object through CreateObjectUnlocked with the
    // saved `parms` string, so a patch file whose no-parameter object carries a
    // non-empty value took the crash down the file-loading path — reachable
    // from any hand-edited or older patch.
    const std::vector<const char*> noParamTypes = {
        YSE::OBJ::G_MEAN,          YSE::OBJ::G_TOGEDGE,       YSE::OBJ::G_ABS,
        YSE::OBJ::G_SQRT,          YSE::OBJ::G_ATODB,         YSE::OBJ::G_DBTOA,
        YSE::OBJ::MIDITOFREQUENCY, YSE::OBJ::FREQUENCYTOMIDI, YSE::OBJ::G_SIN,
        YSE::OBJ::G_COSH,
    };

    patcherImplementation p(1, nullptr);
    for (const char* type : noParamTypes) {
      CAPTURE(type);
      REQUIRE(p.CreateObject(type, "5") != nullptr);
    }
    REQUIRE(p.Objects() == (unsigned int)noParamTypes.size());

    patcherImplementation loaded(1, nullptr);
    loaded.ParseJSON(p.DumpJSON());
    REQUIRE(loaded.Objects() == (unsigned int)noParamTypes.size());
    for (unsigned int i = 0; i < loaded.Objects(); i++) {
      YSE::pHandle* h = loaded.GetHandleFromList(i);
      CAPTURE(h->Type());
      // The stray argument survives the round trip verbatim; loading a patch
      // must not quietly rewrite it.
      CHECK(h->GetParams() == "5");
    }
  }

  TEST_CASE("setparams: a stray argument does not disturb a no-parameter object (#627)") {
    // Ignored means ignored: the object still behaves like the bare one. .mean
    // averages from scratch, and a live re-parse on the parented object is the
    // no-op the scalar path already made it.
    MultiSink sink;
    patcherImplementation p(1, nullptr);
    YSE::pHandle* mean = p.CreateObject(YSE::OBJ::G_MEAN, "5");
    REQUIRE(mean != nullptr);

    YSE::pHandle hSink(&sink);
    p.Connect(mean, 0, &hSink, 0);

    mean->SetFloatData(0, 2.f);
    CHECK(sink.floatValue == doctest::Approx(2.f)); // mean of {2}, not of {5, 2}
    mean->SetFloatData(0, 4.f);
    CHECK(sink.floatValue == doctest::Approx(3.f)); // mean of {2, 4}

    mean->SetParams("11 12");
    CHECK(mean->GetParams() == "11 12");
    p.Calculate(YSE::T_DSP);
    mean->SetFloatData(0, 6.f);
    CHECK(sink.floatValue == doctest::Approx(4.f)); // still {2, 4, 6}
  }

  // ---- Whitespace between arguments (issue #936) ----
  //
  // The tokenizer split on every single ' ', so a run of two spaces, or a
  // leading one, produced an empty token, and an empty token on an INT/FLOAT
  // param went to std::stoi("") / std::stof("") and threw. A tab was not a
  // separator at all. Arguments now split on runs of whitespace, like a list
  // message; the string itself is still stored verbatim (#627).

  namespace {
    // Send `value` through a `.clip` and return what came out, so the limits
    // the creation arguments set are observed through the object itself.
    float ClipThrough(patcherImplementation& p, YSE::pHandle* clip, float value) {
      MultiSink sink;
      YSE::pHandle hSink(&sink);
      p.Connect(clip, 0, &hSink, 0);
      clip->SetFloatData(0, value);
      p.Disconnect(clip, 0, &hSink, 0);
      return sink.floatValue;
    }
  } // namespace

  TEST_CASE("setparams: creation arguments split on runs of whitespace (#936)") {
    const char* spellings[] = {"0  10", "  0 10", "0 10  ", "0\t10", " \t0 \r\n 10\t"};
    for (const char* args : spellings) {
      CAPTURE(args);
      patcherImplementation p(1, nullptr);
      YSE::pHandle* clip = nullptr;
      CHECK_NOTHROW(clip = p.CreateObject(YSE::OBJ::G_CLIP, args));
      REQUIRE(clip != nullptr);
      // Both limits landed: 0 and 10, not the -1 / 1 defaults.
      CHECK(ClipThrough(p, clip, 20.f) == doctest::Approx(10.f));
      CHECK(ClipThrough(p, clip, -5.f) == doctest::Approx(0.f));
      CHECK(clip->GetParams() == args);
    }
  }

  TEST_CASE("setparams: whitespace-only creation arguments are the no-argument object (#936)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "   ");
    REQUIRE(gate != nullptr);
    CHECK(gate->GetOutputs() == 2); // .gate's default, as for ""
    YSE::pHandle* clip = p.CreateObject(YSE::OBJ::G_CLIP, " \t ");
    REQUIRE(clip != nullptr);
    CHECK(ClipThrough(p, clip, 5.f) == doctest::Approx(1.f));
  }

  TEST_CASE("setparams: a live re-parse splits on runs of whitespace on both paths (#936)") {
    patcherImplementation p(1, nullptr);

    // Scalar plan (BuildPlanFrom).
    YSE::pHandle* clip = p.CreateObject(YSE::OBJ::G_CLIP, "0 1");
    REQUIRE(clip != nullptr);
    CHECK_NOTHROW(clip->SetParams("  -3\t\t3 "));
    CHECK(clip->GetParams() == "  -3\t\t3 ");
    p.Calculate(YSE::T_DSP);
    CHECK(ClipThrough(p, clip, 9.f) == doctest::Approx(3.f));
    CHECK(ClipThrough(p, clip, -9.f) == doctest::Approx(-3.f));

    // Whitespace only parses like "": the defaults (-1 / 1), as a rebuild or
    // a reload of the stored string would give (#935).
    clip->SetParams("   ");
    p.Calculate(YSE::T_DSP);
    CHECK(clip->GetParams() == "   ");
    CHECK(ClipThrough(p, clip, 9.f) == doctest::Approx(1.f));

    // Structural rebuild (Set on the replacement).
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "2");
    REQUIRE(gate != nullptr);
    CHECK_NOTHROW(gate->SetParams("  4  "));
    CHECK(gate->GetOutputs() == 4);
    CHECK(gate->GetParams() == "  4  ");
  }

  TEST_CASE("setparams: a patch file's parms string splits on whitespace and round-trips (#936)") {
    // ParseJSON restores each object through the same Parameters::Set, so a
    // hand-edited `parms` with a double space or a tab loads, and re-saving
    // writes the string back exactly as it was read.
    patcherImplementation p(1, nullptr);
    REQUIRE(p.CreateObject(YSE::OBJ::G_CLIP, "0  10\t") != nullptr);
    const std::string saved = p.DumpJSON();

    patcherImplementation loaded(1, nullptr);
    CHECK_NOTHROW(loaded.ParseJSON(saved));
    REQUIRE(loaded.Objects() == 1u);
    YSE::pHandle* clip = loaded.GetHandleFromList(0);
    CHECK(clip->GetParams() == "0  10\t");
    CHECK(ClipThrough(loaded, clip, 20.f) == doctest::Approx(10.f));
    CHECK(loaded.DumpJSON() == saved);
  }

  // ---- Arguments a live SetParams leaves out (issue #935) ----
  //
  // The scalar path wrote only the parameters the new string named and kept
  // the rest, while GetParams / DumpJSON recorded only the shorter string, so
  // the saved patch reloaded to a different object than the live one. The
  // structural path rebuilds, so omitted arguments took their defaults there.
  // One rule now, the rebuild's: a live SetParams(args) leaves the object
  // CreateObject(type, args) would build, and DumpJSON reloads to it.

  TEST_CASE("setparams: an omitted scalar argument takes its default, and the dump reloads to the "
            "live object (#935)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* clip = p.CreateObject(YSE::OBJ::G_CLIP, "-5 10");
    REQUIRE(clip != nullptr);
    REQUIRE(ClipThrough(p, clip, 20.f) == doctest::Approx(10.f));

    clip->SetParams("-3"); // low -3; high left out, so its default 1
    CHECK(clip->GetParams() == "-3");
    p.Calculate(YSE::T_DSP);
    CHECK(ClipThrough(p, clip, 20.f) == doctest::Approx(1.f)); // was 10: high kept
    CHECK(ClipThrough(p, clip, -20.f) == doctest::Approx(-3.f));

    // Round trip: the saved patch builds the object that is playing.
    const std::string saved = p.DumpJSON();
    patcherImplementation loaded(1, nullptr);
    loaded.ParseJSON(saved);
    REQUIRE(loaded.Objects() == 1u);
    YSE::pHandle* reloaded = loaded.GetHandleFromList(0);
    CHECK(reloaded->GetParams() == "-3");
    CHECK(ClipThrough(loaded, reloaded, 20.f) == doctest::Approx(1.f));
    CHECK(ClipThrough(loaded, reloaded, -20.f) == doctest::Approx(-3.f));
    CHECK(loaded.DumpJSON() == saved);
  }

  TEST_CASE("setparams: empty args reset both kinds of object and round-trip (#935)") {
    patcherImplementation p(1, nullptr);
    YSE::pHandle* clip = p.CreateObject(YSE::OBJ::G_CLIP, "-5 10"); // scalar
    YSE::pHandle* gate = p.CreateObject(YSE::OBJ::G_GATE, "3"); // structural
    REQUIRE(clip != nullptr);
    REQUIRE(gate != nullptr);

    clip->SetParams("");
    gate->SetParams("");
    p.Calculate(YSE::T_DSP);
    CHECK(clip->GetParams().empty());
    CHECK(gate->GetParams().empty());
    CHECK(ClipThrough(p, clip, 20.f) == doctest::Approx(1.f)); // defaults -1 / 1
    CHECK(ClipThrough(p, clip, -20.f) == doctest::Approx(-1.f));
    CHECK(gate->GetOutputs() == 2);

    patcherImplementation loaded(1, nullptr);
    loaded.ParseJSON(p.DumpJSON());
    REQUIRE(loaded.Objects() == 2u);
    for (unsigned int i = 0; i < loaded.Objects(); i++) {
      YSE::pHandle* h = loaded.GetHandleFromList(i);
      CAPTURE(h->Type());
      CHECK(h->GetParams().empty());
      if (std::string(h->Type()) == YSE::OBJ::G_GATE) {
        CHECK(h->GetOutputs() == 2);
      } else {
        CHECK(ClipThrough(loaded, h, 20.f) == doctest::Approx(1.f));
      }
    }
  }

  TEST_CASE("setparams: a bad argument leaves the scalar object and its string alone (#935)") {
    // The new args are parsed into a staged object first; a throw there must
    // not have queued a plan or touched the stored string.
    patcherImplementation p(1, nullptr);
    YSE::pHandle* clip = p.CreateObject(YSE::OBJ::G_CLIP, "-5 10");
    REQUIRE(clip != nullptr);
    CHECK_THROWS(clip->SetParams("2 nope"));
    p.Calculate(YSE::T_DSP);
    CHECK(clip->GetParams() == "-5 10");
    CHECK(ClipThrough(p, clip, 20.f) == doctest::Approx(10.f));
    CHECK(ClipThrough(p, clip, -20.f) == doctest::Approx(-5.f));
  }

} // TEST_SUITE("patcher")
