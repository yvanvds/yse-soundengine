// Two messages that meet on two threads in an object that packs or walks a .dict or an .array
// (issue #1712). Without a turn for each, the second one gave no output, and what it brought to a
// .dict.pack was lost.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "headers/constants.hpp"
#include "internal/rtLogQueue.h"
#include "patcher/genericObjects/gArray.h"
#include "patcher/genericObjects/gArrayExpr.h"
#include "patcher/genericObjects/gArrayGroup.h"
#include "patcher/genericObjects/gArrayIter.h"
#include "patcher/genericObjects/gArrayRoutepass.h"
#include "patcher/genericObjects/gDict.h"
#include "patcher/genericObjects/gDictIter.h"
#include "patcher/genericObjects/gDictPack.h"
#include "patcher/genericObjects/gDictPrint.h"
#include "patcher/genericObjects/gDictRoute.h"
#include "patcher/genericObjects/gDictSerialize.h"
#include "patcher/genericObjects/gDictUnpack.h"
#include "patcher/meeting.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "patcher/textTurns.h"
#include "patcher/voiceSource.h"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"
#include "support/work_file.hpp"

namespace {

  using namespace TestHelpers::meeting;
  using TestHelpers::Wire;
  using YSE::PATCHER::patcherImplementation;

  // A dictionary `d` and an array `x`, for the objects that use them by name.
  struct Stores {
    patcherImplementation patcher{1, nullptr};
    YSE::PATCHER::gDict dict;
    YSE::PATCHER::gArray array;

    Stores() {
      patcher.SetName("store_collisions");
      dict.SetParent(&patcher);
      dict.SetParams("d");
      array.SetParent(&patcher);
      array.SetParams("x");
      Tell(dict, "set a 60");
      Tell(dict, "set b 100");
      Tell(array, "append 60");
      Tell(array, "append 60");
      Tell(array, "append 100");
    }
    static void Tell(YSE::PATCHER::pObject& object, const std::string& message) {
      object.GetInlet(0)->SetList(message, YSE::T_GUI);
    }
  };

  template <typename Object> struct StoreRig : Rig<Object> {
    StoreRig(Stores& stores, const std::string& args, int outlets = 1)
      : Rig<Object>(args, outlets) {
      this->obj.SetParent(&stores.patcher);
    }
  };

  // A .dict.pack with a .dict.unpack behind it, that says what is in the dictionary by then.
  struct PackRig : StoreRig<YSE::PATCHER::gDictPack> {
    YSE::PATCHER::gDictUnpack unpack;

    explicit PackRig(Stores& stores) : StoreRig(stores, "d a b") {
      unpack.SetParams("d a b");
      unpack.SetParent(&stores.patcher);
      Wire(obj, 0, unpack, 0);
      Wire(unpack, 0, out, 0);
      Wire(unpack, 1, out, 0);
    }
  };

