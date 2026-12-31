// Two messages that meet in one of the objects that make a text of what comes in and send it
// (issue #1710): .prepend, .append, .sprintf, .substitute, .combine, .tosymbol, .fromsymbol,
// .spell, .tolower, .toupper, .atoi and .itoa. A note passes through them as a list, so one that
// is lost can be the end of a note.
//
// These objects also carry out a message that comes back from their own outlet, which the list
// objects (test_patcher_list_collisions.cpp) refuse. That is the second half of this file.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "headers/constants.hpp"
#include "patcher/genericObjects/gAffix.h"
#include "patcher/genericObjects/gCase.h"
#include "patcher/genericObjects/gCharCode.h"
#include "patcher/genericObjects/gCombine.h"
#include "patcher/genericObjects/gSpell.h"
#include "patcher/genericObjects/gSprintf.h"
#include "patcher/genericObjects/gSubstitute.h"
#include "patcher/genericObjects/gSymbol.h"
#include "patcher/inlet.h"
#include "patcher/meeting.hpp"
#include "patcher/midi/mFlush.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "patcher/textSender.h"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using namespace TestHelpers::meeting;
  using YSE::PATCHER::patcherImplementation;

  // What an object with these arguments makes of a note, and of the end of one.
  struct Notes {
    std::string args;
    std::string on, onOut;
    std::string off, offOut;
  };

  // Runs `test(rig, notes, name)` for each of the objects.
  template <typename Test> void EachObject(const Test& test) {
    const auto run = [&test](auto* object, const std::string& what, const Notes& notes) {
      Rig<std::remove_pointer_t<decltype(object)>> rig(notes.args);
      CAPTURE(what);
      test(rig, notes, what);
    };
    using namespace YSE::PATCHER;
    run((gPrepend*)nullptr, "prepend", {"note", "60 100", "note 60 100", "61 0", "note 61 0"});
    run((gAppend*)nullptr, "append", {"1", "60 100", "60 100 1", "61 0", "61 0 1"});
    run((gSprintf*)nullptr, "sprintf", {"%d and %d", "60 100", "60 and 100", "61 0", "61 and 0"});
    run((gSubstitute*)nullptr, "substitute", {"100 64", "60 100", "60 64", "100 0", "64 0"});
    run((gCombine*)nullptr, "combine", {"a b c", "60 100", "60100c", "61 0", "610c"});
    run((gToSymbol*)nullptr, "tosymbol", {"/", "60 100", "60/100", "61 0", "61/0"});
    run((gFromSymbol*)nullptr, "fromsymbol", {"/", "60/100", "60 100", "61/0", "61 0"});
    run((gSpell*)nullptr, "spell", {"", "60 1", "54 48 32 49", "61 0", "54 49 32 48"});
    run((gToLower*)nullptr, "tolower",
        {"", "NOTE 60 100", "note 60 100", "NOTE 61 0", "note 61 0"});
    run((gToUpper*)nullptr, "toupper",
        {"", "note 60 100", "NOTE 60 100", "note 61 0", "NOTE 61 0"});
    run((gAtoi*)nullptr, "atoi", {"", "60 1", "54 48 32 49", "61 0", "54 49 32 48"});
    run((gItoa*)nullptr, "itoa", {"", "54 48 32 49", "60 1", "54 49 32 48", "61 0"});
  }

  std::string Times(int times, const std::string& text) {
    std::string all;
    for (int i = 0; i < times; i++)
      all += "a(" + text + ") ";
    return all;
  }

  // Counts what comes in, and stores nothing.
  struct Counter : TestHelpers::SinkBase {
    Counter() : SinkBase(false) {
      inputs.emplace_back(this, false, 0);
      inputs.back().RegisterBang([this](int, YSE::THREAD) { Came(); });
      inputs.back().RegisterInt([this](int, int, YSE::THREAD) { Came(); });
      inputs.back().RegisterFloat([this](float, int, YSE::THREAD) { Came(); });
      inputs.back().RegisterList([this](const std::string&, int, YSE::THREAD) { Came(); });
    }
    const char* Type() const override {
      return "text_collisions_counter";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}
    void Came() {
      const int number = ++count;
      if (onCame) onCame(number);
    }
    std::atomic<int> count{0};
    std::function<void(int)> onCame;
  };

  // As deep as sends go into one another (outlet.cpp, issue #236).
  constexpr int DEEPEST = 64;

} // namespace

