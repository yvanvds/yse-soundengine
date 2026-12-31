// Objects of different kinds in one patch, when two threads play through it. A number object has
// no guard and keeps its operand for the event (coldFloat, issue #1716), the objects of
// genericObjects/ take turns at their inlets (objectTurns, #1714), the note objects have a queue
// (messageTurns, #1713), and .pack, .offer and .bag go by the event too (#1709, #1711). They all
// share the places where a message, its cold values and its text are kept. So what goes wrong
// between them does not show in the tests of one kind.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/meeting.hpp"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/textTurns.h"

namespace {

  using TestHelpers::meeting::Counter;
  using TestHelpers::meeting::Log;
  using YSE::PATCHER::patcherImplementation;

  void Until(const std::atomic<bool>& what) {
    while (!what)
      std::this_thread::yield();
  }

  // An object that the pitch of both threads goes through: `in` gets it and `out` sends it on.
  struct Middle {
    const char* type;
    const char* args;
    int in = 0;
    int out = 0;
    std::vector<std::string> before{};
  };

  struct Patch {
    Log out{1}; // before the patcher: these outlive it
    Counter stored; // hears what went to a cold inlet, after it did
    Counter passed; // hears the pitch that comes out of the middle, before the target does
    Counter other;
    YSE::pHandle outHandle{&out};
    YSE::pHandle storedHandle{&stored};
    YSE::pHandle passedHandle{&passed};
    YSE::pHandle otherHandle{&other};
    patcherImplementation patcher{1, nullptr};

    YSE::pHandle* Make(const char* type, const std::string& args) {
      YSE::pHandle* const made = patcher.CreateObject(type, args);
      REQUIRE(made != nullptr);
      return made;
    }
    YSE::pHandle* Make(const Middle& middle) {
      YSE::pHandle* const made = Make(middle.type, middle.args);
      for (const std::string& message : middle.before)
        made->SetListData(0, message);
      return made;
    }
    // Two lists that are taken apart, one for each thread: the first number goes through `middle`
    // to the left inlet of `target`, and the others straight to its cold ones.
    std::vector<YSE::pHandle*> Sources(const Middle& middle, YSE::pHandle* target, int numbers) {
      YSE::pHandle* const between = Make(middle);
      patcher.Connect(between, middle.out, &passedHandle, 0);
      patcher.Connect(between, middle.out, target, 0);
      std::string args = "0";
      for (int i = 1; i < numbers; i++)
        args += " 0.";
      std::vector<YSE::pHandle*> sources;
      for (int side = 0; side < 2; side++) {
        sources.push_back(Make(YSE::OBJ::G_UNPACK, args));
        for (int i = numbers - 1; i > 0; i--)
          patcher.Connect(sources.back(), i, target, i);
        patcher.Connect(sources.back(), 1, &storedHandle, 0);
        patcher.Connect(sources.back(), 0, between, middle.in);
      }
      return sources;
    }
    // This thread sends `mine`. When its cold values are stored, another one sends `theirs`, and
    // is held up as soon as its pitch is out of the middle. So the pitch of this one waits there,
    // and the cold values that came last are not its own.
    std::string Crossed(YSE::pHandle* mine, const std::string& list, YSE::pHandle* theirs,
                        const std::string& others) {
      std::atomic<bool> held{false};
      std::atomic<bool> left{false};
      const std::thread::id here = std::this_thread::get_id();
      std::thread thread;
      out.Take();
      passed.onCame = [&](int) {
        if (!held.exchange(true)) Until(left);
      };
      stored.onCame = [&](int) {
        if (std::this_thread::get_id() != here || thread.joinable()) return;
        thread = std::thread([&] { theirs->SetListData(0, others); });
        Until(held);
      };
      mine->SetListData(0, list);
      left = true;
      thread.join();
      passed.onCame = nullptr;
      stored.onCame = nullptr;
      return out.Take();
    }
  };

} // namespace

