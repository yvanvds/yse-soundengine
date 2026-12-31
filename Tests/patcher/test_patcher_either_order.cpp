// Two things that happen to an object at the same moment on two threads, and what has to come out
// of it: the same as when one of the two is first and the other second (issue #1702).
//
// .metro and the others that run on and on are in test_patcher_collisions.cpp. Here are the ones
// that send once for what they get: .delay, .timepoint, .thresh, .quickthresh and .bondo, and the
// objects that pass notes on, where a lost note-off is a note that hangs.
//
// Meet() first runs both orders on the test thread. What it sees then is what the two may give
// when they meet. A side can be more than one message; these keep their order.
//
// During() makes sure that they meet: the other thread comes in while the object is sending. So
// it also shows what happens to more messages than can wait.

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "clock/clockManager.h"
#include "headers/constants.hpp"
#include "patcher/genericObjects/dPoly.h"
#include "patcher/genericObjects/gBondo.h"
#include "patcher/midi/byteTurns.h"
#include "patcher/midi/mBorax.h"
#include "patcher/midi/mFlush.h"
#include "patcher/midi/mMidiCodec.h"
#include "patcher/midi/mMidiFlush.h"
#include "patcher/midi/mMpe.h"
#include "patcher/midi/mPoly.h"
#include "patcher/midi/mSustain.h"
#include "patcher/inlet.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "patcher/time/clockBridge.h"
#include "patcher/time/gLine.h"
#include "patcher/time/gThresh.h"
#include "patcher/time/messageScheduler.h"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using YSE::PATCHER::patcherImplementation;

  constexpr int ROUNDS = 1000;

  using Steps = std::vector<std::function<void()>>;

  // What came out, in order: a letter for the inlet it came in on, and the value.
  struct Log : TestHelpers::SinkBase {
    explicit Log(const std::string& letters) : SinkBase(false) {
      for (std::size_t i = 0; i < letters.size(); i++) {
        const std::string letter(1, letters[i]);
        inputs.emplace_back(this, i == 0, static_cast<int>(i));
        inputs.back().RegisterBang([this, letter](int, YSE::THREAD) { Add(letter); });
        inputs.back().RegisterInt(
            [this, letter](int v, int, YSE::THREAD) { Add(letter + std::to_string(v)); });
        inputs.back().RegisterFloat(
            [this, letter](float v, int, YSE::THREAD) { Add(letter + std::to_string(v)); });
        inputs.back().RegisterList([this, letter](const std::string& v, int, YSE::THREAD) {
          std::string what(letter);
          what.append("(").append(v).append(")");
          Add(what);
        });
      }
    }
    const char* Type() const override {
      return "either_order_log";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    void Add(const std::string& what) {
      if (onAdd) onAdd(what);
      const std::scoped_lock lock(mutex_);
      text_ += what + " ";
    }
    std::string Take() {
      const std::scoped_lock lock(mutex_);
      return std::exchange(text_, std::string());
    }

    std::function<void(const std::string&)> onAdd;

  private:
    std::mutex mutex_;
    std::string text_;
  };

  struct Meeting {
    std::string name;
    Steps one;
    Steps two;
  };

  // Calls `with` with every order of the steps in which each side keeps its own.
  void EveryOrder(const Steps& one, const Steps& two, std::size_t a, std::size_t b, Steps& order,
                  const std::function<void(const Steps&)>& with) {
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

  // `before` brings the object where every round begins, and `after` lets it do what is left.
  void Meet(Log& log, const std::string& what, const std::vector<Meeting>& meetings,
            const std::function<void()>& before, const std::function<void()>& after,
            int rounds = ROUNDS) {
    std::function<void()> other;
    TestHelpers::Together together([&other] { other(); });
    for (const Meeting& m : meetings) {
      std::set<std::string> right;
      Steps order;
      EveryOrder(m.one, m.two, 0, 0, order, [&](const Steps& steps) {
        before();
        log.Take();
        for (const auto& step : steps)
          step();
        after();
        right.insert(log.Take());
      });
      other = [&m] {
        for (const auto& step : m.one)
          step();
      };
      int wrong = 0;
      std::string example;
      for (int round = 0; round < rounds; round++) {
        before();
        log.Take();
        together(round % 256, [&m] {
          for (const auto& step : m.two)
            step();
        });
        after();
        const std::string came = log.Take();
        if (right.count(came) != 0) continue;
        wrong++;
        example = came;
      }
      std::string expected;
      for (const std::string& text : right)
        expected += "[" + text + "] ";
      CAPTURE(what);
      CAPTURE(m.name);
      CAPTURE(expected);
      CAPTURE(example);
      CHECK(wrong == 0);
    }
  }

  // One message that comes in on another thread while the object is sending, so that it finds
  // the guard held for certain. `others` is what that thread does.
  void During(Log& log, const std::function<void()>& sends, const std::function<void()>& others) {
    bool first = true;
    log.onAdd = [&](const std::string&) {
      if (std::exchange(first, false)) std::thread(others).join();
    };
    sends();
    log.onAdd = nullptr;
    REQUIRE(!first);
  }

  // A patcher whose blocks the test renders, with one object in it.
  struct Rig {
    Log out{"b"};
    YSE::pHandle outHandle{&out};
    patcherImplementation patcher{1, nullptr};
    YSE::pHandle* obj = nullptr;

    Rig(const char* type, const std::string& args) {
      obj = patcher.CreateObject(type, args);
      REQUIRE(obj != nullptr);
      patcher.Connect(obj, 0, &outHandle, 0);
    }
    std::function<void()> List(const std::string& text, int inlet = 0) {
      return [this, text, inlet] { obj->SetListData(inlet, text); };
    }
    std::function<void()> Int(int value, int inlet = 0) {
      return [this, value, inlet] { obj->SetIntData(inlet, value); };
    }
    std::function<void()> Bang() {
      return [this] { obj->SetBang(0); };
    }
    std::function<void()> Block() {
      return [this] { patcher.Calculate(YSE::T_DSP); };
    }
    void Blocks(int count) {
      for (int i = 0; i < count; i++)
        patcher.Calculate(YSE::T_DSP);
    }
    std::size_t Waiting() {
      return patcher.Scheduler()->PendingCount();
    }
  };

} // namespace

TEST_SUITE("clock") {

  TEST_CASE("delay: a bang, a stop and a wakeup that meet leave one bang or none (#1702)") {
    Rig rig(YSE::OBJ::G_DELAY, "1"); // a block
    const Steps wakeup{rig.Block()};
    Meet(
        rig.out, "delay",
        {{"wakeup, bang", wakeup, {rig.Bang()}},
         {"wakeup, stop", wakeup, {rig.List("stop")}},
         {"wakeup, bang + stop", wakeup, {rig.Bang(), rig.List("stop")}},
         {"wakeup, stop + bang", wakeup, {rig.List("stop"), rig.Bang()}},
         {"bang, bang", {rig.Bang()}, {rig.Bang()}},
         {"bang, stop", {rig.Bang()}, {rig.List("stop")}},
         {"bang, bang + stop", {rig.Bang()}, {rig.Bang(), rig.List("stop")}},
         {"bang, number", {rig.Bang()}, {rig.Int(1)}}},
        [&rig] {
          rig.obj->SetListData(0, "stop");
          rig.Blocks(2);
          rig.obj->SetBang(0);
        },
        [&rig] {
          rig.Blocks(3);
          if (rig.Waiting() != 0) rig.out.Add("waits");
          // The next one works.
          rig.out.Add("|");
          rig.obj->SetBang(0);
          rig.Blocks(2);
        });
  }

  TEST_CASE(
      "timepoint: a wakeup and messages that meet leave the bang that was asked for (#1702)") {
    auto& mgr = YSE::CLOCK::Manager();
    REQUIRE(mgr.createClock("either.a", 120.f));
    REQUIRE(mgr.createClock("either.b", 120.f));
    {
      Rig rig(YSE::OBJ::G_TIMEPOINT, "");
      rig.obj->SetListData(0, "clock either.b");
      rig.obj->SetListData(0, "clock either.a");
      rig.patcher.Clocks()->WaitIdle();
      rig.Blocks(2);
      double now = 0.0; // both clocks
      const auto pass = [&](float beats) {
        mgr.update(beats * 0.5f);
        now = mgr.beatPosition("either.a");
      };
      const auto time = [&](float ahead) {
        return [&rig, &now, ahead] { rig.obj->SetFloatData(0, static_cast<float>(now) + ahead); };
      };
      const Steps wakeup{rig.Block()};
      Meet(
          rig.out, "timepoint",
          {{"wakeup, new time", wakeup, {time(1.f)}},
           {"wakeup, active 1", wakeup, {rig.List("active 1")}},
           {"wakeup, active 0", wakeup, {rig.List("active 0")}},
           {"wakeup, active 0 + new time + active 1",
            wakeup,
            {rig.List("active 0"), time(1.f), rig.List("active 1")}},
           {"wakeup, clock", wakeup, {rig.List("clock either.b")}},
           {"wakeup, clock + new time", wakeup, {rig.List("clock either.b"), time(1.f)}},
           {"new time, new time", {time(1.f)}, {time(1.f)}},
           {"new time, active 0", {time(1.f)}, {rig.List("active 0")}},
           {"new time, clock", {time(1.f)}, {rig.List("clock either.b")}},
           {"new time, no clock", {time(1.f)}, {rig.List("clock")}}},
          [&] {
            rig.obj->SetListData(0, "active 0");
            rig.obj->SetListData(0, "clock either.a");
            rig.Blocks(1);
            time(1.f)();
            rig.obj->SetListData(0, "active 1");
            pass(1.f);
          },
          [&] {
            rig.Blocks(1);
            rig.out.Add("|");
            pass(1.f);
            rig.Blocks(2);
            if (rig.Waiting() != 0) rig.out.Add("waits");
          });
    }
    mgr.destroyClock("either.a");
    mgr.destroyClock("either.b");
    mgr.update(0.01f);
  }

  TEST_CASE("thresh, quickthresh: every group is sent, also when a value meets its end (#1702)") {
    for (const char* type : {YSE::OBJ::G_THRESH, YSE::OBJ::G_QUICKTHRESH}) {
      const bool quick = std::string(type) == YSE::OBJ::G_QUICKTHRESH;
      Rig rig(type, quick ? "1 1 1" : "1"); // a block
      auto* obj =
          static_cast<YSE::PATCHER::gThreshBase*>(rig.patcher.GetObjectFromID(rig.obj->GetID()));
      std::uint64_t dropped = 0;
      const Steps wakeup{rig.Block()};
      std::vector<Meeting> meetings{{"wakeup, value", wakeup, {rig.Int(2)}},
                                    {"wakeup, two values", wakeup, {rig.Int(2), rig.Int(2)}}};
      if (quick) {
        meetings.push_back({"wakeup, bang", wakeup, {rig.Bang()}});
        meetings.push_back({"bang, value", {rig.Bang()}, {rig.Int(2)}});
      }
      Meet(
          rig.out, type, meetings,
          [&] {
            rig.Blocks(4);
            rig.obj->SetIntData(0, 1);
            dropped = obj->Dropped();
          },
          [&] {
            // A value that meets another one, or a send, is refused and counted.
            for (int again = static_cast<int>(obj->Dropped() - dropped); again > 0; again--)
              rig.obj->SetIntData(0, 2);
            rig.Blocks(4);
            if (rig.Waiting() != 0) rig.out.Add("waits");
            rig.out.Add("|");
            rig.obj->SetIntData(0, 3);
            rig.Blocks(4);
          });
    }
  }

  TEST_CASE("bondo: a release and new values that meet (#1702)") {
    Rig rig(YSE::OBJ::G_BONDO, "2 1"); // a block
    rig.patcher.Connect(rig.obj, 1, &rig.outHandle, 0);
    const Steps wakeup{rig.Block()};
    Meet(
        rig.out, "bondo",
        {{"wakeup, value", wakeup, {rig.Int(2)}},
         {"wakeup, two values", wakeup, {rig.Int(2), rig.Int(3)}},
         {"wakeup, list", wakeup, {rig.List("2 3")}},
         {"wakeup, text", wakeup, {rig.List("text text text text text")}},
         {"value, value", {rig.Int(2)}, {rig.Int(3, 1)}},
         {"wakeup, bang", wakeup, {rig.Bang()}}},
        [&rig] {
          rig.Blocks(2);
          rig.obj->SetListData(0, "1 1");
        },
        [&rig] {
          rig.Blocks(3);
          if (rig.Waiting() != 0) rig.out.Add("waits");
        });
  }

  // ─── while a send is under way ────────────────────────────────────────────

  TEST_CASE("line, bline: the last target counts, also of more than can wait (#1702)") {
    for (const char* type : {YSE::OBJ::G_LINE, YSE::OBJ::G_BLINE}) {
      CAPTURE(type);
      const bool banged = std::string(type) == YSE::OBJ::G_BLINE;
      Rig rig(type, "0");
      auto* obj =
          static_cast<YSE::PATCHER::gLineBase*>(rig.patcher.GetObjectFromID(rig.obj->GetID()));
      const auto first = [&] {
        rig.obj->SetIntData(0, 1);
        if (banged) rig.obj->SetBang(0);
      };
      for (const int count : {1, 200}) {
        CAPTURE(count);
        const std::uint64_t dropped = obj->Dropped();
        During(rig.out, first, [&] {
          for (int target = 100; target < 100 + count; target++)
            rig.obj->SetIntData(0, target);
        });
        CHECK((obj->Dropped() > dropped) == (count > 1));
        if (banged) rig.obj->SetBang(0);
        const std::string last = "b" + std::to_string(99 + count) + " ";
        const std::string log = rig.out.Take();
        REQUIRE(log.size() >= last.size());
        CHECK(log.substr(log.size() - last.size()) == last);
        CHECK(obj->Value() == doctest::Approx(99 + count));
      }

      // A bang never pushes a target out.
      During(rig.out, first, [&] {
        rig.obj->SetIntData(0, 50);
        for (int bang = 0; banged && bang < 200; bang++)
          rig.obj->SetBang(0);
      });
      CHECK(obj->Value() == doctest::Approx(50));
    }
  }

  TEST_CASE("bondo: the last value counts, also of more than can wait (#1702)") {
    Rig rig(YSE::OBJ::G_BONDO, "2");
    rig.patcher.Connect(rig.obj, 1, &rig.outHandle, 0);
    auto* obj = static_cast<YSE::PATCHER::gBondo*>(rig.patcher.GetObjectFromID(rig.obj->GetID()));
    rig.obj->SetListData(0, "1 1");
    rig.out.Take();

    // Not in the middle of the release that is under way.
    During(rig.out, rig.Int(2), rig.List("3 3"));
    CHECK(rig.out.Take() == "b1 b2 b3 b3 ");
    CHECK(obj->Dropped() == 0u);

    During(rig.out, rig.Int(2), [&] {
      for (int value = 0; value < 200; value++)
        rig.obj->SetIntData(1, value);
    });
    CHECK(obj->Dropped() > 0u);
    CHECK(obj->HeldInt(1) == 199);
    const std::string log = rig.out.Take();
    CHECK(log.substr(log.size() - 8) == "b199 b2 ");
  }

  TEST_CASE("thresh, quickthresh: a value that comes in during a send opens a group (#1702)") {
    for (const char* type : {YSE::OBJ::G_THRESH, YSE::OBJ::G_QUICKTHRESH}) {
      CAPTURE(type);
      Rig rig(type, "1"); // a block
      auto* obj =
          static_cast<YSE::PATCHER::gThreshBase*>(rig.patcher.GetObjectFromID(rig.obj->GetID()));
      rig.obj->SetIntData(0, 1);
      During(rig.out, [&] { rig.Blocks(20); }, rig.Int(2));
      CHECK(rig.out.Take() == "b1 b2 ");
      CHECK(obj->Dropped() == 0u);
      CHECK(rig.Waiting() == 0);
    }
  }

} // TEST_SUITE

namespace {

  // An object that passes notes on, on its own. A letter for each outlet, and a space for one
  // that is not logged.
  template <typename Object> struct NoteRig {
    Log out;
    Object obj;

    explicit NoteRig(const std::string& letters) : out(letters) {
      for (std::size_t i = 0; i < letters.size(); i++) {
        if (letters[i] == ' ') continue;
        TestHelpers::Wire(obj, static_cast<int>(i), out, static_cast<int>(i));
      }
    }
    void Send(const std::string& text) {
      if (text == "bang")
        obj.GetInlet(0)->SetBang(YSE::T_GUI);
      else
        obj.GetInlet(0)->SetList(text, YSE::T_GUI);
    }
    // The numbers one at a time.
    void Bytes(const std::vector<int>& bytes) {
      for (const int byte : bytes)
        obj.GetInlet(0)->SetInt(byte, YSE::T_GUI);
    }
    std::function<void()> Text(const std::string& text) {
      return [this, text] { Send(text); };
    }
    Steps Texts(const std::vector<std::string>& texts) {
      Steps steps;
      steps.reserve(texts.size());
      for (const std::string& text : texts)
        steps.push_back(Text(text));
      return steps;
    }
  };

  // A ~poly of three voices that send what they get: the number of the voice, and then the
  // message.
  struct PolyRig {
    Log out{"mv"};
    YSE::pHandle outHandle{&out};
    patcherImplementation patcher{1, nullptr};
    YSE::pHandle* poly = patcher.CreateObject(YSE::OBJ::D_POLY, "v 3 1 0 1");

    PolyRig() {
      REQUIRE(poly != nullptr);
      YSE::pHandle* in = Inside(YSE::OBJ::G_VOICE_IN, "0");
      YSE::pHandle* midi = Inside(YSE::OBJ::M_POLYMIDIIN, "");
      YSE::pHandle* send = Inside(YSE::OBJ::G_VOICE_OUT, "0");
      patcher.Connect(in, 0, send, 0);
      patcher.Connect(midi, 0, send, 0);
      patcher.Connect(poly, 0, &outHandle, 0);
      patcher.Connect(poly, 1, &outHandle, 1);
    }
    YSE::pHandle* Inside(const char* type, const std::string& args) {
      YSE::pHandle* handle = patcher.CreateObject(type, args);
      REQUIRE(handle != nullptr);
      patcher.SetObjectContainer(handle, poly);
      return handle;
    }
    void Send(const std::string& text) {
      poly->SetListData(0, text);
    }
    std::function<void()> Text(const std::string& text) {
      return [this, text] { Send(text); };
    }
    // No notes, and every voice is free.
    void Reset() {
      Send("allnotesoff");
      Send("steal 0");
      patcher.Calculate(YSE::T_DSP);
      out.Take();
    }
    std::uint64_t Dropped() {
      return static_cast<YSE::PATCHER::dPoly*>(patcher.GetObjectFromID(poly->GetID()))->Dropped();
    }
  };

  // The notes that still sound after the pairs in `log`, a velocity before its pitch. `key` is
  // the letter of what names a note: its pitch, or its voice.
  std::set<std::string> Sounding(const std::string& log, char key) {
    std::set<std::string> notes;
    std::istringstream all(log);
    std::string word;
    bool on = false;
    while (all >> word) {
      if (word[0] == 'v') on = word != "v0";
      if (word[0] != key) continue;
      if (on)
        notes.insert(word);
      else
        notes.erase(word);
    }
    return notes;
  }

  std::string ListOf(const std::vector<int>& bytes) {
    std::string text;
    for (const int byte : bytes)
      text += (text.empty() ? "" : " ") + std::to_string(byte);
    return text;
  }

  // Every one of the first against every one of the second.
  template <typename SendSteps>
  std::vector<Meeting> Table(const std::vector<std::vector<std::string>>& one,
                             const std::vector<std::vector<std::string>>& two, SendSteps&& steps) {
    std::vector<Meeting> meetings;
    const auto name = [](const std::vector<std::string>& texts) {
      std::string all;
      for (const std::string& text : texts)
        all += "'" + text + "' ";
      return all;
    };
    for (const auto& a : one)
      for (const auto& b : two)
        meetings.push_back({name(a) + "x " + name(b), steps(a), steps(b)});
    return meetings;
  }

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("flush: notes, bangs and clears that meet all go through (#1702)") {
    NoteRig<YSE::PATCHER::mFlush> rig("pv");
    Meet(
        rig.out, "flush",
        Table({{"60 100"}, {"60 100", "60 0"}, {"62 0"}, {"bang"}},
              {{"64 0"}, {"65 90"}, {"65 90", "65 0"}, {"bang"}, {"clear"}, {"clear", "65 90"}},
              [&rig](const auto& texts) { return rig.Texts(texts); }),
        [&rig] {
          for (const char* text : {"bang", "62 80", "64 80"})
            rig.Send(text);
        },
        [&rig] {
          rig.out.Add("|");
          rig.Send("bang");
        });
  }

  TEST_CASE("sustain: notes and pedals that meet all go through (#1702)") {
    NoteRig<YSE::PATCHER::mSustain> rig("pv");
    Meet(
        rig.out, "sustain",
        Table({{"60 100"}, {"60 100", "60 0"}, {"62 0"}, {"sustain 0"}, {"sustain 0", "60 0"}},
              {{"64 0"},
               {"65 90"},
               {"sustain 0"},
               {"sustain 1"},
               {"flush"},
               {"clear"},
               {"sustain 0", "sustain 1", "65 0"}},
              [&rig](const auto& texts) { return rig.Texts(texts); }),
        [&rig] {
          for (const char* text : {"clear", "sustain 1", "61 0"})
            rig.Send(text);
        },
        [&rig] {
          rig.out.Add(rig.obj.Pedal() ? "down" : "up");
          rig.Send("60 0");
          rig.out.Add("|");
          rig.Send("flush");
        });
  }

  TEST_CASE("poly: notes and stops that meet all go through (#1702)") {
    NoteRig<YSE::PATCHER::mPoly> rig("npvo");
    rig.obj.SetParams("3");
    Meet(
        rig.out, "poly",
        Table({{"60 100"}, {"60 100", "60 0"}, {"62 0"}, {"stop"}},
              {{"64 0"}, {"65 90"}, {"65 90", "66 80"}, {"63 0"}, {"stop"}},
              [&rig](const auto& texts) { return rig.Texts(texts); }),
        [&rig] {
          for (const char* text : {"stop", "62 80", "64 80"})
            rig.Send(text);
        },
        [&rig] {
          rig.out.Add("|");
          rig.Send("stop");
        });
  }

  TEST_CASE("midiflush: messages and bangs that meet all go through (#1702)") {
    NoteRig<YSE::PATCHER::mMidiFlush> rig("m");
    Meet(
        rig.out, "midiflush",
        Table({{"144 60 100"}, {"144 60 100", "128 60 0"}, {"144 62 0"}, {"bang"}},
              {{"129 64 0"}, {"145 65 90"}, {"\x81@\x01"}, {"bang"}, {"176 1 2 144 62 0"}},
              [&rig](const auto& texts) { return rig.Texts(texts); }),
        [&rig] {
          for (const char* text : {"bang", "144 62 80", "145 64 80"})
            rig.Send(text);
        },
        [&rig] {
          rig.out.Add("|");
          rig.Send("bang");
        });
  }

  TEST_CASE("~poly: what is for a voice goes through when two messages meet (#1702)") {
    PolyRig rig;
    const auto steps = [&rig](const std::vector<std::string>& texts) {
      Steps all;
      for (const std::string& text : texts)
        all.push_back(rig.Text(text));
      return all;
    };
    Meet(
        rig.out, "~poly",
        Table({{"midinote 60 100"},
               {"midinote 60 100", "midinote 60 0"},
               {"midinote 62 0"},
               {"midievent 145 60 100", "midievent 129 60 0"},
               {"allnotesoff"}},
              {{"midinote 64 0"},
               {"midievent 128 64 0"},
               {"midinote 65 90"},
               {"allnotesoff"},
               {"setvalue 2 5"},
               {"list 1 2"},
               {"steal 1", "midinote 65 90", "midinote 66 90"}},
              steps),
        [&rig] {
          rig.Reset();
          for (const char* text : {"midinote 62 80", "midievent 144 64 80"})
            rig.Send(text);
        },
        [&rig] {
          rig.out.Add("|");
          rig.Send("allnotesoff");
        });
  }

  TEST_CASE("borax: notes, resets and readings that meet are all counted (#1704)") {
    NoteRig<YSE::PATCHER::mBorax> rig("sonpvf d"); // no milliseconds
    const auto reset = [&rig] { rig.obj.GetInlet(2)->SetBang(YSE::T_GUI); };
    const auto steps = [&](const std::vector<std::string>& texts) {
      Steps all;
      for (const std::string& text : texts)
        all.push_back(text == "bang" ? std::function<void()>(reset) : rig.Text(text));
      return all;
    };
    for (const int velocity : {0, 90}) {
      CAPTURE(velocity);
      Meet(
          rig.out, "borax",
          Table({{"62"}, {"62", "63"}, {"bang"}}, {{"64"}, {"64", "65"}, {"bang"}, {"delta"}},
                steps),
          [&] {
            reset();
            for (const char* text : {"62 80", "63 80", "64 80", "65 80"})
              rig.Send(text);
            rig.obj.GetInlet(1)->SetInt(velocity, YSE::T_GUI);
          },
          [&] {
            rig.out.Add("|");
            reset();
          });
    }
    // Each with a velocity of its own (#1705).
    Meet(
        rig.out, "borax, pairs",
        Table({{"60 100"}, {"60 100", "60 0"}, {"62 0"}, {"bang"}},
              {{"64 0"}, {"65 90"}, {"65 90", "65 0"}, {"bang"}}, steps),
        [&] {
          reset();
          for (const char* text : {"62 80", "64 80"})
            rig.Send(text);
        },
        [&] {
          rig.out.Add("|");
          reset();
        });
  }

  TEST_CASE("midiparse, mpeparse: bytes that meet are all read (#1704)") {
    const std::vector<std::vector<std::string>> one{
        {"144 60 100"}, {"144 60 100", "60 0"}, {"144 60 100 62 0"}, {"144", "60", "100"}};
    const std::vector<std::vector<std::string>> two{
        {"128 62 0"}, {"145 65 90", "65 0"},        {"176 74 1"},
        {"248"},      {"240 1 2 247", "145 65 90"}, {"192 5"}};
    const auto before = [](auto& rig) { return [&rig] { rig.Send("144 62 80"); }; };
    // Which status the bytes that follow are read with is of the order too.
    const auto after = [](auto& rig) {
      return [&rig] {
        rig.out.Add("|");
        rig.Send("61 0");
      };
    };
    {
      NoteRig<YSE::PATCHER::mMidiParse> rig("nycgabhr");
      Meet(rig.out, "midiparse",
           Table(one, two, [&rig](const auto& texts) { return rig.Texts(texts); }), before(rig),
           after(rig));
    }
    {
      NoteRig<YSE::PATCHER::mMpeParse> rig("nbalhem");
      Meet(rig.out, "mpeparse",
           Table(one, two, [&rig](const auto& texts) { return rig.Texts(texts); }), before(rig),
           after(rig));
    }
  }

  TEST_CASE("midiformat, mpeformat: every message is sent when two meet (#1704)") {
    // `channel` is the inlet of the channel, and `others` are those that take one number.
    const auto run = [](auto& rig, const char* what, int channel, const std::vector<int>& others) {
      const auto number = [&rig](int value, int inlet) {
        return [&rig, value, inlet] { rig.obj.GetInlet(inlet)->SetInt(value, YSE::T_GUI); };
      };
      std::vector<Meeting> meetings{
          {"note-off, note-on", {rig.Text("62 0")}, {rig.Text("64 100")}},
          {"note-off, note-off", {rig.Text("62 0")}, {rig.Text("64 0")}},
          {"two notes", rig.Texts({"62 100", "62 0"}), rig.Texts({"64 100", "64 0"})},
          {"note-off, channel", {rig.Text("62 0")}, {number(3, channel)}}};
      for (const int inlet : others)
        meetings.push_back(
            {"note-off, inlet " + std::to_string(inlet), {rig.Text("62 0")}, {number(5, inlet)}});
      if (rig.obj.NumInputs() > 7) {
        const auto raw = [&rig](const std::string& text) {
          return [&rig, text] { rig.obj.GetInlet(7)->SetList(text, YSE::T_GUI); };
        };
        meetings.push_back({"note-off, raw", {rig.Text("62 0")}, {raw("128 64 0")}});
        meetings.push_back({"raw, raw", {raw("240 1 2 3 4 5 6 247")}, {raw("128 64 0")}});
      }
      Meet(rig.out, what, meetings, number(1, channel), [&rig] {
        rig.out.Add("|");
        rig.Send("61 0"); // on the channel that is left
      });
    };
    {
      NoteRig<YSE::PATCHER::mMidiFormat> rig("m");
      run(rig, "midiformat", 6, {0, 1, 2, 3, 4, 5, 7});
    }
    {
      NoteRig<YSE::PATCHER::mMpeFormat> rig("m");
      run(rig, "mpeformat", 4, {0, 1, 2, 3});
    }
  }

  // ─── more messages than can wait ──────────────────────────────────────────
  //
  // The thread that has the object is held up in the middle of a send, and another one goes on.

  TEST_CASE("flush: every note-off goes through, also when the queue is full (#1702)") {
    NoteRig<YSE::PATCHER::mFlush> rig("pv");
    for (const bool bang : {false, true}) {
      const std::uint64_t dropped = rig.obj.Dropped();
      During(rig.out, rig.Text("60 100"), [&] {
        for (int note = 0; note < 300; note++) {
          const std::string pitch = std::to_string(note % 60);
          rig.Send(pitch + " 90");
          if (!bang) rig.Send(pitch + " 0");
        }
        if (bang) rig.Send("bang");
      });
      const std::string log = rig.out.Take();
      CHECK(rig.obj.Dropped() > dropped); // note-ons
      // With the bang every note of the other thread, and the first one too.
      const std::set<std::string> left = Sounding(log, 'p');
      CHECK(left == (bang ? std::set<std::string>{} : std::set<std::string>{"p60"}));
      CHECK(rig.obj.Held() == static_cast<int>(left.size()));
      rig.Send("bang");
      rig.out.Take();
    }
    // And it goes on as ever.
    rig.Send("60 100");
    rig.Send("60 0");
    CHECK(rig.out.Take() == "v100 p60 v0 p60 ");
  }

  TEST_CASE("sustain: every note-off goes through, also when the queue is full (#1702)") {
    NoteRig<YSE::PATCHER::mSustain> rig("pv");
    for (const bool lift : {false, true}) {
      rig.Send("sustain 1");
      During(rig.out, rig.Text("60 100"), [&] {
        for (int note = 0; note < 300; note++) {
          const std::string pitch = std::to_string(note % 60);
          rig.Send(pitch + " 90");
          rig.Send(pitch + " 0");
        }
        if (lift) rig.Send("sustain 0");
      });
      CHECK(rig.obj.Pedal() == !lift);
      if (!lift) rig.Send("flush");
      CHECK(Sounding(rig.out.Take(), 'p') == std::set<std::string>{"p60"});
      CHECK(rig.obj.Held() == 0);
    }
  }

  TEST_CASE("sustain: the pedal ends where it went last, also when the queue is full (#1702)") {
    NoteRig<YSE::PATCHER::mSustain> rig("pv");
    rig.Send("sustain 1");
    rig.Send("50 0");
    During(rig.out, rig.Text("60 100"), [&] {
      for (int note = 0; note < 300; note++)
        rig.Send("61 90");
      rig.Send("sustain 0");
      rig.Send("sustain 1");
    });
    CHECK(rig.obj.Pedal());
    CHECK(rig.obj.Held() == 0); // the pedal was up in between
  }

  TEST_CASE("poly: every note-off goes through, also when the queue is full (#1702)") {
    NoteRig<YSE::PATCHER::mPoly> rig("npvo");
    rig.obj.SetParams("8 1");
    for (const bool stop : {false, true}) {
      During(rig.out, rig.Text("60 100"), [&] {
        for (int note = 0; note < 300; note++) {
          const std::string pitch = std::to_string(note % 60);
          rig.Send(pitch + " 90");
          if (!stop) rig.Send(pitch + " 0");
        }
        if (stop) rig.Send("stop");
      });
      CHECK(rig.obj.Dropped() > 0);
      CHECK(rig.obj.Held() == (stop ? 0 : 1));
      const std::set<std::string> left = Sounding(rig.out.Take(), 'n');
      CHECK(static_cast<int>(left.size()) == rig.obj.Held());
      rig.Send("stop");
      rig.out.Take();
    }
    // Outside the MIDI range there is nothing to count a note-off with: every voice stops.
    During(rig.out, rig.Text("60 100"), [&] {
      rig.Send("200 90");
      for (int note = 0; note < 300; note++)
        rig.Send("61 90");
      rig.Send("200 0");
    });
    CHECK(rig.obj.Held() == 0);
  }

  TEST_CASE("midiflush: no note hangs when the queue is full (#1702)") {
    NoteRig<YSE::PATCHER::mMidiFlush> rig("m");
    During(rig.out, rig.Text("144 60 100"), [&] {
      for (int note = 0; note < 300; note++) {
        const std::string pitch = std::to_string(note % 60);
        rig.Send("144 " + pitch + " 90");
        rig.Send("128 " + pitch + " 0");
      }
    });
    CHECK(rig.obj.Dropped() > 0);
    CHECK(rig.obj.Held() == 0);

    // What cannot end a note only gets lost.
    rig.Send("144 60 100");
    During(rig.out, rig.Text("144 61 100"), [&] {
      for (int message = 0; message < 300; message++)
        rig.Send("176 1 2");
    });
    CHECK(rig.obj.Held() == 2);
  }

  TEST_CASE("~poly: every note-off goes through, also when the queue is full (#1702)") {
    PolyRig rig;
    for (const char* off : {"midinote", "midievent", "allnotesoff"}) {
      CAPTURE(off);
      const std::string word(off);
      rig.Reset();
      During(rig.out, rig.Text("midinote 100 100"), [&] {
        rig.Send("midinote 60 90");
        rig.Send("midievent 145 61 90");
        for (int message = 0; message < 200; message++)
          rig.Send("setvalue 0 5");
        if (word == "midinote") {
          rig.Send("midinote 60 0");
          rig.Send("midinote 61 0");
        } else if (word == "midievent") {
          rig.Send("midievent 129 60 0");
          rig.Send("midievent 129 61 0");
        } else {
          rig.Send(word);
        }
      });
      CHECK(rig.Dropped() > 0);
      const std::string log = rig.out.Take();
      // Each ends the way it began: a pair for the .in, and bytes for the .polymidiin.
      CHECK(log.find("m(60 90)") != std::string::npos);
      CHECK(log.find("m(60 0)") != std::string::npos);
      CHECK(log.find("m(145 61 90)") != std::string::npos);
      CHECK(log.find("m(129 61 0)") != std::string::npos);
      CHECK((log.find("m(100 0)") != std::string::npos) == (word == "allnotesoff"));
      rig.out.Take();
      rig.Send("allnotesoff");
      CHECK(rig.out.Take() == (word == "allnotesoff" ? "" : "v1 m(100 0) "));
    }

    // The last `steal` counts, also when it finds the queue full.
    rig.Reset();
    During(rig.out, rig.Text("midinote 100 100"), [&] {
      for (int message = 0; message < 200; message++)
        rig.Send("setvalue 0 5");
      rig.Send("steal 1");
    });
    for (const char* text : {"midinote 70 90", "midinote 71 90"})
      rig.Send(text);
    rig.out.Take();
    rig.Send("midinote 72 90");
    CHECK(rig.out.Take() == "v1 m(72 90) ");
  }

  TEST_CASE("borax: every note-off is counted, also when the queue is full (#1704)") {
    NoteRig<YSE::PATCHER::mBorax> rig("sonpvf d");
    for (const bool reset : {false, true}) {
      CAPTURE(reset);
      const std::uint64_t dropped = rig.obj.Dropped();
      During(rig.out, rig.Text("60 100"), [&] {
        for (int note = 0; note < 300; note++) {
          const std::string pitch = std::to_string(note % 60);
          rig.Send(pitch + " 90");
          if (!reset) rig.Send(pitch + " 0");
        }
        if (reset) rig.obj.GetInlet(2)->SetBang(YSE::T_GUI);
      });
      CHECK(rig.obj.Dropped() > dropped); // note-ons
      const std::set<std::string> left = Sounding(rig.out.Take(), 'p');
      CHECK(left == (reset ? std::set<std::string>{} : std::set<std::string>{"p60"}));
      CHECK(rig.obj.Poly() == static_cast<int>(left.size()));
      CHECK((rig.obj.NoteCount() == 0u) == reset);
      rig.obj.GetInlet(2)->SetBang(YSE::T_GUI);
      rig.out.Take();
    }

    // Outside the MIDI range there is nothing to count a note-off with: the notes there end.
    During(rig.out, rig.Text("60 100"), [&] {
      rig.Send("-1 90");
      rig.Send("200 90");
      for (int note = 0; note < 200; note++)
        rig.Send("61 90");
      rig.Send("200 0");
    });
    const std::set<std::string> left = Sounding(rig.out.Take(), 'p');
    CHECK(left == std::set<std::string>{"p60", "p61"});
    CHECK(rig.obj.NoteOffCount() == 2u);
  }

  TEST_CASE("borax: a note that waited is measured from when it came in (#1704)") {
    NoteRig<YSE::PATCHER::mBorax> rig("sonpvf d");
    During(rig.out, rig.Text("60 100"), [&] {
      rig.Send("61 90");
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      rig.Send("61 0");
    });
    CHECK(rig.obj.NoteOffCount() == 1u);
    CHECK(rig.obj.LastDurationMs() > 15.0);
  }

  TEST_CASE_TEMPLATE("midi parsers: no note hangs when the queue is full (#1704)", Parser,
                     YSE::PATCHER::mMidiParse, YSE::PATCHER::mMpeParse) {
    // What sounds behind it.
    YSE::PATCHER::mFlush heard;
    NoteRig<Parser> rig("n");
    TestHelpers::Wire(rig.obj, 0, heard, 0);

    During(rig.out, rig.Text("144 60 100"), [&] {
      for (int note = 0; note < 300; note++) {
        const std::string pitch = std::to_string(note % 60);
        rig.Send("145 " + pitch + " 90");
        rig.Send("129 " + pitch + " 0");
      }
    });
    CHECK(rig.obj.Dropped() > 0);
    CHECK(heard.Held() == 0);

    // The same as bytes, with a running status.
    During(rig.out, rig.Text("144 60 100"), [&] {
      rig.Bytes({145});
      for (int note = 0; note < 300; note++)
        rig.Bytes({note % 60, 90, note % 60, 0});
    });
    CHECK(heard.Held() == 0);

    // What cannot end a note only gets lost.
    std::uint64_t dropped = rig.obj.Dropped();
    During(rig.out, rig.Text("144 60 100"), [&] {
      for (int message = 0; message < 300; message++)
        rig.Send(message % 2 == 0 ? "176 1 2" : "248");
    });
    CHECK(rig.obj.Dropped() > dropped);
    CHECK(heard.Held() == 1);

    // A list that is longer than what can wait.
    std::string list;
    for (int message = 0; message < 100; message++)
      list += "176 1 2 ";
    dropped = rig.obj.Dropped();
    During(rig.out, rig.Text("144 61 100"), rig.Text(list));
    CHECK(rig.obj.Dropped() == dropped + 1);
    CHECK(heard.Held() == 2);
    During(rig.out, rig.Text("144 62 100"), rig.Text(list + "128 60 0"));
    CHECK(rig.obj.Dropped() == dropped + 2);
    CHECK(heard.Held() == 0);

    // And it goes on as ever.
    rig.out.Take();
    rig.Send("144 60 100 60 0");
    CHECK(rig.out.Take() == "n(60 100) n(60 0) ");
  }

  TEST_CASE_TEMPLATE("midi parsers: bytes are read for what they are after some were lost (#1704)",
                     Parser, YSE::PATCHER::mMidiParse, YSE::PATCHER::mMpeParse) {
    using Lists = std::vector<std::vector<int>>;
    const Lists full(64, std::vector<int>{176, 74, 2}); // as many as can wait
    struct Case {
      const char* what;
      Lists lost;
      std::vector<int> after;
    };
    const std::vector<Case> cases{
        {"nothing", {}, {75, 9, 1}},
        {"a status", {{145}}, {60, 90, 60, 0}},
        {"half of a pair", {{145}, {60}}, {90, 60, 0}},
        {"half of a pair, twice", {{145}, {60}, {90}, {61}}, {80, 61, 0}},
        {"a pair", {{145}, {60, 90}}, {60, 0}},
        {"data bytes", {{74}, {5}, {74}}, {6, 74, 7}},
        {"data bytes of a program change", {{193}, {5}}, {6, 7}},
        {"the last pair of a status", {{145, 60, 90}, {146, 61, 90, 61}}, {0, 62, 90}},
        {"a clock in a pair", {{145, 60}, {248}, {250}}, {90, 60, 0}},
        {"a dump", {{240, 1, 2, 247}, {146}}, {61, 90}},
        {"a song position", {{242}, {1}, {2}}, {60, 90, 145, 60, 90}},
        {"no status any more", {{145, 60, 90}, {246}}, {60, 90, 145, 60, 90}}};
    for (const Case& c : cases) {
      // A byte that has come in before: a pair that is under way.
      for (const bool half : {false, true}) {
        CAPTURE(c.what);
        CAPTURE(half);
        NoteRig<Parser> rig("nabcdef");
        NoteRig<Parser> whole("nabcdef"); // that loses nothing
        During(rig.out, rig.Text("144 1 100"), [&] {
          Lists lists(full);
          if (half) lists.back() = {176, 74};
          for (const auto& list : lists)
            rig.Send(ListOf(list));
          for (const auto& list : c.lost)
            rig.Send(ListOf(list));
        });
        CHECK(rig.obj.Dropped() == c.lost.size());
        for (const auto& list : full)
          whole.Send(ListOf(list));
        if (half) whole.Send("176 74");
        for (const auto& list : c.lost)
          whole.Send(ListOf(list));
        rig.out.Take();
        whole.out.Take();
        rig.Bytes(c.after);
        whole.Bytes(c.after);
        CHECK(rig.out.Take() == whole.out.Take());
      }
    }
  }

  TEST_CASE("midiparse: a dump that lost bytes ends (#1704)") {
    NoteRig<YSE::PATCHER::mMidiParse> rig("nycgabhr");
    rig.Send("240 1 2");
    During(rig.out, rig.Text("248"), [&] {
      for (int byte = 0; byte < 200; byte++)
        rig.Bytes({3});
    });
    rig.out.Take();
    rig.Send("4 5 247");
    CHECK(rig.out.Take() == "r(247) ");
    rig.Send("144 60 100");
    CHECK(rig.out.Take() == "h1 n(60 100) ");
  }

  TEST_CASE("midiparse: bytes that come in while the lost ones are made up for (#1704)") {
    NoteRig<YSE::PATCHER::mMidiParse> rig("n");
    rig.Send("144 1 100");
    rig.out.Take();
    rig.out.onAdd = [&rig](const std::string& what) {
      const auto elsewhere = [&rig](const std::vector<int>& bytes) {
        std::thread([&] { rig.Bytes(bytes); }).join();
      };
      if (what == "n(2 100)") {
        elsewhere(std::vector<int>(64, 248)); // as many as can wait
        elsewhere({145, 60});
      }
      // The first of the notes that end because of that.
      if (what == "n(1 0)") elsewhere({90});
    };
    rig.Send("144 2 100");
    rig.out.onAdd = nullptr;
    CHECK(rig.out.Take() == "n(2 100) n(1 0) n(2 0) ");
    rig.Bytes({61, 80});
    CHECK(rig.out.Take() == "n(61 80) ");
  }

  TEST_CASE("midi parsers: what was lost waits for what is in the queue (#1704)") {
    YSE::PATCHER::byteTurns turns(2);
    YSE::PATCHER::lostBytes lost;
    CHECK_FALSE(lost.Any());
    CHECK(lost.Take(turns).Empty());

    YSE::PATCHER::byteGap gap;
    gap.Add(146);
    gap.Add(60);
    REQUIRE(turns.Push(YSE::PATCHER::midiBytes()));
    lost.Add(gap);
    CHECK(lost.Take(turns).Empty());
    CHECK(lost.Any());
    CHECK(turns.Owing());

    YSE::PATCHER::byteTurns empty(2);
    const YSE::PATCHER::byteGap taken = lost.Take(empty);
    CHECK(taken.status == 146);
    CHECK(taken.last == 60);
    CHECK(taken.odd);
    CHECK_FALSE(lost.Any());
  }

  TEST_CASE("midiparse: a stream stays in step however often the queue is full (#1704)") {
    // Whatever the other thread sends takes a while, so the notes of this one find the object
    // busy and the queue full at every moment of a pair.
    NoteRig<YSE::PATCHER::mMidiParse> rig("n      r");
    std::atomic<int> wrong{0};
    rig.out.onAdd = [&wrong, here = std::this_thread::get_id()](const std::string& what) {
      if (std::this_thread::get_id() != here) {
        // No sleep: that takes milliseconds on Windows.
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(20);
        while (std::chrono::steady_clock::now() < until)
          std::this_thread::yield();
      }
      if (what[0] == 'r') return;
      int pitch = -1;
      int velocity = -1;
      char open = 0;
      std::istringstream(what.substr(1)) >> open >> pitch >> velocity;
      // Pitches are below 60, and the velocity is 100 or 0.
      if (pitch < 1 || pitch >= 60 || (velocity != 100 && velocity != 0)) wrong++;
    };
    YSE::PATCHER::mFlush heard;
    TestHelpers::Wire(rig.obj, 0, heard, 0);
    TestHelpers::Together together([&rig] {
      for (int clock = 0; clock < 10; clock++)
        rig.Send("248");
    });
    rig.Send("145");
    for (int round = 0; round < 200; round++) {
      together(round % 64, [&rig] {
        for (int note = 0; note < 100; note++)
          rig.Bytes({1 + (note % 59), 100, 1 + (note % 59), 0});
      });
      if (heard.Held() != 0) wrong++;
    }
    CHECK(rig.obj.Dropped() > 0);
    CHECK(wrong == 0);
    rig.out.onAdd = nullptr;
    rig.out.Take();
    rig.Bytes({60, 100});
    CHECK(rig.out.Take() == "n(60 100) ");
  }

  TEST_CASE("midiformat: nothing is lost, however many messages come in (#1704)") {
    NoteRig<YSE::PATCHER::mMidiFormat> rig("m");
    During(rig.out, rig.Text("60 100"), [&] {
      for (int note = 0; note < 300; note++) {
        rig.Send("61 0");
        rig.obj.GetInlet(7)->SetList("128 1 2 3 4 5 6 7", YSE::T_GUI);
      }
    });
    std::string expected;
    for (int note = 0; note < 300; note++)
      expected += "m(144 61 0) m(128 1 2 3 4 5 6 7) ";
    CHECK(rig.out.Take() == expected + "m(144 60 100) ");
    CHECK(rig.obj.Dropped() == 0);
  }

  // ─── in a patch ───────────────────────────────────────────────────────────

  TEST_CASE("midi objects: two threads that play through one patch leave no note (#1704)") {
    struct Pair {
      const char* format;
      const char* parse;
    };
    for (const Pair& type : {Pair{YSE::OBJ::M_FORMAT, YSE::OBJ::M_PARSE},
                             Pair{YSE::OBJ::M_MPEFORMAT, YSE::OBJ::M_MPEPARSE}}) {
      CAPTURE(type.parse);
      patcherImplementation patcher(1, nullptr);
      YSE::pHandle* format = patcher.CreateObject(type.format, "");
      YSE::pHandle* parse = patcher.CreateObject(type.parse, "");
      YSE::pHandle* flush = patcher.CreateObject(YSE::OBJ::M_FLUSH, "");
      YSE::pHandle* borax = patcher.CreateObject(YSE::OBJ::M_BORAX, "");
      patcher.Connect(format, 0, parse, 0);
      patcher.Connect(parse, 0, flush, 0);
      patcher.Connect(parse, 0, borax, 0);
      const auto play = [format](int lowest) {
        for (int note = 0; note < 3000; note++) {
          const std::string pitch = std::to_string(lowest + (note % 50));
          format->SetListData(0, pitch + " 100");
          format->SetListData(0, pitch + " 0");
        }
      };
      std::thread other(play, 0);
      play(50);
      other.join();
      const auto* heard =
          static_cast<YSE::PATCHER::mFlush*>(patcher.GetObjectFromID(flush->GetID()));
      const auto* counted =
          static_cast<YSE::PATCHER::mBorax*>(patcher.GetObjectFromID(borax->GetID()));
      CHECK(heard->Held() == 0);
      CHECK(counted->Poly() == 0);
      CHECK(counted->NoteCount() > 1000u);
      CHECK(counted->NoteOffCount() == counted->NoteCount());
    }
  }

  // ─── what comes back from an outlet ───────────────────────────────────────

  TEST_CASE("midi parsers, midiformat: an outlet wired back into the inlet is refused (#1704)") {
    {
      NoteRig<YSE::PATCHER::mMidiParse> rig("n");
      TestHelpers::Wire(rig.obj, 0, rig.obj, 0);
      rig.Send("144 60 100 60 0");
      CHECK(rig.out.Take() == "n(60 100) n(60 0) ");
      CHECK(rig.obj.Dropped() == 2);
    }
    {
      NoteRig<YSE::PATCHER::mMpeParse> rig("n");
      TestHelpers::Wire(rig.obj, 0, rig.obj, 0);
      rig.Send("144 60 100 60 0");
      CHECK(rig.out.Take() == "n(60 100) n(60 0) ");
      CHECK(rig.obj.Dropped() == 2);
    }
    // Also when it comes back by way of another one.
    NoteRig<YSE::PATCHER::mMidiFormat> rig("m");
    YSE::PATCHER::mMidiFormat between;
    TestHelpers::Wire(rig.obj, 0, between, 7);
    TestHelpers::Wire(between, 0, rig.obj, 0);
    for (int note = 0; note < 2; note++) {
      rig.Send("60 100");
      CHECK(rig.out.Take() == "m(144 60 100) ");
      CHECK(rig.obj.Dropped() == static_cast<std::uint64_t>(note + 1));
    }
    CHECK(between.Dropped() == 0);
  }

  // ─── real-time discipline ─────────────────────────────────────────────────

  TEST_CASE("midi objects: a message that finds another one allocates nothing (#1704)") {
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
        return "either_order_hold";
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
        for (int message = 0; message < 200; message++)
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
    const std::vector<std::string> pairs{"60 100", "60 0"};
    const std::vector<std::string> bytes{"144 60 100", "128 60 0", "240 1 2 3 4 5 6 7 8 247"};
    {
      YSE::PATCHER::mBorax obj;
      run(obj, "borax", pairs);
    }
    {
      YSE::PATCHER::mMidiParse obj;
      run(obj, "midiparse", bytes);
    }
    {
      YSE::PATCHER::mMpeParse obj;
      run(obj, "mpeparse", bytes);
    }
    {
      YSE::PATCHER::mMidiFormat obj;
      run(obj, "midiformat", pairs);
    }
  }

  // ─── what a message that waited keeps ─────────────────────────────────────

  TEST_CASE("flush: a message that waited is its own event, on the thread that sends it (#1702)") {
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
        return "either_order_events";
      }
      void Calculate(YSE::THREAD) override {}
      void SetMessage(const std::string&, float) override {}
      std::function<void()> onSend;
      std::vector<std::pair<std::uint64_t, YSE::THREAD>> seen;
    };
    Events out;
    YSE::PATCHER::mFlush obj;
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