TEST_SUITE("patcher") {

  // ─── two messages that meet ───────────────────────────────────────────────

  TEST_CASE("prepend, append: no message is lost or torn when two meet (#1710)") {
    const std::vector<Meeting> meetings{
        {{{0, "60 100"}}, {{0, "64 0"}}},
        {{{0, "60 100"}, {0, "60 0"}}, {{0, "64 100"}, {0, "64 0"}}},
        {{{0, "60 100"}}, {{0, "64", as::INT}}},
        {{{0, "60 100"}}, {BANG}},
        {{{0, "60 100"}}, {{1, "off"}}},
        {{{0, "60 100"}, {0, "60 0"}}, {{1, NOTHING}, {0, "64", as::INT}, {0, "65", as::FLOAT}}}};
    {
      Rig<YSE::PATCHER::gPrepend> rig("note");
      Meet(rig, "prepend", meetings, {{1, "note"}, {0, "1 2"}}, {{0, "3 4"}});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gAppend> rig("1");
    Meet(rig, "append", meetings, {{1, "1"}, {0, "1 2"}}, {{0, "3 4"}});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("sprintf, combine: no message is lost or torn when two meet (#1710)") {
    const std::vector<Meeting> meetings{
        {{{0, "60 100"}}, {{0, "64 0"}}},
        {{{0, "60 100"}, {0, "60 0"}}, {{0, "64 100"}, {0, "64 0"}}},
        {{{0, "60", as::INT}}, {{0, "64", as::INT}}},
        {{{0, "60", as::INT}}, {{1, "90", as::INT}}},
        {{{0, "60 100"}}, {BANG}}};
    {
      Rig<YSE::PATCHER::gSprintf> rig("%d %s");
      Meet(rig, "sprintf", meetings, {{0, "1 2"}}, {BANG});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gCombine> rig("a b");
    Meet(rig, "combine", meetings, {{0, "1 2"}}, {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("substitute: no message is lost or torn when two meet (#1710)") {
    Rig<YSE::PATCHER::gSubstitute> rig("7 8", 2);
    Meet(rig, "substitute",
         {{{{0, "60 7"}}, {{0, "64 7"}}},
          {{{0, "60 7"}, {0, "60 0"}}, {{0, "64 7"}, {0, "64 0"}}},
          {{{0, "60 7"}}, {{0, "7", as::INT}}},
          {{{0, "60 7"}}, {{1, "60"}}},
          {{{0, "60 7"}, {0, "7", as::INT}}, {{2, "word"}}},
          {{{0, "60 7"}}, {{1, NOTHING}, {0, "7", as::FLOAT}}}},
         {{1, "7"}, {2, "8"}, {0, "1 2"}}, {{0, "60 7"}});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("tosymbol, fromsymbol: no message is lost or torn when two meet (#1710)") {
    {
      Rig<YSE::PATCHER::gToSymbol> rig("/");
      Meet(rig, "tosymbol",
           {{{{0, "60 100"}}, {{0, "64 0"}}},
            {{{0, "60 100"}, {0, "60 0"}}, {{0, "64 100"}, {0, "64 0"}}},
            {{{0, "60 100"}}, {{0, "64", as::INT}}},
            {{{0, "60 100"}}, {BANG}},
            {{{0, "60 100"}}, {{1, "-"}}}},
           {{1, "/"}, {0, "1 2"}}, {{0, "3 4"}});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gFromSymbol> rig("/");
    Meet(rig, "fromsymbol",
         {{{{0, "60/100"}}, {{0, "64/0"}}},
          {{{0, "60/100"}, {0, "60/0"}}, {{0, "64/100"}, {0, "64/0"}}},
          {{{0, "60/100"}, {0, "7", as::INT}}, {{0, "64"}, {0, "bang"}}},
          {{{0, "60/100"}}, {{1, "-"}}}},
         {{1, "/"}, {0, "1/2"}}, {{0, "3/4-5"}});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("spell, tolower, toupper: no message is lost or torn when two meet (#1710)") {
    {
      Rig<YSE::PATCHER::gSpell> rig("");
      Meet(rig, "spell",
           {{{{0, "60 100"}}, {{0, "64 0"}}}, {{{0, "60 100"}}, {{0, "64", as::INT}}}},
           {{0, "1 2"}}, {{0, "3 4"}});
      CHECK(rig.obj.Dropped() == 0);
    }
    const std::vector<Meeting> meetings{
        {{{0, "Note 60 100"}}, {{0, "Note 64 0"}}},
        {{{0, "Note 60 100"}, {0, "Note 60 0"}}, {{0, "Note 64 100"}, {0, "Note 64 0"}}},
        {{{0, "Note 60 100"}, {0, "64", as::INT}}, {{0, "Note 64 0"}, BANG}}};
    {
      Rig<YSE::PATCHER::gToLower> rig("");
      Meet(rig, "tolower", meetings, {{0, "One"}}, {{0, "Two"}});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gToUpper> rig("");
    Meet(rig, "toupper", meetings, {{0, "One"}}, {{0, "Two"}});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("atoi, itoa: no message is lost or torn when two meet (#1710)") {
    const std::vector<Meeting> meetings{
        {{{0, "60 100"}}, {{0, "64 90"}}},
        {{{0, "60 100"}}, {BANG}},
        {{{0, "60 100"}}, {{1, "65"}}},
        {{{1, "65"}, {1, "66", as::INT}}, {{1, "67"}, {1, "68", as::INT}}},
        {{{0, "60 100"}}, {{2, NOTHING}, {1, "65"}}}};
    {
      Rig<YSE::PATCHER::gAtoi> rig("");
      Meet(rig, "atoi", meetings, {{0, "1 2"}}, {BANG});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gItoa> rig("");
    Meet(rig, "itoa", meetings, {{0, "49 50"}}, {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  // ─── one that comes in during a send ──────────────────────────────────────

  TEST_CASE("text objects: what comes in during a send is sent after it, in order (#1710)") {
    EachObject([](auto& rig, const Notes& notes, const std::string&) {
      During(rig, {0, notes.on}, [&] {
        for (int note = 0; note < 20; note++) {
          rig.Send({0, notes.off});
          rig.Send({0, notes.on});
        }
      });
      std::string expected = Times(1, notes.onOut);
      for (int note = 0; note < 20; note++)
        expected += Times(1, notes.offOut) + Times(1, notes.onOut);
      CHECK(rig.out.Take() == expected);
      CHECK(rig.obj.Dropped() == 0);
    });
  }

  TEST_CASE("text objects: what waited and passes unchanged is what it was (#1710)") {
    const auto pass = [](auto& rig) {
      During(rig, {0, "60 100"}, [&] {
        rig.Send({0, "61  90"});
        rig.Send({0, "62", as::INT});
        rig.Send({0, "63", as::FLOAT});
        rig.Send(BANG);
      });
      CHECK(rig.obj.Dropped() == 0);
    };
    {
      Rig<YSE::PATCHER::gPrepend> rig("");
      pass(rig);
      CHECK(rig.out.Take() == "a(60 100) a(61  90) a62 a63. a! ");
    }
    {
      Rig<YSE::PATCHER::gSubstitute> rig("7", 2);
      pass(rig);
      CHECK(rig.out.Take() == "b(60 100) b(61  90) b62 b63. b! ");
    }
    {
      Rig<YSE::PATCHER::gToLower> rig("");
      pass(rig);
      CHECK(rig.out.Take() == "a(60 100) a(61  90) a62 a63. a! ");
    }
    Rig<YSE::PATCHER::gFromSymbol> rig("");
    pass(rig);
    CHECK(rig.out.Take() == "a(60 100) a(61 90) a62 a63. a! ");
  }

  // ─── more than two threads ────────────────────────────────────────────────

  TEST_CASE("prepend: lists of four threads stay whole and in order (#1710)") {
    constexpr int THREADS = 4;
    constexpr int LISTS = 3000;
    Rig<YSE::PATCHER::gPrepend> rig("note");
    std::vector<std::thread> threads;
    threads.reserve(THREADS);
    for (int thread = 0; thread < THREADS; thread++) {
      threads.emplace_back([&rig, thread] {
        for (int i = 1; i <= LISTS; i++)
          rig.Send({0, std::to_string(thread) + " " + std::to_string(i)});
      });
    }
    for (std::thread& thread : threads)
      thread.join();
    std::istringstream came(rig.out.Take());
    std::vector<int> last(THREADS, 0);
    std::string word;
    std::size_t thread = 0;
    int number = 0;
    char end = 0;
    int lists = 0;
    int torn = 0;
    while (came >> word >> thread >> number >> end) {
      lists++;
      if (word != "a(note" || end != ')' || thread >= last.size() || number <= last[thread]) {
        torn++;
        continue;
      }
      last[thread] = number;
    }
    CHECK(torn == 0);
    // A thread that is held up while it sends can leave the others without a place.
    CHECK(lists + static_cast<int>(rig.obj.Dropped()) == THREADS * LISTS);
  }

  // ─── in a patch ───────────────────────────────────────────────────────────

  TEST_CASE("text objects: two threads that play through one patch leave no note (#1710)") {
    patcherImplementation patcher(1, nullptr);
    // A note as a list, through all of them, and at the end a list again.
    const std::vector<std::pair<const char*, const char*>> chain{
        {YSE::OBJ::G_TOSYMBOL, "/"},   {YSE::OBJ::G_FROMSYMBOL, "/"}, {YSE::OBJ::G_ATOI, ""},
        {YSE::OBJ::G_ITOA, ""},        {YSE::OBJ::G_SPELL, ""},       {YSE::OBJ::G_ITOA, ""},
        {YSE::OBJ::G_APPEND, "1"},     {YSE::OBJ::G_TOLOWER, ""},     {YSE::OBJ::G_TOUPPER, ""},
        {YSE::OBJ::G_SPRINTF, "%d %d"}};
    std::vector<YSE::pHandle*> objects;
    objects.reserve(chain.size());
    for (const auto& [type, args] : chain) {
      objects.push_back(patcher.CreateObject(type, args));
      REQUIRE(objects.back() != nullptr);
      if (objects.size() > 1) patcher.Connect(objects[objects.size() - 2], 0, objects.back(), 0);
    }
    // The end of a note has another way out than its start.
    YSE::pHandle* const substitute = patcher.CreateObject(YSE::OBJ::G_SUBSTITUTE, "100 90");
    YSE::pHandle* const flush = patcher.CreateObject(YSE::OBJ::M_FLUSH, "");
    patcher.Connect(objects.back(), 0, substitute, 0);
    patcher.Connect(substitute, 0, flush, 0);
    patcher.Connect(substitute, 1, flush, 0);

    YSE::pHandle* const first = objects.front();
    // A few notes at a time, so that there is always a place to wait.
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

  // ─── what comes back from the outlet ──────────────────────────────────────

  TEST_CASE("text objects: what comes back is carried out inside the send (#1710)") {
    EachObject([](auto& rig, const Notes& notes, const std::string&) {
      Log after(1);
      TestHelpers::Wire(rig.obj, 0, after, 0);
      bool back = false;
      rig.out.onAdd = [&] {
        if (!std::exchange(back, true)) rig.Send({0, notes.off});
      };
      for (int round = 0; round < 3; round++) {
        back = false;
        rig.Send({0, notes.on});
        CHECK(rig.out.Take() == Times(1, notes.offOut) + Times(1, notes.onOut));
        // The object after the one that it came back from gets both, and both whole.
        CHECK(after.Take() == Times(1, notes.offOut) + Times(1, notes.onOut));
      }
      rig.out.onAdd = nullptr;
      CHECK(rig.obj.Dropped() == 0);
    });
  }

  TEST_CASE("text objects: what comes back can change what the object holds (#1710)") {
    const auto change = [](auto& rig, const Message& with) {
      Log after(1);
      TestHelpers::Wire(rig.obj, 0, after, 0);
      rig.out.onAdd = [&rig, &with] { rig.Send(with); };
      rig.Send({0, "60"});
      rig.Send({0, "60"});
      rig.out.onAdd = nullptr;
      CHECK(rig.out.Take() == after.Take());
      rig.Send({0, "60"});
      return after.Take();
    };
    {
      Rig<YSE::PATCHER::gPrepend> rig("on");
      CHECK(change(rig, {1, "off"}) == "a(off 60) ");
    }
    {
      Rig<YSE::PATCHER::gSprintf> rig("%d %s");
      CHECK(change(rig, {1, "off"}) == "a(60 off) ");
    }
    {
      Rig<YSE::PATCHER::gToSymbol> rig("/");
      CHECK(change(rig, {1, "-"}) == "a(60) ");
    }
    // The replacement goes out as it is, without a text around it.
    Rig<YSE::PATCHER::gSubstitute> rig("60 on");
    Log after(1);
    TestHelpers::Wire(rig.obj, 0, after, 0);
    rig.out.onAdd = [&rig] { rig.Send({2, "off"}); };
    rig.Send({0, "60", as::INT});
    CHECK(after.Take() == "a(on) ");
    rig.Send({0, "60", as::INT});
    CHECK(after.Take() == "a(off) ");
    rig.out.onAdd = nullptr;
  }

  TEST_CASE("text objects: a loop goes as deep as it did (#1710)") {
    EachObject([](auto& rig, const Notes& notes, const std::string&) {
      rig.out.onAdd = [&] { rig.Send({0, notes.on}); };
      for (int round = 0; round < 10; round++) {
        rig.Send({0, notes.on});
        CHECK(rig.out.Take() == Times(DEEPEST, notes.onOut));
      }
      rig.out.onAdd = nullptr;
      CHECK(rig.obj.Dropped() == 0);
    });
  }

  TEST_CASE("text objects: a send that finds no place for its text is counted (#1710)") {
    constexpr int PLACES = static_cast<int>(YSE::PATCHER::textSender::PLACES);
    constexpr int THREADS = PLACES / (DEEPEST - 1);
    const std::string text = "60 100";
    // A loop of its own on each thread, held up at its deepest point.
    std::atomic<int> held{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(THREADS);
    for (int thread = 0; thread < THREADS; thread++) {
      threads.emplace_back([&held, &go, &text] {
        Counter counter;
        YSE::PATCHER::gPrepend obj;
        obj.SetParams("note");
        TestHelpers::Wire(obj, 0, counter, 0);
        counter.onCame = [&](int number) {
          if (number < DEEPEST) {
            obj.GetInlet(0)->SetList(text, YSE::T_GUI);
            return;
          }
          held++;
          while (!go)
            std::this_thread::yield();
        };
        obj.GetInlet(0)->SetList(text, YSE::T_GUI);
      });
    }
    while (held != THREADS)
      std::this_thread::yield();

    constexpr int LEFT = PLACES - (THREADS * (DEEPEST - 1));
    Rig<YSE::PATCHER::gAppend> rig("1");
    rig.out.onAdd = [&] { rig.Send({0, text}); };
    for (int round = 1; round <= 3; round++) {
      rig.Send({0, text});
      CHECK(rig.out.Take() == Times(1 + LEFT, "60 100 1"));
      CHECK(rig.obj.Dropped() == static_cast<std::uint64_t>(round));
    }
    go = true;
    for (std::thread& thread : threads)
      thread.join();
    rig.Send({0, text});
    CHECK(rig.out.Take() == Times(DEEPEST, "60 100 1"));
    CHECK(rig.obj.Dropped() == 3);
    rig.out.onAdd = nullptr;
  }

  // ─── real-time discipline ─────────────────────────────────────────────────

  TEST_CASE("text objects: a message that finds another one allocates nothing (#1710)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    REQUIRE(TestHelpers::probeSeesStringAllocations());

    EachObject([](auto& rig, const Notes& notes, const std::string&) {
      // Not to the log, which allocates.
      Counter counter;
      std::remove_reference_t<decltype(rig.obj)> obj;
      obj.SetParams(notes.args);
      TestHelpers::Wire(obj, 0, counter, 0);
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
        obj.GetInlet(0)->SetList(notes.on, YSE::T_GUI);
        busy = TestHelpers::g_alloc_count.load();
      });
      while (!held)
        std::this_thread::yield();
      int waits = -1;
      {
        const TestHelpers::ProbeScope probe;
        for (int message = 0; message < 100; message++) {
          obj.GetInlet(0)->SetList(notes.off, YSE::T_GUI);
          obj.GetInlet(0)->SetInt(64, YSE::T_GUI);
        }
        waits = TestHelpers::g_alloc_count.load();
      }
      go = true;
      other.join();
      CHECK(waits == 0);
      CHECK(busy == 0); // what it had to carry out too
      CHECK(counter.count > 100);

      // Inside a send of its own.
      counter.count = 0;
      counter.onCame = [&](int) { obj.GetInlet(0)->SetList(notes.off, YSE::T_GUI); };
      int back = -1;
      {
        const TestHelpers::ProbeScope probe;
        obj.GetInlet(0)->SetList(notes.on, YSE::T_GUI);
        back = TestHelpers::g_alloc_count.load();
      }
      CHECK(back == 0);
      CHECK(counter.count == DEEPEST);
    });
  }

  TEST_CASE("text objects: a list that passes unchanged is not copied (#1710)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    REQUIRE(TestHelpers::probeSeesStringAllocations());
    // More than any of them has room for.
    const std::string longest(20000, 'x');
    Counter counter;
    YSE::PATCHER::gPrepend prepend;
    TestHelpers::Wire(prepend, 0, counter, 0);
    YSE::PATCHER::gSubstitute substitute;
    TestHelpers::Wire(substitute, 1, counter, 0);
    int allocations = -1;
    {
      const TestHelpers::ProbeScope probe;
      prepend.GetInlet(0)->SetList(longest, YSE::T_GUI);
      substitute.GetInlet(0)->SetList(longest, YSE::T_GUI);
      allocations = TestHelpers::g_alloc_count.load();
    }
    CHECK(allocations == 0);
    CHECK(counter.count == 2);
  }

} // TEST_SUITE
