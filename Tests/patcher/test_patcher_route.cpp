// Tests for .route (issue #672) — route a message by what its first item
// matches, and take that item off.
//
// The object had two defects, and both are pinned here because both are the
// kind a plausible implementation reintroduces:
//
//   - **the matched selector was never stripped.** What .route implemented was
//     Max's `routepass`, while the engine's own .sel documentation described
//     Max's `route` ("a list is matched on its first element alone and the rest
//     is dropped — .route is the object that keeps the remainder"). Every
//     "which outlet fired" assertion passes either way, so what *arrives* at
//     the sink is asserted here, never merely where it arrived.
//   - **a float could not match.** The matcher compared std::to_string(value)
//     against the selector text, and std::to_string(5.f) is "5.000000", a
//     spelling no hand-written selector ever has — so `.route 5` could not
//     match the float 5.0 and `.route 5.0` could not either. The float cases
//     are asserted directly.
//
// The stripped remainder has a *kind*, which is the subtle half of the fix: the
// patcher carries a list as text, so `foo 1` has to come back out as the int 1
// rather than as a one-element list, `foo 1.5` as a float, and `foo` alone as a
// bang. Each of those shapes has its own case.
//
// Issue #679 adds the third defect, a *shape* one this time: a bare `.route`
// had no outlets at all, so it silently swallowed everything sent to it, where
// Max's no-argument `route` has two outlets and matches the number 0 — the same
// sentence of Max's reference `.sel` already reproduces. The outlets are now
// built in the constructor as well as in the parameter callbacks, so the
// invariant "there is always at least one match outlet and a fall-through"
// holds from construction and no handler has to check.
//
// Issue #1721: the remainder was a new string for every message, on whichever
// thread sent it. It now comes from texts that the process shares, so the last
// cases count allocations, and check that no remainder gets into another one.
//
// No audio device required.

#include <doctest/doctest.h>
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include "patcher/patcher.hpp"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pEnums.h"
#include "patcher/inlet.h"
#include "patcher/genericObjects/gRoute.h"
#include "patcher/meeting.hpp"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {
  using TestHelpers::FloatSink;
  using TestHelpers::MultiSink;
  using TestHelpers::OrderSink;
  using YSE::PATCHER::gRoute;

  // One order-logging sink per outlet, all sharing one log. Outlet i is tagged
  // 'a' + i, so a single message reads back as the outlet it left by — and,
  // because OrderSink records the kind and the value too, as exactly what left
  // it. A sink per outlet rather than one on the outlet under test is what
  // makes "exactly one outlet fired" assertable.
  struct Rig {
    gRoute op;
    std::vector<std::unique_ptr<OrderSink>> sinks;
    std::vector<char> order;

    // A bare `.route`, with no SetParams call at all — the object as the
    // registry hands it over (#679).
    Rig() {
      Wire();
    }

    explicit Rig(const std::string& args) {
      op.SetParams(args);
      Wire();
    }

    void Wire() {
      for (int i = 0; i < op.NumOutputs(); i++) {
        sinks.push_back(std::unique_ptr<OrderSink>(new OrderSink()));
        sinks.back()->tag = (char)('a' + (i % 26));
        sinks.back()->log = &order;
        op.ConnectOutlet(sinks.back()->GetInlet(0), i);
        sinks.back()->ConnectInlet(op.GetOutlet(i), 0);
      }
    }

    void Bang() {
      op.GetInlet(0)->SetBang(YSE::T_GUI);
    }
    void Int(int value) {
      op.GetInlet(0)->SetInt(value, YSE::T_GUI);
    }
    void Float(float value) {
      op.GetInlet(0)->SetFloat(value, YSE::T_GUI);
    }
    void List(const std::string& text) {
      op.GetInlet(0)->SetList(text, YSE::T_GUI);
    }

    // The outlets that fired, in order, as tags.
    std::string Log() const {
      return std::string(order.begin(), order.end());
    }
    OrderSink& Sink(int index) {
      return *sinks[(std::size_t)index];
    }
    OrderSink& RestSink() {
      return *sinks.back();
    }
    int Total() const {
      int t = 0;
      for (const auto& s : sinks)
        t += s->count;
      return t;
    }
    void Reset() {
      order.clear();
      for (auto& s : sinks)
        s->count = 0;
    }
  };
} // namespace

