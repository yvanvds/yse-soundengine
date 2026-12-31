// Two messages that meet in one of the list objects on two threads (issue #1708). Notes pass
// through them, often `.unpack 0 0`, so one that is dropped can be the end of a note.
//
// Meet() and During() are those of test_patcher_either_order.cpp, for an object that sends more
// than once for a message: what belongs together has to come out together.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/constants.hpp"
#include "patcher/genericObjects/gIter.h"
#include "patcher/genericObjects/gJoin.h"
#include "patcher/genericObjects/gListFunnel.h"
#include "patcher/genericObjects/gPack.h"
#include "patcher/genericObjects/gUnjoin.h"
#include "patcher/genericObjects/gUnpack.h"
#include "patcher/genericObjects/gZl.h"
#include "patcher/inlet.h"
#include "patcher/midi/mFlush.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "patcher/textTurns.h"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using YSE::PATCHER::patcherImplementation;

  // What came out, in order: a letter for the outlet, and the value.
  struct Log : TestHelpers::SinkBase {
    explicit Log(int outlets) : SinkBase(false) {
      for (int i = 0; i < outlets; i++) {
        const std::string letter(1, static_cast<char>('a' + i));
        inputs.emplace_back(this, i == 0, i);
        inputs.back().RegisterInt(
            [this, letter](int v, int, YSE::THREAD) { Add(letter + std::to_string(v)); });
        inputs.back().RegisterFloat([this, letter](float v, int, YSE::THREAD) {
          Add(letter + std::to_string(static_cast<int>(v)) + ".");
        });
        inputs.back().RegisterList([this, letter](const std::string& v, int, YSE::THREAD) {
          std::string what(letter);
          what.append("(").append(v).append(")");
          Add(what);
        });
      }
    }
    const char* Type() const override {
      return "list_collisions_log";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    void Add(const std::string& what) {
      if (onAdd) onAdd();
      const std::scoped_lock lock(mutex_);
      text_ += what + " ";
    }
    std::string Take() {
      const std::scoped_lock lock(mutex_);
      return std::exchange(text_, std::string());
    }

    std::function<void()> onAdd;

  private:
    std::mutex mutex_;
    std::string text_;
  };

  // A message: its inlet, and what it says. Without text it is a bang.
  struct Message {
    int inlet = 0;
    std::string text;
  };
  using Messages = std::vector<Message>;
  const Message BANG;

  // An object with an inlet for a log on each of its outlets.
  template <typename Object> struct Rig {
    Log out;
    Object obj;

    explicit Rig(const std::string& args, int outlets = 1) : out(outlets) {
      obj.SetParams(args);
      REQUIRE(obj.NumOutputs() >= outlets);
      for (int i = 0; i < outlets; i++)
        TestHelpers::Wire(obj, i, out, i);
    }
    void Send(const Message& message) {
      if (message.text.empty()) {
        obj.GetInlet(message.inlet)->SetBang(YSE::T_GUI);
      } else {
        obj.GetInlet(message.inlet)->SetList(message.text, YSE::T_GUI);
      }
    }
    void Send(const Messages& messages) {
      for (const Message& message : messages)
        Send(message);
    }
  };

  // Every order of the two sides in which each keeps its own.
  void EveryOrder(const Messages& one, const Messages& two, std::size_t a, std::size_t b,
                  Messages& order, const std::function<void(const Messages&)>& with) {
    if (a == one.size() && b == two.size()) {
      with(order);
      return;
    }
    if (a < one.size()) {
      order.push_back(one[a]);
      EveryOrder(one, two, a + 1, b, order, with);
      order.pop_back();
    }
    if (b < two.size()) {
      order.push_back(two[b]);
      EveryOrder(one, two, a, b + 1, order, with);
      order.pop_back();
    }
  }

  struct Meeting {
    Messages one;
    Messages two;
  };

  // Lets the two sides meet again and again. What comes out, and what `after` gives then, has to be
  // what one of the orders gives on one thread.
  template <typename Object>
  void Meet(Rig<Object>& rig, const std::string& what, const std::vector<Meeting>& meetings,
            const Messages& before, const Messages& after) {
    constexpr int ROUNDS = 1000;
    Messages others;
    TestHelpers::Together together([&] { rig.Send(others); });
    for (const Meeting& m : meetings) {
      std::set<std::string> right;
      Messages order;
      EveryOrder(m.one, m.two, 0, 0, order, [&](const Messages& messages) {
        rig.Send(before);
        rig.out.Take();
        rig.Send(messages);
        rig.Send(after);
        right.insert(rig.out.Take());
      });
      others = m.one;
      int wrong = 0;
      std::string example;
      for (int round = 0; round < ROUNDS; round++) {
        rig.Send(before);
        rig.out.Take();
        together(round % 256, [&] { rig.Send(m.two); });
        rig.Send(after);
        const std::string came = rig.out.Take();
        if (right.count(came) != 0) continue;
        wrong++;
        example = came;
      }
      std::string expected;
      for (const std::string& text : right)
        expected += "[" + text + "] ";
      CAPTURE(what);
      CAPTURE(m.one[0].text);
      CAPTURE(m.two[0].text);
      CAPTURE(expected);
      CAPTURE(example);
      CHECK(wrong == 0);
    }
  }

  // `others` comes in on another thread while the object sends `message` for the first time, so
  // that it finds the object busy for certain.
  template <typename Object>
  void During(Rig<Object>& rig, const Message& message, const std::function<void()>& others) {
    bool first = true;
    rig.out.onAdd = [&] {
      if (std::exchange(first, false)) std::thread(others).join();
    };
    rig.Send(message);
    rig.out.onAdd = nullptr;
    REQUIRE(!first);
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── two messages that meet ───────────────────────────────────────────────

  TEST_CASE("unpack: both lists come out whole when two meet (#1708)") {
    Rig<YSE::PATCHER::gUnpack> rig("0 0", 2);
    Meet(rig, "unpack",
         {{{{0, "60 100"}}, {{0, "64 0"}}},
          {{{0, "60 100"}, {0, "60 0"}}, {{0, "64 100"}, {0, "64 0"}}},
          {{{0, "60 100"}}, {{0, "64"}}},
          {{{0, "60 100"}}, {BANG}}},
         {{0, "1 2"}}, {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("pack, pak: both values are in the list when two meet (#1708)") {
    {
      Rig<YSE::PATCHER::gPack> rig("0 0");
      Meet(rig, "pack",
           {{{{0, "60 100"}}, {{0, "64 0"}}},
            {{{0, "60"}}, {{1, "90"}}},
            {{{0, "60 100"}, {0, "60 0"}}, {{0, "64 100"}, {0, "64 0"}}},
            {{{0, "60"}}, {{0, "set 64 0"}}},
            {{{0, "60 100"}}, {BANG}}},
           {{0, "1 2"}}, {BANG});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gPak> rig("0 0");
    Meet(rig, "pak", {{{{0, "60"}}, {{1, "90"}}}, {{{1, "80"}}, {{1, "90"}}}}, {{0, "1 2"}},
         {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("join, unjoin: no list is lost when two meet (#1708)") {
    {
      Rig<YSE::PATCHER::gJoin> rig("2");
      Meet(rig, "join",
           {{{{0, "60 100"}}, {{0, "64 0"}}},
            {{{0, "60 100"}}, {{1, "7 8 9"}}},
            {{{0, "60 100"}}, {{0, "set 64"}}},
            {{{0, "60 100"}}, {{1, ""}}}},
           {{1, "0"}, {0, "1 2"}}, {BANG});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gUnjoin> rig("2 2", 3);
    Meet(rig, "unjoin",
         {{{{0, "60 100 61 101 5"}}, {{0, "64 0"}}}, {{{0, "60 100"}}, {{0, "64 0 65 0"}}}},
         {{0, "1 2"}}, {{0, "3 4"}});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("iter, listfunnel: no list is lost or torn when two meet (#1708)") {
    {
      Rig<YSE::PATCHER::gIter> rig("");
      Meet(rig, "iter", {{{{0, "60 100"}}, {{0, "64 0"}}}, {{{0, "60 100"}}, {BANG}}}, {{0, "1 2"}},
           {BANG});
      CHECK(rig.obj.Dropped() == 0);
    }
    Rig<YSE::PATCHER::gListFunnel> rig("");
    Meet(rig, "listfunnel",
         {{{{0, "60 100"}}, {{0, "64 0"}}}, {{{0, "60 100"}}, {{0, "offset 5"}}}},
         {{0, "offset 0"}, {0, "1 2"}}, {{0, "3 4"}});
    CHECK(rig.obj.Dropped() == 0);
  }

  TEST_CASE("zl: both messages count when two meet (#1708)") {
    Rig<YSE::PATCHER::gZl> rig("rev", 2);
    Meet(rig, "zl",
         {{{{0, "60 100"}}, {{0, "64 0"}}},
          {{{0, "60 100"}}, {BANG}},
          {{{0, "60 100"}}, {{0, "mode len"}}},
          {{{0, "60 100"}}, {{0, "zlclear"}}},
          {{{0, "60 100"}}, {{0, "64 0 1"}, {0, "mode len"}, {0, "7 8 9 10"}}}},
         {{0, "mode rev"}, {0, "1 2"}}, {BANG});
    CHECK(rig.obj.Dropped() == 0);
    // The argument, on the right inlet.
    rig.Send({0, "mode nth"});
    Meet(rig, "zl nth",
         {{{{0, "60 100"}}, {{1, "2"}}}, {{{0, "60 100"}}, {{1, "2"}, {0, "64 0"}, {1, "1"}}}},
         {{1, "1"}, {0, "1 2"}}, {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  // ─── one that comes in during a send ──────────────────────────────────────

  TEST_CASE("list objects: what comes in during a send is sent after it, in order (#1708)") {
    const auto chord = [](auto& rig) {
      return [&rig] {
        for (int note = 0; note < 20; note++)
          rig.Send({0, std::to_string(note) + " 0"});
      };
    };
    // What a chord gives, with each note as `one` says it: P for the pitch.
    const auto notes = [](const std::string& one) {
      std::string all;
      for (int note = 0; note < 20; note++) {
        for (const char c : one)
          all += c == 'P' ? std::to_string(note) : std::string(1, c);
      }
      return all;
    };
    {
      Rig<YSE::PATCHER::gUnpack> rig("0 0", 2);
      During(rig, {0, "60 100"}, chord(rig));
      CHECK(rig.out.Take() == "b100 a60 " + notes("b0 aP "));
      CHECK(rig.obj.Dropped() == 0);
    }
    {
      Rig<YSE::PATCHER::gPack> rig("0 0");
      During(rig, {0, "60 100"}, chord(rig));
      CHECK(rig.out.Take() == "a(60 100) " + notes("a(P 0) "));
      CHECK(rig.obj.Dropped() == 0);
    }
    {
      Rig<YSE::PATCHER::gJoin> rig("1");
      During(rig, {0, "60 100"}, chord(rig));
      CHECK(rig.out.Take() == "a(60 100) " + notes("a(P 0) "));
      CHECK(rig.obj.Dropped() == 0);
    }
    {
      Rig<YSE::PATCHER::gUnjoin> rig("2", 3);
      During(rig, {0, "60 100"}, chord(rig));
      CHECK(rig.out.Take() == "b100 a60 " + notes("b0 aP "));
      CHECK(rig.obj.Dropped() == 0);
    }
    {
      Rig<YSE::PATCHER::gIter> rig("");
      During(rig, {0, "60 100"}, chord(rig));
      CHECK(rig.out.Take() == "a60 a100 " + notes("aP a0 "));
      CHECK(rig.obj.Dropped() == 0);
    }
    {
      Rig<YSE::PATCHER::gListFunnel> rig("");
      During(rig, {0, "60 100"}, chord(rig));
      CHECK(rig.out.Take() == "a(0 60) a(1 100) " + notes("a(0 P) a(1 0) "));
      CHECK(rig.obj.Dropped() == 0);
    }
    {
      Rig<YSE::PATCHER::gZl> rig("rev", 2);
      During(rig, {0, "60 100"}, chord(rig));
      CHECK(rig.out.Take() == "a(100 60) " + notes("a(0 P) "));
      CHECK(rig.obj.Dropped() == 0);
    }
  }

  // ─── the places to wait in ────────────────────────────────────────────────

  TEST_CASE("list objects: what finds no place to wait is counted, and places come free (#1708)") {
    constexpr int PLACES = static_cast<int>(YSE::PATCHER::waitingText::COUNT);
    Rig<YSE::PATCHER::gUnpack> one("0 0", 2);
    Rig<YSE::PATCHER::gPack> two("0 0");
    for (int round = 1; round <= 3; round++) {
      CAPTURE(round);
      // Both are busy, and share the places.
      During(one, {0, "60 100"}, [&] {
        During(two, {0, "60 100"}, [&] {
          for (int note = 0; note < PLACES; note++) {
            one.Send({0, std::to_string(note) + " 0"});
            two.Send({0, std::to_string(note) + " 0"});
          }
        });
      });
      std::string first = "b100 a60 ";
      std::string second = "a(60 100) ";
      for (int note = 0; note < PLACES / 2; note++) {
        first += "b0 a" + std::to_string(note) + " ";
        second += "a(" + std::to_string(note) + " 0) ";
      }
      CHECK(one.out.Take() == first);
      CHECK(two.out.Take() == second);
      CHECK(one.obj.Dropped() == static_cast<std::uint64_t>(round * PLACES / 2));
      CHECK(two.obj.Dropped() == static_cast<std::uint64_t>(round * PLACES / 2));
    }
  }

  TEST_CASE("list objects: a list of any length that the object can hold waits whole (#1708)") {
    Rig<YSE::PATCHER::gIter> rig("");
    // 256 items, and as many characters as fit: 4 for each and a space.
    std::string longest;
    std::string expected = "a1 ";
    for (int i = 0; i < 256; i++) {
      const std::string item = std::to_string(1000 + i);
      longest += item + (i < 255 ? " " : "");
      expected += "a" + item + " ";
    }
    During(rig, {0, "1"}, [&] { rig.Send({0, longest}); });
    CHECK(rig.out.Take() == expected);
    CHECK(rig.obj.Dropped() == 0);
    // Longer than that can not wait.
    const std::string more(YSE::PATCHER::waitingText::CAPACITY + 1, ' ');
    During(rig, {0, "1"}, [&] {
      rig.Send({0, "2" + more});
      rig.Send({0, "3"});
    });
    CHECK(rig.out.Take() == "a1 a3 ");
    CHECK(rig.obj.Dropped() == 1);
  }

  // ─── more than two threads ────────────────────────────────────────────────

  TEST_CASE("unpack: lists of four threads stay whole and in order (#1708)") {
    constexpr int THREADS = 4;
    constexpr int LISTS = 3000;
    Rig<YSE::PATCHER::gUnpack> rig("0 0", 2);
    std::vector<std::thread> threads;
    threads.reserve(THREADS);
    for (int thread = 0; thread < THREADS; thread++) {
      threads.emplace_back([&rig, thread] {
        for (int i = 1; i <= LISTS; i++)
          rig.Send({0, std::to_string(i) + " " + std::to_string(thread)});
      });
    }
    for (std::thread& thread : threads)
      thread.join();
    std::istringstream came(rig.out.Take());
    std::vector<int> last(THREADS, 0);
    std::string right;
    std::string left;
    int lists = 0;
    int torn = 0;
    while (came >> right >> left) {
      lists++;
      const std::size_t thread = right[1] - '0';
      const int number = std::stoi(left.substr(1));
      if (right[0] != 'b' || left[0] != 'a' || thread >= last.size() || number <= last[thread]) {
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

  TEST_CASE("list objects: two threads that play through one patch leave no note (#1708)") {
    patcherImplementation patcher(1, nullptr);
    // A note as a list, taken apart and put together again, by each of the pairs.
    YSE::pHandle* const unjoin = patcher.CreateObject(YSE::OBJ::G_UNJOIN, "2");
    YSE::pHandle* const join = patcher.CreateObject(YSE::OBJ::G_JOIN, "2");
    YSE::pHandle* const zl = patcher.CreateObject(YSE::OBJ::G_ZL, "reg");
    YSE::pHandle* const unpack = patcher.CreateObject(YSE::OBJ::G_UNPACK, "0 0");
    YSE::pHandle* const pack = patcher.CreateObject(YSE::OBJ::G_PACK, "0 0");
    YSE::pHandle* const flush = patcher.CreateObject(YSE::OBJ::M_FLUSH, "");
    patcher.Connect(unjoin, 0, join, 0);
    patcher.Connect(unjoin, 1, join, 1);
    patcher.Connect(join, 0, zl, 0);
    patcher.Connect(zl, 0, unpack, 0);
    patcher.Connect(unpack, 0, pack, 0);
    patcher.Connect(unpack, 1, pack, 1);
    patcher.Connect(pack, 0, flush, 0);

    // A few notes at a time, so that there is always a place to wait.
    const auto play = [unjoin](int lowest) {
      for (int note = 0; note < 5; note++) {
        const std::string pitch = std::to_string(lowest + note);
        unjoin->SetListData(0, pitch + " 100");
        unjoin->SetListData(0, pitch + " 0");
      }
    };
    const auto* heard = static_cast<YSE::PATCHER::mFlush*>(patcher.GetObjectFromID(flush->GetID()));
    TestHelpers::Together together([&play] { play(0); });
    int hang = 0;
    for (int round = 0; round < 1000; round++) {
      together(round % 256, [&play] { play(50); });
      if (heard->Held() != 0) hang++;
      flush->SetBang(0);
    }
    CHECK(hang == 0);
  }

  // ─── what comes back from an outlet ───────────────────────────────────────

  TEST_CASE("list objects: an outlet wired back into the inlet is still refused (#1708)") {
    {
      Rig<YSE::PATCHER::gUnpack> rig("0 0", 2);
      TestHelpers::Wire(rig.obj, 0, rig.obj, 0);
      rig.Send({0, "60 100"});
      CHECK(rig.out.Take() == "b100 a60 ");
      CHECK(rig.obj.Dropped() == 1);
    }
    {
      Rig<YSE::PATCHER::gPack> rig("0 0");
      TestHelpers::Wire(rig.obj, 0, rig.obj, 0);
      rig.Send({0, "60 100"});
      CHECK(rig.out.Take() == "a(60 100) ");
      CHECK(rig.obj.Dropped() == 1);
    }
    // .zl still takes a mode there: it is stored, and sends nothing.
    Rig<YSE::PATCHER::gZl> rig("rev", 2);
    rig.out.onAdd = [&rig] { rig.Send({0, "mode len"}); };
    rig.Send({0, "60 100"});
    rig.out.onAdd = nullptr;
    CHECK(rig.out.Take() == "a(100 60) ");
    rig.Send(BANG);
    CHECK(rig.out.Take() == "a2 ");
    CHECK(rig.obj.Dropped() == 0);
  }

  // ─── real-time discipline ─────────────────────────────────────────────────

  TEST_CASE("list objects: a message that finds another one allocates nothing (#1708)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    REQUIRE(TestHelpers::probeSeesStringAllocations());

    // Holds up the first send that comes in.
    struct Hold : TestHelpers::SinkBase {
      Hold() : SinkBase(false) {
        inputs.emplace_back(this, false, 0);
        inputs.back().RegisterInt([this](int, int, YSE::THREAD) { Wait(); });
        inputs.back().RegisterList([this](const std::string&, int, YSE::THREAD) { Wait(); });
      }
      const char* Type() const override {
        return "list_collisions_hold";
      }
      void Calculate(YSE::THREAD) override {}
      void SetMessage(const std::string&, float) override {}
      void Wait() {
        sends++;
        if (held.exchange(true)) return;
        while (!go)
          std::this_thread::yield();
      }
      std::atomic<int> sends{0};
      std::atomic<bool> held{false};
      std::atomic<bool> go{false};
    };
    const auto run = [](auto& obj, const std::string& what, const std::vector<std::string>& texts) {
      CAPTURE(what);
      Hold hold;
      TestHelpers::Wire(obj, 0, hold, 0);
      int busy = -1;
      std::thread other([&] {
        const TestHelpers::ProbeScope probe;
        obj.GetInlet(0)->SetList(texts[0], YSE::T_GUI);
        busy = TestHelpers::g_alloc_count.load();
      });
      while (!hold.held)
        std::this_thread::yield();
      int waits = -1;
      {
        const TestHelpers::ProbeScope probe;
        for (int message = 0; message < 100; message++)
          for (const std::string& text : texts)
            obj.GetInlet(0)->SetList(text, YSE::T_GUI);
        waits = TestHelpers::g_alloc_count.load();
      }
      hold.go = true;
      other.join();
      CHECK(waits == 0);
      CHECK(busy == 0); // what it had to carry out too
      CHECK(hold.sends > 40);
    };
    const std::vector<std::string> lists{"60 100", "a_symbol_that_is_not_short_at_all 0 1 2 3"};
    YSE::PATCHER::gUnpack unpack;
    run(unpack, "unpack", lists);
    YSE::PATCHER::gPack pack;
    run(pack, "pack", lists);
    YSE::PATCHER::gJoin join;
    run(join, "join", lists);
    YSE::PATCHER::gUnjoin unjoin;
    run(unjoin, "unjoin", lists);
    YSE::PATCHER::gIter iter;
    run(iter, "iter", lists);
    YSE::PATCHER::gListFunnel listfunnel;
    run(listfunnel, "listfunnel", lists);
    YSE::PATCHER::gZl zl;
    zl.SetParams("rev");
    run(zl, "zl", lists);
  }

  // ─── what a message that waited keeps ─────────────────────────────────────

  TEST_CASE("unpack: a list that waited is its own event, on the thread that sends it (#1708)") {
    // The event and the thread of everything that comes out.
    struct Events : TestHelpers::SinkBase {
      Events() : SinkBase(false) {
        for (int i = 0; i < 2; i++) {
          inputs.emplace_back(this, i == 0, i);
          inputs.back().RegisterInt([this](int, int, YSE::THREAD thread) {
            seen.emplace_back(YSE::PATCHER::CurrentMessageEvent(), thread);
            if (onSend) std::exchange(onSend, nullptr)();
          });
        }
      }
      const char* Type() const override {
        return "list_collisions_events";
      }
      void Calculate(YSE::THREAD) override {}
      void SetMessage(const std::string&, float) override {}
      std::function<void()> onSend;
      std::vector<std::pair<std::uint64_t, YSE::THREAD>> seen;
    };
    Events out;
    YSE::PATCHER::gUnpack obj;
    TestHelpers::Wire(obj, 0, out, 0);
    TestHelpers::Wire(obj, 1, out, 1);
    out.onSend = [&obj] {
      std::thread([&obj] { obj.GetInlet(0)->SetList("61 90", YSE::T_DSP); }).join();
    };
    obj.GetInlet(0)->SetList("60 100", YSE::T_GUI);

    REQUIRE(out.seen.size() == 4);
    CHECK(out.seen[0].first == out.seen[1].first);
    CHECK(out.seen[2].first == out.seen[3].first);
    CHECK(out.seen[0].first != out.seen[2].first);
    CHECK(out.seen[2].first != 0);
    for (const auto& [event, thread] : out.seen)
      CHECK(thread == YSE::T_GUI);
    CHECK(YSE::PATCHER::CurrentMessageEvent() == 0);
  }

} // TEST_SUITE
