// A note that comes in over two inlets, the velocity first and then the pitch, while another
// thread sends one to the same object (issue #1705). Each pitch has to go out with the velocity
// that belongs to it: a note-off that takes the velocity of another note is a note-on, and that
// note hangs.
//
// What belongs together is one event (CurrentMessageEvent). The other thread comes in between
// the two messages here, so the notes meet for certain. A note as one list has no such moment:
// there the other thread stores velocities all the time.

#include <doctest/doctest.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/coldInt.h"
#include "patcher/inlet.h"
#include "patcher/midi/mBorax.h"
#include "patcher/midi/mFlush.h"
#include "patcher/midi/mMakeNote.h"
#include "patcher/midi/mPoly.h"
#include "patcher/midi/mStripNote.h"
#include "patcher/midi/mSustain.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"

namespace {

  using YSE::PATCHER::messageEventScope;

  // The notes that came out: "60/100" for a pitch and the velocity that its own thread sent for
  // it. Two threads can send at the same time, so the velocity is kept for each.
  struct Notes : TestHelpers::SinkBase {
    Notes() : SinkBase(false) {
      for (int i = 0; i < 2; i++)
        inputs.emplace_back(this, i == 0, i);
      inputs[0].RegisterInt([this](int pitch, int, YSE::THREAD) {
        if (Velocity() != 0) attacks++;
        if (!keep) return;
        const std::scoped_lock lock(mutex_);
        text_ += std::to_string(pitch) + "/" + std::to_string(Velocity()) + " ";
      });
      inputs[1].RegisterInt([](int velocity, int, YSE::THREAD) { Velocity() = velocity; });
    }
    const char* Type() const override {
      return "note_pairs_sink";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    std::string Take() {
      const std::scoped_lock lock(mutex_);
      return std::exchange(text_, std::string());
    }

    std::atomic<int> attacks{0}; // with another velocity than 0
    bool keep = true; // the text, not only the count

  private:
    static int& Velocity() {
      thread_local int velocity = -1;
      return velocity;
    }
    std::mutex mutex_;
    std::string text_;
  };

  // The outlets of the pitch and the velocity, and what the object does with a note.
  template <typename Object> struct Facts {
    static constexpr int PITCH = 0;
    static constexpr int VELOCITY = 1;
    static constexpr const char* END = "bang"; // ends every note
    // What comes out of 60 with velocity 0, while 60 sounds, and of 62 with 100.
    static constexpr const char* OFF = "60/0 ";
    static constexpr const char* ON = "62/100 ";
  };
  template <> struct Facts<YSE::PATCHER::mPoly> : Facts<void> {
    static constexpr int PITCH = 1;
    static constexpr int VELOCITY = 2;
    static constexpr const char* END = "stop";
  };
  template <> struct Facts<YSE::PATCHER::mBorax> : Facts<void> {
    static constexpr int PITCH = 3;
    static constexpr int VELOCITY = 4;
    static constexpr const char* END = "reset";
  };
  template <> struct Facts<YSE::PATCHER::mSustain> : Facts<void> {
    static constexpr const char* END = "clear";
  };
  template <> struct Facts<YSE::PATCHER::mStripNote> : Facts<void> {
    static constexpr const char* END = "";
    static constexpr const char* OFF = "";
  };
  // On its own it has no clock, so a note ends at once.
  template <> struct Facts<YSE::PATCHER::mMakeNote> : Facts<void> {
    static constexpr const char* END = "stop";
    static constexpr const char* ON = "62/100 62/0 ";
  };

  // The ways to spell a number.
  enum class AS { INT, FLOAT, LIST };
  constexpr AS SPELLINGS[] = {AS::INT, AS::FLOAT, AS::LIST};

  template <typename Object> struct PairRig {
    Notes out;
    Object obj;

    PairRig() {
      TestHelpers::Wire(obj, Facts<Object>::PITCH, out, 0);
      TestHelpers::Wire(obj, Facts<Object>::VELOCITY, out, 1);
    }
    void Send(int inlet, int value, AS as = AS::INT) {
      switch (as) {
      case AS::INT:
        obj.GetInlet(inlet)->SetInt(value, YSE::T_GUI);
        break;
      case AS::FLOAT:
        obj.GetInlet(inlet)->SetFloat(static_cast<float>(value), YSE::T_GUI);
        break;
      case AS::LIST:
        obj.GetInlet(inlet)->SetList(std::to_string(value), YSE::T_GUI);
        break;
      }
    }
    void List(const std::string& text) {
      obj.GetInlet(0)->SetList(text, YSE::T_GUI);
    }
    // One note over two inlets, as `.unpack` and `.notein` send it. `between` is what happens
    // after the velocity.
    void Note(int pitch, int velocity, AS as = AS::INT,
              const std::function<void()>& between = nullptr) {
      const messageEventScope event;
      Send(1, velocity, as);
      if (between) between();
      Send(0, pitch, as);
    }
    // Only 60 sounds.
    void Begin() {
      const std::string end = Facts<Object>::END;
      if (end == "bang")
        obj.GetInlet(0)->SetBang(YSE::T_GUI);
      else if (end == "reset")
        obj.GetInlet(2)->SetBang(YSE::T_GUI);
      else if (!end.empty())
        List(end);
      List("60 80");
      out.Take();
    }
  };

