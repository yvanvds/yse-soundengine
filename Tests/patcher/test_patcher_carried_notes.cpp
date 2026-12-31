// A note that another thread carries out (issues #1705 and #1708). A message that meets another
// one in an object waits, and the thread that is busy there sends it on after its own
// (messageTurns, textTurns). But a pitch plays with the velocity that its own thread stored
// (coldInt). So what that thread stored has to come along, and nothing of the thread that is busy
// may take its place, or the other way round. A note-off with the velocity of another note hangs.
//
// Everything here goes through a real patch, on two threads.

#include <doctest/doctest.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/coldInt.h"
#include "patcher/inlet.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using YSE::PATCHER::patcherImplementation;

  // The notes that came out: "60/100" for a pitch and its velocity. Two threads can send at the
  // same time, so the velocity is kept for each.
  struct Notes : TestHelpers::SinkBase {
    Notes() : SinkBase(false) {
      for (int i = 0; i < 3; i++)
        inputs.emplace_back(this, i == 0, i);
      inputs[0].RegisterInt([this](int pitch, int, YSE::THREAD) { Add(pitch, Velocity()); });
      inputs[1].RegisterInt([](int velocity, int, YSE::THREAD) { Velocity() = velocity; });
      // The message of a sender.
      inputs[2].RegisterList([this](const std::string& message, int, YSE::THREAD) {
        if (message.size() == 3) Add(message[1], message[2]);
      });
    }
    const char* Type() const override {
      return "carried_notes_sink";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    void Add(int pitch, int velocity) {
      if (keep) {
        const std::scoped_lock lock(mutex_);
        text_ += std::to_string(pitch) + "/" + std::to_string(velocity) + " ";
      }
      if (onNote) onNote();
    }
    std::string Take() {
      const std::scoped_lock lock(mutex_);
      return std::exchange(text_, std::string());
    }

    bool keep = true;
    std::function<void()> onNote; // while the object that plays is still sending

  private:
    static int& Velocity() {
      thread_local int velocity = -1;
      return velocity;
    }
    std::mutex mutex_;
    std::string text_;
  };

  // Tells that a number came by.
  struct Tap : TestHelpers::SinkBase {
    Tap() : SinkBase(false) {
      inputs.emplace_back(this, false, 0);
      inputs.back().RegisterInt([this](int, int, YSE::THREAD) {
        if (onNumber) onNumber();
      });
    }
    const char* Type() const override {
      return "carried_notes_tap";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}
    std::function<void()> onNumber;
  };

  // An object that takes a note over two inlets.
  struct Target {
    const char* type;
    const char* args;
    int pitch; // its outlets
    int velocity; // -1 when it sends one message
    const char* clear; // ends every note
  };
  const std::vector<Target> TARGETS{
      {YSE::OBJ::M_FLUSH, "", 0, 1, "clear"},
      {YSE::OBJ::M_SUSTAIN, "", 0, 1, "clear"},
      {YSE::OBJ::M_MAKENOTE, "", 0, 1, "stop"},
      {YSE::OBJ::M_NOTEON, "0", 0, -1, ""},
  };

  // A patch that ends in one of these objects, and hears what comes out of it.
  struct Patch {
    Notes out; // before the patcher: these outlive it
    Tap stored;
    YSE::pHandle outHandle{&out};
    YSE::pHandle storedHandle{&stored};
    patcherImplementation patcher{1, nullptr};
    YSE::pHandle* target;
    std::string clear;

    explicit Patch(const Target& what) : target(Make(what.type, what.args)), clear(what.clear) {
      if (what.velocity < 0) {
        patcher.Connect(target, what.pitch, &outHandle, 2);
        return;
      }
      patcher.Connect(target, what.velocity, &outHandle, 1);
      patcher.Connect(target, what.pitch, &outHandle, 0);
    }
    YSE::pHandle* Make(const char* type, const std::string& args) {
      YSE::pHandle* const made = patcher.CreateObject(type, args);
      REQUIRE(made != nullptr);
      return made;
    }
    // What came out. After it no note sounds.
    std::string Take() {
      std::string came = out.Take();
      if (!clear.empty()) target->SetListData(0, clear);
      out.Take();
      return came;
    }
    // An .unpack from `pitch` on, for a note as a list: straight into both inlets.
    YSE::pHandle* Unpack(const std::string& args, int pitch) {
      YSE::pHandle* const unpack = Make(YSE::OBJ::G_UNPACK, args);
      patcher.Connect(unpack, pitch + 1, target, 1);
      patcher.Connect(unpack, pitch, target, 0);
      return unpack;
    }
    // One for a note of which the pitch goes through `middle` first.
    YSE::pHandle* Around(YSE::pHandle* middle) {
      YSE::pHandle* const unpack = Make(YSE::OBJ::G_UNPACK, "0 0");
      patcher.Connect(unpack, 1, target, 1);
      patcher.Connect(unpack, 1, &storedHandle, 0);
      patcher.Connect(unpack, 0, middle, 0);
      return unpack;
    }
  };

  using YSE::PATCHER::carriedInts;
  using YSE::PATCHER::waitingInts;

  // What comes before the .unpack that both threads send to.
  struct Front {
    const char* name;
    std::function<YSE::pHandle*(Patch&)> make;
  };
  std::vector<Front> Fronts() {
    const auto before = [](const char* type, const char* args, const char* unpack, int pitch) {
      return [=](Patch& patch) {
        YSE::pHandle* const front = patch.Make(type, args);
        patch.patcher.Connect(front, 0, patch.Unpack(unpack, pitch), 0);
        return front;
      };
    };
    return {
        {".unpack", [](Patch& patch) { return patch.Unpack("0 0", 0); }},
        {".prepend", before(YSE::OBJ::G_PREPEND, "note", "s 0 0", 1)},
        {".sprintf", before(YSE::OBJ::G_SPRINTF, "%ld %ld", "0 0", 0)},
        {".pack", before(YSE::OBJ::G_PACK, "0 0", "0 0", 0)},
        {".zl", before(YSE::OBJ::G_ZL, "reg", "0 0", 0)},
    };
  }

  // Objects that a pitch passes on its way, and in which it can meet another one.
  struct Middle {
    const char* type;
    const char* args;
  };
  const std::vector<Middle> MIDDLES{
      {YSE::OBJ::G_ITER, ""},
      {YSE::OBJ::G_UNPACK, "0"},
      {YSE::OBJ::G_ZL, "reg"},
  };

  void Until(const std::atomic<bool>& what) {
    while (!what)
      std::this_thread::yield();
  }

  // `waits` is played by this thread and `busy` by another one, over two inlets each. The other
  // one stores its velocity after this one did, and is then held up while it sends its pitch, so
  // that the pitch of this one has to wait for it.
  std::string PitchWaits(Patch& patch, YSE::pHandle* waits, const std::string& note,
                         YSE::pHandle* busy, const std::string& others) {
    std::atomic<bool> sends{false};
    std::atomic<bool> left{false};
    std::thread other;
    const std::thread::id here = std::this_thread::get_id();
    bool first = true;
    patch.Take();
    patch.out.onNote = [&] {
      if (sends.exchange(true)) return;
      Until(left);
    };
    patch.stored.onNumber = [&] {
      // The velocity of the other thread comes by here too.
      if (std::this_thread::get_id() != here || !std::exchange(first, false)) return;
      other = std::thread([&] { busy->SetListData(0, others); });
      Until(sends);
    };
    waits->SetListData(0, note);
    left = true;
    other.join();
    patch.out.onNote = nullptr;
    patch.stored.onNumber = nullptr;
    return patch.Take();
  }

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("carried notes: a whole note that waits keeps its velocity (#1705, #1708)") {
    for (const Target& target : TARGETS) {
      for (const Front& front : Fronts()) {
        CAPTURE(std::string(target.type));
        CAPTURE(std::string(front.name));
        Patch patch(target);
        YSE::pHandle* const in = front.make(patch);
        const auto during = [&](const std::string& note, const std::vector<std::string>& others) {
          bool first = true;
          patch.Take();
          patch.out.onNote = [&] {
            if (!std::exchange(first, false)) return;
            std::thread([&] {
              for (const std::string& other : others)
                in->SetListData(0, other);
            }).join();
          };
          in->SetListData(0, note);
          patch.out.onNote = nullptr;
          return patch.Take();
        };
        CHECK(during("60 0", {"62 100"}) == "60/0 62/100 ");
        CHECK(during("60 100", {"62 0"}) == "60/100 62/0 ");
        CHECK(during("60 0", {"62 100", "62 0", "64 90", "64 0"}) ==
              "60/0 62/100 62/0 64/90 64/0 ");
      }
    }
  }

  TEST_CASE("carried notes: two threads that play through one patch (#1705, #1708)") {
    constexpr int ROUNDS = 300;
    constexpr int NOTES = 5;
    for (const Target& target : TARGETS) {
      for (const Front& front : Fronts()) {
        CAPTURE(std::string(target.type));
        CAPTURE(std::string(front.name));
        Patch patch(target);
        YSE::pHandle* const in = front.make(patch);
        const auto play = [in](int lowest) {
          for (int pitch = lowest; pitch < lowest + NOTES; pitch++) {
            in->SetListData(0, std::to_string(pitch) + " " + std::to_string(pitch + 1));
            in->SetListData(0, std::to_string(pitch) + " 0");
          }
        };
        TestHelpers::Together together([&play] { play(10); });
        int wrong = 0;
        std::string example;
        for (int round = 0; round < ROUNDS; round++) {
          together(round % 256, [&play] { play(50); });
          const std::string came = patch.Take();
          std::istringstream notes(came);
          std::map<int, std::string> of;
          int pitch = 0;
          char slash = 0;
          int velocity = 0;
          while (notes >> pitch >> slash >> velocity)
            of[pitch] += std::to_string(velocity) + " ";
          bool right = of.size() == 2 * NOTES;
          for (const auto& [which, velocities] : of)
            right = right && velocities == std::to_string(which + 1) + " 0 ";
          if (right) continue;
          if (wrong++ == 0) example = came;
        }
        CAPTURE(example);
        CHECK(wrong == 0);
      }
    }
  }

  TEST_CASE("carried notes: the thread that is busy keeps its own velocity (#1705, #1708)") {
    for (const Target& target : TARGETS) {
      CAPTURE(std::string(target.type));
      Patch patch(target);
      // Three numbers: the velocity, a pitch that goes through the .unpack of the other thread,
      // and a pitch after that.
      YSE::pHandle* const others = patch.Unpack("0 0", 0);
      YSE::pHandle* const mine = patch.Make(YSE::OBJ::G_UNPACK, "0 0 0");
      patch.patcher.Connect(mine, 2, patch.target, 1);
      patch.patcher.Connect(mine, 1, others, 0);
      patch.patcher.Connect(mine, 0, patch.target, 0);
      // More than a thread remembers, too.
      for (const int count : {1, 40}) {
        CAPTURE(count);
        std::string expected = "61/0 ";
        for (int note = 0; note < count; note++)
          expected += std::to_string(note) + "/100 ";
        expected += "60/0 ";
        bool first = true;
        patch.Take();
        patch.out.onNote = [&] {
          if (!std::exchange(first, false)) return;
          std::thread([&] {
            for (int note = 0; note < count; note++)
              others->SetListData(0, std::to_string(note) + " 100");
          }).join();
        };
        mine->SetListData(0, "60 61 0");
        patch.out.onNote = nullptr;
        CHECK(patch.Take() == expected);
      }
    }
  }

  TEST_CASE("carried notes: a pitch that waits keeps the velocity of its event (#1705, #1708)") {
    for (const Target& target : TARGETS) {
      for (const Middle& middle : MIDDLES) {
        CAPTURE(std::string(target.type));
        CAPTURE(std::string(middle.type));
        Patch patch(target);
        YSE::pHandle* const both = patch.Make(middle.type, middle.args);
        patch.patcher.Connect(both, 0, patch.target, 0);
        YSE::pHandle* const one = patch.Around(both);
        YSE::pHandle* const two = patch.Around(both);
        CHECK(PitchWaits(patch, one, "62 100", two, "60 0") == "60/0 62/100 ");
        CHECK(PitchWaits(patch, one, "62 0", two, "60 100") == "60/100 62/0 ");
        // More notes in one event: each has its own.
        YSE::pHandle* const chord = patch.Make(YSE::OBJ::G_ZL, "iter 2");
        patch.patcher.Connect(chord, 0, one, 0);
        CHECK(PitchWaits(patch, chord, "62 100 64 0 65 90", two, "60 50") ==
              "60/50 62/100 64/0 65/90 ");
      }
    }
  }

  TEST_CASE("carried notes: two threads with one object for their pitches (#1705, #1708)") {
    constexpr int ROUNDS = 1000;
    constexpr int NOTES = 5;
    for (const Target& target : TARGETS) {
      for (const Middle& middle : MIDDLES) {
        CAPTURE(std::string(target.type));
        CAPTURE(std::string(middle.type));
        Patch patch(target);
        YSE::pHandle* const both = patch.Make(middle.type, middle.args);
        patch.patcher.Connect(both, 0, patch.target, 0);
        YSE::pHandle* const one = patch.Around(both);
        YSE::pHandle* const two = patch.Around(both);
        const auto play = [](YSE::pHandle* in, int lowest) {
          for (int pitch = lowest; pitch < lowest + NOTES; pitch++) {
            in->SetListData(0, std::to_string(pitch) + " " + std::to_string(pitch + 1));
            in->SetListData(0, std::to_string(pitch) + " 0");
          }
        };
        TestHelpers::Together together([&] { play(one, 10); });
        int wrong = 0;
        int notes = 0;
        std::string example;
        for (int round = 0; round < ROUNDS; round++) {
          together(round % 256, [&] { play(two, 50); });
          std::istringstream came(patch.Take());
          std::map<int, int> count;
          int pitch = 0;
          char slash = 0;
          int velocity = 0;
          while (came >> pitch >> slash >> velocity) {
            notes++;
            const bool on = count[pitch]++ == 0;
            if (velocity == (on ? pitch + 1 : 0)) continue;
            if (wrong++ == 0) example = std::to_string(pitch) + "/" + std::to_string(velocity);
          }
        }
        CAPTURE(example);
        CHECK(wrong == 0);
        CHECK(notes == ROUNDS * 4 * NOTES);
      }
    }
  }

  TEST_CASE("carried notes: what waits gives its place back (#1705, #1708)") {
    Patch patch(TARGETS[0]);
    YSE::pHandle* const both = patch.Make(YSE::OBJ::G_ITER, "");
    patch.patcher.Connect(both, 0, patch.target, 0);
    YSE::pHandle* const one = patch.Around(both);
    YSE::pHandle* const two = patch.Around(both);
    // More than there is room for, straight into an object that keeps what waits itself. The
    // first one refuses the last ones, and in the second one the oldest give way.
    YSE::pHandle* const notes = patch.Unpack("0 0", 0);
    YSE::pHandle* const rpnout = patch.Make(YSE::OBJ::M_RPNOUT, "0");
    patch.patcher.Connect(rpnout, 0, &patch.outHandle, 2);
    YSE::pHandle* const numbers = patch.Make(YSE::OBJ::G_UNPACK, "0 0");
    patch.patcher.Connect(numbers, 1, rpnout, 1);
    patch.patcher.Connect(numbers, 0, rpnout, 0);
    const auto fill = [&patch](YSE::pHandle* busy, YSE::pHandle* others) {
      bool first = true;
      patch.out.onNote = [&] {
        if (!std::exchange(first, false)) return;
        std::thread([&] {
          for (int i = 0; i < 400; i++)
            others->SetListData(0, "70 100");
        }).join();
      };
      busy->SetIntData(0, 60);
      patch.out.onNote = nullptr;
      CHECK(!first);
    };
    for (int round = 0; round < 5; round++) {
      CAPTURE(round);
      fill(patch.target, notes);
      fill(rpnout, numbers);
      CHECK(PitchWaits(patch, one, "62 100", two, "60 0") == "60/0 62/100 ");
    }
    int wrong = 0;
    for (int note = 0; note < 600; note++)
      if (PitchWaits(patch, one, "62 100", two, "60 0") != "60/0 62/100 ") wrong++;
    CHECK(wrong == 0);
  }

  TEST_CASE("carried notes: what a message brings, and what it leaves (#1705, #1708)") {
    using YSE::PATCHER::CurrentMessageEvent;
    using YSE::PATCHER::messageEventScope;
    YSE::PATCHER::coldInt one;
    YSE::PATCHER::coldInt two;
    std::uint64_t others = 0;
    waitingInts* waits = nullptr;
    std::thread([&] {
      const messageEventScope event;
      others = CurrentMessageEvent();
      CHECK(waitingInts::Keep() == nullptr); // nothing to bring
      one.Set(10);
      waits = waitingInts::Keep();
      one.Set(11); // not for the message that waits
    }).join();
    REQUIRE(waits != nullptr);
    const messageEventScope event;
    one.Set(1);
    two.Set(2);
    {
      const carriedInts brought(waits, others);
      const messageEventScope theirs(others);
      CHECK(one.Get() == 10);
      two.Set(20);
      CHECK(two.Get() == 20);
      // It has to wait once more, in the next object.
      waits = waitingInts::Keep();
      REQUIRE(waits != nullptr);
      const carriedInts again(waits, others);
      CHECK(one.Get() == 10);
      CHECK(two.Get() == 20);
    }
    CHECK(one.Get() == 1);
    CHECK(two.Get() == 2);

    // A message of this thread itself, that the other one did not get to. Only what it stored
    // counts after it.
    waits = waitingInts::Keep();
    one.Set(3);
    two.Set(4);
    {
      const carriedInts brought(waits, CurrentMessageEvent());
      const messageEventScope mine(CurrentMessageEvent());
      CHECK(one.Get() == 1);
      CHECK(two.Get() == 2);
      two.Set(5);
    }
    CHECK(one.Get() == 3);
    one.Set(6);
    std::thread([&] { two.Set(100); }).join();
    CHECK(two.Get() == 5);
    CHECK(one.Get() == 6);
  }

  TEST_CASE("carried notes: a pitch that waits allocates nothing (#1705, #1708)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    Patch patch(TARGETS[0]);
    patch.out.keep = false;
    YSE::pHandle* const both = patch.Make(YSE::OBJ::G_ITER, "");
    patch.patcher.Connect(both, 0, patch.target, 0);
    YSE::pHandle* const one = patch.Around(both);
    YSE::pHandle* const two = patch.Around(both);
    const std::string note = "62 100";
    const std::string others = "60 0";
    std::atomic<bool> stored{false};
    std::atomic<bool> sends{false};
    std::atomic<bool> left{false};
    int busy = -1;
    int waits = -1;
    patch.out.onNote = [&] {
      if (!sends.exchange(true)) Until(left);
    };
    patch.stored.onNumber = [&] {
      if (!stored.exchange(true)) Until(sends);
    };
    std::thread other([&] {
      Until(stored);
      const TestHelpers::ProbeScope probe;
      two->SetListData(0, others);
      busy = TestHelpers::g_alloc_count.load();
    });
    {
      const TestHelpers::ProbeScope probe;
      one->SetListData(0, note);
      waits = TestHelpers::g_alloc_count.load();
    }
    left = true;
    other.join();
    patch.out.onNote = nullptr;
    patch.stored.onNumber = nullptr;
    CHECK(waits == 0);
    CHECK(busy == 0);
  }

} // TEST_SUITE
