// Two threads that send to one math or number object (issue #1716), for example the host and a
// sequencer in the patch. A number that comes in goes out once: not twice with the number of the
// other thread lost, and with the operand that its own thread stored in the same event. A
// transposed note-off that gets lost is a note that hangs.
//
// An outlet delivers on the thread that sends. So each thread can hold what it hears against
// what the object sends for the same number when it is alone.

#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/coldInt.h"
#include "patcher/inlet.h"
#include "patcher/math/gVexpr.h"
#include "patcher/meeting.hpp"
#include "patcher/midi/mMidiFlush.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using YSE::PATCHER::messageEventScope;

  // What arrives on the calling thread: a letter for the outlet, and the value.
  struct Heard : TestHelpers::SinkBase {
    static constexpr int INLETS = 3;

    Heard() : SinkBase(false) {
      for (int i = 0; i < INLETS; i++) {
        const char letter = static_cast<char>('a' + i);
        inputs.emplace_back(this, i == 0, i);
        inputs.back().RegisterBang([this, letter](int, YSE::THREAD) {
          if (keep) Add(letter, "!");
        });
        inputs.back().RegisterInt([this, letter](int v, int, YSE::THREAD) {
          if (keep) Add(letter, std::to_string(v));
        });
        inputs.back().RegisterFloat([this, letter](float v, int, YSE::THREAD) {
          if (keep) Add(letter, std::to_string(v));
        });
        inputs.back().RegisterList([this, letter](const std::string& v, int, YSE::THREAD) {
          if (keep) Add(letter, "(" + v + ")");
        });
      }
    }
    const char* Type() const override {
      return "number_objects_sink";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    void Add(char outlet, const std::string& what) {
      Mine() += outlet + what + " ";
      if (const auto first = std::exchange(During(), nullptr)) first();
    }
    static std::string& Mine() {
      thread_local std::string mine;
      return mine;
    }
    // Runs once, in the middle of the first message that this thread hears.
    static std::function<void()>& During() {
      thread_local std::function<void()> during;
      return during;
    }
    bool keep = true;
  };

  struct Object {
    const char* type;
    const char* args;
    float top = 127.f; // the highest number that is sent
    std::vector<int> cold{}; // the inlets that store
    std::array<std::vector<float>, 2> stored{}; // and what each of two threads stores there
    bool bang = false; // whether a bang sends again
  };

  std::vector<Object> Objects() {
    using YSE::OBJ;
    return {
        {OBJ::G_ADD, "", 127.f, {1}, {{{12.f}, {40.f}}}},
        {OBJ::G_SUBSTRACT, "", 127.f, {1}, {{{12.f}, {40.f}}}},
        {OBJ::G_MULTIPLY, "", 127.f, {1}, {{{2.f}, {3.f}}}},
        {OBJ::G_DIVIDE, "", 127.f, {1}, {{{2.f}, {3.f}}}},
        {OBJ::G_REVERSESUBSTRACT, "", 127.f, {1}, {{{12.f}, {40.f}}}},
        {OBJ::G_REVERSEDIVIDE, "", 127.f, {1}, {{{12.f}, {40.f}}}},
        {OBJ::G_POW, "", 10.f, {1}, {{{1.f}, {2.f}}}},
        {OBJ::G_ATAN2, "", 127.f, {1}, {{{12.f}, {40.f}}}},
        {OBJ::G_ROUND, "", 127.f, {1}, {{{1.f}, {5.f}}}},
        {OBJ::G_MODULO, "", 127.f, {1}, {{{12.f}, {40.f}}}},
        {OBJ::G_INTDIVIDE, "", 127.f, {1}, {{{2.f}, {3.f}}}},
        {OBJ::G_BITAND, "", 127.f, {1}, {{{15.f}, {112.f}}}},
        {OBJ::G_BITOR, "", 127.f, {1}, {{{128.f}, {256.f}}}},
        {OBJ::G_SHIFTLEFT, "", 127.f, {1}, {{{1.f}, {4.f}}}},
        {OBJ::G_SHIFTRIGHT, "", 127.f, {1}, {{{1.f}, {3.f}}}},
        {OBJ::G_EQUAL, "", 127.f, {1}, {{{5.f}, {70.f}}}},
        {OBJ::G_NOTEQUAL, "", 127.f, {1}, {{{5.f}, {70.f}}}},
        {OBJ::G_LESS, "", 127.f, {1}, {{{200.f}, {-1.f}}}},
        {OBJ::G_LESSEQUAL, "", 127.f, {1}, {{{200.f}, {-1.f}}}},
        {OBJ::G_GREATER, "", 127.f, {1}, {{{200.f}, {-1.f}}}},
        {OBJ::G_GREATEREQUAL, "", 127.f, {1}, {{{200.f}, {-1.f}}}},
        {OBJ::G_LOGICALAND, "", 127.f, {1}, {{{0.f}, {1.f}}}},
        {OBJ::G_LOGICALOR, "", 127.f, {1}, {{{0.f}, {1.f}}}},
        {OBJ::G_ABS, ""},
        {OBJ::G_SQRT, ""},
        {OBJ::G_SIN, ""},
        {OBJ::G_COS, ""},
        {OBJ::G_TAN, ""},
        {OBJ::G_ASIN, "", 1.f},
        {OBJ::G_ACOS, "", 1.f},
        {OBJ::G_ATAN, ""},
        {OBJ::G_SINH, "", 5.f},
        {OBJ::G_COSH, "", 5.f},
        {OBJ::G_TANH, "", 5.f},
        {OBJ::G_ASINH, ""},
        {OBJ::G_ACOSH, ""},
        {OBJ::G_ATANH, "", 0.9f},
        {OBJ::G_ATODB, ""},
        {OBJ::G_DBTOA, "", 24.f},
        {OBJ::MIDITOFREQUENCY, ""},
        {OBJ::FREQUENCYTOMIDI, ""},
        {OBJ::G_CLIP, "", 127.f, {1, 2}, {{{10.f, 127.f}, {70.f, 90.f}}}},
        {OBJ::G_PONG, "", 127.f, {1, 2}, {{{10.f, 127.f}, {70.f, 90.f}}}},
        {OBJ::G_SPLIT, "", 127.f, {1, 2}, {{{10.f, 127.f}, {70.f, 90.f}}}},
        {OBJ::G_SCALE, "", 127.f, {1, 2, 3, 4, 5}, {{{0, 127, 0, 1, 1}, {0, 64, 5, 9, 2}}}},
        {OBJ::G_ZMAP, "", 127.f, {1, 2, 3, 4}, {{{0, 127, 0, 1}, {0, 64, 5, 9}}}},
        {OBJ::G_LINEDRIVE, "", 127.f, {1, 2, 3}, {{{127, 1, 1.06f}, {100, 2, 1.03f}}}},
        {OBJ::G_CARTOPOL, "", 127.f, {1}, {{{12.f}, {40.f}}}},
        {OBJ::G_POLTOCAR, "", 127.f, {1}, {{{1.f}, {2.f}}}},
        {OBJ::G_EXPR, "$i1 + $f2 * $f3", 127.f, {1, 2}, {{{12, 0.5f}, {40, 3}}}, true},
        {OBJ::G_VEXPR, "$i1 + $f2", 127.f, {1}, {{{12.f}, {40.f}}}, true},
        {OBJ::G_SWAP, "", 127.f, {1}, {{{12.f}, {40.f}}}, true},
        {OBJ::G_MAXIMUM, "", 127.f, {1}, {{{10.f}, {90.f}}}},
        {OBJ::G_MINIMUM, "", 127.f, {1}, {{{10.f}, {90.f}}}},
        {OBJ::G_SLIDE, ""},
        {OBJ::G_COUNTER, ""},
        {OBJ::G_ACCUM, ""},
        {OBJ::G_INT, "", 127.f, {1}, {{{12.f}, {40.f}}}, true},
        {OBJ::G_FLOAT, "", 127.f, {1}, {{{12.f}, {40.f}}}, true},
        {OBJ::G_SLIDER, "", 1.f, {}, {}, true},
        {OBJ::G_DIAL, "0 127 1 1", 1.f, {}, {}, true},
        {OBJ::G_RSLIDER, "", 127.f, {1}, {{{12.f}, {40.f}}}, true},
        {OBJ::G_XYSLIDER, "", 127.f, {1}, {{{12.f}, {40.f}}}, true},
        {OBJ::G_NSLIDER, "", 127.f, {}, {}, true},
        {OBJ::G_KSLIDER, "0 127", 127.f, {1}, {{{0.f}, {100.f}}}},
    };
  }

  constexpr int NUMBERS = 64; // that each thread sends

  struct ObjectRig {
    Heard out;
    Object object;
    std::unique_ptr<YSE::PATCHER::pObject> obj;

    explicit ObjectRig(const Object& what)
      : object(what), obj(YSE::PATCHER::Register().Get(what.type)) {
      REQUIRE(obj != nullptr);
      if (*what.args != '\0') obj->SetParams(what.args);
      REQUIRE(obj->NumOutputs() <= Heard::INLETS);
      for (int i = 0; i < obj->NumOutputs(); i++)
        TestHelpers::Wire(*obj, i, out, i);
    }

    void Store(int who) {
      for (std::size_t i = 0; i < object.cold.size(); i++)
        obj->GetInlet(object.cold[i])->SetFloat(object.stored[who][i], YSE::T_GUI);
    }
    // The numbers of the two threads differ.
    void Number(int who, int n) {
      const auto number = static_cast<float>((n % NUMBERS) + (who * NUMBERS));
      const float value = number * object.top / 127.f;
      // Whole numbers come as ints and as floats.
      if (object.top == 127.f && n % 2 == 0)
        obj->GetInlet(0)->SetInt(static_cast<int>(value), YSE::T_GUI);
      else
        obj->GetInlet(0)->SetFloat(value, YSE::T_GUI);
    }
    // What sends with the values that are stored. For a number box that is a bang.
    void Again(int n) {
      if (object.bang)
        obj->GetInlet(0)->SetBang(YSE::T_GUI);
      else
        Number(n / NUMBERS, n);
    }
    // All of it, as `.unpack` sends it. `between` is what happens after the values that are
    // stored.
    void Play(int who, int n, const std::function<void()>& between = nullptr) {
      const messageEventScope event;
      Store(who);
      if (between) between();
      Number(who, n);
    }
  };

  // What goes out on this thread.
  template <typename What> std::string Sent(const What& what) {
    Heard::Mine().clear();
    what();
    return Heard::Mine();
  }

  template <typename What> void OnAnotherThread(const What& what) {
    std::thread(what).join();
  }

  // The same on two threads at once: `run(0)` and `run(1)`.
  template <typename Run> void OnTwoThreads(const Run& run) {
    std::atomic<int> ready{0};
    const auto start = [&](int who) {
      ready++;
      while (ready < 2) {}
      run(who);
    };
    std::thread other(start, 1);
    start(0);
    other.join();
  }

  std::unique_ptr<YSE::PATCHER::pObject> Make(const char* type, const char* args = "") {
    std::unique_ptr<YSE::PATCHER::pObject> obj(YSE::PATCHER::Register().Get(type));
    REQUIRE(obj != nullptr);
    if (*args != '\0') obj->SetParams(args);
    return obj;
  }

  // Counts what comes out of one outlet, for each value.
  struct Counts : TestHelpers::SinkBase {
    Counts() : SinkBase(false) {
      inputs.emplace_back(this, false, 0);
      inputs.back().RegisterBang([this](int, YSE::THREAD) { Add(1); });
      inputs.back().RegisterInt([this](int v, int, YSE::THREAD) { Add(v); });
      inputs.back().RegisterFloat([this](float v, int, YSE::THREAD) { Add(static_cast<int>(v)); });
    }
    const char* Type() const override {
      return "number_objects_counts";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}
    void Add(int value) {
      const std::scoped_lock lock(mutex_);
      of[value]++;
    }
    std::map<int, int> of;

  private:
    std::mutex mutex_;
  };

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("number objects: a number goes out once when two threads send (#1716)") {
    constexpr int ROUNDS = 150;
    for (const Object& object : Objects()) {
      if (std::string(object.type) == YSE::OBJ::G_VEXPR) continue; // takes turns: see below
      CAPTURE(std::string(object.type));
      ObjectRig rig(object);
      std::array<std::vector<std::string>, 2> alone;
      for (int who = 0; who < 2; who++)
        for (int n = 0; n < NUMBERS; n++)
          alone[who].push_back(Sent([&] { rig.Play(who, n); }));
      REQUIRE(alone[0] != alone[1]);

      std::array<int, 2> wrong{};
      std::array<std::string, 2> example;
      OnTwoThreads([&](int who) {
        for (int i = 0; i < ROUNDS * NUMBERS; i++) {
          const int n = i % NUMBERS;
          const std::string came = Sent([&] { rig.Play(who, n); });
          if (came == alone[who][n]) continue;
          if (wrong[who]++ == 0) example[who] = alone[who][n] + " became " + came;
        }
      });
      CAPTURE(example[0]);
      CAPTURE(example[1]);
      CHECK(wrong[0] == 0);
      CHECK(wrong[1] == 0);
    }
  }

  TEST_CASE("number objects: a number keeps what was stored in its own event (#1716)") {
    for (const Object& object : Objects()) {
      if (object.cold.empty()) continue;
      CAPTURE(std::string(object.type));
      ObjectRig rig(object);
      for (int who = 0; who < 2; who++) {
        CAPTURE(who);
        const std::string mine = Sent([&] { rig.Play(who, 5); });
        const std::string others = Sent([&] { rig.Play(1 - who, 9); });

        // Only what the other thread stores in between, and all that it sends.
        CHECK(Sent([&] {
                rig.Play(who, 5, [&] { OnAnotherThread([&] { rig.Store(1 - who); }); });
              }) == mine);
        std::string came;
        CHECK(Sent([&] {
                rig.Play(who, 5, [&] {
                  OnAnotherThread([&] { came = Sent([&] { rig.Play(1 - who, 9); }); });
                });
              }) == mine);
        CHECK(came == others);
      }
    }
  }

  TEST_CASE("number objects: what is stored on its own is for every thread (#1716)") {
    for (const Object& object : Objects()) {
      if (object.cold.empty()) continue;
      CAPTURE(std::string(object.type));
      ObjectRig rig(object);
      // One of the numbers for which the two operands give another result.
      int n = 0;
      std::string low;
      std::string high;
      for (; n < 2 * NUMBERS && low == high; n++) {
        const auto play = [&](int stored) {
          rig.Store(stored);
          return Sent([&] { rig.Again(n); });
        };
        low = play(0);
        high = play(1);
      }
      n--;
      REQUIRE(low != high);
      const auto number = [&] { return Sent([&] { rig.Again(n); }); };
      // A slider on another thread, also after this thread stored something itself.
      OnAnotherThread([&] { rig.Store(0); });
      CHECK(number() == low);
      rig.Store(0);
      OnAnotherThread([&] { rig.Store(1); });
      CHECK(number() == high);
    }
  }

  TEST_CASE("number objects: a bang sends what its own event stored (#1716)") {
    for (const Object& object : Objects()) {
      if (!object.bang) continue;
      CAPTURE(std::string(object.type));
      ObjectRig rig(object);
      const std::string mine = Sent([&] { rig.Play(0, 5); });
      const std::string others = Sent([&] { rig.Play(1, 9); });
      const auto bang = [&rig] { rig.obj->GetInlet(0)->SetBang(YSE::T_GUI); };
      CHECK(Sent([&] {
              const messageEventScope event;
              rig.Store(0);
              rig.Number(0, 5);
              OnAnotherThread([&] { rig.Play(1, 9); });
              bang();
            }) == mine + mine);
      // On its own it sends what was stored last, by any thread.
      CHECK(Sent(bang) == others);
    }
  }

  // The number box is where a patch keeps a number until a bang asks for it.
  TEST_CASE("number objects: a number box sends what its own event put there silently (#1716)") {
    for (const char* type : {YSE::OBJ::G_INT, YSE::OBJ::G_FLOAT}) {
      CAPTURE(type);
      ObjectRig rig({type, ""});
      const auto store = [&rig](int value) { rig.obj->GetInlet(1)->SetInt(value, YSE::T_GUI); };
      const auto bang = [&rig] { rig.obj->GetInlet(0)->SetBang(YSE::T_GUI); };
      const std::string seven = Sent([&] {
        store(7);
        bang();
      });
      CHECK(Sent([&] {
              const messageEventScope event;
              store(7);
              OnAnotherThread([&] { store(9); });
              bang();
            }) == seven);
      CHECK(rig.obj->GetGuiValue().substr(0, 1) == "9");
    }
  }

  TEST_CASE("number objects: a count loses no bang when two threads send (#1716)") {
    constexpr int BANGS = 20000;
    const auto counter = Make(YSE::OBJ::G_COUNTER);
    const auto stepper = Make(YSE::OBJ::G_INCDEC);
    const std::string inc = "inc";
    const std::vector<std::pair<YSE::PATCHER::pObject*, std::function<void()>>> all{
        {counter.get(), [&] { counter->GetInlet(0)->SetBang(YSE::T_GUI); }},
        {stepper.get(), [&] { stepper->GetInlet(0)->SetList(inc, YSE::T_GUI); }},
    };
    for (const auto& [obj, step] : all) {
      CAPTURE(std::string(obj->Type()));
      Counts out;
      TestHelpers::Wire(*obj, 0, out);
      OnTwoThreads([&, &send = step](int) {
        for (int i = 0; i < BANGS; i++)
          send();
      });
      int wrong = 0;
      for (int value = 1; value <= 2 * BANGS; value++)
        if (out.of[value] != 1) wrong++;
      CHECK(wrong == 0);
      CHECK(out.of.size() == 2 * BANGS);
    }
  }

  TEST_CASE("number objects: every flip of a switch goes out when two threads bang (#1716)") {
    constexpr int BANGS = 20000;
    for (const char* type : {YSE::OBJ::G_TOGGLE, YSE::OBJ::G_LED, YSE::OBJ::G_TEXTBUTTON}) {
      CAPTURE(type);
      const auto obj = Make(type);
      Counts out;
      TestHelpers::Wire(*obj, 0, out);
      OnTwoThreads([&](int) {
        for (int i = 0; i < BANGS; i++)
          obj->GetInlet(0)->SetBang(YSE::T_GUI);
      });
      CHECK(out.of[0] == BANGS);
      CHECK(out.of[1] == BANGS);
    }
  }

  TEST_CASE("number objects: what two threads add up is all there (#1716)") {
    constexpr int COUNT = 20000;
    SUBCASE(".accum") {
      const auto obj = Make(YSE::OBJ::G_ACCUM);
      const std::string add = "add 1";
      OnTwoThreads([&](int who) {
        for (int i = 0; i < COUNT; i++) {
          if (who == 0)
            obj->GetInlet(1)->SetInt(1, YSE::T_GUI);
          else
            obj->GetInlet(0)->SetList(add, YSE::T_GUI);
        }
      });
      CHECK(Sent([&] {
              Heard out;
              TestHelpers::Wire(*obj, 0, out);
              obj->GetInlet(0)->SetBang(YSE::T_GUI);
            }) == "a" + std::to_string(static_cast<float>(2 * COUNT)) + " ");
    }
    SUBCASE(".histo") {
      const auto obj = Make(YSE::OBJ::G_HISTO);
      Heard out;
      TestHelpers::Wire(*obj, 0, out);
      OnTwoThreads([&](int) {
        for (int i = 0; i < COUNT; i++)
          obj->GetInlet(0)->SetInt(60, YSE::T_GUI);
      });
      // One more: the count goes out with the number.
      CHECK(Sent([&] { obj->GetInlet(0)->SetInt(60, YSE::T_GUI); }) ==
            "a(60 " + std::to_string(2 * COUNT + 1) + ") ");
    }
  }

  TEST_CASE("number objects: every edge goes out once when two threads send (#1716)") {
    constexpr int COUNT = 20000;
    struct Edges {
      const char* type;
      int rises;
      int falls;
    };
    for (const Edges& edges : {Edges{YSE::OBJ::G_TOGEDGE, 0, 1}, Edges{YSE::OBJ::G_CHANGE, 1, 2}}) {
      CAPTURE(std::string(edges.type));
      const auto obj = Make(edges.type);
      Counts rises;
      Counts falls;
      TestHelpers::Wire(*obj, edges.rises, rises);
      TestHelpers::Wire(*obj, edges.falls, falls);
      OnTwoThreads([&](int who) {
        for (int i = 0; i < COUNT; i++)
          obj->GetInlet(0)->SetInt((i + who) % 2, YSE::T_GUI);
      });
      obj->GetInlet(0)->SetInt(0, YSE::T_GUI);
      CHECK(rises.of[1] > 0);
      CHECK(rises.of[1] == falls.of[1]);
    }
    SUBCASE("a bang of .togedge") {
      const auto obj = Make(YSE::OBJ::G_TOGEDGE);
      Counts rises;
      Counts falls;
      TestHelpers::Wire(*obj, 0, rises);
      TestHelpers::Wire(*obj, 1, falls);
      OnTwoThreads([&](int) {
        for (int i = 0; i < COUNT; i++)
          obj->GetInlet(0)->SetBang(YSE::T_GUI);
      });
      CHECK(rises.of[1] == COUNT);
      CHECK(falls.of[1] == COUNT);
    }
  }

  TEST_CASE("number objects: .change passes on every number that differs (#1716)") {
    constexpr int COUNT = 20000;
    const auto obj = Make(YSE::OBJ::G_CHANGE);
    Counts out;
    TestHelpers::Wire(*obj, 0, out);
    OnTwoThreads([&](int who) {
      for (int i = 1; i <= COUNT; i++)
        obj->GetInlet(0)->SetInt(2 * i + who, YSE::T_GUI);
    });
    int wrong = 0;
    for (int value = 2; value <= 2 * COUNT + 1; value++)
      if (out.of[value] != 1) wrong++;
    CHECK(wrong == 0);
  }

  TEST_CASE("number objects: .peak and .trough send their own number and flags (#1716)") {
    constexpr int COUNT = 20000;
    for (const bool peak : {true, false}) {
      CAPTURE(peak);
      const auto obj = Make(peak ? YSE::OBJ::G_PEAK : YSE::OBJ::G_TROUGH);
      Heard out;
      for (int i = 0; i < 3; i++)
        TestHelpers::Wire(*obj, i, out, i);
      std::array<int, 2> wrong{};
      std::array<int, 2> records{};
      OnTwoThreads([&](int who) {
        for (int i = 1; i <= COUNT; i++) {
          const int value = (peak ? 1 : -1) * (2 * i + who);
          const std::string came = Sent([&] { obj->GetInlet(0)->SetInt(value, YSE::T_GUI); });
          if (came == "c0 b1 a" + std::to_string(static_cast<float>(value)) + " ")
            records[who]++;
          else if (came != "c1 b0 ")
            wrong[who]++;
        }
      });
      CHECK(wrong[0] == 0);
      CHECK(wrong[1] == 0);
      CHECK(records[0] + records[1] > 0);
      // The highest of all is the record, whoever sent it.
      CHECK(Sent([&] { obj->GetInlet(0)->SetBang(YSE::T_GUI); }) ==
            "a" + std::to_string(static_cast<float>((peak ? 1 : -1) * (2 * COUNT + 1))) + " ");
    }
  }

  TEST_CASE("number objects: the text of a list is not that of another thread (#1716)") {
    constexpr int ROUNDS = 5000;
    struct Lists {
      const char* type;
      const char* args;
      std::array<const char*, 2> list;
    };
    for (const Lists& lists : {
             Lists{YSE::OBJ::G_RSLIDER, "", {"1 2", "100.25 120.125"}},
             Lists{YSE::OBJ::G_XYSLIDER, "", {"1 2", "100.25 120.125"}},
             Lists{YSE::OBJ::G_KSLIDER, "0 127", {"60 0", "61 100"}},
             Lists{YSE::OBJ::G_NSLIDER, "", {"61 1", "63 -1"}},
         }) {
      CAPTURE(std::string(lists.type));
      ObjectRig rig({lists.type, lists.args});
      const std::array<std::string, 2> list{lists.list[0], lists.list[1]};
      const auto send = [&](int who) {
        return Sent([&] { rig.obj->GetInlet(0)->SetList(list[who], YSE::T_GUI); });
      };
      const std::array<std::string, 2> alone{send(0), send(1)};
      std::array<int, 2> wrong{};
      OnTwoThreads([&](int who) {
        for (int i = 0; i < ROUNDS; i++) {
          if (send(who) != alone[who]) wrong[who]++;
        }
      });
      CHECK(wrong[0] == 0);
      CHECK(wrong[1] == 0);
    }
  }

  // This one takes turns, so a list can go out on the other thread.
  TEST_CASE("vexpr: no list is lost or torn when two meet (#1716)") {
    using namespace TestHelpers::meeting;
    Rig<YSE::PATCHER::gVexpr> rig("$i1 + $i2");
    Meet(rig, "vexpr",
         {{{{0, "60 100 20 30 40 50"}}, {{0, "64 0"}}},
          {{{0, "60 100"}, {0, "60 0"}}, {{0, "64 100"}, {0, "64 0"}}},
          {{{0, "60", as::INT}}, {{0, "64", as::INT}}},
          {{{0, "60", as::INT}, {0, "1 2"}}, {{0, "64", as::FLOAT}, {0, "3 4"}}},
          {{{0, "60 100 20 30 40 50"}}, {{1, "1 2 3 4 5 6"}}},
          {{{0, "60 100"}}, {{1, "12", as::INT}}},
          {{{0, "60 100"}}, {BANG}}},
         {{1, "0", as::INT}, {0, "1 2 3"}}, {BANG});
    CHECK(rig.obj.Dropped() == 0);
  }

  // A cord back to a cold inlet, and a list that is not that of the message inside.
  TEST_CASE("number objects: a list that is being sent stays as it is (#1716)") {
    for (const char* type : {YSE::OBJ::G_VEXPR, YSE::OBJ::G_RSLIDER, YSE::OBJ::G_XYSLIDER}) {
      CAPTURE(type);
      const bool vexpr = std::string(type) == YSE::OBJ::G_VEXPR;
      const auto obj = Make(type, vexpr ? "$i1 + 1" : "");
      const int list = vexpr ? 0 : 2;
      Heard first;
      Heard second;
      TestHelpers::Wire(*obj, list, first);
      TestHelpers::Wire(*obj, list, second);
      const std::string one = "10 20";
      const std::string two = "30 40";
      const auto text = [&](const std::string& what) {
        const std::string both = Sent([&] { obj->GetInlet(0)->SetList(what, YSE::T_GUI); });
        return both.substr(0, both.size() / 2);
      };
      const std::string ofOne = text(one);
      const std::string ofTwo = text(two);
      std::string right;
      for (const std::string& part : {ofOne, ofTwo, ofTwo, ofOne})
        right += part;
      CHECK(Sent([&] {
              Heard::During() = [&] { obj->GetInlet(0)->SetList(two, YSE::T_GUI); };
              obj->GetInlet(0)->SetList(one, YSE::T_GUI);
            }) == right);
    }
  }

  TEST_CASE("number objects: two threads that play into one patch leave no note (#1716)") {
    // Each thread has an `.unpack` that sends a note: the velocity straight to `.noteon`, and the
    // pitch through the object.
    const std::vector<std::pair<const char*, const char*>> between{
        {YSE::OBJ::G_ADD, "12"},        {YSE::OBJ::G_SUBSTRACT, "-12"},
        {YSE::OBJ::G_INT, ""},          {YSE::OBJ::G_FLOAT, ""},
        {YSE::OBJ::G_CLIP, "0 127"},    {YSE::OBJ::G_SPLIT, "0 127"},
        {YSE::OBJ::G_EXPR, "$i1 + 12"}, {YSE::OBJ::G_VEXPR, "$i1 + 12"},
        {YSE::OBJ::G_ROUND, "1"},       {YSE::OBJ::G_SCALE, "0 127 0 127"},
        {YSE::OBJ::G_BITOR, "0"},       {YSE::OBJ::G_MAXIMUM, "0"},
    };
    for (const auto& [type, args] : between) {
      CAPTURE(std::string(type));
      YSE::PATCHER::patcherImplementation patcher(1, nullptr);
      YSE::pHandle* const object = patcher.CreateObject(type, args);
      YSE::pHandle* const sender = patcher.CreateObject(YSE::OBJ::M_NOTEON, "0");
      YSE::pHandle* const flush = patcher.CreateObject(YSE::OBJ::M_MIDIFLUSH, "");
      patcher.Connect(object, 0, sender, 0);
      patcher.Connect(sender, 0, flush, 0);
      std::array<YSE::pHandle*, 2> from{};
      for (YSE::pHandle*& unpack : from) {
        unpack = patcher.CreateObject(YSE::OBJ::G_UNPACK, "0 0");
        patcher.Connect(unpack, 1, sender, 1);
        patcher.Connect(unpack, 0, object, 0);
      }
      // In short runs, so that a note that hangs is seen before it is played again.
      constexpr int RUNS = 400;
      constexpr int NOTES = 40;
      const auto play = [&](int who) {
        for (int note = 0; note < NOTES; note++) {
          const std::string pitch = std::to_string(note + (who * NOTES));
          from[who]->SetListData(0, pitch + " 100");
          from[who]->SetListData(0, pitch + " 0");
        }
      };
      const auto* const played =
          static_cast<YSE::PATCHER::mMidiFlush*>(patcher.GetObjectFromID(flush->GetID()));
      int hanging = 0;
      TestHelpers::Together together([&] { play(1); });
      for (int run = 0; run < RUNS; run++) {
        together(run % 256, [&] { play(0); });
        if (played->Held() != 0) hanging++;
        flush->SetBang(0);
      }
      CHECK(hanging == 0);
    }
  }

  // A note over both inlets of the object itself: the pitch and what is added to it.
  TEST_CASE("number objects: two threads that send both operands keep them together (#1716)") {
    YSE::PATCHER::patcherImplementation patcher(1, nullptr);
    Counts out;
    YSE::pHandle outHandle(&out);
    YSE::pHandle* const add = patcher.CreateObject(YSE::OBJ::G_ADD, "");
    patcher.Connect(add, 0, &outHandle, 0);
    std::array<YSE::pHandle*, 2> from{};
    for (YSE::pHandle*& unpack : from) {
      unpack = patcher.CreateObject(YSE::OBJ::G_UNPACK, "0 0");
      patcher.Connect(unpack, 1, add, 1);
      patcher.Connect(unpack, 0, add, 0);
    }
    constexpr int COUNT = 10000;
    OnTwoThreads([&](int who) {
      const std::string list = who == 0 ? "100 -100" : "1000 -999";
      for (int i = 0; i < COUNT; i++)
        from[who]->SetListData(0, list);
    });
    CHECK(out.of == std::map<int, int>{{0, COUNT}, {1, COUNT}});
    patcher.Disconnect(add, 0, &outHandle, 0);
  }

  TEST_CASE("number objects: the arguments can change while another thread sends (#1716)") {
    struct Arguments {
      const char* type;
      const char* first;
      const char* second;
    };
    for (const Arguments& a : {
             Arguments{YSE::OBJ::G_ADD, "12", "24"},
             Arguments{YSE::OBJ::G_MODULO, "4", "3"},
             Arguments{YSE::OBJ::G_CLIP, "0 1", "0 2"},
             Arguments{YSE::OBJ::G_PONG, "0 2 1", "0 2 3"},
             Arguments{YSE::OBJ::G_SCALE, "0 127 0 1 1 0", "0 127 0 1 1 1"},
             Arguments{YSE::OBJ::G_DIAL, "0 10 1 0", "0 10 1 1"},
             Arguments{YSE::OBJ::G_NSLIDER, "0 3", "0 4"},
         }) {
      CAPTURE(std::string(a.type));
      Heard out; // before the patcher (#967)
      YSE::PATCHER::patcherImplementation patcher(1, nullptr);
      YSE::pHandle* const obj = patcher.CreateObject(a.type, a.first);
      TestHelpers::Wire(*patcher.GetObjectFromID(obj->GetID()), 0, out);
      patcher.CreateObject(YSE::OBJ::G_ADD, ""); // publishes the cord
      const auto send = [&] { obj->SetFloatData(0, 5.5f); };
      const std::string first = Sent(send);
      obj->SetParams(a.second);
      const std::string second = Sent(send);
      std::atomic<bool> stop{false};
      std::thread other([&] {
        for (int i = 0; !stop; i++)
          obj->SetParams(i % 2 == 0 ? a.first : a.second);
      });
      int wrong = 0;
      for (int i = 0; i < 2000; i++) {
        const std::string came = Sent(send);
        if (came != first && came != second) wrong++;
      }
      stop = true;
      other.join();
      CHECK(wrong == 0);
    }
  }

  TEST_CASE("number objects: a message allocates nothing (#1716)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    std::vector<Object> all = Objects();
    for (const char* type : {YSE::OBJ::G_TOGGLE, YSE::OBJ::G_LED, YSE::OBJ::G_INCDEC,
                             YSE::OBJ::G_CHANGE, YSE::OBJ::G_TOGEDGE, YSE::OBJ::G_PEAK})
      all.push_back({type, ""});
    const std::string list = "100.25 120.125 100.25 120.125 100.25 120.125";
    for (const Object& object : all) {
      CAPTURE(std::string(object.type));
      ObjectRig rig(object);
      rig.out.keep = false;
      int allocations = -1;
      OnAnotherThread([&] {
        const TestHelpers::ProbeScope probe;
        for (int n = 0; n < 100; n++) {
          rig.Play(n % 2, n);
          rig.obj->GetInlet(0)->SetBang(YSE::T_GUI);
          rig.obj->GetInlet(0)->SetList(list, YSE::T_GUI);
        }
        allocations = TestHelpers::g_alloc_count.load();
      });
      CHECK(allocations == 0);
    }
  }

  TEST_CASE("cold numbers: each kind has the number of its own event (#1716)") {
    using YSE::PATCHER::coldFloat;
    using YSE::PATCHER::coldInt;
    using YSE::PATCHER::coldNumber;
    coldInt whole(1);
    coldFloat real(0.5f);
    coldNumber either;
    const auto get = [&either] {
      int i = -1;
      float f = -1.f;
      return either.Get(i, f) ? "float " + std::to_string(f) : "int " + std::to_string(i);
    };
    CHECK(whole.Get() == 1);
    CHECK(real.Get() == 0.5f);
    CHECK(get() == "int 0");
    {
      const messageEventScope event;
      whole.Set(2);
      real.Set(-2.25f);
      either.Set(3.5f);
      OnAnotherThread([&] {
        whole.Set(20);
        real.Set(20.5f);
        either.Set(16777217); // more than a float holds
      });
      CHECK(whole.Get() == 2);
      CHECK(real.Get() == -2.25f);
      CHECK(get() == "float 3.500000");
      either.Set(7);
      CHECK(get() == "int 7");
      OnAnotherThread([&] { either.Set(16777217); });
      CHECK(get() == "int 7");
    }
    // The event is over: what was stored last counts.
    CHECK(whole.Get() == 20);
    CHECK(real.Get() == 20.5f);
    CHECK(get() == "int 16777217");
    {
      const messageEventScope event;
      CHECK(real.Get() == 20.5f);
      // More than a thread remembers.
      std::array<coldFloat, 40> many;
      real.Set(1.5f);
      for (std::size_t i = 0; i < many.size(); i++)
        many[i].Set(static_cast<float>(i));
      OnAnotherThread([&] { real.Set(9.5f); });
      CHECK(real.Get() == 9.5f);
      CHECK(many.back().Get() == 39.f);
    }
  }

  // A pitch that another thread carries out (messageTurns) goes through a `.+` with the interval
  // of its own thread (#1705, #1708).
  TEST_CASE("number objects: a number that another thread carries out has its operand (#1716)") {
    struct Other {
      const char* type;
      const char* args;
    };
    for (const Other& middle : {Other{YSE::OBJ::G_ITER, ""}, Other{YSE::OBJ::G_UNPACK, "0"}}) {
      for (const char* type : {YSE::OBJ::G_ADD, YSE::OBJ::G_SWAP, YSE::OBJ::G_BITOR}) {
        CAPTURE(std::string(middle.type));
        CAPTURE(std::string(type));
        // One at a time from each thread. In a loop, one of them can leave more than can wait.
        constexpr int COUNT = 3000;
        Counts out;
        YSE::pHandle outHandle(&out);
        YSE::PATCHER::patcherImplementation patcher(1, nullptr);
        YSE::pHandle* const object = patcher.CreateObject(type, "");
        YSE::pHandle* const both = patcher.CreateObject(middle.type, middle.args);
        patcher.Connect(object, 0, &outHandle, 0);
        patcher.Connect(both, 0, object, 0);
        std::array<YSE::pHandle*, 2> from{};
        for (YSE::pHandle*& unpack : from) {
          unpack = patcher.CreateObject(YSE::OBJ::G_UNPACK, "0 0");
          patcher.Connect(unpack, 1, object, 1);
          patcher.Connect(unpack, 0, both, 0);
        }
        const std::string one = "1 2";
        const std::string two = "16 32";
        {
          TestHelpers::Together together([&] { from[1]->SetListData(0, two); });
          for (int i = 0; i < COUNT; i++)
            together(i % 256, [&] { from[0]->SetListData(0, one); });
        }
        const bool swap = std::string(type) == YSE::OBJ::G_SWAP;
        std::string came;
        for (const auto& [value, times] : out.of)
          came += std::to_string(times) + " times " + std::to_string(value) + ", ";
        CAPTURE(came);
        CHECK(out.of == std::map<int, int>{{swap ? 2 : 3, COUNT}, {swap ? 32 : 48, COUNT}});
      }
    }
  }

} // TEST_SUITE