TEST_SUITE("patcher") {

  // ─── the headline: the matched selector is consumed ──────────────────────────

  TEST_CASE("route: a matched list arrives without its selector (#672)") {
    // Max: "the rest of the message is sent out the outlet that corresponds to
    // that argument". The object used to forward "note 60 100" whole, which is
    // routepass's contract, not this one's.
    Rig rig("note ctl");
    rig.List("note 60 100");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::LIST);
    CHECK(rig.Sink(0).lastList == std::string("60 100"));
  }

  TEST_CASE("route: a remainder of one number arrives as that number (#672)") {
    // Not a one-element list: in Max `route foo` turns `foo 1` into the int 1,
    // and everything downstream that tells an int from a list (.i, .sel, .match)
    // has to see the same thing here.
    Rig rig("note");
    rig.List("note 60");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::INT);
    CHECK(rig.Sink(0).lastInt == 60);
  }

  TEST_CASE("route: a remainder spelled as a float arrives as a float (#672)") {
    // The int/float decision is the spelling, the test .trigger and .match
    // already share — so a patch that sent `note 60` does not get `60.` back.
    Rig rig("note");
    rig.List("note 60.5");
    CHECK(rig.Sink(0).lastKind == OrderSink::FLOAT);
    CHECK(rig.Sink(0).lastFloat == doctest::Approx(60.5f));

    rig.Reset();
    rig.List("note 60.");
    CHECK(rig.Sink(0).lastKind == OrderSink::FLOAT);
    CHECK(rig.Sink(0).lastFloat == doctest::Approx(60.f));

    rig.Reset();
    rig.List("note 1e3");
    CHECK(rig.Sink(0).lastKind == OrderSink::FLOAT);
    CHECK(rig.Sink(0).lastFloat == doctest::Approx(1000.f));
  }

  TEST_CASE("route: a whole number too large for an int arrives as a float (#672)") {
    // Casting a float outside the int range is undefined behaviour, so the
    // value is kept rather than the type.
    Rig rig("note");
    rig.List("note 5000000000");
    CHECK(rig.Sink(0).lastKind == OrderSink::FLOAT);
    CHECK(rig.Sink(0).lastFloat == doctest::Approx(5000000000.f));
  }

  TEST_CASE("route: a remainder of one symbol arrives as a list (#672)") {
    // A lone symbol has no type of its own in this patcher, so it stays text.
    Rig rig("set");
    rig.List("set freq");
    CHECK(rig.Sink(0).lastKind == OrderSink::LIST);
    CHECK(rig.Sink(0).lastList == std::string("freq"));
  }

  TEST_CASE("route: a message that was only the selector arrives as a bang (#672)") {
    // Max: "If the first item of a message matches one of the arguments, but
    // the message has no additional items, bang is sent out the specified
    // outlet."
    Rig rig("note ctl");
    rig.List("note");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::BANG);
  }

  TEST_CASE("route: a matched bare number arrives as a bang (#672)") {
    // The number was the whole message, so there is nothing left of it — the
    // clearest difference from .routepass, which sends the number itself.
    Rig rig("5");
    rig.Int(5);
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::BANG);

    rig.Reset();
    rig.Float(5.f);
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::BANG);
  }

  TEST_CASE("route: the remainder is trimmed of the separators around it (#672)") {
    // Leading whitespace must not hide the first item, and the separator
    // between the selector and the rest is not part of the rest.
    Rig rig("note");
    rig.List("   note   60 100");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::LIST);
    CHECK(rig.Sink(0).lastList == std::string("60 100"));

    rig.Reset();
    // And a trailing separator does not turn a lone number into a list.
    rig.List("note 60 ");
    CHECK(rig.Sink(0).lastKind == OrderSink::INT);
    CHECK(rig.Sink(0).lastInt == 60);
  }

  // ─── the second defect: matching a float ────────────────────────────────────

  TEST_CASE("route: a numeric selector answers both the int and the float (#672)") {
    // The regression this file exists for as much as the stripping: the object
    // compared std::to_string(value) — "5.000000" — against the selector text,
    // so neither spelling of the selector could ever match a float.
    Rig five("5");
    five.Float(5.f);
    CHECK(five.Log() == std::string("a"));
    five.Reset();
    five.Int(5);
    CHECK(five.Log() == std::string("a"));

    Rig spelled("5.0");
    spelled.Float(5.f);
    CHECK(spelled.Log() == std::string("a"));
    spelled.Reset();
    spelled.Int(5);
    CHECK(spelled.Log() == std::string("a"));
  }

  TEST_CASE("route: a numeric selector matches a numeric leading token by value (#672)") {
    // `.route 5` answers the list `5 6` — and answers `5.0 6` too, because the
    // token is read as a number rather than compared as text.
    Rig rig("5");
    rig.List("5 6");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::INT);
    CHECK(rig.Sink(0).lastInt == 6);

    rig.Reset();
    rig.List("5.0 6");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastInt == 6);
  }

  TEST_CASE("route: a number and a symbol never match each other (#672)") {
    Rig symbolic("note");
    symbolic.Int(5);
    CHECK(symbolic.Log() == std::string("b"));
    CHECK(symbolic.RestSink().lastKind == OrderSink::INT);

    Rig numeric("5");
    numeric.List("note 60");
    CHECK(numeric.Log() == std::string("b"));
    numeric.Reset();
    // A token that merely contains the digits is still a symbol.
    numeric.List("5abc 1");
    CHECK(numeric.Log() == std::string("b"));
  }

  TEST_CASE("route: a NaN matches nothing (#672)") {
    // A NaN compares unequal to everything including itself, so it leaves the
    // fall-through outlet rather than the outlet a patch wired for a real 0.
    Rig rig("0");
    rig.Float(std::nanf(""));
    CHECK(rig.Log() == std::string("b"));
  }

  // ─── which outlet, and how many ─────────────────────────────────────────────

  TEST_CASE("route: a list is matched on its first element alone (#672)") {
    // `.route 60` must not answer `note 60`: scanning the message for the
    // selector passes every single-item test and fails here.
    Rig rig("60");
    rig.List("note 60");
    CHECK(rig.Log() == std::string("b"));
    CHECK(rig.RestSink().lastList == std::string("note 60"));
  }

  TEST_CASE("route: each selector gets its own outlet, in order (#672)") {
    Rig rig("note ctl bend");
    rig.List("ctl 7 64");
    CHECK(rig.Log() == std::string("b"));
    CHECK(rig.Sink(1).lastList == std::string("7 64"));

    rig.Reset();
    rig.List("bend 8192");
    CHECK(rig.Log() == std::string("c"));
    CHECK(rig.Sink(2).lastKind == OrderSink::INT);
    CHECK(rig.Sink(2).lastInt == 8192);
  }

  TEST_CASE("route: exactly one outlet fires per input (#672)") {
    Rig rig("note ctl");
    rig.List("note 60");
    CHECK(rig.Total() == 1);
    rig.Reset();
    rig.List("nothing at all");
    CHECK(rig.Total() == 1);
  }

  TEST_CASE("route: a repeated selector uses the leftmost of its outlets (#672)") {
    Rig rig("note note");
    rig.List("note 60");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Total() == 1);
  }

  TEST_CASE("route: a bang matches a selector spelled 'bang' (#672)") {
    // There is nothing in a bang to strip, so a bang leaves as a bang whichever
    // outlet it takes.
    Rig rig("note bang");
    rig.Bang();
    CHECK(rig.Log() == std::string("b"));
    CHECK(rig.Sink(1).lastKind == OrderSink::BANG);

    Rig none("note ctl");
    none.Bang();
    CHECK(none.Log() == std::string("c"));
    CHECK(none.RestSink().lastKind == OrderSink::BANG);
  }

  TEST_CASE("route: an empty message matches nothing (#672)") {
    Rig rig("note");
    rig.List("");
    CHECK(rig.Log() == std::string("b"));
    rig.Reset();
    rig.List("   ");
    CHECK(rig.Log() == std::string("b"));
  }

  TEST_CASE("route: the fall-through outlet passes each kind through whole (#672)") {
    // Max: "If the first item does not match any of the arguments, the entire
    // message is passed out the rightmost outlet." Nothing is stripped there —
    // which is what lets a chain of .route objects be strung together.
    Rig rig("nothingmatchesthis");

    rig.Int(42);
    CHECK(rig.RestSink().lastKind == OrderSink::INT);
    CHECK(rig.RestSink().lastInt == 42);

    rig.Float(1.25f);
    CHECK(rig.RestSink().lastKind == OrderSink::FLOAT);
    CHECK(rig.RestSink().lastFloat == doctest::Approx(1.25f));

    rig.List("ctl 7 64");
    CHECK(rig.RestSink().lastKind == OrderSink::LIST);
    CHECK(rig.RestSink().lastList == std::string("ctl 7 64"));

    rig.Bang();
    CHECK(rig.RestSink().lastKind == OrderSink::BANG);

    CHECK(rig.Log() == std::string("bbbb"));
  }

  // ─── shape and lifecycle ────────────────────────────────────────────────────

  TEST_CASE("route: a bare .route has two outlets and matches the number 0 (#679)") {
    // Max: "If there is no argument, there is one other outlet, which is
    // assigned the number 0." Before #679 the outlets were built by the
    // parameter callbacks alone, so an object whose list was never set had none
    // at all and swallowed every message sent to it.
    Rig rig;
    REQUIRE(rig.op.NumOutputs() == 2);

    // The default selector is a *number*, matched by value, so both spellings
    // of zero reach it — and a matched bare number was the whole message, so
    // what leaves is a bang.
    rig.Int(0);
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::BANG);

    rig.Reset();
    rig.Float(0.f);
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::BANG);

    // And it strips like any other selector: the leading 0 is taken off.
    rig.Reset();
    rig.List("0 60 100");
    CHECK(rig.Log() == std::string("a"));
    CHECK(rig.Sink(0).lastKind == OrderSink::LIST);
    CHECK(rig.Sink(0).lastList == std::string("60 100"));
  }

  TEST_CASE("route: a bare .route passes everything else through, dropping nothing (#679)") {
    // The defect #679 names is the dropping, not the missing 0 outlet: the
    // object used to be a black hole. Every kind has to come out somewhere.
    Rig rig;

    rig.Int(5);
    CHECK(rig.Log() == std::string("b"));
    CHECK(rig.RestSink().lastKind == OrderSink::INT);
    CHECK(rig.RestSink().lastInt == 5);

    rig.Reset();
    rig.Float(1.25f);
    CHECK(rig.Log() == std::string("b"));
    CHECK(rig.RestSink().lastKind == OrderSink::FLOAT);
    CHECK(rig.RestSink().lastFloat == doctest::Approx(1.25f));

    rig.Reset();
    rig.List("note 60");
    CHECK(rig.Log() == std::string("b"));
    CHECK(rig.RestSink().lastKind == OrderSink::LIST);
    CHECK(rig.RestSink().lastList == std::string("note 60"));

    rig.Reset();
    rig.Bang();
    CHECK(rig.Log() == std::string("b"));
    CHECK(rig.RestSink().lastKind == OrderSink::BANG);

    // Exactly one outlet fired for each of the four, and the shape never moved.
    CHECK(rig.op.NumOutputs() == 2);
  }

  TEST_CASE("route: SetParams(\"\") restores the bare shape rather than a portless object (#679)") {
    // Parameters::Set calls the clear callback and returns without parsing for
    // an empty argument, so ClearParams() is the whole of `SetParams("")` and
    // has to leave Max's no-argument object behind.
    gRoute op;
    op.SetParams("note ctl");
    REQUIRE(op.NumOutputs() == 3);

    op.SetParams("");
    REQUIRE(op.NumOutputs() == 2);

    MultiSink zero, rest;
    op.ConnectOutlet(zero.GetInlet(0), 0);
    zero.ConnectInlet(op.GetOutlet(0), 0);
    op.ConnectOutlet(rest.GetInlet(0), 1);
    rest.ConnectInlet(op.GetOutlet(1), 0);

    op.GetInlet(0)->SetInt(0, YSE::T_GUI);
    CHECK(zero.gotBang);
    CHECK_FALSE(rest.gotBang);

    // The old selectors are gone with the old outlets.
    op.GetInlet(0)->SetList("note 60", YSE::T_GUI);
    CHECK(rest.gotList);
    CHECK(rest.listValue == std::string("note 60"));
  }

  TEST_CASE("route: a shorter argument list shrinks the outlet set (#679)") {
    // Not a #679 regression — the old ClearParams() emptied `outputs` and the
    // old ParseParams() refilled it, so shrinking already worked. Pinned
    // because #679 moved the outlet building into ShapePorts(), and a later
    // "just grow the vector" optimisation there would silently break it while
    // every growing case still passed.
    gRoute op;
    op.SetParams("a b c");
    REQUIRE(op.NumOutputs() == 4);

    op.SetParams("x");
    CHECK(op.NumOutputs() == 2);
    CHECK(op.GetParams() == std::string("x"));
  }

  TEST_CASE("route: every outlet is documented, bare object included (#679)") {
    // A bare object with outlets has to satisfy test_doc_coverage, which
    // constructs each registered object with no parameters and requires a label
    // and a description on every port it finds.
    gRoute op;
    REQUIRE(op.NumOutputs() == 2);
    CHECK(op.GetOutlet(0)->GetDocLabel() == std::string("match0"));
    CHECK(op.GetOutlet(1)->GetDocLabel() == std::string("rest"));

    op.SetParams("note ctl");
    REQUIRE(op.NumOutputs() == 3);
    for (int i = 0; i < op.NumOutputs(); i++) {
      CAPTURE(i);
      CHECK_FALSE(op.GetOutlet(i)->GetDocLabel().empty());
      CHECK_FALSE(op.GetOutlet(i)->GetDocDescription().empty());
    }
    CHECK(op.GetOutlet(0)->GetDocLabel() == std::string("match0"));
    CHECK(op.GetOutlet(2)->GetDocLabel() == std::string("rest"));
  }

  TEST_CASE("route: Calculate() emits nothing (#672)") {
    Rig rig("note ctl");
    rig.List("note 60");
    rig.Reset();
    for (int i = 0; i < 8; i++)
      rig.op.Calculate(YSE::T_DSP);
    CHECK(rig.Total() == 0);
  }

  TEST_CASE("route: survives a DumpJSON / ParseJSON round trip (#672)") {
    MultiSink sink;
    YSE::patcher src;
    src.create(2);
    YSE::pHandle* h = src.CreateObject(YSE::OBJ::G_ROUTE, "note ctl 5");
    REQUIRE(h != nullptr);
    const std::string json = src.DumpJSON();
    CHECK(json.find(".route") != std::string::npos);

    YSE::patcher loaded;
    loaded.create(2);
    loaded.ParseJSON(json);
    REQUIRE(loaded.Objects() == 1);

    YSE::pHandle* copy = loaded.GetHandleFromList(0);
    REQUIRE(copy != nullptr);
    CHECK(std::string(copy->Type()) == std::string(".route"));
    CHECK(copy->GetParams() == std::string("note ctl 5"));
    CHECK(copy->GetInputs() == 1);
    CHECK(copy->GetOutputs() == 4);

    // And the reloaded object still routes, and still strips.
    YSE::pHandle sinkHandle(&sink);
    loaded.Connect(copy, 1, &sinkHandle, 0);
    copy->SetListData(0, "ctl 7 64");
    CHECK(sink.gotList);
    CHECK(sink.listValue == std::string("7 64"));
  }

  // ─── end to end, through a real patcher graph ───────────────────────────────

  TEST_CASE("route: dispatches a tagged stream and hands each branch bare values (#672)") {
    // The headline use, end to end through real objects: a tagged stream is
    // split by its tag and each branch receives only what follows the tag, so
    // the branch works in bare values. Anything unmatched leaves the
    // fall-through whole, which is what lets the next .route test it.
    MultiSink notes;
    MultiSink controls;
    MultiSink bends;
    MultiSink rest;
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* first = p.CreateObject(YSE::OBJ::G_ROUTE, "note ctl");
    YSE::pHandle* second = p.CreateObject(YSE::OBJ::G_ROUTE, "bend");
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    REQUIRE(first->GetOutputs() == 3);

    YSE::pHandle notesHandle(&notes);
    YSE::pHandle controlsHandle(&controls);
    YSE::pHandle bendsHandle(&bends);
    YSE::pHandle restHandle(&rest);

    p.Connect(first, 0, &notesHandle, 0);
    p.Connect(first, 1, &controlsHandle, 0);
    p.Connect(first, 2, second, 0); // the fall-through chains into the next test
    p.Connect(second, 0, &bendsHandle, 0);
    p.Connect(second, 1, &restHandle, 0);

    first->SetListData(0, "note 60 100");
    CHECK(notes.gotList);
    CHECK(notes.listValue == std::string("60 100"));
    CHECK_FALSE(controls.gotList);
    CHECK_FALSE(bends.gotList);

    first->SetListData(0, "ctl 7 64");
    CHECK(controls.gotList);
    CHECK(controls.listValue == std::string("7 64"));

    // Unmatched by the first object, matched by the second — only possible
    // because the fall-through outlet passes the message on whole.
    first->SetListData(0, "bend 8192");
    CHECK(bends.gotInt);
    CHECK(bends.intValue == 8192);
    CHECK_FALSE(rest.gotList);

    first->SetListData(0, "aftertouch 5");
    CHECK(rest.gotList);
    CHECK(rest.listValue == std::string("aftertouch 5"));
  }

  TEST_CASE("route: the stripped remainder reaches real arithmetic downstream (#672)") {
    // The consequence a patch actually feels: the note branch feeds a `.+ 100`
    // directly, with no object in between to take the word off. Before #672 the
    // list "note 60" arrived at the adder instead of the number 60.
    FloatSink sum;
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* route = p.CreateObject(YSE::OBJ::G_ROUTE, "note");
    YSE::pHandle* add = p.CreateObject(YSE::OBJ::G_ADD, "100");
    REQUIRE(route != nullptr);
    REQUIRE(add != nullptr);

    YSE::pHandle sumHandle(&sum);
    p.Connect(route, 0, add, 0);
    p.Connect(add, 0, &sumHandle, 0);

    route->SetListData(0, "note 60");
    CHECK(sum.gotFloat);
    CHECK(sum.received == doctest::Approx(160.f));

    // And a message for another branch never reaches the adder at all.
    sum.gotFloat = false;
    route->SetListData(0, "ctl 7");
    CHECK_FALSE(sum.gotFloat);
  }

  TEST_CASE("route: a bare .route dropped into a real patch still carries its messages (#679)") {
    // The user-visible half of #679, through a real graph: a `.route` created
    // with no arguments — the object as a patch gets it before its arguments
    // are typed — has ports to wire and passes what it is sent on to them
    // instead of swallowing it. Before the fix there were no outlets, so
    // Connect() had nothing to attach to and every message vanished.
    MultiSink zeros;
    MultiSink rest;
    MultiSink reloaded;
    YSE::patcher p;
    p.create(2);
    YSE::pHandle* route = p.CreateObject(YSE::OBJ::G_ROUTE, "");
    REQUIRE(route != nullptr);
    CHECK(route->GetInputs() == 1);
    REQUIRE(route->GetOutputs() == 2);

    // Taken before the sinks are wired, so the dump holds the object alone.
    const std::string json = p.DumpJSON();

    YSE::pHandle zerosHandle(&zeros);
    YSE::pHandle restHandle(&rest);
    p.Connect(route, 0, &zerosHandle, 0);
    p.Connect(route, 1, &restHandle, 0);

    route->SetListData(0, "0 60 100");
    CHECK(zeros.gotList);
    CHECK(zeros.listValue == std::string("60 100"));
    CHECK_FALSE(rest.gotList);

    route->SetListData(0, "note 60");
    CHECK(rest.gotList);
    CHECK(rest.listValue == std::string("note 60"));

    // And the bare shape survives the round trip a saved patch takes.
    YSE::patcher loaded;
    loaded.create(2);
    loaded.ParseJSON(json);
    REQUIRE(loaded.Objects() == 1);
    YSE::pHandle* copy = loaded.GetHandleFromList(0);
    REQUIRE(copy != nullptr);
    CHECK(std::string(copy->Type()) == std::string(".route"));
    CHECK(copy->GetOutputs() == 2);

    YSE::pHandle reloadedHandle(&reloaded);
    loaded.Connect(copy, 0, &reloadedHandle, 0);
    copy->SetIntData(0, 0);
    CHECK(reloaded.gotBang);
  }

  // ─── what is sent (#1721) ─────────────────────────────────────────────────

  TEST_CASE("route: a remainder of any length allocates nothing (#1721)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    REQUIRE(TestHelpers::probeSeesStringAllocations());

    const std::string longest(gRoute::REST_CAPACITY, 'x');
    const std::string messages[] = {"note 60", "note 60 100", "note 60 100 1 480 2 96",
                                    "note " + longest, "note " + longest + "x"};
    for (const int fanOut : {1, 3}) {
      CAPTURE(fanOut);
      TestHelpers::meeting::Counter counters[3];
      gRoute route;
      route.SetParams("note");
      for (int i = 0; i < fanOut; i++)
        TestHelpers::Wire(route, 0, counters[i]);
      int allocations = -1;
      {
        const TestHelpers::ProbeScope probe;
        for (const std::string& message : messages)
          route.GetInlet(0)->SetList(message, YSE::T_GUI);
        allocations = TestHelpers::g_alloc_count.load();
      }
      CHECK(allocations == 0);
      for (int i = 0; i < fanOut; i++)
        CHECK(counters[i].count == 4); // the last one is too long
    }
  }

  TEST_CASE("route: a remainder that is too long is counted and not sent (#1721)") {
    const std::string longest(gRoute::REST_CAPACITY, 'x');
    Rig rig("note");
    rig.List("note  " + longest + " "); // without the separators around it
    CHECK(rig.Log() == "a");
    CHECK(rig.Sink(0).lastList == longest);
    CHECK(rig.op.Dropped() == 0);

    rig.List("note " + longest + "x");
    CHECK(rig.Log() == "a");
    CHECK(rig.op.Dropped() == 1);

    // What matches nothing is not copied, so its length does not matter.
    rig.List("ctl " + longest + "x");
    CHECK(rig.Log() == "ab");
    CHECK(rig.RestSink().lastList == "ctl " + longest + "x");
    CHECK(rig.op.Dropped() == 1);
  }

  TEST_CASE("route: a message from its own outlet leaves the outer remainder whole (#1721)") {
    const std::string outer = "60 100 1 480 2 96";
    const std::string inner = "64 0 1 480 2 96 7";
    TestHelpers::meeting::Log first(1);
    TestHelpers::meeting::Log second(1);
    gRoute route;
    route.SetParams("note");
    TestHelpers::Wire(route, 0, first);
    TestHelpers::Wire(route, 0, second);
    bool back = false;
    first.onAdd = [&] {
      if (back) return;
      back = true;
      route.GetInlet(0)->SetList("note " + inner, YSE::T_GUI);
    };
    route.GetInlet(0)->SetList("note " + outer, YSE::T_GUI);
    // The inner one is sent right away, so it is the first for both.
    const std::string expected = "a(" + inner + ") a(" + outer + ") ";
    CHECK(first.Take() == expected);
    CHECK(second.Take() == expected);
    CHECK(route.Dropped() == 0);
  }

  TEST_CASE("route: two threads each send their own remainder (#1721)") {
    const std::string one = "60 100 1 480 2 96 60 100 1 480";
    const std::string two = "64 0 7";
    TestHelpers::meeting::Log out(1);
    gRoute route;
    route.SetParams("note");
    TestHelpers::Wire(route, 0, out);
    const std::string noteOne = "note " + one;
    const std::string noteTwo = "note " + two;
    const std::string oneFirst = "a(" + one + ") a(" + two + ") ";
    const std::string twoFirst = "a(" + two + ") a(" + one + ") ";
    TestHelpers::Together together([&] { route.GetInlet(0)->SetList(noteOne, YSE::T_GUI); });
    int wrong = 0;
    for (int round = 0; round < 1000; round++) {
      together(round % 256, [&] { route.GetInlet(0)->SetList(noteTwo, YSE::T_GUI); });
      const std::string came = out.Take();
      if (came != oneFirst && came != twoFirst) wrong++;
    }
    CHECK(wrong == 0);
    CHECK(route.Dropped() == 0);
  }

} // TEST_SUITE("patcher")