TEST_SUITE("patcher") {

  // ─── what they share ──────────────────────────────────────────────────────

  TEST_CASE("mixed objects: too much in one leaves a note in another its velocity (#1714, #1716)") {
    constexpr int PLACES = static_cast<int>(YSE::PATCHER::waitingText::PER_OBJECT);
    // A number box, so that each message has a cold value to take along.
    for (const Middle& middle : {Middle{YSE::OBJ::G_BONDO, "1"}, Middle{YSE::OBJ::G_ITER, ""},
                                 Middle{YSE::OBJ::G_IF, "1 then $i1"}}) {
      CAPTURE(std::string(middle.type));
      Patch patch;
      YSE::pHandle* const box = patch.Make(YSE::OBJ::G_INT, "");
      YSE::pHandle* const flooded = patch.Make(YSE::OBJ::G_TRIGGER, "b");
      patch.patcher.Connect(box, 0, flooded, 0);
      patch.patcher.Connect(flooded, 0, &patch.otherHandle, 0);
      YSE::pHandle* const pack = patch.Make(YSE::OBJ::G_PACK, "0 0");
      patch.patcher.Connect(pack, 0, &patch.outHandle, 0);
      const std::vector<YSE::pHandle*> sources = patch.Sources(middle, pack, 2);

      std::string came;
      patch.other.onCame = [&](int number) {
        if (number != 1) return;
        std::thread([&] {
          for (int i = 0; i < 5000; i++)
            box->SetIntData(0, i);
          came = patch.Crossed(sources[0], "60 0", sources[1], "61 100");
        }).join();
      };
      box->SetIntData(0, 1);
      CHECK(came == "a(61 100) a(60 0) ");
      CHECK(patch.other.count == 1 + PLACES);
    }
  }

  // An object of which the outlets go back to its inlet, and what sends it round.
  struct Cycle {
    const char* type;
    const char* args;
    std::vector<int> outlets;
    std::vector<std::string> before;
    std::string text;
  };

  TEST_CASE("mixed objects: a cycle leaves a text for the note of another thread (#1714, #1721)") {
    struct Beside {
      Cycle cycle;
      const char* type; // what the note goes through, that sends from the same texts
      const char* args;
      const char* note;
    };
    std::string words; // one less each time round
    for (int i = 0; i < 100; i++)
      words += "a ";
    for (const Beside& beside :
         {Beside{{YSE::OBJ::G_IF, "1 then $i1 $i2", {0}, {}, "61 100"},
                 YSE::OBJ::G_ROUTE,
                 "note",
                 "note 60 0"},
          Beside{
              {YSE::OBJ::G_BUDDY, "1", {0}, {}, "61 100"}, YSE::OBJ::G_ROUTE, "note", "note 60 0"},
          Beside{
              {YSE::OBJ::G_ROUTE, "a", {0}, {}, words}, YSE::OBJ::G_IF, "1 then $i1 $i2", "60 0"},
          Beside{{YSE::OBJ::G_REGEXP, R"((\w+)\s(\w+))", {1}, {}, "61 100"},
                 YSE::OBJ::G_VEXPR,
                 "$i1",
                 "60 0"}}) {
      CAPTURE(std::string(beside.cycle.type));
      Patch patch;
      YSE::pHandle* const cycle = patch.Make(beside.cycle.type, beside.cycle.args);
      patch.patcher.Connect(cycle, beside.cycle.outlets[0], cycle, 0);
      patch.patcher.Connect(cycle, beside.cycle.outlets[0], &patch.otherHandle, 0);
      YSE::pHandle* const note = patch.Make(beside.type, beside.args);
      patch.patcher.Connect(note, 0, &patch.outHandle, 0);
      int lost = 0;
      patch.other.onCame = [&](int) {
        std::thread([&] { note->SetListData(0, beside.note); }).join();
        if (patch.out.Take() != "a(60 0) ") lost++;
      };
      cycle->SetListData(0, beside.cycle.text);
      CHECK(patch.other.count > 20);
      CHECK(lost == 0);
    }
  }

  TEST_CASE("mixed objects: a cycle that branches ends when there is no text left (#1714)") {
    for (const Cycle& cycle : {Cycle{YSE::OBJ::G_COLL, "", {0, 1}, {"store next next"}, "next"},
                               Cycle{YSE::OBJ::G_BUDDY, "1", {0}, {}, "60 100"}}) {
      CAPTURE(std::string(cycle.type));
      Patch patch;
      YSE::pHandle* const first = patch.Make(cycle.type, cycle.args);
      for (const std::string& message : cycle.before)
        first->SetListData(0, message);
      YSE::pHandle* last = first;
      std::vector<int> outlets = cycle.outlets;
      if (outlets.size() == 1) {
        last = patch.Make(YSE::OBJ::G_TRIGGER, "l l");
        patch.patcher.Connect(first, outlets[0], last, 0);
        outlets = {0, 1};
      }
      for (const int outlet : outlets)
        patch.patcher.Connect(last, outlet, first, 0);
      patch.patcher.Connect(last, 0, &patch.otherHandle, 0);
      patch.other.onCame = [](int number) {
        if (number > 100000) throw std::runtime_error("it goes on");
      };
      CHECK_NOTHROW(first->SetListData(0, cycle.text));
      CHECK(patch.other.count > 0);
    }
  }

} // TEST_SUITE