  void OnAnotherThread(const std::function<void()>& what) {
    std::thread(what).join();
  }

  // The notes of `text` with this pitch.
  std::string Of(const std::string& pitch, const std::string& text) {
    std::istringstream all(text);
    std::string found;
    for (std::string note; all >> note;)
      if (note.rfind(pitch + "/", 0) == 0) found += note + " ";
    return found;
  }

} // namespace

#define NOTE_OBJECTS                                                                               \
  YSE::PATCHER::mFlush, YSE::PATCHER::mSustain, YSE::PATCHER::mPoly, YSE::PATCHER::mBorax,         \
      YSE::PATCHER::mStripNote, YSE::PATCHER::mMakeNote

TEST_SUITE("patcher") {

  TEST_CASE_TEMPLATE("note pairs: a pitch keeps the velocity of its own event (#1705)", Object,
                     NOTE_OBJECTS) {
    using facts = Facts<Object>;
    const std::string off = facts::OFF;
    const std::string on = facts::ON;
    PairRig<Object> rig;
    CAPTURE(std::string(rig.obj.Type()));
    for (const AS as : SPELLINGS) {
      CAPTURE(static_cast<int>(as));
      // Only the velocity of the other note in between, and the whole of it.
      rig.Begin();
      rig.Note(60, 0, as, [&] { OnAnotherThread([&] { rig.Send(1, 100, as); }); });
      CHECK(rig.out.Take() == off);

      rig.Begin();
      rig.Note(60, 0, as, [&] { OnAnotherThread([&] { rig.Note(62, 100, as); }); });
      CHECK(rig.out.Take() == on + off);

      rig.Begin();
      rig.Note(62, 100, as, [&] { OnAnotherThread([&] { rig.Note(60, 0, as); }); });
      CHECK(rig.out.Take() == off + on);
    }
  }

  TEST_CASE_TEMPLATE("note pairs: a list keeps its own velocity (#1705)", Object, NOTE_OBJECTS) {
    PairRig<Object> rig;
    CAPTURE(std::string(rig.obj.Type()));
    rig.Begin();
    rig.out.keep = false;
    rig.out.attacks = 0;
    std::atomic<bool> stop{false};
    std::atomic<bool> runs{false};
    std::thread other([&] {
      while (!stop) {
        rig.Send(1, 100);
        runs = true;
      }
    });
    while (!runs)
      std::this_thread::yield();
    for (int note = 0; note < 50000; note++)
      rig.List("60 0");
    stop = true;
    other.join();
    CHECK(rig.out.attacks.load() == 0);
  }

  TEST_CASE_TEMPLATE("note pairs: no number of other threads takes a velocity away (#1705)", Object,
                     NOTE_OBJECTS) {
    PairRig<Object> rig;
    CAPTURE(std::string(rig.obj.Type()));
    rig.Begin();
    rig.Note(60, 0, AS::INT, [&] {
      for (int i = 0; i < 100; i++) {
        OnAnotherThread([&] {
          rig.Note(62, 100);
          rig.Note(62, 0);
        });
      }
    });
    CHECK(Of("60", rig.out.Take()) == Facts<Object>::OFF);
  }

  // messageTurns: a thread that carries out what another one left does it as part of the event
  // the message came in with, in the middle of its own. Then both threads are in that event.
  TEST_CASE_TEMPLATE("note pairs: a message carried out for another thread (#1705)", Object,
                     NOTE_OBJECTS) {
    using facts = Facts<Object>;
    const std::string off = facts::OFF;
    const std::string on = facts::ON;
    PairRig<Object> rig;
    CAPTURE(std::string(rig.obj.Type()));
    std::uint64_t others = 0;
    OnAnotherThread([&others] {
      const messageEventScope event;
      others = YSE::PATCHER::CurrentMessageEvent();
    });
    REQUIRE(others != 0);
    const auto carried = [&] {
      const YSE::PATCHER::carriedInts stored(nullptr, others); // as messageTurns does
      const messageEventScope event(others);
      rig.Send(1, 100);
      rig.Send(0, 62);
    };

    rig.Begin();
    rig.Note(60, 0, AS::INT, carried); // on this thread
    CHECK(rig.out.Take() == on + off);

    rig.Begin();
    {
      const messageEventScope event(others);
      rig.Send(1, 0);
      OnAnotherThread(carried);
      rig.Send(0, 60);
    }
    CHECK(rig.out.Take() == on + off);
  }

  TEST_CASE_TEMPLATE("note pairs: a velocity on its own is for every thread (#1705)", Object,
                     NOTE_OBJECTS) {
    const std::string on = Facts<Object>::ON;
    PairRig<Object> rig;
    CAPTURE(std::string(rig.obj.Type()));

    // A slider on one thread, and pitches on another that never sent a velocity.
    rig.Begin();
    OnAnotherThread([&] { rig.Send(1, 100); });
    rig.Send(0, 62);
    CHECK(rig.out.Take() == on);

    // A thread that did send one does not hold on to it.
    rig.Begin();
    rig.Send(1, 30);
    OnAnotherThread([&] { rig.Send(1, 100); });
    rig.Send(0, 62);
    CHECK(rig.out.Take() == on);
    CHECK(rig.obj.Velocity() == 100);

    // One velocity, and then more than one pitch.
    rig.Begin();
    {
      const messageEventScope event;
      rig.Send(1, 0);
      OnAnotherThread([&] { rig.Send(1, 100); });
      for (int pitch = 60; pitch < 63; pitch++)
        rig.Send(0, pitch);
    }
    rig.Send(0, 64); // another event
    const std::string came = rig.out.Take();
    CHECK(Of("60", came) == Facts<Object>::OFF);
    CHECK(Of("62", came).find("100") == std::string::npos);
    CHECK(Of("64", came).find("64/100") == 0);
  }

  TEST_CASE("note pairs: a velocity that goes to many objects (#1705)") {
    // More than a thread remembers. Without another thread it makes no difference.
    std::vector<std::unique_ptr<PairRig<YSE::PATCHER::mStripNote>>> rigs;
    rigs.reserve(100);
    for (int i = 0; i < 100; i++)
      rigs.push_back(std::make_unique<PairRig<YSE::PATCHER::mStripNote>>());
    for (int velocity = 100; velocity < 103; velocity++) {
      const messageEventScope event;
      for (const auto& rig : rigs)
        rig->Send(1, velocity);
      for (const auto& rig : rigs) {
        rig->Send(0, 62);
        CHECK(rig->out.Take() == "62/" + std::to_string(velocity) + " ");
      }
    }
  }

  TEST_CASE("makenote: a pitch keeps the duration of its own event (#1705)") {
    YSE::PATCHER::mMakeNote obj;
    const auto duration = [&obj](int ms) { obj.GetInlet(2)->SetInt(ms, YSE::T_GUI); };
    {
      const messageEventScope event;
      duration(500);
      OnAnotherThread([&] { duration(20); });
      CHECK(obj.Duration() == 500);
    }
    CHECK(obj.Duration() == 20);
  }

  TEST_CASE("note pairs: two threads that play one object leave no note (#1705)") {
    struct Outlets {
      const char* type;
      int pitch;
      int velocity;
    };
    for (const Outlets& object :
         {Outlets{YSE::OBJ::M_FLUSH, 0, 1}, Outlets{YSE::OBJ::M_SUSTAIN, 0, 1},
          Outlets{YSE::OBJ::M_POLY, 1, 2}, Outlets{YSE::OBJ::M_BORAX, 3, 4}}) {
      CAPTURE(std::string(object.type));
      YSE::PATCHER::patcherImplementation patcher(1, nullptr);
      YSE::pHandle* notes = patcher.CreateObject(object.type, "");
      YSE::pHandle* heard = patcher.CreateObject(YSE::OBJ::M_FLUSH, "");
      YSE::pHandle* count = patcher.CreateObject(YSE::OBJ::M_BORAX, "");
      for (YSE::pHandle* to : {heard, count}) {
        patcher.Connect(notes, object.velocity, to, 1);
        patcher.Connect(notes, object.pitch, to, 0);
      }
      const auto play = [&patcher, notes](int lowest) {
        YSE::pHandle* unpack = patcher.CreateObject(YSE::OBJ::G_UNPACK, "0 0");
        patcher.Connect(unpack, 0, notes, 0);
        patcher.Connect(unpack, 1, notes, 1);
        return [unpack, lowest] {
          for (int note = 0; note < 10000; note++) {
            const std::string pitch = std::to_string(lowest + (note % 50));
            unpack->SetListData(0, pitch + " 100");
            unpack->SetListData(0, pitch + " 0");
          }
        };
      };
      const std::function<void()> low = play(0);
      const std::function<void()> high = play(50);
      std::thread other(low);
      high();
      other.join();
      CHECK(static_cast<YSE::PATCHER::mFlush*>(patcher.GetObjectFromID(heard->GetID()))->Held() ==
            0);
      const auto* counted =
          static_cast<YSE::PATCHER::mBorax*>(patcher.GetObjectFromID(count->GetID()));
      CHECK(counted->NoteCount() > 10000u);
      CHECK(counted->NoteOffCount() == counted->NoteCount());
    }
  }

  TEST_CASE_TEMPLATE("note pairs: a note over two inlets allocates nothing (#1705)", Object,
                     NOTE_OBJECTS) {
    if (!TestHelpers::probeCountsAllocations()) return;
    PairRig<Object> rig;
    CAPTURE(std::string(rig.obj.Type()));
    rig.out.keep = false;
    int allocations = -1;
    OnAnotherThread([&] {
      const TestHelpers::ProbeScope probe;
      for (int note = 0; note < 100; note++) {
        rig.Note(60, 100);
        rig.Note(60, 0);
      }
      allocations = TestHelpers::g_alloc_count.load();
    });
    CHECK(allocations == 0);
  }

} // TEST_SUITE
