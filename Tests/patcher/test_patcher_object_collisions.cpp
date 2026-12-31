// Two messages that meet on two threads in one of the other objects of genericObjects/
// (issue #1714): those that a note passes through (.if, .regexp, .match, .buddy, .cycle, .bucket,
// .funnel, .spray, .coll, .trigger), those that hold something (.table, .funbuff, .capture,
// .textfile, .value, .matrix, .router ...), and those of the .dict and .array families that
// test_patcher_store_collisions.cpp does not have.
//
// What an object does for two messages at once is compared with what it does for the same two on
// one thread, one after the other. What it does for one message is up to its own test file.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "headers/constants.hpp"
#include "patcher/genericObjects/gArray.h"
#include "patcher/genericObjects/gArrayAt.h"
#include "patcher/genericObjects/gArrayConcat.h"
#include "patcher/genericObjects/gArrayConvert.h"
#include "patcher/genericObjects/gArrayEnds.h"
#include "patcher/genericObjects/gArrayExpr.h"
#include "patcher/genericObjects/gArrayFind.h"
#include "patcher/genericObjects/gArrayFlatten.h"
#include "patcher/genericObjects/gArrayLength.h"
#include "patcher/genericObjects/gArrayPosition.h"
#include "patcher/genericObjects/gArraySetOps.h"
#include "patcher/genericObjects/gArraySlice.h"
#include "patcher/genericObjects/gArrayStats.h"
#include "patcher/genericObjects/gBucket.h"
#include "patcher/genericObjects/gBuddy.h"
#include "patcher/genericObjects/gCapture.h"
#include "patcher/genericObjects/gColl.h"
#include "patcher/genericObjects/gCycle.h"
#include "patcher/genericObjects/gDecode.h"
#include "patcher/genericObjects/gDict.h"
#include "patcher/genericObjects/gDictCompare.h"
#include "patcher/genericObjects/gDictGroup.h"
#include "patcher/genericObjects/gDictJoin.h"
#include "patcher/genericObjects/gDictSlice.h"
#include "patcher/genericObjects/gDictStrip.h"
#include "patcher/genericObjects/gForward.h"
#include "patcher/genericObjects/gFunbuff.h"
#include "patcher/genericObjects/gFunnel.h"
#include "patcher/genericObjects/gIf.h"
#include "patcher/genericObjects/gLoadmess.h"
#include "patcher/genericObjects/gMatch.h"
#include "patcher/genericObjects/gMatrix.h"
#include "patcher/genericObjects/gNext.h"
#include "patcher/genericObjects/gOneBang.h"
#include "patcher/genericObjects/gRegexp.h"
#include "patcher/genericObjects/gRouter.h"
#include "patcher/genericObjects/gSpray.h"
#include "patcher/genericObjects/gTable.h"
#include "patcher/genericObjects/gTextfile.h"
#include "patcher/genericObjects/gTrigger.h"
#include "patcher/genericObjects/gUzi.h"
#include "patcher/genericObjects/gValue.h"
#include "patcher/inlet.h"
#include "patcher/meeting.hpp"
#include "patcher/midi/mFlush.h"
#include "patcher/objectTurns.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "patcher/textTurns.h"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using namespace TestHelpers::meeting;
  using TestHelpers::Wire;
  using YSE::PATCHER::patcherImplementation;

  std::uint64_t Dropped(YSE::PATCHER::pObject& object) {
    const YSE::PATCHER::objectTurns* const turns = object.Turns();
    return turns == nullptr ? 0 : turns->Dropped();
  }

  // An object, and two messages for it that meet. `before` brings it back to where it was.
  struct Case {
    std::string args;
    int outlets;
    Messages before;
    Message one;
    Messages two;
    std::function<void()> clear = {}; // a store that the object has no message for
  };

  template <typename Object> void Reset(Rig<Object>& rig, const Case& c) {
    if (c.clear) c.clear();
    rig.Send(c.before);
    rig.out.Take();
  }

  // The dictionaries and arrays that objects use by name.
  struct Stores {
    patcherImplementation patcher{1, nullptr};
    std::vector<std::unique_ptr<YSE::PATCHER::pObject>> all;

    Stores() {
      patcher.SetName("object_collisions");
      Dict("d", {"set a 60", "set b 100", "set c::x 7", "set c::y word"});
      Dict("e", {"set a 60", "set b 0"});
      Dict("t", {});
      Dict("u", {});
      Array("x", {"append 60", "append word", "append 100", "append 7"});
      Array("y", {"append 61", "append 100"});
      Array("t2", {});
    }
    void Dict(const std::string& name, const std::vector<std::string>& messages) {
      Add(std::make_unique<YSE::PATCHER::gDict>(), name, messages);
    }
    void Array(const std::string& name, const std::vector<std::string>& messages) {
      Add(std::make_unique<YSE::PATCHER::gArray>(), name, messages);
    }
    void Add(std::unique_ptr<YSE::PATCHER::pObject> object, const std::string& name,
             const std::vector<std::string>& messages) {
      object->SetParent(&patcher);
      object->SetParams(name);
      for (const std::string& message : messages)
        object->GetInlet(0)->SetList(message, YSE::T_GUI);
      all.push_back(std::move(object));
    }
  };

  // Runs `test(rig, case)` for each of the objects, or `test(rig, case, patcher)`.
  template <typename Test> void EachObject(const Test& test) {
    Stores stores;
    const auto run = [&](auto* object, const std::string& what, const Case& c) {
      Rig<std::remove_pointer_t<decltype(object)>> rig(c.args, c.outlets);
      rig.obj.SetParent(&stores.patcher);
      CAPTURE(what);
      if constexpr (std::is_invocable_v<Test, decltype(rig)&, const Case&>)
        test(rig, c);
      else
        test(rig, c, stores.patcher);
    };
    using namespace YSE::PATCHER;
    const Message note{0, "60 100"};
    const Message noteOff{0, "61 0"};
    const Message number{0, "7", as::INT};
    // What notes pass through.
    run((gIf*)nullptr, "if",
        {"$i1 > 60 then $i1 $i2 else out2 $i2 $i1", 2, {{0, "1 2"}}, note, {noteOff, number}});
    run((gRegexp*)nullptr, "regexp",
        {R"(([0-9]+)\s([0-9]+) n%1v%2)", 4, {}, note, {noteOff, number, {0, "3 4 5 6"}}});
    run((gMatch*)nullptr, "match",
        {"60 nn 1", 1, {{0, "clear"}}, {0, "60 100 1"}, {{0, "60 0 1"}, {0, "60 90 1 60 80 1"}}});
    run((gBuddy*)nullptr, "buddy",
        {"3",
         3,
         {{0, "clear"}, {0, "1 2"}, {1, "3 4"}},
         {2, "5 6"},
         {{0, "7 8"}, {1, "9 10"}, {2, "11 12"}}});
    run((gCycle*)nullptr, "cycle",
        {"3", 3, {{0, "set 0"}}, {0, "60 on 100 off"}, {{0, "61 up"}, {0, "down"}, BANG}});
    run((gBucket*)nullptr, "bucket", {"3", 3, {{0, "1 2 3"}}, note, {noteOff, number, BANG}});
    run((gFunnel*)nullptr, "funnel",
        {"2", 1, {{0, "set 1 2"}}, note, {noteOff, {1, "7", as::INT}, BANG, {1, "8 9"}}});
    run((gSpray*)nullptr, "spray", {"3 0", 3, {}, {0, "0 60 100 1"}, {{0, "0 61 0 2"}}});
    run((gSpray*)nullptr, "spray, lists",
        {"3 0 1", 3, {}, {0, "-1 60 100"}, {{0, "-1 61 0"}, {0, "2 7 8"}}});
    run((gTrigger*)nullptr, "trigger", {"s b i l", 4, {}, note, {noteOff, number}});
    run((gColl*)nullptr, "coll",
        {"",
         3,
         {{0, "clear"}, {0, "1 60 100"}, {0, "a 61 0"}},
         {0, "dump"},
         {{0, "a"}, {0, "2 7 8"}, {0, "2", as::INT}, {0, "dump"}}});
    // And the rest.
    run((gUzi*)nullptr, "uzi", {"3", 3, {{1, "3", as::INT}}, BANG, {{0, "2", as::INT}, BANG}});
    run((gOneBang*)nullptr, "onebang", {"0", 2, {{1, "1", as::INT}}, note, {noteOff, BANG}});
    run((gDecode*)nullptr, "decode",
        {"3",
         3,
         {{1, "0", as::INT}, {0, "0", as::INT}},
         {0, "1", as::INT},
         {{0, "2", as::INT}, {1, "1", as::INT}}});
    run((gMatrix*)nullptr, "matrix",
        {"2 2",
         3,
         {{0, "clear"}, {0, "connect 0 0 2"}, {0, "connect 0 1 0.5"}},
         {1, "60 100"},
         {{1, "62 0"}, {0, "dumpconnections"}, {0, "disconnect 0 0"}, {1, "7", as::INT}}});
    run((gMatrix*)nullptr, "matrix, dump",
        {"2 2",
         3,
         {{0, "clear"}, {0, "connect 0 0 2"}, {0, "connect 1 1 3"}},
         {0, "dumpconnections"},
         {{0, "disconnect 1 1"}, {0, "dumpconnections"}}});
    run((gRouter*)nullptr, "router",
        {"2 2",
         3,
         {{0, "clear"}, {0, "connect 0 0"}, {0, "connect 0 1"}},
         {0, "dump"},
         {{0, "patch 1 0"}, {1, "60 100"}, {2, "61 0"}, {0, "dump"}}});
    run((gCapture*)nullptr, "capture",
        {"8",
         2,
         {{0, "clear"}, {0, "count"}, {0, "on 60 off"}},
         {0, "dump"},
         {number, {0, "count"}, {0, "dump"}}});
    run((gTextfile*)nullptr, "textfile",
        {"",
         2,
         {{0, "clear"}, note, {0, "cr"}, noteOff},
         {0, "dump"},
         {{0, "line 1"}, {0, "more"}, {0, "dump"}, {0, "query"}}});
    run((gValue*)nullptr, "value", {"", 1, {note}, BANG, {noteOff, BANG}});
    run((gTable*)nullptr, "table",
        {"4",
         1,
         {{0, "clear"}, {0, "set 0 5 6 7 8"}},
         {0, "dump"},
         {{0, "set 3 9"}, {0, "3", as::INT}, {0, "1 2"}, {0, "1", as::INT}, {0, "dump"}}});
    run((gFunbuff*)nullptr, "funbuff",
        {"",
         3,
         {{0, "clear"}, {0, "1 10"}, {0, "2 20"}},
         {0, "dump"},
         {{0, "3 30"}, {0, "3", as::INT}, {0, "delete 1"}, {0, "dump"}}});
    run((gLoadmess*)nullptr, "loadmess",
        {"60 100", 1, {{0, "set 60 100"}}, BANG, {{0, "set 61 0"}, BANG}});
    run((gDict*)nullptr, "dict",
        {"",
         3,
         {{0, "clear"}, {0, "set a on it"}, {0, "set b 7"}},
         {0, "getkeys"},
         {{0, "set a off it"}, {0, "get a"}, {0, "get b"}, {0, "get c"}, {0, "getsize"}}});
    run((gDictCompare*)nullptr, "dict.compare", {"d e", 2, {}, BANG, {{0, "dictionary d"}, BANG}});
    run((gDictGroup*)nullptr, "dict.group", {"d t", 1, {}, BANG, {BANG, BANG}});
    run((gDictJoin*)nullptr, "dict.join", {"d e t", 1, {}, BANG, {BANG, BANG}});
    run((gDictSlice*)nullptr, "dict.slice", {"d t u c", 2, {}, BANG, {BANG, BANG}});
    run((gDictStrip*)nullptr, "dict.strip", {"t c", 1, {}, BANG, {BANG, BANG}});
    run((gArray*)nullptr, "array",
        {"",
         3,
         {{0, "clear"}, {0, "append on"}, {0, "append 60"}},
         {0, "getvalue"},
         {{0, "append off"}, {0, "get 0"}, {0, "get 2"}, {0, "getvalue"}}});
    run((gArrayAt*)nullptr, "array.at",
        {"x", 2, {}, {0, "1 0"}, {{0, "2 1"}, {0, "1", as::INT}, {0, "9", as::INT}, BANG}});
    run((gArrayLength*)nullptr, "array.length", {"x", 1, {}, BANG, {BANG, {0, "array x"}}});
    run((gArrayPush*)nullptr, "array.push",
        {"t2", 1, {}, {0, "1 2"}, {{0, "3 4"}, number}, [&stores] {
           stores.all.back()->GetInlet(0)->SetList("clear", YSE::T_GUI);
         }});
    run((gArraySplit*)nullptr, "array.split",
        {"x 2", 2, {}, BANG, {{1, "1", as::INT}, BANG, {1, "2", as::INT}}});
    run((gArraySubarray*)nullptr, "array.subarray",
        {"x 0 2", 1, {}, BANG, {{1, "1", as::INT}, BANG, {1, "0", as::INT}}});
    run((gArrayUnion*)nullptr, "array.union", {"x y", 1, {}, BANG, {BANG, BANG}});
    run((gArrayJoin*)nullptr, "array.join", {"x -", 1, {}, BANG, {BANG, BANG}});
    run((gArrayFlatten*)nullptr, "array.flatten", {"x", 1, {}, BANG, {BANG, BANG}});
    run((gArrayToString*)nullptr, "array.tostring", {"x", 1, {}, BANG, {BANG, BANG}});
    run((gArrayToSymbol*)nullptr, "array.tosymbol", {"x", 1, {}, BANG, {BANG, BANG}});
    run((gArrayExpr*)nullptr, "array.expr", {"x $i1 + 1", 1, {}, BANG, {BANG, BANG}});
    run((gArrayMode*)nullptr, "array.mode", {"x", 1, {}, BANG, {BANG, BANG}});
    run((gArrayIndexOf*)nullptr, "array.indexof",
        {"x", 1, {}, number, {{0, "100", as::INT}, {0, "word"}, {0, "none"}}});
  }

  // What comes out for these messages on one thread.
  template <typename Object> std::string OneByOne(Rig<Object>& rig, const Case& c) {
    Reset(rig, c);
    rig.Send(c.one);
    rig.Send(c.two);
    return rig.out.Take();
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── one that comes in during a send ──────────────────────────────────────

  TEST_CASE("objects: what comes in during a send is carried out after it, in order (#1714)") {
    EachObject([](auto& rig, const Case& c) {
      const std::string expected = OneByOne(rig, c);
      REQUIRE(!expected.empty());
      for (int round = 0; round < 3; round++) {
        Reset(rig, c);
        During(rig, c.one, [&] { rig.Send(c.two); });
        CHECK(rig.out.Take() == expected);
      }
      CHECK(Dropped(rig.obj) == 0);
    });
  }

  // ─── what comes back from an outlet ───────────────────────────────────────

  TEST_CASE("objects: what comes back from an outlet leaves the text that is sent alone (#1714)") {
    EachObject([](auto& rig, const Case& c) {
      // Hears the same as `out`, but after what came back from there.
      Log after(c.outlets);
      for (int outlet = 0; outlet < c.outlets; outlet++)
        Wire(rig.obj, outlet, after, outlet);
      Reset(rig, c);
      after.Take();
      bool back = false;
      rig.out.onAdd = [&] {
        if (!std::exchange(back, true)) rig.Send(c.two);
      };
      rig.Send(c.one);
      rig.out.onAdd = nullptr;
      CHECK(back);
      const std::string came = rig.out.Take();
      CHECK(!came.empty());
      CHECK(after.Take() == came);
      CHECK(Dropped(rig.obj) == 0);
    });
  }

  TEST_CASE("objects: what comes back leaves what still has to be sent alone (#1714)") {
    // The outlets to the left get the parts of the message that was being sent.
    const auto parts = [](auto& rig, const Message& one, const Messages& back) {
      bool first = true;
      rig.out.onAdd = [&] {
        if (std::exchange(first, false)) rig.Send(back);
      };
      rig.Send(one);
      rig.out.onAdd = nullptr;
      return rig.out.Take();
    };
    {
      Rig<YSE::PATCHER::gBuddy> rig("3", 3);
      rig.Send({{0, "1 2"}, {1, "3 4"}});
      CHECK(parts(rig, {2, "5 6"}, {{0, "7 8"}, {1, "9 10"}, {2, "11 12"}}) ==
            "c(11 12) b(9 10) a(7 8) c(5 6) b(3 4) a(1 2) ");
    }
    Stores stores;
    {
      Rig<YSE::PATCHER::gArraySplit> rig("x 2", 2);
      rig.obj.SetParent(&stores.patcher);
      CHECK(parts(rig, BANG, {{1, "1", as::INT}, BANG}) ==
            "b(word 100 7) a60 b(100 7) a(60 word) ");
    }
    Rig<YSE::PATCHER::gDictCompare> rig("d e", 2);
    rig.obj.SetParent(&stores.patcher);
    const std::string once = "a0 b(b c::x c::y) ";
    rig.Send(BANG);
    REQUIRE(rig.out.Take() == once);
    CHECK(parts(rig, BANG, {{0, "nothing"}, BANG}) == once + once);
  }

  // ─── two messages that meet ───────────────────────────────────────────────

  TEST_CASE("objects: no message is lost or torn when two meet (#1714)") {
    EachObject([](auto& rig, const Case& c) {
      std::set<std::string> right;
      Messages order;
      EveryOrder({c.one}, c.two, 0, 0, order, [&](const Messages& messages) {
        Reset(rig, c);
        rig.Send(messages);
        right.insert(rig.out.Take());
      });
      TestHelpers::Together together([&] { rig.Send(c.one); });
      int wrong = 0;
      std::string example;
      for (int round = 0; round < 500; round++) {
        Reset(rig, c);
        together(round % 256, [&] { rig.Send(c.two); });
        const std::string came = rig.out.Take();
        if (right.count(came) != 0) continue;
        wrong++;
        example = came;
      }
      CAPTURE(example);
      CHECK(wrong == 0);
      CHECK(Dropped(rig.obj) == 0);
    });
  }

  TEST_CASE("next: messages of two threads are never one event (#1714)") {
    Rig<YSE::PATCHER::gNext> rig("", 2);
    rig.Send(BANG);
    CHECK(rig.out.Take() == "a! ");
    TestHelpers::Together together([&] { rig.Send({0, "60 100"}); });
    int wrong = 0;
    for (int round = 0; round < 1000; round++) {
      together(round % 256, [&] { rig.Send({0, "60", as::INT}); });
      if (rig.out.Take() != "a! a! ") wrong++;
    }
    CHECK(wrong == 0);
    CHECK(Dropped(rig.obj) == 0);
  }

  TEST_CASE("if: the end of a note keeps its own velocity when two notes meet (#1714)") {
    // A velocity on the cold inlet and its pitch, both in one event, from two threads.
    patcherImplementation patcher(1, nullptr);
    YSE::pHandle* const test =
        patcher.CreateObject(YSE::OBJ::G_IF, "$i2 > 0 then $i1 $i2 else $i1 0");
    YSE::pHandle* const flush = patcher.CreateObject(YSE::OBJ::M_FLUSH, "");
    patcher.Connect(test, 0, flush, 0);
    std::vector<YSE::pHandle*> sources;
    for (int side = 0; side < 2; side++) {
      sources.push_back(patcher.CreateObject(YSE::OBJ::G_UNPACK, "0 0"));
      patcher.Connect(sources.back(), 1, test, 1);
      patcher.Connect(sources.back(), 0, test, 0);
    }
    const auto play = [&sources](std::size_t side) {
      for (int note = 0; note < 5; note++) {
        const std::string pitch = std::to_string((50 * static_cast<int>(side)) + note);
        sources[side]->SetListData(0, pitch + " 100");
        sources[side]->SetListData(0, pitch + " 0");
      }
    };
    const auto* heard = static_cast<YSE::PATCHER::mFlush*>(patcher.GetObjectFromID(flush->GetID()));
    sources[0]->SetListData(0, "60 100");
    REQUIRE(heard->Held() == 1);
    sources[0]->SetListData(0, "60 0");
    REQUIRE(heard->Held() == 0);
    TestHelpers::Together together([&play] { play(0); });
    int hang = 0;
    for (int round = 0; round < 1000; round++) {
      together(round % 256, [&play] { play(1); });
      if (heard->Held() != 0) hang++;
      flush->SetBang(0);
    }
    CHECK(hang == 0);
  }

  TEST_CASE("objects: two threads that play through one patch leave no note (#1714)") {
    patcherImplementation patcher(1, nullptr);
    const auto make = [&patcher](const char* type, const std::string& args) {
      YSE::pHandle* const made = patcher.CreateObject(type, args);
      REQUIRE(made != nullptr);
      return made;
    };
    // A note as a list, through all of them, and at the end a list again.
    YSE::pHandle* const first = make(YSE::OBJ::G_TRIGGER, "l");
    YSE::pHandle* const regexp = make(YSE::OBJ::G_REGEXP, R"((\d+)\s(\d+) %1\x20%2)");
    YSE::pHandle* const test = make(YSE::OBJ::G_IF, "$i2 > 0 then $i1 $i2 else out2 $i1 0");
    YSE::pHandle* const router = make(YSE::OBJ::G_ROUTER, "2 1");
    YSE::pHandle* const matrix = make(YSE::OBJ::G_MATRIX, "1 1");
    YSE::pHandle* const funnel = make(YSE::OBJ::G_FUNNEL, "1 0");
    YSE::pHandle* const spray = make(YSE::OBJ::G_SPRAY, "1 0 1");
    YSE::pHandle* const buddy = make(YSE::OBJ::G_BUDDY, "1");
    YSE::pHandle* const cycle = make(YSE::OBJ::G_MATCH, "nn nn");
    YSE::pHandle* const flush = make(YSE::OBJ::M_FLUSH, "");
    // The groups of a match are the note again.
    patcher.Connect(first, 0, regexp, 0);
    patcher.Connect(regexp, 1, test, 0);
    patcher.Connect(test, 0, router, 1);
    patcher.Connect(test, 1, router, 2);
    router->SetListData(0, "connect 0 0");
    router->SetListData(0, "connect 1 0");
    patcher.Connect(router, 0, matrix, 1);
    matrix->SetListData(0, "connect 0 0 1");
    patcher.Connect(matrix, 0, funnel, 0);
    patcher.Connect(funnel, 0, spray, 0);
    patcher.Connect(spray, 0, buddy, 0);
    patcher.Connect(buddy, 0, cycle, 0);
    patcher.Connect(cycle, 0, flush, 0);

    const auto play = [first](int lowest) {
      for (int note = 0; note < 5; note++) {
        const std::string pitch = std::to_string(lowest + note);
        first->SetListData(0, pitch + " 100");
        first->SetListData(0, pitch + " 0");
      }
    };
    const auto* heard = static_cast<YSE::PATCHER::mFlush*>(patcher.GetObjectFromID(flush->GetID()));
    first->SetListData(0, "60 100");
    REQUIRE(heard->Held() == 1);
    first->SetListData(0, "60 0");
    REQUIRE(heard->Held() == 0);
    TestHelpers::Together together([&play] { play(0); });
    int hang = 0;
    for (int round = 0; round < 1000; round++) {
      together(round % 256, [&play] { play(50); });
      if (heard->Held() != 0) hang++;
      flush->SetBang(0);
    }
    CHECK(hang == 0);
  }

  // ─── what has no outlet to look at ────────────────────────────────────────

  // Objects that send by name: each needs a patch with a receiver.
  struct Named {
    Log heard{2}; // before the patcher: these outlive it
    YSE::pHandle handle{&heard};
    patcherImplementation patcher{1, nullptr};
    YSE::pHandle* object;

    Named(const char* type, const std::string& args) : object(patcher.CreateObject(type, args)) {
      REQUIRE(object != nullptr);
      patcher.Connect(patcher.CreateObject(YSE::OBJ::G_RECEIVE, "left"), 0, &handle, 0);
      patcher.Connect(patcher.CreateObject(YSE::OBJ::G_RECEIVE, "right"), 0, &handle, 1);
    }
    YSE::PATCHER::pObject& Object() {
      return *patcher.GetObjectFromID(object->GetID());
    }
    // `others` comes in on another thread, or on this one, while the first message is sent.
    std::string While(const std::string& first, bool otherThread,
                      const std::function<void()>& others) {
      bool once = true;
      heard.onAdd = [&] {
        if (!std::exchange(once, false)) return;
        if (otherThread)
          std::thread(others).join();
        else
          others();
      };
      object->SetListData(0, first);
      heard.onAdd = nullptr;
      return heard.Take();
    }
  };

  TEST_CASE("forward: a message goes to the name it found, also when two meet (#1714)") {
    Named patch(YSE::OBJ::G_FORWARD, "left");
    const auto others = [&patch] {
      patch.object->SetListData(1, "right");
      patch.object->SetListData(0, "61 0");
    };
    CHECK(patch.While("60 100", true, others) == "a(60 100) b(61 0) ");
    patch.object->SetListData(1, "left");
    CHECK(patch.While("60 100", false, others) == "b(61 0) a(60 100) ");
    CHECK(Dropped(patch.Object()) == 0);

    patch.object->SetListData(1, "left");
    TestHelpers::Together together([&patch] {
      patch.object->SetListData(1, "right");
      patch.object->SetListData(1, "left");
    });
    int wrong = 0;
    for (int round = 0; round < 1000; round++) {
      together(round % 256, [&patch] { patch.object->SetListData(0, "60 100"); });
      const std::string came = patch.heard.Take();
      if (came != "a(60 100) " && came != "b(60 100) ") wrong++;
    }
    CHECK(wrong == 0);
  }

  TEST_CASE("table: a send that meets the send of another thread is not lost (#1714)") {
    Named patch(YSE::OBJ::G_TABLE, "8");
    patch.object->SetListData(0, "set 0 60 61 62");
    const auto others = [&patch] { patch.object->SetListData(0, "send right 1"); };
    CHECK(patch.While("send left 0", true, others) == "a60 b61 ");
    CHECK(Dropped(patch.Object()) == 0);
    // One that comes back from the first is still refused: it could go round forever.
    CHECK(patch.While("send left 0", false, others) == "a60 ");
    CHECK(patch.While("send left 2", true, others) == "a62 b61 ");
  }

  // ─── what finds no place ──────────────────────────────────────────────────

  TEST_CASE("objects: a message that finds no place to wait is counted (#1714)") {
    constexpr int PLACES = static_cast<int>(YSE::PATCHER::waitingText::PER_OBJECT);
    Rig<YSE::PATCHER::gTrigger> rig("l b", 2);
    REQUIRE(rig.obj.Turns() != nullptr);
    During(rig, {0, "60 100"}, [&rig] {
      for (int i = 0; i < PLACES + 3; i++)
        rig.Send({0, "61 0"});
    });
    std::string expected = "b! a(60 100) ";
    for (int i = 0; i < PLACES; i++)
      expected += "b! a(61 0) ";
    CHECK(rig.out.Take() == expected);
    CHECK(Dropped(rig.obj) == 3);
  }

  // ─── real-time discipline ─────────────────────────────────────────────────

  TEST_CASE("objects: a message that finds another one allocates nothing (#1714)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    REQUIRE(TestHelpers::probeSeesStringAllocations());

    EachObject([](auto& rig, const Case& c, patcherImplementation& patcher) {
      REQUIRE(rig.obj.Turns() != nullptr);
      // Not to the log, which allocates.
      Counter counter;
      std::remove_reference_t<decltype(rig.obj)> obj;
      obj.SetParent(&patcher);
      obj.SetParams(c.args);
      for (int outlet = 0; outlet < c.outlets; outlet++)
        Wire(obj, outlet, counter, 0);
      const auto send = [&obj](const Message& message) {
        YSE::PATCHER::inlet* const in = obj.GetInlet(message.inlet);
        if (message.text.empty())
          in->SetBang(YSE::T_GUI);
        else if (message.kind == as::INT)
          in->SetInt(std::stoi(message.text), YSE::T_GUI);
        else
          in->SetList(message.text, YSE::T_GUI);
      };
      for (const Message& message : c.before)
        send(message);
      counter.count = 0;
      std::atomic<bool> held{false};
      std::atomic<bool> go{false};
      counter.onCame = [&](int number) {
        if (number != 1) return;
        held = true;
        while (!go)
          std::this_thread::yield();
      };
      int busy = -1;
      std::thread other([&] {
        const TestHelpers::ProbeScope probe;
        send(c.one);
        busy = TestHelpers::g_alloc_count.load();
      });
      while (!held)
        std::this_thread::yield();
      int waits = -1;
      {
        const TestHelpers::ProbeScope probe;
        for (int i = 0; i < 20; i++) {
          for (const Message& message : c.two)
            send(message);
        }
        waits = TestHelpers::g_alloc_count.load();
      }
      go = true;
      other.join();
      CHECK(waits == 0);
      CHECK(busy == 0); // what it had to carry out too
      CHECK(Dropped(obj) == 0);
    });
  }

} // TEST_SUITE
