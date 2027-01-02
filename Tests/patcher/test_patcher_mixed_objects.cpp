// Objects of different kinds in one patch, when two threads play through it. A number object has
// no guard and keeps its operand for the event (coldFloat, issue #1716), the objects of
// genericObjects/ take turns at their inlets (objectTurns, #1714), the note objects have a queue
// (messageTurns, #1713), and .pack, .offer and .bag go by the event too (#1709, #1711), as do the
// objects that make one message of their inlets, .join and .sprintf for example (#1720). One that
// finds a store with a name busy waits for the next block (textTurns::Again, #1717). They all
// share the places where a message, its cold values and its text are kept. So what goes wrong
// between them does not show in the tests of one kind.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/genericObjects/gArray.h"
#include "patcher/genericObjects/gColl.h"
#include "patcher/meeting.hpp"
#include "patcher/namedStore.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/textTurns.h"
#include "patcher/voiceSource.h"
#include "support/together.hpp"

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

  // ─── what belongs together ────────────────────────────────────────────────

  // An object that takes numbers over several inlets, and what two threads play on it.
  struct Target {
    const char* type;
    const char* args;
    int numbers;
    const char* one;
    const char* two;
    std::vector<std::string> before{}; // to begin with
    std::vector<std::string> ask{}; // sent when both are done: what the object has then
  };

  TEST_CASE("mixed objects: a message that waits in one keeps its numbers for the next "
            "(#1709, #1711, #1714, #1716, #1720)") {
    const std::vector<Middle> middles{{YSE::OBJ::G_IF, "1 then $i1"},
                                      {YSE::OBJ::G_TRIGGER, "i"},
                                      {YSE::OBJ::G_BUDDY, "1"},
                                      {YSE::OBJ::G_CYCLE, "1"},
                                      {YSE::OBJ::G_MATRIX, "1 1", 1, 0, {"connect 0 0 1"}},
                                      {YSE::OBJ::G_ROUTER, "1 1", 1, 0, {"connect 0 0"}},
                                      {YSE::OBJ::G_COLL, "", 0, 0, {"1 1", "60 60"}},
                                      {YSE::OBJ::G_TABLE, "128", 0, 0, {"set 1 1", "set 60 60"}},
                                      {YSE::OBJ::G_PACK, "0"},
                                      {YSE::OBJ::G_ITER, ""},
                                      {YSE::OBJ::G_BONDO, "1"},
                                      {YSE::OBJ::G_VEXPR, "$i1"},
                                      {YSE::OBJ::G_INT, ""},
                                      {YSE::OBJ::G_ADD, "0"},
                                      {YSE::OBJ::G_JOIN, "1"},
                                      {YSE::OBJ::G_PREPEND, ""},
                                      {YSE::OBJ::G_SUBSTITUTE, "x y", 0, 1}};
    const std::vector<Target> targets{
        {YSE::OBJ::G_ADD, "", 2, "1 1000", "60 12"},
        {YSE::OBJ::G_SCALE, "", 6, "1 0 127 0 1000 1", "60 0 64 5 9 2"},
        {YSE::OBJ::G_CLIP, "", 3, "1 10 127", "60 70 90"},
        {YSE::OBJ::G_SWAP, "", 2, "1 1000", "60 12"},
        {YSE::OBJ::G_EXPR, "$i1 + $f2", 2, "1 1000", "60 12.5"},
        {YSE::OBJ::G_VEXPR, "$i1 + $f2", 2, "1 1000", "60 12.5"},
        {YSE::OBJ::G_PACK, "0 0", 2, "1 100", "60 0"},
        {YSE::OBJ::G_IF, "$i2 > 0 then $i1 $i2 else $i1 0", 2, "1 100", "60 0"},
        {YSE::OBJ::G_BAG, "", 2, "1 1", "60 0", {"60 1"}, {"bang"}},
        {YSE::OBJ::M_OFFER, "", 2, "1 13", "60 72", {}, {"1", "60"}},
        {YSE::OBJ::G_JOIN, "2", 2, "1 100", "60 0"},
        {YSE::OBJ::G_SPRINTF, "%ld %.1f %s", 3, "1 100 5", "60 0 6"},
        {YSE::OBJ::G_COMBINE, "0 0", 2, "1 100", "60 0"},
        {YSE::OBJ::G_PREPEND, "", 2, "1 100", "60 0"},
        {YSE::OBJ::G_APPEND, "", 2, "1 100", "60 0"},
        {YSE::OBJ::G_ZL, "join", 2, "1 100", "60 0"},
        {YSE::OBJ::G_SUBSTITUTE, "", 3, "1 1 100", "60 60 72"},
    };
    for (const Target& target : targets) {
      for (const Middle& middle : middles) {
        CAPTURE(std::string(target.type));
        CAPTURE(std::string(middle.type));
        const auto play =
            [&](const std::function<void(Patch&, const std::vector<YSE::pHandle*>&)>& with) {
              Patch patch;
              YSE::pHandle* const object =
                  patch.Make({target.type, target.args, 0, 0, target.before});
              for (int i = 0; i < object->GetOutputs(); i++)
                patch.patcher.Connect(object, i, &patch.outHandle, 0);
              const std::vector<YSE::pHandle*> sources =
                  patch.Sources(middle, object, target.numbers);
              with(patch, sources);
              std::string came = patch.out.Take();
              for (const std::string& question : target.ask) {
                if (question == "bang") {
                  object->SetBang(0);
                } else {
                  object->SetIntData(0, std::stoi(question));
                }
              }
              return came + patch.out.Take();
            };
        // On one thread, in both orders.
        std::vector<std::string> right;
        for (const bool swap : {false, true}) {
          right.push_back(play([&](Patch&, const std::vector<YSE::pHandle*>& sources) {
            sources[0]->SetListData(0, swap ? target.two : target.one);
            sources[1]->SetListData(0, swap ? target.one : target.two);
          }));
          CHECK_FALSE(right.back().empty());
        }
        std::string came;
        const std::string rest = play([&](Patch& patch, const std::vector<YSE::pHandle*>& sources) {
          came = patch.Crossed(sources[0], target.two, sources[1], target.one);
        });
        came += rest;
        CAPTURE(came);
        CHECK((came == right[0] || came == right[1]));
      }
    }
  }

  TEST_CASE("mixed objects: a transposed note on two threads comes out whole (#1714, #1716, "
            "#1720)") {
    // The pitch goes through objects of every kind, the velocity goes to the last one at once.
    for (const auto& [type, args] :
         {std::pair{YSE::OBJ::G_PACK, "0 0"}, std::pair{YSE::OBJ::G_JOIN, "2"},
          std::pair{YSE::OBJ::G_SPRINTF, "%ld %ld"}, std::pair{YSE::OBJ::G_APPEND, "x"}}) {
      CAPTURE(std::string(type));
      Patch patch;
      YSE::pHandle* const pack = patch.Make(type, args);
      patch.patcher.Connect(pack, 0, &patch.outHandle, 0);
      YSE::pHandle* const add = patch.Make(YSE::OBJ::G_ADD, "");
      YSE::pHandle* first = nullptr;
      YSE::pHandle* last = nullptr;
      for (YSE::pHandle* const made :
           {patch.Make(YSE::OBJ::G_TRIGGER, "i"), patch.Make(YSE::OBJ::G_INT, ""),
            patch.Make(YSE::OBJ::G_BUDDY, "1"), add, patch.Make(YSE::OBJ::G_ITER, ""),
            patch.Make(YSE::OBJ::G_IF, "1 then $i1")}) {
        if (first == nullptr) first = made;
        if (last != nullptr) patch.patcher.Connect(last, 0, made, 0);
        last = made;
      }
      patch.patcher.Connect(last, 0, pack, 0);
      std::vector<YSE::pHandle*> sources;
      for (int side = 0; side < 2; side++) {
        sources.push_back(patch.Make(YSE::OBJ::G_UNPACK, "0 0 0"));
        patch.patcher.Connect(sources.back(), 2, add, 1);
        patch.patcher.Connect(sources.back(), 1, pack, 1);
        patch.patcher.Connect(sources.back(), 0, first, 0);
      }
      int wrong = 0;
      TestHelpers::Together together([&] { sources[1]->SetListData(0, "40 0 -12"); });
      for (int round = 0; round < 5000; round++) {
        together(round % 256, [&] { sources[0]->SetListData(0, "60 100 12"); });
        const std::string came = patch.out.Take();
        if (came != "a(72 100) a(28 0) " && came != "a(28 0) a(72 100) ") wrong++;
      }
      CHECK(wrong == 0);
    }
  }

  TEST_CASE("mixed objects: a note that is put together in more than one object (#1709, #1720)") {
    // The channel and the velocity go to their objects at once, and the pitch past both: it can
    // have to wait in each of them. What comes out goes the other way, to the numbers it had.
    Patch patch;
    YSE::pHandle* const append = patch.Make(YSE::OBJ::G_APPEND, "x");
    YSE::pHandle* const prepend = patch.Make(YSE::OBJ::G_PREPEND, "x");
    YSE::pHandle* const apart = patch.Make(YSE::OBJ::G_UNPACK, "0 0 0");
    YSE::pHandle* const text = patch.Make(YSE::OBJ::G_SPRINTF, "%ld/%ld/%s");
    patch.patcher.Connect(append, 0, prepend, 0);
    patch.patcher.Connect(prepend, 0, apart, 0);
    for (int i = 2; i >= 0; i--)
      patch.patcher.Connect(apart, i, text, i);
    patch.patcher.Connect(text, 0, &patch.outHandle, 0);
    std::vector<YSE::pHandle*> sources;
    for (int side = 0; side < 2; side++) {
      sources.push_back(patch.Make(YSE::OBJ::G_UNPACK, "0 0 0"));
      patch.patcher.Connect(sources.back(), 2, prepend, 1);
      patch.patcher.Connect(sources.back(), 1, append, 1);
      patch.patcher.Connect(sources.back(), 0, append, 0);
    }
    int wrong = 0;
    std::string example;
    TestHelpers::Together together([&] { sources[1]->SetListData(0, "40 0 2"); });
    for (int round = 0; round < 5000; round++) {
      together(round % 256, [&] { sources[0]->SetListData(0, "60 100 1"); });
      const std::string came = patch.out.Take();
      if (came == "a(1/60/100) a(2/40/0) " || came == "a(2/40/0) a(1/60/100) ") continue;
      wrong++;
      example = came;
    }
    CAPTURE(example);
    CHECK(wrong == 0);
  }

  // Objects that find the pitch in a store with a name, which another object can be busy in.
  const std::vector<Middle>& Finders() {
    static const std::vector<Middle> all{{YSE::OBJ::G_COLL, "c"},
                                         {YSE::OBJ::G_ARRAY_AT, "x"},
                                         {YSE::OBJ::G_ARRAY_INDEXOF, "x"},
                                         {YSE::OBJ::G_ARRAY_INDEX, "x"}};
    return all;
  }

  // The pitches 0 to 99, each at its own place.
  struct Found {
    std::vector<YSE::pHandle*> owners;

    explicit Found(Patch& patch)
      : owners{patch.Make(YSE::OBJ::G_COLL, "c"), patch.Make(YSE::OBJ::G_ARRAY, "x")} {
      for (int i = 0; i < 100; i++) {
        owners[0]->SetListData(0, std::to_string(i) + " " + std::to_string(i));
        owners[1]->SetListData(0, "append " + std::to_string(i));
      }
    }
  };

  TEST_CASE("mixed objects: a note that waits for a store keeps its velocity (#1714, #1717, "
            "#1720)") {
    const auto locked = [](patcherImplementation& patcher, const auto& with) {
      bool created = true;
      const auto coll = YSE::PATCHER::AcquireNamedStore<YSE::PATCHER::collStore>(
          patcher.ScopedAddress("c"), created);
      REQUIRE_FALSE(created);
      const auto array = YSE::PATCHER::AcquireNamedStore<YSE::PATCHER::arrayStore>(
          patcher.ScopedAddress("x"), created);
      REQUIRE_FALSE(created);
      REQUIRE(coll->lock.TryWrite());
      REQUIRE(array->lock.TryWrite());
      with();
      coll->lock.DoneWriting();
      array->lock.DoneWriting();
    };
    for (const Middle& middle : Finders()) {
      for (const Target& target :
           {Target{YSE::OBJ::G_PACK, "0 0", 2, "60 100", "61 0"},
            Target{YSE::OBJ::G_ADD, "", 2, "60 12", "61 1000"},
            Target{YSE::OBJ::G_CLIP, "", 3, "1 10 127", "60 70 90"},
            Target{YSE::OBJ::G_IF, "$i2 > 0 then $i1 $i2 else $i1 0", 2, "60 100", "61 0"},
            Target{YSE::OBJ::G_JOIN, "2", 2, "60 100", "61 0"},
            Target{YSE::OBJ::G_SPRINTF, "%ld %ld", 2, "60 100", "61 0"},
            Target{YSE::OBJ::G_APPEND, "", 2, "60 100", "61 0"},
            Target{YSE::OBJ::G_BAG, "", 2, "60 1", "61 1", {}, {"bang"}}}) {
        CAPTURE(std::string(middle.type));
        CAPTURE(std::string(target.type));
        std::string right;
        for (const bool busy : {false, true}) {
          Patch patch;
          const Found found(patch);
          YSE::pHandle* const object = patch.Make(target.type, target.args);
          patch.patcher.Connect(object, 0, &patch.outHandle, 0);
          const std::vector<YSE::pHandle*> sources = patch.Sources(middle, object, target.numbers);
          const auto play = [&] {
            sources[0]->SetListData(0, target.one);
            std::thread([&] { sources[1]->SetListData(0, target.two); }).join();
          };
          if (busy) {
            locked(patch.patcher, [&] {
              play();
              // Not in this block either.
              patch.patcher.Calculate(YSE::T_DSP);
              CHECK(patch.out.Take().empty());
            });
            patch.patcher.Calculate(YSE::T_DSP);
          } else {
            play();
          }
          if (!target.ask.empty()) object->SetBang(0);
          const std::string came = patch.out.Take();
          CHECK_FALSE(came.empty());
          if (busy) CHECK(came == right);
          right = came;
        }
      }
    }
  }

  TEST_CASE("mixed objects: notes that look up their pitch stay whole while a store changes "
            "(#1717)") {
    constexpr int NOTES = 3000;
    for (const Middle& middle : Finders()) {
      CAPTURE(std::string(middle.type));
      std::atomic<int> wrong{0};
      std::atomic<int> offs{0};
      std::atomic<int> ons{0};
      Patch patch;
      const Found found(patch);
      YSE::pHandle* const pack = patch.Make(YSE::OBJ::G_PACK, "0 0");
      patch.patcher.Connect(pack, 0, &patch.outHandle, 0);
      patch.patcher.Connect(pack, 0, &patch.otherHandle, 0);
      // An odd pitch is a note-off, so each velocity shows whose it is.
      const std::vector<YSE::pHandle*> sources = patch.Sources(middle, pack, 2);
      std::atomic<int> running{2};
      const auto play = [&](int side) {
        for (int i = 0; i < NOTES; i++) {
          const int pitch = 2 * (i % 40) + side;
          sources[static_cast<std::size_t>(side)]->SetListData(0, std::to_string(pitch) +
                                                                      (side == 0 ? " 100" : " 0"));
          // Not more in line than can wait.
          while (2 * i - patch.other.count > 100 && running == 2)
            std::this_thread::yield();
        }
        running--;
      };
      std::thread on([&] { play(0); });
      std::thread off([&] { play(1); });
      while (running > 0) {
        found.owners[0]->SetListData(0, "99 99");
        found.owners[1]->SetListData(0, "set 99 99");
        patch.patcher.Calculate(YSE::T_DSP);
      }
      on.join();
      off.join();
      for (int i = 0; i < 100 && patch.patcher.MayHaveResults(false); i++)
        patch.patcher.Calculate(YSE::T_DSP);
      std::istringstream came(patch.out.Take());
      std::string pitch;
      std::string velocity;
      while (came >> pitch >> velocity) {
        const bool isOff = (std::stoi(pitch.substr(2)) % 2) == 1;
        if (velocity != (isOff ? "0)" : "100)")) wrong++;
        (isOff ? offs : ons)++;
      }
      CHECK(wrong == 0);
      CHECK(ons == NOTES);
      CHECK(offs == NOTES);
    }
  }

  // ─── in a synth voice ─────────────────────────────────────────────────────

  TEST_CASE("mixed objects: a message that waits keeps the note that caused it (#1714, #1718)") {
    using YSE::PATCHER::messageCause;
    using YSE::PATCHER::voiceSource;
    constexpr messageCause PASSED_ON{1, 7, 5};
    constexpr messageCause OF_A_NOTE{};
    const auto same = [](const messageCause& a, const messageCause& b) {
      return a.depth == b.depth && a.message == b.message && a.start == b.start;
    };
    for (const Middle& middle :
         {Middle{YSE::OBJ::G_IF, "1 then $i1 $i2"}, Middle{YSE::OBJ::G_TRIGGER, "l"},
          Middle{YSE::OBJ::G_BUDDY, "1"}, Middle{YSE::OBJ::G_REGEXP, "(\\d+)", 0, 1},
          Middle{YSE::OBJ::G_MATCH, "nn nn"}, Middle{YSE::OBJ::G_CYCLE, "1"},
          Middle{YSE::OBJ::G_MATRIX, "1 1", 1, 0, {"connect 0 0 1"}},
          Middle{YSE::OBJ::G_ROUTER, "1 1", 1, 0, {"connect 0 0"}}, Middle{YSE::OBJ::G_FUNNEL, "1"},
          Middle{YSE::OBJ::G_BAG, "", 0, 0, {"5 1"}}, Middle{YSE::OBJ::G_PACK, "0 0"},
          Middle{YSE::OBJ::G_PREPEND, "x"}}) {
      for (const bool noteWaits : {false, true}) {
        CAPTURE(std::string(middle.type));
        CAPTURE(noteWaits);
        const messageCause mine = noteWaits ? PASSED_ON : OF_A_NOTE;
        const messageCause theirs = noteWaits ? OF_A_NOTE : PASSED_ON;
        Patch patch;
        YSE::pHandle* const object = patch.Make(middle);
        patch.patcher.Connect(object, middle.out, &patch.passedHandle, 0);
        const bool bag = std::string(middle.type) == YSE::OBJ::G_BAG;
        const auto send = [&](const char* note) {
          if (bag) {
            object->SetBang(0);
          } else {
            object->SetListData(middle.in, note);
          }
        };
        std::string causes;
        patch.passed.onCame = [&](int number) {
          const messageCause& now = voiceSource::Cause();
          const char is = same(now, mine) ? '1' : same(now, theirs) ? '2' : '?';
          if (causes.empty() || causes.back() != is) causes += is;
          if (number != 1) return;
          std::thread([&] {
            const voiceSource::causing by(theirs);
            send("61 90");
          }).join();
        };
        {
          const voiceSource::causing by(mine);
          send("60 90");
        }
        CHECK(causes == "12");
      }
    }
  }

} // TEST_SUITE