  // Every way for two threads to ask for the same.
  std::vector<Meeting> Triggers(const std::string& reference) {
    return {{{BANG}, {BANG}},
            {{BANG}, {{0, reference}}},
            {{BANG, {0, reference}, BANG}, {{0, reference}, BANG}}};
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── two messages that meet ───────────────────────────────────────────────

  TEST_CASE("dict.pack: both values are in the dictionary when two meet (#1712)") {
    Stores stores;
    PackRig rig(stores);
    Meet(rig, "dict.pack",
         {{{{0, "60"}}, {{1, "90"}}},
          {{{1, "80"}}, {{1, "90"}}},
          {{{0, "60"}}, {{0, "64"}}},
          {{{0, "60"}}, {{0, "set 64"}}},
          {{{1, "90"}}, {BANG}},
          {{{1, "90", as::INT}, {0, "60", as::INT}}, {{1, "0", as::FLOAT}, {0, "dictionary d"}}}},
         {{1, "2"}, {0, "1"}}, {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("dict.unpack, dict.iter, dict.route: each trigger gets its output when two meet "
            "(#1712)") {
    Stores stores;
    {
      StoreRig<YSE::PATCHER::gDictUnpack> rig(stores, "d a b", 2);
      Meet(rig, "dict.unpack", Triggers("dictionary d"), {}, {});
      CHECK(rig.obj.Dropped() == 0);
    }
    {
      StoreRig<YSE::PATCHER::gDictIter> rig(stores, "d", 2);
      Meet(rig, "dict.iter", Triggers("dictionary d"), {}, {});
      CHECK(rig.obj.Dropped() == 0);
    }
    StoreRig<YSE::PATCHER::gDictRoute> rig(stores, "d z a", 3);
    Meet(rig, "dict.route", Triggers("dictionary d"), {}, {});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("dict.serialize: each trigger gets its document when two meet (#1712)") {
    Stores stores;
    StoreRig<YSE::PATCHER::gDictSerialize> rig(stores, "d");
    Meet(rig, "dict.serialize", Triggers("dictionary d"), {}, {});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("dict.print: each trigger prints the whole dictionary when two meet (#1712)") {
    constexpr int ROUNDS = 1000;
    constexpr std::uint64_t LINES = 4; // {, a, b, }
    Stores stores;
    YSE::PATCHER::gDictPrint print;
    print.SetParams("d");
    print.SetParent(&stores.patcher);
    const auto trigger = [&print] { print.GetInlet(0)->SetBang(YSE::T_GUI); };
    TestHelpers::Together together(trigger);
    YSE::INTERNAL::RtLog().drain();
    int wrong = 0;
    for (int round = 0; round < ROUNDS; round++) {
      const std::uint64_t before = print.Posted();
      together(round % 256, trigger);
      if (print.Posted() - before != 2 * LINES) wrong++;
      YSE::INTERNAL::RtLog().drain();
    }
    CHECK(wrong == 0);
    CHECK(print.Dropped() == 0);
  }

  TEST_CASE("array.iter, array.foreach: each trigger gets its elements when two meet (#1712)") {
    Stores stores;
    {
      StoreRig<YSE::PATCHER::gArrayIter> rig(stores, "x", 2);
      Meet(rig, "array.iter", Triggers("array x"), {}, {});
      CHECK(rig.obj.Dropped() == 0);
    }
    StoreRig<YSE::PATCHER::gArrayForeach> rig(stores, "x $i1 + 1", 2);
    Meet(rig, "array.foreach", Triggers("array x"), {}, {});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("array.group, array.routepass: each trigger gets its output when two meet (#1712)") {
    Stores stores;
    {
      StoreRig<YSE::PATCHER::gArrayGroup> rig(stores, "x", 2);
      Meet(rig, "array.group", Triggers("array x"), {}, {});
      CHECK(rig.obj.Dropped() == 0);
    }
    StoreRig<YSE::PATCHER::gArrayRoutepass> rig(stores, "x 7 100", 3);
    Meet(rig, "array.routepass", Triggers("array x"), {}, {});
    CHECK(rig.obj.Dropped() == 0);
  }

  // ─── one that comes in during a send ──────────────────────────────────────

  TEST_CASE("dict.pack: what comes in during a send is packed after it, in order (#1712)") {
    Stores stores;
    PackRig rig(stores);
    During(rig, {0, "1"}, [&rig] {
      for (int i = 2; i < 20; i++) {
        rig.Send({1, std::to_string(100 + i), as::INT});
        rig.Send({0, std::to_string(i)});
      }
      rig.Send({0, "set 20"});
      rig.Send({1, "7 8 9"});
      rig.Send(BANG);
    });
    std::string expected = "a(dictionary d) a1 ";
    for (int i = 2; i < 20; i++)
      expected += "a(dictionary d) a" + std::to_string(100 + i) + " a" + std::to_string(i) + " ";
    CHECK(rig.out.Take() == expected + "a(dictionary d) a(7 8 9) a20 ");
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("dict.pack: a value that is too long still packs when it had to wait (#1712)") {
    // Longer than what can wait. The slot keeps what it had, as it does on one thread.
    const std::string value(YSE::PATCHER::waitingText::CAPACITY + 1, 'x');
    Stores stores;
    PackRig rig(stores);
    During(rig, {0, "1"}, [&] {
      rig.Send({0, value});
      rig.Send({1, value});
    });
    CHECK(rig.out.Take() == "a(dictionary d) a1 a(dictionary d) a1 ");
    CHECK(rig.obj.Dropped() == 2);
  }

  TEST_CASE("dict and array objects: a trigger during a walk sees what changed since (#1712)") {
    // It is a trigger of its own, so it reads the store again.
    Stores stores;
    {
      StoreRig<YSE::PATCHER::gDictIter> rig(stores, "d", 2);
      During(rig, BANG, [&] {
        Stores::Tell(stores.dict, "set b 101");
        rig.Send(BANG);
      });
      CHECK(rig.out.Take() == "a(a 60) a(b 100) b! a(a 60) a(b 101) b! ");
      CHECK(rig.obj.Dropped() == 0);
    }
    StoreRig<YSE::PATCHER::gArrayIter> rig(stores, "x", 2);
    During(rig, BANG, [&] {
      Stores::Tell(stores.array, "set 2 101");
      rig.Send({0, "array x"});
    });
    CHECK(rig.out.Take() == "a60 a60 a100 b! a60 a60 a101 b! ");
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("dict.serialize: a write that comes in during a send is written (#1712)") {
    Stores stores;
    StoreRig<YSE::PATCHER::gDictSerialize> rig(stores, "d");
    const std::string path = TestHelpers::WorkFile("yse_store_collisions_1712.json");
    During(rig, BANG, [&] {
      rig.Send({0, "write " + path});
      Stores::Tell(stores.dict, "set b 101");
      rig.Send(BANG);
    });
    REQUIRE(stores.patcher.FileIO() != nullptr);
    stores.patcher.FileIO()->WaitIdle();
    CHECK(rig.out.Take() == R"(a({"a":60,"b":100}) a({"a":60,"b":101}) )");
    CHECK(rig.obj.Dropped() == 0);
    // Written after the send, so with what is in the dictionary by then.
    std::ifstream file(path);
    std::string written;
    CHECK(std::getline(file, written));
    CHECK(written == R"({"a":60,"b":101})");
    file.close();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
  }

  TEST_CASE("dict.unpack: a trigger that finds no place to wait is counted (#1712)") {
    constexpr int PLACES = static_cast<int>(YSE::PATCHER::waitingText::PER_OBJECT);
    Stores stores;
    StoreRig<YSE::PATCHER::gDictUnpack> rig(stores, "d a");
    for (int round = 1; round <= 2; round++) {
      During(rig, BANG, [&rig] {
        for (int i = 0; i < PLACES + 3; i++)
          rig.Send(BANG);
      });
      std::string expected;
      for (int i = 0; i < PLACES + 1; i++)
        expected += "a60 ";
      CHECK(rig.out.Take() == expected);
      CHECK(rig.obj.Dropped() == static_cast<std::uint64_t>(3 * round));
    }
  }

  // ─── in a synth voice ─────────────────────────────────────────────────────

  TEST_CASE("dict.pack: a voice writes for its own note and not for the patch when they meet "
            "(#1712)") {
    using YSE::PATCHER::voiceSource;
    // What the patch has done and passed on to its voices (pObject::LeavesToSource).
    const YSE::PATCHER::messageCause passedOn{1, 2};
    Stores stores;
    StoreRig<YSE::PATCHER::gDictPack> rig(stores, "d a");
    rig.obj.EnterVoiceCopy();
    {
      const voiceSource::causing by(passedOn);
      During(rig, {0, "70"}, [&rig] { rig.Send({0, "64"}); });
    }
    CHECK(rig.obj.Lookup("a") == "64");
    During(rig, {0, "65"}, [&] {
      const voiceSource::causing by(passedOn);
      rig.Send({0, "70"});
    });
    CHECK(rig.obj.ValueAt(0) == "70");
    CHECK(rig.obj.Lookup("a") == "65");
    CHECK(rig.obj.Dropped() == 0);
  }

  // ─── real-time discipline ─────────────────────────────────────────────────

  TEST_CASE("dict and array objects: a message that finds another one allocates nothing (#1712)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    REQUIRE(TestHelpers::probeSeesStringAllocations());

    Stores stores;
    const auto run = [&stores](auto& obj, const std::string& what, const std::string& args,
                               const std::string& message) {
      CAPTURE(what);
      Counter counter;
      obj.SetParams(args);
      obj.SetParent(&stores.patcher);
      Wire(obj, 0, counter, 0);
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
        obj.GetInlet(0)->SetList(message, YSE::T_GUI);
        busy = TestHelpers::g_alloc_count.load();
      });
      while (!held)
        std::this_thread::yield();
      int waits = -1;
      {
        const TestHelpers::ProbeScope probe;
        for (int i = 0; i < 50; i++) {
          obj.GetInlet(0)->SetList(message, YSE::T_GUI);
          obj.GetInlet(0)->SetBang(YSE::T_GUI);
        }
        waits = TestHelpers::g_alloc_count.load();
      }
      go = true;
      other.join();
      CHECK(waits == 0);
      CHECK(busy == 0); // what it had to carry out too
      CHECK(counter.count > 100);
      CHECK(obj.Dropped() == 0);
    };
    const std::string dict = "dictionary d";
    const std::string array = "array x";
    YSE::PATCHER::gDictUnpack unpack;
    run(unpack, "dict.unpack", "d a b", dict);
    YSE::PATCHER::gDictIter iter;
    run(iter, "dict.iter", "d", dict);
    YSE::PATCHER::gDictRoute route;
    run(route, "dict.route", "d a b", dict);
    YSE::PATCHER::gDictSerialize serialize;
    run(serialize, "dict.serialize", "d", dict);
    YSE::PATCHER::gArrayIter walk;
    run(walk, "array.iter", "x", array);
    YSE::PATCHER::gArrayForeach each;
    run(each, "array.foreach", "x $i1 + 1", array);
    YSE::PATCHER::gArrayGroup group;
    run(group, "array.group", "x", array);
    YSE::PATCHER::gArrayRoutepass routepass;
    run(routepass, "array.routepass", "x 60", array);
    YSE::PATCHER::gDictPack pack;
    run(pack, "dict.pack", "d a b", "a_value_that_is_not_short_at_all 0 1 2 3");
  }

} // TEST_SUITE
