// What belongs together comes into .offer, .pack, .bag and the objects that make one message of
// their inlets, as .join does, over two inlets, and two threads do that at the same moment (issues
// #1709, #1711 and #1720). In .offer a y waits for its x, once, and an x
// without one asks for what was stored. So an x that takes the y of another thread stores a note
// where it should have ended one. In .pack a pitch that finds the velocity of another note turns a
// note-off into a note-on, in .join and .sprintf too, and in .bag it leaves the note in the
// collection.
//
// What belongs together is one event (CurrentMessageEvent), here one list that an .unpack takes
// apart.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/coldInt.h"
#include "patcher/genericObjects/gBag.h"
#include "patcher/genericObjects/gPack.h"
#include "patcher/inlet.h"
#include "patcher/meeting.hpp"
#include "patcher/midi/mOffer.h"
#include "patcher/openEvent.h"
#include "patcher/pAtomList.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using namespace TestHelpers::meeting;
  using YSE::PATCHER::patcherImplementation;

  // What came out of the object, and a function that is called for each of these.
  struct Heard : TestHelpers::SinkBase {
    Heard() : SinkBase(false) {
      inputs.emplace_back(this, false, 0);
      inputs.back().RegisterInt([this](int v, int, YSE::THREAD) {
        if (keep) Add(std::to_string(v));
        if (onCame) onCame();
      });
      inputs.back().RegisterList([this](const std::string& v, int, YSE::THREAD) {
        if (keep) Add(v);
        if (onCame) onCame();
      });
    }
    const char* Type() const override {
      return "two_inlets_heard";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    void Add(const std::string& what) {
      const std::scoped_lock lock(mutex_);
      text_ += what + ", ";
      count_[what]++;
    }
    std::string Take() {
      const std::scoped_lock lock(mutex_);
      count_.clear();
      return std::exchange(text_, std::string());
    }
    std::map<std::string, int> Count() {
      const std::scoped_lock lock(mutex_);
      return count_;
    }

    bool keep = true;
    std::function<void()> onCame;

  private:
    std::mutex mutex_;
    std::string text_;
    std::map<std::string, int> count_;
  };

  // One of these objects in a patch.
  struct Patch {
    Heard out; // before the patcher: these outlive it
    Heard cold; // hears what went to a cold inlet, after it did
    Heard hot; // hears what goes to the hot inlet of the object, before it does
    YSE::pHandle outHandle{&out};
    YSE::pHandle coldHandle{&cold};
    YSE::pHandle hotHandle{&hot};
    patcherImplementation patcher{1, nullptr};
    YSE::pHandle* target;

    Patch(const char* type, const std::string& args) : target(Make(type, args)) {
      cold.keep = false;
      hot.keep = false;
      patcher.Connect(target, 0, &outHandle, 0);
    }
    YSE::pHandle* Make(const char* type, const std::string& args) {
      YSE::pHandle* const made = patcher.CreateObject(type, args);
      REQUIRE(made != nullptr);
      return made;
    }
    // Takes a list apart: the first number for the hot inlet, straight or through `middle`, and
    // the others for the cold ones. A list of one number goes to the hot inlet alone.
    YSE::pHandle* Source(int numbers = 2, YSE::pHandle* middle = nullptr) {
      std::string args = "0";
      for (int i = 1; i < numbers; i++)
        args += " 0";
      YSE::pHandle* const unpack = Make(YSE::OBJ::G_UNPACK, args);
      for (int i = numbers - 1; i > 0; i--) {
        patcher.Connect(unpack, i, target, i);
        patcher.Connect(unpack, i, &coldHandle, 0);
      }
      patcher.Connect(unpack, 0, middle != nullptr ? middle : target, 0);
      return unpack;
    }
    // An object that the x of both threads goes through.
    YSE::pHandle* Middle() {
      YSE::pHandle* const iter = Make(YSE::OBJ::G_ITER, "");
      patcher.Connect(iter, 0, &hotHandle, 0);
      patcher.Connect(iter, 0, target, 0);
      return iter;
    }
    // Sends `list`, and in between its two messages `others` runs on another thread.
    void Between(YSE::pHandle* source, const std::string& list,
                 const std::function<void()>& others) {
      const std::thread::id here = std::this_thread::get_id();
      bool first = true;
      cold.onCame = [&] {
        if (std::this_thread::get_id() != here || !std::exchange(first, false)) return;
        std::thread(others).join();
      };
      source->SetListData(0, list);
      cold.onCame = nullptr;
      REQUIRE(!first);
    }
  };

  // What a .pack with these arguments sends for a note.
  std::string Packed(const std::string& args, const std::string& pitch,
                     const std::string& velocity) {
    std::string list = pitch;
    if (args.rfind("0.", 0) == 0) list += ".";
    list += " ";
    list += velocity;
    if (args.find("0.", 1) != std::string::npos) list += ".";
    if (args.find("foo") != std::string::npos) list += " foo";
    return list;
  }

  // What a .bag holds, and how many times.
  std::map<std::string, int> Held(Patch& patch) {
    patch.out.Take();
    patch.target->SetBang(0);
    std::map<std::string, int> held = patch.out.Count();
    patch.out.Take();
    return held;
  }

  // An object that makes one message of what came in over its inlets (issue #1720).
  struct Maker {
    const char* type;
    const char* args;
  };
  const std::vector<Maker>& Makers() {
    static const std::vector<Maker> all{
        {YSE::OBJ::G_JOIN, "2"},          {YSE::OBJ::G_SPRINTF, "%ld %ld"},
        {YSE::OBJ::G_SPRINTF, "%s/%.1f"}, {YSE::OBJ::G_SPRINTF, "%03ld-%s"},
        {YSE::OBJ::G_COMBINE, "0 0"},     {YSE::OBJ::G_PREPEND, "x"},
        {YSE::OBJ::G_APPEND, "x"},        {YSE::OBJ::G_SUBSTITUTE, "x y"},
        {YSE::OBJ::G_DICT_PACK, "d p v"}, {YSE::OBJ::G_ZL, "join"},
    };
    return all;
  }

  // One of these in a patch, with a source that plays a pitch and a velocity on it.
  struct Making : Patch {
    std::string type;
    std::string args;

    explicit Making(const Maker& maker)
      : Patch(maker.type, maker.args), type(maker.type), args(maker.args) {
      if (type != YSE::OBJ::G_DICT_PACK) return;
      // What is in the dictionary, at the moment that its name goes out.
      patcher.Disconnect(target, 0, &outHandle, 0);
      YSE::pHandle* const unpack = Make(YSE::OBJ::G_DICT_UNPACK, args);
      YSE::pHandle* const join = Make(YSE::OBJ::G_JOIN, "2");
      patcher.Connect(target, 0, unpack, 0);
      patcher.Connect(unpack, 1, join, 1);
      patcher.Connect(unpack, 0, join, 0);
      patcher.Connect(join, 0, &outHandle, 0);
    }
    // .substitute gets the pitch, a match for it, and what has to come out.
    bool Substitutes() const {
      return type == YSE::OBJ::G_SUBSTITUTE;
    }
    YSE::pHandle* Player(YSE::pHandle* middle = nullptr) {
      return Source(Substitutes() ? 3 : 2, middle);
    }
    unsigned Cold() const {
      return Substitutes() ? 2 : 1;
    }
    std::string List(int pitch, int velocity) const {
      const std::string p = std::to_string(pitch);
      if (Substitutes()) return p + " " + p + " " + std::to_string(1000 * velocity + pitch);
      return p + " " + std::to_string(velocity);
    }
    std::string Sent(int pitch, int velocity) const {
      std::string p = std::to_string(pitch);
      const std::string v = std::to_string(velocity);
      if (Substitutes()) return std::to_string(1000 * velocity + pitch);
      if (type == YSE::OBJ::G_PREPEND) return v + " " + p;
      if (type == YSE::OBJ::G_COMBINE) return p + v;
      if (args == "%s/%.1f") return p + "/" + v + ".0";
      if (args == "%03ld-%s") return p.insert(0, 3 - p.size(), '0') + "-" + v;
      return p + " " + v;
    }
  };

  // Messages of one event, and in between those of another thread, each an event of its own.
  struct Said {
    enum by { MINE, THEIRS } who;
    int inlet;
    std::string text; // empty for a bang
    as kind = as::LIST;
  };
  void Say(Patch& patch, const std::vector<Said>& all) {
    const auto send = [&patch](const Said& one) {
      const auto inlet = static_cast<unsigned>(one.inlet);
      if (one.text.empty())
        patch.target->SetBang(inlet);
      else if (one.kind == as::INT)
        patch.target->SetIntData(inlet, std::stoi(one.text));
      else if (one.kind == as::FLOAT)
        patch.target->SetFloatData(inlet, std::stof(one.text));
      else
        patch.target->SetListData(inlet, one.text);
    };
    const YSE::PATCHER::messageEventScope event;
    for (const Said& one : all) {
      if (one.who == Said::MINE)
        send(one);
      else
        std::thread([&] { send(one); }).join();
    }
  }

  void Until(const std::atomic<bool>& what) {
    while (!what)
      std::this_thread::yield();
  }

  // The other thread sends `busy` and is held up in the .iter before the object. This one then
  // sends `waits`, so that the y arrives and the x has to wait. And then the other one goes on.
  void XWaits(Patch& patch, YSE::pHandle* mine, const std::vector<std::string>& waits,
              YSE::pHandle* theirs, const std::string& busy) {
    std::atomic<bool> held{false};
    std::atomic<bool> left{false};
    patch.hot.onCame = [&] {
      if (held.exchange(true)) return;
      Until(left);
    };
    std::thread other([&] { theirs->SetListData(0, busy); });
    Until(held);
    for (const std::string& list : waits)
      mine->SetListData(0, list);
    left = true;
    other.join();
    patch.hot.onCame = nullptr;
  }

  // Two threads that play notes, each through its own source. `note` sends the start of a note and
  // its end. `expected` is what has to come out for it, once. Gives how many of these did not.
  int Play(Patch& patch, const std::function<void(int side, int pitch)>& note,
           const std::function<std::vector<std::string>(int pitch)>& expected, int rounds,
           std::string& example) {
    constexpr int NOTES = 5;
    const auto play = [&note](int side) {
      for (int pitch = 0; pitch < NOTES; pitch++)
        note(side, 40 * side + pitch);
    };
    TestHelpers::Together together([&play] { play(1); });
    int wrong = 0;
    for (int round = 0; round < rounds; round++) {
      together(round % 256, [&play] { play(0); });
      std::map<std::string, int> count = patch.out.Count();
      const std::string came = patch.out.Take();
      const int before = wrong;
      for (const int side : {0, 1}) {
        for (int pitch = 0; pitch < NOTES; pitch++) {
          for (const std::string& one : expected(40 * side + pitch))
            if (count[one] != 1) wrong++;
        }
      }
      if (wrong != before && example.empty()) example = came;
    }
    return wrong;
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── .offer ───────────────────────────────────────────────────────────────

  TEST_CASE("offer: two threads that store and ask for notes get their own (#1709)") {
    constexpr int ROUNDS = 3000;
    const auto expected = [](int pitch) {
      return std::vector<std::string>{std::to_string(pitch + 1000)};
    };
    for (const bool shared : {false, true}) {
      CAPTURE(shared);
      Patch patch(YSE::OBJ::M_OFFER, "");
      YSE::pHandle* const middle = shared ? patch.Middle() : nullptr;
      YSE::pHandle* const sources[] = {patch.Source(2, middle), patch.Source(2, middle)};
      const auto note = [&](int side, int pitch) {
        const std::string x = std::to_string(pitch);
        sources[side]->SetListData(0, x + " " + std::to_string(pitch + 1000));
        sources[side]->SetListData(0, x);
      };
      std::string example;
      const int wrong = Play(patch, note, expected, ROUNDS, example);
      CAPTURE(example);
      CHECK(wrong == 0);
      // Nothing is left.
      patch.target->SetBang(0);
      CHECK(patch.out.Take().empty());
    }
  }

  TEST_CASE("offer: a pair as a list and a question as a number lose nothing (#1709)") {
    constexpr int ROUNDS = 3000;
    Patch patch(YSE::OBJ::M_OFFER, "");
    const auto note = [&](int, int pitch) {
      patch.target->SetListData(0, std::to_string(pitch) + " " + std::to_string(pitch + 1000));
      patch.target->SetIntData(0, pitch);
    };
    std::string example;
    const int wrong = Play(
        patch, note,
        [](int pitch) { return std::vector<std::string>{std::to_string(pitch + 1000)}; }, ROUNDS,
        example);
    CAPTURE(example);
    CHECK(wrong == 0);
    patch.target->SetBang(0);
    CHECK(patch.out.Take().empty());
  }

  TEST_CASE("offer: an x stores the y of its own event (#1709)") {
    Patch patch(YSE::OBJ::M_OFFER, "");
    YSE::pHandle* const mine = patch.Source();
    YSE::pHandle* const theirs = patch.Source();
    const std::vector<std::function<void()>> others{
        [&] { theirs->SetListData(0, "62 74"); }, [&] { patch.target->SetListData(0, "62 74"); },
        [&] { patch.target->SetIntData(1, 99); }, [&] { patch.target->SetListData(0, "clear"); },
        [&] { patch.target->SetIntData(0, 60); }, // nothing there yet
    };
    for (std::size_t which = 0; which < others.size(); which++) {
      CAPTURE(which);
      patch.target->SetListData(0, "clear");
      patch.Between(mine, "60 72", others[which]);
      CHECK(patch.out.Take().empty());
      patch.target->SetIntData(0, 60);
      CHECK(patch.out.Take() == "72, ");
      if (which > 1) continue;
      patch.target->SetIntData(0, 62);
      CHECK(patch.out.Take() == "74, ");
    }
  }

  TEST_CASE("offer: an x without a y asks, also while another event has one (#1709)") {
    Patch patch(YSE::OBJ::M_OFFER, "");
    YSE::pHandle* const mine = patch.Source();
    patch.target->SetListData(0, "62 74");
    patch.Between(mine, "60 72", [&] { patch.target->SetIntData(0, 62); });
    CHECK(patch.out.Take() == "74, ");
    // But one that waited before is for any x.
    patch.target->SetIntData(1, 80);
    patch.Between(mine, "61 73", [&] { patch.target->SetIntData(0, 62); });
    CHECK(patch.out.Take().empty());
    for (const char* const x : {"60", "61", "62"})
      patch.target->SetListData(0, x);
    CHECK(patch.out.Take() == "72, 73, 80, ");
  }

  TEST_CASE("offer: two calls of a host are two events, on any thread (#1709)") {
    Patch patch(YSE::OBJ::M_OFFER, "");
    for (int round = 0; round < 3; round++) {
      patch.target->SetIntData(1, 71);
      patch.target->SetIntData(1, 72); // replaces it
      std::thread([&] { patch.target->SetIntData(0, 60); }).join();
      CHECK(patch.out.Take().empty());
      patch.target->SetIntData(0, 60);
      CHECK(patch.out.Take() == "72, ");
    }
    // An event that has a y of its own replaces the one that waited.
    patch.target->SetIntData(1, 99);
    patch.Source()->SetListData(0, "60 72");
    patch.target->SetIntData(0, 60);
    CHECK(patch.out.Take() == "72, ");
  }

  TEST_CASE("offer: an x that has to wait keeps its y for itself (#1709)") {
    Patch patch(YSE::OBJ::M_OFFER, "");
    YSE::pHandle* const middle = patch.Middle();
    YSE::pHandle* const mine = patch.Source(2, middle);
    YSE::pHandle* const theirs = patch.Source(2, middle);
    // The other thread asks. The y that is there by then is not for that.
    patch.target->SetListData(0, "62 74");
    XWaits(patch, mine, {"60 72"}, theirs, "62");
    CHECK(patch.out.Take() == "74, ");
    patch.target->SetIntData(0, 60);
    CHECK(patch.out.Take() == "72, ");
    // Both store. And more than one that waits, each with a y of its own.
    std::vector<std::string> notes;
    std::string expected;
    for (int x = 0; x < 100; x++) {
      notes.push_back(std::to_string(x) + " " + std::to_string(x + 1000));
      expected += std::to_string(x + 1000) + ", ";
    }
    XWaits(patch, mine, notes, theirs, "200 1200");
    CHECK(patch.out.Take().empty());
    for (int x = 0; x < 100; x++)
      patch.target->SetIntData(0, x);
    patch.target->SetIntData(0, 200);
    CHECK(patch.out.Take() == expected + "1200, ");
  }

  TEST_CASE("offer: a y is used once (#1709)") {
    Patch patch(YSE::OBJ::M_OFFER, "");
    YSE::pHandle* const middle = patch.Middle();
    // Two x in one event, of which the first has to wait in front of the object and the second
    // passes it.
    patch.target->SetListData(0, "62 74");
    std::atomic<bool> held{false};
    std::atomic<bool> left{false};
    patch.hot.onCame = [&] {
      if (!held.exchange(true)) Until(left);
    };
    std::thread other([&] { middle->SetIntData(0, 62); });
    Until(held);
    {
      const YSE::PATCHER::messageEventScope event;
      patch.target->SetIntData(1, 72);
      middle->SetIntData(0, 60);
      patch.target->SetIntData(0, 60);
    }
    left = true;
    other.join();
    patch.hot.onCame = nullptr;
    CHECK(patch.out.Take() == "74, 72, ");
    patch.target->SetBang(0);
    CHECK(patch.out.Take().empty());

    // And the same where they wait in the object.
    patch.target->SetListData(0, "62 74");
    bool first = true;
    patch.out.onCame = [&] {
      if (!std::exchange(first, false)) return;
      std::thread([&] {
        const YSE::PATCHER::messageEventScope event;
        patch.target->SetIntData(1, 72);
        patch.target->SetIntData(0, 60);
        patch.target->SetIntData(0, 60);
      }).join();
    };
    patch.target->SetIntData(0, 62);
    patch.out.onCame = nullptr;
    CHECK(patch.out.Take() == "74, 72, ");
    patch.target->SetBang(0);
    CHECK(patch.out.Take().empty());
  }

  TEST_CASE("offer: both messages count when two meet (#1709)") {
    const auto number = [](int inlet, int value) {
      return Message{inlet, std::to_string(value), as::INT};
    };
    const Messages before{{0, "clear"}, {0, "60 72"}, {0, "62 74"}};
    Rig<YSE::PATCHER::mOffer> rig("");
    Meet(rig, "offer",
         {{{number(0, 60)}, {number(0, 62)}},
          {{number(0, 60)}, {{0, "64 76"}}},
          {{{0, "60 71"}}, {{0, "60 70"}, number(0, 60)}},
          {{number(1, 76), number(0, 64)}, {number(0, 62)}},
          {{BANG}, {number(0, 60)}},
          {{{0, "clear"}}, {number(0, 60)}},
          {{{0, "clear"}}, {number(1, 76), number(0, 64)}}},
         before, {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("offer: what comes in during a send is done after it, in order (#1709)") {
    Rig<YSE::PATCHER::mOffer> rig("");
    rig.Send({{0, "60 72"}, {0, "62 74"}});
    During(rig, BANG, [&rig] {
      for (int x = 0; x < 40; x++) {
        rig.Send({1, std::to_string(x + 100)});
        rig.Send({0, std::to_string(x)});
      }
      rig.Send(BANG);
      rig.Send({0, "60"});
    });
    std::string expected = "a72 a74 a72 a74 ";
    for (int x = 0; x < 40; x++)
      expected += "a" + std::to_string(x + 100) + " ";
    CHECK(rig.out.Take() == expected + "a72 ");
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("offer: the places for what waits come free (#1709)") {
    constexpr int PLACES = static_cast<int>(YSE::PATCHER::openEvent::COUNT);
    // Every event leaves a y, and the object is gone before there is an x.
    for (int i = 0; i < 2 * PLACES; i++) {
      YSE::PATCHER::mOffer gone;
      gone.GetInlet(1)->SetInt(i, YSE::T_GUI);
    }
    {
      // More objects that hold one than there are places. On one thread nothing changes.
      std::vector<std::unique_ptr<YSE::PATCHER::mOffer>> many;
      for (int i = 0; i < PLACES + 10; i++) {
        many.push_back(std::make_unique<YSE::PATCHER::mOffer>());
        many.back()->GetInlet(1)->SetInt(i, YSE::T_GUI);
      }
      int wrong = 0;
      for (int i = 0; i < PLACES + 10; i++) {
        YSE::PATCHER::mOffer& one = *many[static_cast<std::size_t>(i)];
        one.GetInlet(0)->SetInt(60, YSE::T_GUI);
        if (one.Count() != 1 || one.YAt(0) != i || one.HasPendingY()) wrong++;
      }
      CHECK(wrong == 0);
    }
    Patch patch(YSE::OBJ::M_OFFER, "");
    YSE::pHandle* const middle = patch.Middle();
    YSE::pHandle* const mine = patch.Source(2, middle);
    YSE::pHandle* const theirs = patch.Source(2, middle);
    int wrong = 0;
    for (int round = 0; round < 2 * PLACES; round++) {
      patch.target->SetListData(0, "62 74");
      XWaits(patch, mine, {"60 72", "61 73"}, theirs, "62");
      patch.target->SetIntData(0, 61);
      patch.target->SetIntData(0, 60);
      if (patch.out.Take() != "74, 73, 72, ") wrong++;
    }
    CHECK(wrong == 0);
  }

  // ─── .pack ────────────────────────────────────────────────────────────────

  TEST_CASE("pack, pak: a list has the numbers of its own event (#1709)") {
    for (const char* const type : {YSE::OBJ::G_PACK, YSE::OBJ::G_PAK}) {
      const bool pak = std::string(type) == YSE::OBJ::G_PAK;
      for (const char* const args : {"0 0", "0. 0.", "0 0. foo"}) {
        CAPTURE(std::string(type));
        CAPTURE(std::string(args));
        const auto list = [&args](const std::string& pitch, const std::string& velocity) {
          return Packed(args, pitch, velocity).append(", ");
        };
        Patch patch(type, args);
        YSE::pHandle* const mine = patch.Source();
        YSE::pHandle* const theirs = patch.Source();
        const std::vector<std::function<void()>> others{
            [&] { theirs->SetListData(0, "62 100"); },
            [&] { patch.target->SetListData(0, "62 100"); },
            [&] { patch.target->SetIntData(1, 100); },
            [&] { patch.target->SetFloatData(1, 100.f); },
        };
        for (std::size_t which = 0; which < others.size(); which++) {
          CAPTURE(which);
          patch.target->SetListData(0, "1 2");
          patch.out.Take();
          patch.Between(mine, "60 0", others[which]);
          const std::string came = patch.out.Take();
          const std::string last = list("60", "0");
          REQUIRE(came.size() >= last.size());
          CHECK(came.substr(came.size() - last.size()) == last);
          if (!pak) CHECK(came == (which < 2 ? list("62", "100") : "") + last);
          // What was stored last is there for the next event.
          patch.target->SetIntData(0, 64);
          CHECK(patch.out.Take() == list("64", "100"));
        }
      }
    }
  }

  TEST_CASE("pack: a bang and a 'set' belong to their event too (#1709)") {
    Patch patch(YSE::OBJ::G_PACK, "0 0 0");
    const auto other = [&patch](const std::string& list) {
      std::thread([&] { patch.target->SetListData(0, "set " + list); }).join();
    };
    {
      const YSE::PATCHER::messageEventScope event;
      patch.target->SetListData(0, "set 60 0 1");
      other("62 100 2");
      patch.target->SetBang(0);
      patch.target->SetIntData(1, 5);
      other("63 101 3");
      patch.target->SetBang(0);
    }
    CHECK(patch.out.Take() == "60 0 1, 60 5 1, ");
    patch.target->SetBang(0);
    CHECK(patch.out.Take() == "63 101 3, ");
  }

  TEST_CASE("pack: a pitch that has to wait keeps its velocity (#1709)") {
    Patch patch(YSE::OBJ::G_PACK, "0 0");
    YSE::pHandle* const middle = patch.Middle();
    YSE::pHandle* const mine = patch.Source(2, middle);
    YSE::pHandle* const theirs = patch.Source(2, middle);
    std::vector<std::string> notes;
    std::string expected = "200 100, ";
    for (int pitch = 0; pitch < 100; pitch++) {
      notes.push_back(std::to_string(pitch) + " " + std::to_string(pitch % 3));
      expected += notes.back() + ", ";
    }
    XWaits(patch, mine, notes, theirs, "200 100");
    CHECK(patch.out.Take() == expected);
  }

  TEST_CASE("pack: one thread gets what the elements hold (#1709)") {
    {
      // A list that does not fit is refused whole, also when a bang follows in the same event.
      Patch patch(YSE::OBJ::G_PACK, "foo 0");
      const std::string longer(YSE::PATCHER::AtomList::TEXT_CAPACITY, 'x');
      const YSE::PATCHER::messageEventScope event;
      patch.target->SetListData(0, "set " + longer + " 5");
      patch.target->SetBang(0);
      patch.target->SetIntData(1, 6);
      patch.target->SetListData(1, "bar"); // no number
      patch.target->SetBang(0);
      CHECK(patch.out.Take() == "foo 0, foo 6, ");
    }
    // More elements than what a thread remembers of one event.
    std::string zeros = "0";
    std::string numbers = "0";
    for (int i = 1; i < 60; i++) {
      zeros += " 0";
      numbers += " " + std::to_string(i);
    }
    Patch patch(YSE::OBJ::G_PACK, zeros);
    {
      const YSE::PATCHER::messageEventScope event;
      for (int i = 59; i >= 0; i--)
        patch.target->SetIntData(static_cast<unsigned>(i), i);
    }
    CHECK(patch.out.Take() == numbers + ", ");
  }

  TEST_CASE("pack, pak: two threads that play notes keep their velocities (#1709)") {
    constexpr int ROUNDS = 3000;
    for (const bool shared : {false, true}) {
      for (const char* const args : {"0 0", "0 0."}) {
        CAPTURE(shared);
        CAPTURE(std::string(args));
        Patch patch(YSE::OBJ::G_PACK, args);
        YSE::pHandle* const middle = shared ? patch.Middle() : nullptr;
        YSE::pHandle* const sources[] = {patch.Source(2, middle), patch.Source(2, middle)};
        const auto note = [&](int side, int pitch) {
          const std::string p = std::to_string(pitch);
          sources[side]->SetListData(0, p + " " + std::to_string(pitch + 1));
          sources[side]->SetListData(0, p + " 0");
        };
        const auto expected = [&args](int pitch) {
          const std::string p = std::to_string(pitch);
          return std::vector<std::string>{Packed(args, p, std::to_string(pitch + 1)),
                                          Packed(args, p, "0")};
        };
        std::string example;
        const int wrong = Play(patch, note, expected, ROUNDS, example);
        CAPTURE(example);
        CHECK(wrong == 0);
      }
    }
  }

  // ─── .bag ─────────────────────────────────────────────────────────────────

  TEST_CASE("bag: two threads that track their notes leave what sounds (#1711)") {
    constexpr int ROUNDS = 3000;
    constexpr int NOTES = 5;
    enum class by { LIST, INLETS, SHARED };
    for (const by way : {by::LIST, by::INLETS, by::SHARED}) {
      CAPTURE(static_cast<int>(way));
      Patch patch(YSE::OBJ::G_BAG, "");
      YSE::pHandle* const middle = way == by::SHARED ? patch.Middle() : nullptr;
      YSE::pHandle* const sources[] = {patch.Source(2, middle), patch.Source(2, middle)};
      const auto send = [&](int side, int pitch, int velocity) {
        const std::string note = std::to_string(pitch) + " " + std::to_string(velocity);
        (way == by::LIST ? patch.target : sources[side])->SetListData(0, note);
      };
      // One note that ends, and one that goes on.
      const auto play = [&](int side) {
        for (int i = 0; i < NOTES; i++) {
          const int pitch = 40 * side + 2 * i;
          send(side, pitch, 100);
          send(side, pitch + 1, 100);
          send(side, pitch, 0);
        }
      };
      TestHelpers::Together together([&play] { play(1); });
      int hangs = 0;
      int missing = 0;
      for (int round = 0; round < ROUNDS; round++) {
        together(round % 256, [&play] { play(0); });
        std::map<std::string, int> held = Held(patch);
        patch.target->SetListData(0, "clear");
        for (const int side : {0, 1}) {
          for (int i = 0; i < NOTES; i++) {
            const int pitch = 40 * side + 2 * i;
            hangs += held[std::to_string(pitch)];
            if (held[std::to_string(pitch + 1)] != 1) missing++;
          }
        }
      }
      CHECK(hangs == 0);
      CHECK(missing == 0);
    }
  }

  TEST_CASE("bag: both messages count when two meet (#1711)") {
    const auto number = [](int inlet, int value) {
      return Message{inlet, std::to_string(value), as::INT};
    };
    const Message sixty{0, "60.5", as::FLOAT};
    const Messages before{{0, "clear"}, {0, "60 1"}, {0, "62 1"}, number(1, 0)};
    // The 70 shows which flag stayed behind.
    const Messages after{BANG, number(0, 70), BANG};
    Rig<YSE::PATCHER::gBag> rig("");
    Meet(rig, "bag",
         {{{{0, "60 0"}}, {{0, "62 0"}}},
          {{{0, "64 1"}}, {{0, "65 1"}}},
          {{{0, "64 1"}}, {{0, "60 0"}}},
          {{{0, "60 1"}}, {{0, "60 0"}}},
          {{{0, "64 1"}}, {number(0, 65)}},
          {{sixty}, {number(0, 62)}},
          {{number(1, 1), number(0, 64)}, {{0, "60 0"}}},
          {{number(0, 60), number(1, 1)}, {{0, "62 0"}}},
          {{BANG}, {{0, "60 0"}}},
          {{BANG}, {BANG}},
          {{{0, "length"}}, {{0, "64 1"}}},
          {{{0, "cut"}}, {{0, "62 0"}}},
          {{{0, "cut"}}, {{0, "cut"}}},
          {{{0, "clear"}}, {{0, "64 1"}}}},
         before, after);
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("bag: a number has the flag of its own event (#1711)") {
    Patch patch(YSE::OBJ::G_BAG, "");
    YSE::pHandle* const mine = patch.Source();
    YSE::pHandle* const theirs = patch.Source();
    const std::vector<std::function<void()>> others{
        [&] { theirs->SetListData(0, "62 1"); },
        [&] { patch.target->SetListData(0, "62 1"); },
        [&] { patch.target->SetIntData(1, 1); },
        [&] { patch.target->SetFloatData(1, 1.f); },
    };
    for (std::size_t which = 0; which < others.size(); which++) {
      CAPTURE(which);
      patch.target->SetListData(0, "clear");
      patch.target->SetListData(0, "60 1");
      patch.Between(mine, "60 0", others[which]);
      std::map<std::string, int> held = Held(patch);
      CHECK(held["60"] == 0);
      CHECK(held["62"] == (which < 2 ? 1 : 0));
      // Without a flag of its own, the last one of any thread.
      patch.target->SetIntData(0, 64);
      CHECK(Held(patch)["64"] == 1);
      std::thread([&] { patch.target->SetIntData(1, 0); }).join();
      patch.target->SetIntData(0, 64);
      CHECK(Held(patch)["64"] == 0);
    }
  }

  TEST_CASE("bag: the flag of a list is for the numbers after it in its event (#1711)") {
    Patch patch(YSE::OBJ::G_BAG, "");
    {
      const YSE::PATCHER::messageEventScope event;
      patch.target->SetListData(0, "60 1");
      std::thread([&] { patch.target->SetListData(0, "62 0"); }).join();
      patch.target->SetIntData(0, 64);
    }
    patch.target->SetIntData(0, 66); // the last flag is a 0
    CHECK(Held(patch) == std::map<std::string, int>{{"60", 1}, {"64", 1}});
  }

  TEST_CASE("bag: a number that has to wait keeps its flag (#1711)") {
    Patch patch(YSE::OBJ::G_BAG, "");
    YSE::pHandle* const middle = patch.Middle();
    YSE::pHandle* const mine = patch.Source(2, middle);
    YSE::pHandle* const theirs = patch.Source(2, middle);
    std::vector<std::string> notes;
    std::map<std::string, int> expected{{"200", 1}};
    for (int pitch = 0; pitch < 50; pitch++) {
      notes.push_back(std::to_string(pitch) + " 100");
      if (pitch % 2 == 0)
        notes.push_back(std::to_string(pitch) + " 0");
      else
        expected[std::to_string(pitch)] = 1;
    }
    XWaits(patch, mine, notes, theirs, "200 100");
    CHECK(Held(patch) == expected);
  }

  TEST_CASE("bag: what comes in during a send is done after it, in order (#1711)") {
    Rig<YSE::PATCHER::gBag> rig("");
    const auto number = [&rig](int inlet, int value) {
      rig.Send({inlet, std::to_string(value), as::INT});
    };
    rig.Send({{0, "60 1"}, {0, "62 1"}});
    During(rig, BANG, [&] {
      number(1, 1);
      number(0, 64);
      rig.Send({0, "60 0"});
      number(0, 62);
      rig.Send(BANG);
      {
        const YSE::PATCHER::messageEventScope event;
        rig.Send({0, "65 1"});
        std::thread([&] { rig.Send({0, "64 0"}); }).join();
        number(0, 66);
      }
      number(0, 67); // the flag of the last list before it, not of that event
      rig.Send(BANG);
      rig.Send({0, "cut"});
      rig.Send({0, "length"});
      rig.Send({0, "clear"});
      rig.Send(BANG);
    });
    CHECK(rig.out.Take() == "a62 a60 a64 a66 a65 a65 a1 ");
    rig.Send({0, "length"});
    CHECK(rig.out.Take() == "a0 ");
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("bag: what comes back from its outlet is carried out inside the send (#1711)") {
    Patch patch(YSE::OBJ::G_BAG, "");
    patch.patcher.Connect(patch.target, 0, patch.target, 0);
    for (const char* const note : {"60 1", "62 1", "64 1"})
      patch.target->SetListData(0, note);
    patch.target->SetIntData(1, 0);
    patch.target->SetBang(0);
    CHECK(patch.out.Take() == "64, 62, 60, ");
    CHECK(Held(patch).empty());
  }

  TEST_CASE("bag: two 'send's at once both go out, each to its own name (#1711)") {
    constexpr int ROUNDS = 1000;
    Patch patch(YSE::OBJ::G_BAG, "");
    patch.cold.keep = true;
    patch.hot.keep = true;
    patch.patcher.Connect(patch.Make(YSE::OBJ::G_RECEIVE, "cold"), 0, &patch.coldHandle, 0);
    patch.patcher.Connect(patch.Make(YSE::OBJ::G_RECEIVE, "hot"), 0, &patch.hotHandle, 0);
    patch.target->SetListData(0, "60 1");
    patch.target->SetListData(0, "62 1");
    TestHelpers::Together together([&] { patch.target->SetListData(0, "send cold"); });
    int wrong = 0;
    for (int round = 0; round < ROUNDS; round++) {
      together(round % 256, [&] { patch.target->SetListData(0, "send hot"); });
      const std::string cold = patch.cold.Take();
      const std::string hot = patch.hot.Take();
      if (cold != "62, 60, " || hot != "62, 60, ") wrong++;
    }
    CHECK(wrong == 0);
    CHECK(patch.out.Take().empty());

    // One that comes back from the first is dropped: they would never end.
    patch.cold.onCame = [&] { patch.target->SetListData(0, "send hot"); };
    patch.target->SetListData(0, "send cold");
    patch.cold.onCame = nullptr;
    CHECK(patch.cold.Take() == "62, 60, ");
  }

  // ─── .join, .sprintf, .combine, .prepend, .append, .substitute, .dict.pack ─
  // And `.zl join`, which does the same.

  TEST_CASE("one message of more inlets has the numbers of its own event (#1720)") {
    for (const Maker& maker : Makers()) {
      CAPTURE(std::string(maker.type));
      CAPTURE(std::string(maker.args));
      Making patch(maker);
      YSE::pHandle* const mine = patch.Player();
      YSE::pHandle* const theirs = patch.Player();
      const unsigned cold = patch.Cold();
      const std::vector<std::function<void()>> others{
          [&] { theirs->SetListData(0, patch.List(62, 100)); },
          [&] { patch.target->SetIntData(cold, 100); },
          [&] { patch.target->SetFloatData(cold, 100.f); },
          [&] { patch.target->SetListData(cold, "foo"); },
          [&] { patch.target->SetListData(cold, "7 8"); },
          [&] { patch.target->SetListData(cold, "set  "); },
          [&] { patch.target->SetListData(cold, " "); },
      };
      for (std::size_t which = 0; which < others.size(); which++) {
        CAPTURE(which);
        patch.Between(mine, patch.List(60, 0), others[which]);
        CHECK(patch.out.Take() ==
              (which == 0 ? patch.Sent(62, 100) + ", " : "") + patch.Sent(60, 0) + ", ");
        // What was stored last is there for the next event.
        if (which != 1 || patch.Substitutes()) continue;
        patch.target->SetIntData(0, 64);
        CHECK(patch.out.Take() == patch.Sent(64, 100) + ", ");
      }
    }
  }

  TEST_CASE("one message of more inlets: two threads that play notes keep them (#1720)") {
    constexpr int ROUNDS = 2000;
    for (const Maker& maker : Makers()) {
      for (const bool shared : {false, true}) {
        CAPTURE(std::string(maker.type));
        CAPTURE(std::string(maker.args));
        CAPTURE(shared);
        Making patch(maker);
        YSE::pHandle* const middle = shared ? patch.Middle() : nullptr;
        YSE::pHandle* const sources[] = {patch.Player(middle), patch.Player(middle)};
        const auto note = [&](int side, int pitch) {
          sources[side]->SetListData(0, patch.List(pitch, pitch + 1));
          sources[side]->SetListData(0, patch.List(pitch, 0));
        };
        const auto expected = [&](int pitch) {
          return std::vector<std::string>{patch.Sent(pitch, pitch + 1), patch.Sent(pitch, 0)};
        };
        std::string example;
        const int wrong = Play(patch, note, expected, ROUNDS, example);
        CAPTURE(example);
        CHECK(wrong == 0);
      }
    }
  }

  TEST_CASE("one message of more inlets: a pitch that has to wait keeps its velocity (#1720)") {
    for (const Maker& maker : Makers()) {
      CAPTURE(std::string(maker.type));
      CAPTURE(std::string(maker.args));
      Making patch(maker);
      YSE::pHandle* const middle = patch.Middle();
      YSE::pHandle* const mine = patch.Player(middle);
      YSE::pHandle* const theirs = patch.Player(middle);
      std::vector<std::string> notes;
      std::string expected = patch.Sent(200, 100) + ", ";
      for (int pitch = 0; pitch < 100; pitch++) {
        notes.push_back(patch.List(pitch, pitch % 3));
        expected += patch.Sent(pitch, pitch % 3) + ", ";
      }
      XWaits(patch, mine, notes, theirs, patch.List(200, 100));
      CHECK(patch.out.Take() == expected);

      // And the same where both wait in the object, with one of another thread in between.
      bool first = true;
      patch.out.onCame = [&] {
        if (!std::exchange(first, false)) return;
        std::thread([&] {
          patch.Between(mine, patch.List(60, 0),
                        [&] { patch.target->SetIntData(patch.Cold(), 100); });
        }).join();
      };
      theirs->SetListData(0, patch.List(62, 100));
      patch.out.onCame = nullptr;
      CHECK(patch.out.Take() == patch.Sent(62, 100) + ", " + patch.Sent(60, 0) + ", ");
    }
  }

  TEST_CASE("one message of more inlets: a bang belongs to its event too (#1720)") {
    for (const Maker& maker : Makers()) {
      CAPTURE(std::string(maker.type));
      CAPTURE(std::string(maker.args));
      Making patch(maker);
      // A bang is for the last list of any thread in a .zl, not for its event.
      if (patch.Substitutes() || patch.type == YSE::OBJ::G_ZL) continue;
      const bool affix = patch.type == YSE::OBJ::G_PREPEND || patch.type == YSE::OBJ::G_APPEND;
      Say(patch, {{Said::MINE, 1, "0", as::INT},
                  {Said::MINE, 0, "60", as::INT},
                  {Said::THEIRS, 1, "100", as::INT},
                  {Said::THEIRS, 0, "62", as::INT},
                  {Said::MINE, 0, ""}});
      // These have no pitch to repeat.
      const std::string again = affix ? "0" : patch.Sent(60, 0);
      CHECK(patch.out.Take() ==
            patch.Sent(60, 0) + ", " + patch.Sent(62, 100) + ", " + again + ", ");
    }
  }

  TEST_CASE("one message of more inlets: what counts as a number of the event (#1720)") {
    constexpr auto MINE = Said::MINE;
    constexpr auto THEIRS = Said::THEIRS;
    struct Case {
      Maker maker;
      std::vector<Said> said;
      std::string sent;
    };
    const Said other{THEIRS, 1, "6"};
    const Said pitch{MINE, 0, "60", as::INT};
    const std::string x64(64, 'x');
    const std::string x65(65, 'x');
    const std::string x257(257, 'x');
    const std::string x1020(1020, 'x');
    const std::vector<Case> cases{
        // A message keeps its spelling, and a number that another thread wrote over its value.
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "007"}, pitch}, "60 007"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "007"}, other, pitch}, "60 7"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, " 5 "}, other, pitch}, "60 5"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "1e3"}, other, pitch}, "60 1000."},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "5"}, {THEIRS, 1, "5."}, pitch}, "60 5"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "5."}, {THEIRS, 1, "5"}, pitch}, "60 5."},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "0.1", as::FLOAT}, other, pitch}, "60 0.1"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "-0.", as::FLOAT}, other, pitch}, "60 0."},
        {{YSE::OBJ::G_JOIN, "2"},
         {{MINE, 1, "16777217", as::INT}, {THEIRS, 1, "16777216"}, pitch},
         "60 16777217"},
        {{YSE::OBJ::G_JOIN, "2"},
         {{MINE, 1, "-2147483648"}, {THEIRS, 1, "0"}, pitch},
         "60 -2147483648"},
        // Too large for an int, so as a word.
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "4294967296"}, pitch}, "60 4294967296"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "4294967296"}, other, pitch}, "60 6"},
        // For a word and a list the last one counts, also after a number of the same event.
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "foo"}, {THEIRS, 1, "bar"}, pitch}, "60 bar"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "5"}, {MINE, 1, "foo"}, pitch}, "60 foo"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "5"}, {MINE, 1, "7 8"}, pitch}, "60 7 8"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "5"}, {MINE, 1, "set  "}, pitch}, "60"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "foo"}, {MINE, 1, "5"}, other, pitch}, "60 5"},
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "foo"}, {MINE, 0, "7 8"}}, "7 8 foo"},
        // Between lists of any length.
        {{YSE::OBJ::G_JOIN, "4"},
         {{MINE, 3, "7"}, {MINE, 2, "8"}, {THEIRS, 1, "1 2 3"}, {THEIRS, 3, "4 5"}, pitch},
         "60 1 2 3 8 7"},
        {{YSE::OBJ::G_JOIN, "4"},
         {{MINE, 3, "7"}, {MINE, 2, "8"}, {THEIRS, 1, "set  "}, {THEIRS, 2, "set  "}, pitch},
         "60 8 7"},
        // One that did not fit was not stored.
        {{YSE::OBJ::G_JOIN, "2"}, {{MINE, 1, "5"}, {MINE, 1, x1020 + "xxxxx"}, pitch}, "60 5"},
        {{YSE::OBJ::G_JOIN, "3"},
         {{MINE, 2, "1"}, {MINE, 1, x1020}, {MINE, 2, "123456"}, pitch},
         "60 " + x1020 + " 1"},

        {{YSE::OBJ::G_SPRINTF, "%ld %s"}, {{MINE, 1, "007"}, pitch}, "60 007"},
        {{YSE::OBJ::G_SPRINTF, "%ld %s"}, {{MINE, 1, "007"}, other, pitch}, "60 7"},
        {{YSE::OBJ::G_SPRINTF, "%ld %s"}, {{MINE, 1, "5"}, {MINE, 1, "foo"}, pitch}, "60 foo"},
        {{YSE::OBJ::G_SPRINTF, "%ld %s"}, {{MINE, 1, "5"}, {MINE, 1, x65}, other, pitch}, "60 5"},
        {{YSE::OBJ::G_SPRINTF, "%ld %.1s"}, {{MINE, 1, "57"}, other, pitch}, "60 5"},
        {{YSE::OBJ::G_SPRINTF, "%ld %ld"},
         {{MINE, 1, "5"}, {MINE, 1, "foo"}, other, pitch},
         "60 5"},
        {{YSE::OBJ::G_SPRINTF, "%ld %ld"}, {{MINE, 1, "5.7", as::FLOAT}, other, pitch}, "60 5"},
        {{YSE::OBJ::G_SPRINTF, "%ld %.2f"}, {{MINE, 1, "5", as::INT}, other, pitch}, "60 5.00"},
        {{YSE::OBJ::G_SPRINTF, "%ld %.2f"}, {{MINE, 1, "5.25"}, other, pitch}, "60 5.25"},
        {{YSE::OBJ::G_SPRINTF, "%ld %c"}, {{MINE, 1, "A"}, {THEIRS, 1, "B"}, pitch}, "60 A"},
        {{YSE::OBJ::G_SPRINTF, "%ld %c"}, {{MINE, 1, "65"}, {THEIRS, 1, "B"}, pitch}, "60 A"},
        {{YSE::OBJ::G_SPRINTF, "%ld %ld %ld"},
         {{MINE, 1, "5 7"}, {THEIRS, 0, "1 2 3"}, pitch},
         "1 2 3, 60 5 7"},

        {{YSE::OBJ::G_COMBINE, "a b"}, {{MINE, 1, "007"}, pitch}, "60007"},
        {{YSE::OBJ::G_COMBINE, "a b"}, {{MINE, 1, "007"}, other, pitch}, "607"},
        {{YSE::OBJ::G_COMBINE, "a b"}, {{MINE, 1, "5"}, {MINE, 1, "foo"}, pitch}, "60foo"},
        {{YSE::OBJ::G_COMBINE, "a b"}, {{MINE, 1, "5"}, {MINE, 1, " "}, pitch}, "60"},
        {{YSE::OBJ::G_COMBINE, "a b"}, {{MINE, 1, "5"}, {MINE, 1, x65}, other, pitch}, "605"},
        {{YSE::OBJ::G_COMBINE, "a b"}, {{MINE, 1, "5"}, {MINE, 1, x64}, pitch}, "60" + x64},
        {{YSE::OBJ::G_COMBINE, "a b c"},
         {{MINE, 1, "5 7"}, {THEIRS, 0, "1 2 3"}, pitch},
         "123, 6057"},

        {{YSE::OBJ::G_PREPEND, ""}, {{MINE, 1, "007"}, pitch}, "007 60"},
        {{YSE::OBJ::G_PREPEND, ""}, {{MINE, 1, " 007\t"}, other, pitch}, "7 60"},
        {{YSE::OBJ::G_PREPEND, ""}, {{MINE, 1, "5"}, {THEIRS, 1, " "}, pitch}, "5 60"},
        {{YSE::OBJ::G_PREPEND, ""}, {{MINE, 1, "5"}, {MINE, 1, " "}, pitch}, "60"},
        {{YSE::OBJ::G_PREPEND, ""}, {{MINE, 1, "5"}, {MINE, 1, "note 3"}, pitch}, "note 3 60"},
        {{YSE::OBJ::G_PREPEND, ""}, {{MINE, 1, "5"}, {MINE, 1, x257}, other, pitch}, "5 60"},
        {{YSE::OBJ::G_PREPEND, ""}, {{MINE, 1, "5"}, other, {MINE, 0, "7 8"}}, "5 7 8"},
        {{YSE::OBJ::G_APPEND, ""}, {{MINE, 1, "0.5", as::FLOAT}, other, pitch}, "60 0.5"},
        {{YSE::OBJ::G_APPEND, ""}, {{MINE, 1, "5"}, other, {MINE, 0, "7 8"}}, "7 8 5"},

        {{YSE::OBJ::G_SUBSTITUTE, "60 72"}, {{THEIRS, 1, "61"}, {MINE, 1, "60"}, pitch}, "72"},
        {{YSE::OBJ::G_SUBSTITUTE, "1 72"}, {{MINE, 1, "60 5"}, other, pitch}, "72"},
        {{YSE::OBJ::G_SUBSTITUTE, "1 72"}, {{MINE, 1, "60", as::FLOAT}, other, pitch}, "72"},
        {{YSE::OBJ::G_SUBSTITUTE, "60 72"}, {{MINE, 1, "60"}, {MINE, 1, "x"}, pitch}, ""},
        {{YSE::OBJ::G_SUBSTITUTE, "60 72"}, {{MINE, 1, "60"}, {MINE, 1, " "}, pitch}, ""},
        {{YSE::OBJ::G_SUBSTITUTE, "60 72"}, {{MINE, 1, "60"}, {MINE, 1, x65}, other, pitch}, "72"},
        {{YSE::OBJ::G_SUBSTITUTE, "60 72"},
         {{MINE, 2, "5"}, {MINE, 2, " "}, {THEIRS, 2, "6"}, {MINE, 0, "1 60 2 60"}},
         "1 5 2 5"},
        {{YSE::OBJ::G_SUBSTITUTE, "60 72"}, {{MINE, 2, "x"}, pitch}, "x"},
        {{YSE::OBJ::G_SUBSTITUTE, "60 72"}, {{MINE, 2, "5"}, {MINE, 2, "x"}, pitch}, "x"},

        {{YSE::OBJ::G_DICT_PACK, "d p v"}, {{MINE, 1, "007"}, other, pitch}, "60 7"},
        {{YSE::OBJ::G_DICT_PACK, "d p v"}, {{MINE, 1, "5"}, {MINE, 1, "7 8"}, pitch}, "60 7 8"},
        {{YSE::OBJ::G_DICT_PACK, "d p v"}, {{MINE, 1, "set 5"}, other, pitch}, "60 5"},
        {{YSE::OBJ::G_DICT_PACK, "d p v"}, {{MINE, 1, "5"}, {MINE, 1, x257}, other, pitch}, "60 5"},
        {{YSE::OBJ::G_DICT_PACK, "d p v"},
         {{MINE, 1, "5"}, other, {MINE, 0, "set 60"}, {THEIRS, 0, "set 61"}, {MINE, 0, ""}},
         "60 5"},
        {{YSE::OBJ::G_DICT_PACK, "d p v"},
         {{MINE, 1, "5"}, other, {MINE, 0, "set 60"}, {MINE, 0, "dictionary d"}},
         "60 5"},
    };
    for (std::size_t which = 0; which < cases.size(); which++) {
      const Case& one = cases[which];
      CAPTURE(which);
      CAPTURE(std::string(one.maker.type));
      CAPTURE(one.said[0].text);
      Making patch(one.maker);
      Say(patch, one.said);
      CHECK(patch.out.Take() == (one.sent.empty() ? "" : one.sent + ", "));
    }
  }

  TEST_CASE("join: every inlet that sends does so with the numbers of its event (#1720)") {
    Patch patch(YSE::OBJ::G_JOIN, "3 -1");
    Say(patch, {{Said::MINE, 2, "1"},
                {Said::THEIRS, 2, "9"},
                {Said::MINE, 1, "2"},
                {Said::THEIRS, 0, "7"},
                {Said::MINE, 0, "3"}});
    CHECK(patch.out.Take() == "0 0 1, 0 0 9, 0 2 1, 7 2 9, 3 2 1, ");
    // More inlets than what a thread remembers of one event.
    std::string numbers = "0";
    for (int i = 1; i < 60; i++)
      numbers += " " + std::to_string(i);
    Patch wide(YSE::OBJ::G_JOIN, "60");
    {
      const YSE::PATCHER::messageEventScope event;
      for (int i = 59; i >= 0; i--)
        wide.target->SetIntData(static_cast<unsigned>(i), i);
    }
    CHECK(wide.out.Take() == numbers + ", ");
    // But words take no place of a number.
    std::string words = "0 5";
    std::vector<Said> said{{Said::MINE, 1, "5"}, {Said::THEIRS, 1, "6"}};
    for (int i = 2; i < 60; i++) {
      words += " x";
      said.push_back({Said::MINE, i, "x"});
    }
    said.push_back({Said::MINE, 0, "0"});
    Say(wide, said);
    CHECK(wide.out.Take() == words + ", ");
  }

  TEST_CASE("coldRow: a word takes back the number of its event, also when it waited (#1720)") {
    using YSE::PATCHER::carriedInts;
    using YSE::PATCHER::coldRow;
    using YSE::PATCHER::CurrentMessageEvent;
    const char row[2] = {};
    int number = 0;
    const YSE::PATCHER::messageEventScope event;
    coldRow::Set(row, 0, 5);
    coldRow::Set(row, 1, 6);
    {
      // A message of this event that was left behind before the 5 came.
      const carriedInts carried(nullptr, CurrentMessageEvent());
      coldRow::SetNone(row, 0);
      CHECK_FALSE(coldRow::Get(row, 0, number));
    }
    CHECK_FALSE(coldRow::Get(row, 0, number));
    CHECK(coldRow::Get(row, 1, number));
    CHECK(number == 6);
    // It has nothing to take along.
    coldRow::SetNone(row, 1);
    CHECK(YSE::PATCHER::waitingInts::Keep() == nullptr);
    coldRow::Set(row, 1, 7);
    CHECK(coldRow::Get(row, 1, number));
    CHECK(number == 7);
  }

  TEST_CASE("pack, pak, join, dict.pack: what comes back from the outlet is not kept for the event "
            "(#1720, #1736)") {
    for (const Maker& maker :
         {Maker{YSE::OBJ::G_PACK, "0 0"}, Maker{YSE::OBJ::G_PAK, "0 0"},
          Maker{YSE::OBJ::G_JOIN, "2"}, Maker{YSE::OBJ::G_DICT_PACK, "d p v"}}) {
      CAPTURE(std::string(maker.type));
      Making patch(maker);
      YSE::pHandle* const back = patch.Make(YSE::OBJ::G_TRIGGER, "5");
      patch.patcher.Connect(patch.target, 0, back, 0);
      patch.patcher.Connect(back, 0, patch.target, 1);
      Say(patch, {{Said::MINE, 1, "0"}, {Said::MINE, 0, "60"}, {Said::MINE, 0, ""}});
      // Every inlet of `.pak` sends, so it also has a list for the first 0.
      const std::string first = maker.type == std::string(YSE::OBJ::G_PAK) ? "0 0, " : "";
      CHECK(patch.out.Take() == first + "60 0, 60 0, ");
    }
  }

  // ─── .zl, .tosymbol, .fromsymbol ──────────────────────────────────────────

  TEST_CASE("zl, tosymbol, fromsymbol: a message has the number of its own event (#1737)") {
    constexpr auto MINE = Said::MINE;
    constexpr auto THEIRS = Said::THEIRS;
    struct Case {
      Maker maker;
      std::vector<Said> said;
      std::string sent;
    };
    const Said two{MINE, 1, "2"};
    const Said one{THEIRS, 1, "1"};
    const Said list{MINE, 0, "10 20 30"};
    const std::string x17(17, 'x');
    const std::vector<Case> cases{
        // Every mode that reads the right inlet as a number.
        {{YSE::OBJ::G_ZL, "nth 1"}, {two, one, list}, "20"},
        {{YSE::OBJ::G_ZL, "mth 0"}, {two, one, list}, "30"},
        {{YSE::OBJ::G_ZL, "rot 1"}, {two, one, list}, "20 30 10"},
        {{YSE::OBJ::G_ZL, "sort"}, {{MINE, 1, "-1"}, one, list}, "30 20 10"},
        {{YSE::OBJ::G_ZL, "slice 1"}, {two, one, list}, "10 20"},
        {{YSE::OBJ::G_ZL, "ecils 1"}, {two, one, list}, "10"},
        {{YSE::OBJ::G_ZL, "indexmap 1"}, {two, {THEIRS, 1, "3 1"}, list}, "20"},
        {{YSE::OBJ::G_ZL, "swap 1 2"}, {two, {THEIRS, 1, "3 1"}, list}, ""},
        {{YSE::OBJ::G_ZL, "iter 1"}, {two, one, list}, "10 20, 30"},
        {{YSE::OBJ::G_ZL, "group 1"}, {two, one, list}, "10 20"},
        {{YSE::OBJ::G_ZL, "stream 1"}, {two, one, list}, "20 30"},
        // And as a list, which is then one of one item.
        {{YSE::OBJ::G_ZL, "lookup 1"},
         {{MINE, 1, "5"}, {THEIRS, 1, "1 2 3"}, {MINE, 0, "1 2"}},
         "5"},
        {{YSE::OBJ::G_ZL, "sub 1"}, {{MINE, 1, "20"}, one, list}, "2"},
        {{YSE::OBJ::G_ZL, "sect"}, {{MINE, 1, "20"}, {THEIRS, 1, "10 30"}, list}, "20"},
        {{YSE::OBJ::G_ZL, "union"}, {two, {THEIRS, 1, "3 4"}, list}, "10 20 30 2"},
        {{YSE::OBJ::G_ZL, "unique"}, {{MINE, 1, "20"}, {THEIRS, 1, "10"}, list}, "10 30"},
        {{YSE::OBJ::G_ZL, "filter"}, {{MINE, 1, "20"}, {THEIRS, 1, "10"}, list}, "10 30"},
        {{YSE::OBJ::G_ZL, "compare"}, {two, one, {MINE, 0, "2"}}, "1"},
        {{YSE::OBJ::G_ZL, "lace"}, {two, {THEIRS, 1, "3 4"}, list}, "10 2 20 30"},
        // A list of any thread becomes the reference, so the number no longer counts.
        {{YSE::OBJ::G_ZL, "change"}, {two, one, {MINE, 0, "2"}}, ""},
        {{YSE::OBJ::G_ZL, "change"}, {two, one, {MINE, 0, "3"}, {MINE, 0, "2"}}, "3, 2"},
        // What came in last is there for an event that sets nothing, and after the mode changes.
        {{YSE::OBJ::G_ZL, "nth 3"}, {two, one, list, {THEIRS, 0, "40 50"}}, "20, 40"},
        {{YSE::OBJ::G_ZL, "len"}, {two, one, list, {MINE, 0, "mode nth"}, {MINE, 0, ""}}, "3, 20"},
        {{YSE::OBJ::G_ZL, "nth 3"}, {{MINE, 1, "2", as::INT}, one, list}, "20"},
        {{YSE::OBJ::G_ZL, "nth 3"}, {{MINE, 1, "2.9", as::FLOAT}, one, list}, "20"},
        {{YSE::OBJ::G_ZL, "nth 3"}, {{MINE, 1, "2.9"}, one, list}, "20"},
        {{YSE::OBJ::G_ZL, "join"}, {{MINE, 1, "2.5"}, one, list}, "10 20 30 2.5"},
        {{YSE::OBJ::G_ZL, "join"}, {{MINE, 1, "007"}, list}, "10 20 30 007"},
        {{YSE::OBJ::G_ZL, "join"}, {{MINE, 1, "007"}, one, list}, "10 20 30 7"},
        // For a word and a longer list the last one counts.
        {{YSE::OBJ::G_ZL, "join"}, {two, {MINE, 1, "foo"}, list}, "10 20 30 foo"},
        {{YSE::OBJ::G_ZL, "join"}, {two, {MINE, 1, "5 6"}, list}, "10 20 30 5 6"},
        {{YSE::OBJ::G_ZL, "join"}, {{MINE, 1, "5 6"}, one, list}, "10 20 30 1"},

        {{YSE::OBJ::G_TOSYMBOL, "/"}, {{MINE, 1, "0"}, one, {MINE, 0, "a b"}}, "a0b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"}, {{MINE, 1, "0", as::INT}, one, {MINE, 0, "a b"}}, "a0b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"},
         {{MINE, 1, "0.5", as::FLOAT}, one, {MINE, 0, "a b"}},
         "a0.5b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"}, {{MINE, 1, " 0 5"}, one, {MINE, 0, "a b"}}, "a0b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"}, {{MINE, 1, "007"}, {MINE, 0, "a b"}}, "a007b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"}, {{MINE, 1, "0"}, {THEIRS, 1, " "}, {MINE, 0, "a b"}}, "a0b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"}, {{MINE, 1, "0"}, {MINE, 1, " "}, {MINE, 0, "a b"}}, "ab"},
        {{YSE::OBJ::G_TOSYMBOL, "/"}, {{MINE, 1, "0"}, {MINE, 1, "-"}, {MINE, 0, "a b"}}, "a-b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"},
         {{MINE, 1, "0"}, {MINE, 1, x17}, one, {MINE, 0, "a b"}},
         "a0b"},
        {{YSE::OBJ::G_TOSYMBOL, "/"},
         {{MINE, 1, "0"}, one, {MINE, 0, "a b"}, {THEIRS, 0, "a b"}},
         "a0b, a1b"},
        {{YSE::OBJ::G_FROMSYMBOL, "/"}, {{MINE, 1, "0"}, one, {MINE, 0, "a0b1c"}}, "a b1c"},
        {{YSE::OBJ::G_FROMSYMBOL, "/"},
         {{MINE, 1, "0"}, {THEIRS, 1, " "}, {MINE, 0, "a0b"}},
         "a b"},
        {{YSE::OBJ::G_FROMSYMBOL, "/"},
         {{MINE, 1, "0"}, {MINE, 1, " "}, {MINE, 0, "a0b"}},
         "a 0 b"},
    };
    for (std::size_t which = 0; which < cases.size(); which++) {
      const Case& it = cases[which];
      CAPTURE(which);
      CAPTURE(std::string(it.maker.type));
      CAPTURE(std::string(it.maker.args));
      Patch patch(it.maker.type, it.maker.args);
      Say(patch, it.said);
      CHECK(patch.out.Take() == (it.sent.empty() ? "" : it.sent + ", "));
    }
  }

  TEST_CASE("tosymbol, fromsymbol: a message that has to wait keeps its separator (#1737)") {
    for (const auto& [type, text, sent] :
         {std::tuple{YSE::OBJ::G_TOSYMBOL, "a b", "9, a0b, "},
          std::tuple{YSE::OBJ::G_FROMSYMBOL, "a0b1c", "9, a b1c, "}}) {
      CAPTURE(std::string(type));
      Patch patch(type, "/");
      bool first = true;
      patch.out.onCame = [&, text = text] {
        if (!std::exchange(first, false)) return;
        std::thread([&] {
          Say(patch, {{Said::MINE, 1, "0"}, {Said::THEIRS, 1, "1"}, {Said::MINE, 0, text}});
        }).join();
      };
      patch.target->SetIntData(0, 9);
      patch.out.onCame = nullptr;
      CHECK(patch.out.Take() == sent);
    }
  }

  TEST_CASE("zl: what comes back from the outlet is not kept for the event (#1737)") {
    Patch patch(YSE::OBJ::G_ZL, "nth 1");
    YSE::pHandle* const back = patch.Make(YSE::OBJ::G_TRIGGER, "3");
    patch.patcher.Connect(patch.target, 0, back, 0);
    patch.patcher.Connect(back, 0, patch.target, 1);
    Say(patch, {{Said::MINE, 1, "2"}, {Said::MINE, 0, "10 20 30"}, {Said::MINE, 0, ""}});
    CHECK(patch.out.Take() == "20, 20, ");
  }

  TEST_CASE("zl, tosymbol, fromsymbol: two threads keep their own numbers (#1737)") {
    constexpr int ROUNDS = 2000;
    // The message for the left inlet, which has the pitch in it, and what it has to become with
    // 1 and with 2 at the right inlet.
    struct Case {
      Maker maker;
      std::string before, after;
      std::function<std::string(const std::string& pitch, int number)> sent;
    };
    const std::vector<Case> cases{
        {{YSE::OBJ::G_ZL, "nth 1"},
         "",
         " x",
         [](const std::string& pitch, int number) { return number == 1 ? pitch : "x"; }},
        {{YSE::OBJ::G_ZL, "rot 1"},
         "a b ",
         "",
         [](const std::string& pitch, int number) {
           return number == 1 ? pitch + " a b" : "b " + pitch + " a";
         }},
        {{YSE::OBJ::G_TOSYMBOL, "/"},
         "a ",
         "",
         [](const std::string& pitch, int number) { return "a" + std::to_string(number) + pitch; }},
        {{YSE::OBJ::G_FROMSYMBOL, "/"},
         "a1b2c",
         "",
         [](const std::string& pitch, int number) {
           return number == 1 ? "a b2c" + pitch : "a1b c" + pitch;
         }},
    };
    for (const Case& it : cases) {
      CAPTURE(std::string(it.maker.type));
      CAPTURE(std::string(it.maker.args));
      Patch patch(it.maker.type, it.maker.args);
      // A letter for each pitch, as the numbers here are separators.
      const auto name = [](int pitch) {
        return std::string(1, static_cast<char>((pitch < 40 ? 'A' : 'N') + (pitch % 40)));
      };
      const auto note = [&](int, int pitch) {
        for (const int number : {1, 2}) {
          const YSE::PATCHER::messageEventScope event;
          patch.target->SetIntData(1, number);
          patch.target->SetListData(0, it.before + name(pitch) + it.after);
        }
      };
      const auto expected = [&](int pitch) {
        std::vector<std::string> all{it.sent(name(pitch), 1), it.sent(name(pitch), 2)};
        if (all.back() == "x") all.pop_back(); // the same for every pitch
        return all;
      };
      std::string example;
      const int wrong = Play(patch, note, expected, ROUNDS, example);
      CAPTURE(example);
      CHECK(wrong == 0);
    }
  }

  // ─── all of them ──────────────────────────────────────────────────────────

  TEST_CASE("two inlets: what waits allocates nothing (#1709, #1711, #1720)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    std::vector<Maker> all{{YSE::OBJ::M_OFFER, ""}, {YSE::OBJ::G_PACK, ""}, {YSE::OBJ::G_BAG, ""}};
    all.insert(all.end(), Makers().begin(), Makers().end());
    for (const Maker& maker : all) {
      CAPTURE(std::string(maker.type));
      CAPTURE(std::string(maker.args));
      Patch patch(maker.type, maker.args);
      patch.out.keep = false;
      YSE::pHandle* const middle = patch.Middle();
      YSE::pHandle* const mine = patch.Source(2, middle);
      YSE::pHandle* const theirs = patch.Source(2, middle);
      const std::string note = "60 72";
      const std::string others = "62 74";
      std::atomic<bool> held{false};
      std::atomic<bool> left{false};
      int busy = -1;
      int waits = -1;
      patch.hot.onCame = [&] {
        if (!held.exchange(true)) Until(left);
      };
      std::thread other([&] {
        const TestHelpers::ProbeScope probe;
        theirs->SetListData(0, others);
        busy = TestHelpers::g_alloc_count.load();
      });
      Until(held);
      {
        const TestHelpers::ProbeScope probe;
        mine->SetListData(0, note);
        waits = TestHelpers::g_alloc_count.load();
      }
      left = true;
      other.join();
      patch.hot.onCame = nullptr;
      CHECK(waits == 0);
      CHECK(busy == 0);
    }
  }

} // TEST_SUITE
