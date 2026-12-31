// Two things that happen to .metro, .tempo, .clocker or .seq at the same moment on two threads:
// two messages, or a message and a tick (issue #1700). None of them may wait for the other, and
// neither may get lost: after it the object runs at the interval that it was given, or it stands
// still when one of the two was a stop.
//
// Every pair is tried, on every clock that the object has: the beats of a domain clock, the
// timer thread, and the blocks of a synth voice. In the `clock` suite, because the cases move
// the domain clocks on themselves.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "clock/clockManager.h"
#include "headers/constants.hpp"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "patcher/time/TimerThread.h"
#include "patcher/time/clockBridge.h"
#include "patcher/time/messageScheduler.h"
#include "patcher/time/timerBridge.h"
#include "patcher/voiceSource.h"
#include "support/together.hpp"

namespace {

  using YSE::PATCHER::patcherImplementation;

  // Half a beat at 120 BPM.
  constexpr float kStepSeconds = 0.25f;
  constexpr float kTempo = 120.f;

  // Per pair. Without the guard of #1700 half of the pairs that go wrong do so in 5% of the
  // rounds or more.
  constexpr int ROUNDS = 1000;

  // Counts what comes out.
  struct Counter : TestHelpers::SinkBase {
    std::atomic<int> count{0};
    std::atomic<int> last{0};
    Counter() : SinkBase(false) {
      inputs.emplace_back(this, true, 0);
      inputs.back().RegisterInt([this](int value, int, YSE::THREAD) {
        last = value;
        count++;
      });
      inputs.back().RegisterBang([this](int, YSE::THREAD) { count++; });
    }
    const char* Type() const override {
      return "collision_counter";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}
  };

  enum class On { BEATS, TIMER, VOICE };

  // Two running clocks that are far apart.
  struct Clocks {
    Clocks() {
      auto& mgr = YSE::CLOCK::Manager();
      REQUIRE(mgr.createClock("hit.ahead", kTempo));
      mgr.update(5000.f); // beat 10,000
      REQUIRE(mgr.createClock("hit.behind", kTempo));
    }
    ~Clocks() {
      auto& mgr = YSE::CLOCK::Manager();
      mgr.destroyClock("hit.ahead");
      mgr.destroyClock("hit.behind");
      mgr.update(0.01f);
    }
    Clocks(const Clocks&) = delete;
    Clocks& operator=(const Clocks&) = delete;
    Clocks(Clocks&&) = delete;
    Clocks& operator=(Clocks&&) = delete;
  };

  // The time of the timers stands still, except in Rig::Step.
  struct TimerTime {
    const bool started = !YSE::PATCHER::TimerThread().offline();
    TimerTime() {
      YSE::PATCHER::TimerThread().StartOffline();
    }
    ~TimerTime() {
      if (started) YSE::PATCHER::TimerThread().StopOffline();
    }
    TimerTime(const TimerTime&) = delete;
    TimerTime& operator=(const TimerTime&) = delete;
    TimerTime(TimerTime&&) = delete;
    TimerTime& operator=(TimerTime&&) = delete;
  };

  struct Rig {
    Clocks clocks;
    TimerTime time;
    Counter out;
    YSE::pHandle outHandle{&out};
    On on;
    patcherImplementation source{1, nullptr}; // only a voice needs it
    std::unique_ptr<patcherImplementation> patcher;
    YSE::pHandle* obj = nullptr;

    Rig(On on, const char* type, const std::string& args) : on(on) {
      if (on == On::VOICE) {
        YSE::PATCHER::voiceDefinition definition;
        source.TakeDefinition(definition);
        patcher = std::make_unique<patcherImplementation>(source.Voices(), definition);
      } else {
        patcher = std::make_unique<patcherImplementation>(1, nullptr);
      }
      obj = patcher->CreateObject(type, args);
      REQUIRE(obj != nullptr);
      patcher->Connect(obj, 0, &outHandle, 0);
      for (const char* clock : {"clock hit.behind", "clock hit.ahead"})
        obj->SetListData(0, clock);
      patcher->Clocks()->WaitIdle();
    }

    // The time goes on, by `steps` of a step each. What is due by then comes with Run().
    void Pass(int steps) {
      if (on == On::BEATS) YSE::CLOCK::Manager().update(kStepSeconds * static_cast<float>(steps));
      ahead = steps;
      if (on == On::VOICE) {
        for (int i = 1; i < steps; i++)
          patcher->Calculate(YSE::T_DSP);
      }
    }
    void Run() {
      if (run) {
        run();
        return;
      }
      if (on == On::TIMER) {
        // 10 ms a step
        YSE::PATCHER::TimerThread().AdvanceOffline(static_cast<int>(YSE::SAMPLERATE / 100) * ahead);
        return;
      }
      patcher->Calculate(YSE::T_DSP);
    }
    int Step() {
      out.count = 0;
      Pass(1);
      Run();
      return out.count;
    }
    int ahead = 1;
    std::function<void()> run; // instead of what Run() does
  };

  // What the object has to do after the two.
  enum class After { RUNS, STANDS, EITHER };

  struct Event {
    std::string name;
    std::function<void()> happen;
  };

  struct Collision {
    Event first;
    Event second;
    After after;
  };

  struct Subject {
    std::unique_ptr<Rig> rig;
    // Outputs in two steps while it runs.
    int least = 2;
    int most = 2;
    // They are 0, 1, 2 and so on from the start.
    bool counts = false;
    // One that was held up is made up for in the next step.
    bool catchesUp = true;
    // What the scheduler and the timer thread hold for it while it runs.
    std::size_t wakeups = 1;
    std::function<void()> start;
    std::function<void()> stop;
    std::function<void()> wake; // starts it when it stands still
    std::function<void()> slow; // the interval: `slowSteps` or one step
    std::function<void()> fast;
    int slowSteps = 8;
    std::vector<Event> events;
  };

  const std::initializer_list<const char*> CLOCKS{"same clock", "new clock", "no clock"};

  bool Is(const Event& a, const Event& b, std::initializer_list<const char*> names) {
    for (const char* name : names)
      if (a.name == name || b.name == name) return true;
    return false;
  }

  // Every pair of the events, also of a message with itself.
  std::vector<Collision> Pairs(const Subject& s,
                               const std::function<After(const Event&, const Event&)>& after) {
    std::vector<Collision> pairs;
    for (std::size_t i = 0; i < s.events.size(); i++) {
      for (std::size_t j = i; j < s.events.size(); j++) {
        const Event& a = s.events[i];
        const Event& b = s.events[j];
        if (a.name == "tick" && b.name == "tick") continue; // on one thread always
        if (Is(a, b, {"new interval"}) && Is(a, b, {"same interval"})) continue;
        pairs.push_back({a, b, after(a, b)});
      }
    }
    return pairs;
  }

  void Collide(Subject& s, const std::string& what, const std::vector<Collision>& collisions) {
    Rig& rig = *s.rig;
    std::function<void()> other;
    TestHelpers::Together together([&other] { other(); });
    for (const Collision& c : collisions) {
      const bool retimes = Is(c.first, c.second, {"new interval"});
      int silent = 0; // or still at the old interval
      int goesOn = 0;
      int rate = 0;
      int armed = 0;
      int place = 0;
      int dead = 0;
      other = c.first.happen;
      for (int round = 0; round < ROUNDS; round++) {
        s.stop();
        rig.obj->SetListData(0, "clock hit.behind");
        if (retimes)
          s.slow();
        else
          s.fast();
        s.start();
        rig.Step();
        rig.Pass(retimes ? s.slowSteps - 1 : 1);
        together(round % 256, c.second.happen);
        YSE::PATCHER::TimerBridge().WaitIdle();

        rig.Step(); // may have what the collision held up
        const int outputs = rig.Step() + rig.Step();
        if (outputs == 0) {
          if (c.after == After::RUNS) silent++;
        } else {
          if (c.after == After::STANDS) goesOn++;
          if (outputs < s.least || outputs > s.most) rate++;
        }

        // One wakeup or timer for a run, and none is left behind by one that stopped.
        const std::size_t waiting =
            rig.patcher->Scheduler()->PendingCount() + YSE::PATCHER::TimerThread().size();
        if (waiting != (outputs != 0 ? s.wakeups : 0U)) armed++;

        // The start, a step, the collision and three steps make 5. A start in the
        // collision begins again. When what is due then comes first or last is not certain.
        if (s.counts && outputs != 0 && !retimes) {
          const int last = rig.out.last;
          const bool again = Is(c.first, c.second, {"start", "stop, start"});
          const bool exact = s.catchesUp && !again && Is(c.first, c.second, {"tick"}) &&
                             !Is(c.first, c.second, CLOCKS);
          if (again ? last < 2 || last > 4 : last < (exact ? 5 : 4) || last > 5) place++;
        }

        // The next start works.
        if (outputs == 0 && Is(c.first, c.second, {"stop", "start, stop"}) &&
            !Is(c.first, c.second, {"no clock"})) {
          s.wake();
          int woken = 0;
          for (int step = 0; step < (retimes ? s.slowSteps : 2); step++)
            woken += rig.Step();
          if (woken == 0) dead++;
        }
      }
      CAPTURE(what);
      CAPTURE(c.first.name);
      CAPTURE(c.second.name);
      CHECK(silent == 0);
      CHECK(goesOn == 0);
      CHECK(rate == 0);
      CHECK(armed == 0);
      CHECK(place == 0);
      CHECK(dead == 0);
    }
  }

  // Two messages of one thread keep their order when they collide with something.
  std::vector<Collision> InOrder(const Subject& s, const Event& with) {
    const Event on{"stop, start", [&s] {
                     s.stop();
                     s.start();
                   }};
    const Event off{"start, stop", [&s] {
                      s.start();
                      s.stop();
                    }};
    const Event tick{"tick", [rig = s.rig.get()] { rig->Run(); }};
    return {{tick, on, After::RUNS},
            {tick, off, After::STANDS},
            {with, on, After::RUNS},
            {with, off, After::STANDS}};
  }

  // The messages that .metro, .tempo and .clocker share.
  void AddEvents(Subject& s) {
    Rig* rig = s.rig.get();
    s.start = [rig] { rig->obj->SetIntData(0, 1); };
    s.stop = [rig] { rig->obj->SetIntData(0, 0); };
    // Not the same for .clocker: one that takes itself for running only goes back to 0.
    s.wake = [rig] { rig->obj->SetBang(0); };
    s.events.push_back({"tick", [rig] { rig->Run(); }});
    s.events.push_back({"start", s.start});
    s.events.push_back({"stop", s.stop});
    s.events.push_back({"same interval", s.fast});
    s.events.push_back({"new interval", s.fast});
    if (rig->on != On::BEATS) return;
    s.events.push_back({"same clock", [rig] { rig->obj->SetListData(0, "clock hit.behind"); }});
    s.events.push_back({"new clock", [rig] { rig->obj->SetListData(0, "clock hit.ahead"); }});
    s.events.push_back({"no clock", [rig] { rig->obj->SetListData(0, "clock"); }});
  }

  Subject MetroOrClocker(const char* type, On on) {
    Subject s;
    s.rig = std::make_unique<Rig>(on, type, "");
    Rig* rig = s.rig.get();
    switch (on) {
    case On::BEATS:
      s.fast = [rig] { rig->obj->SetListData(1, "8n"); };
      s.slow = [rig] { rig->obj->SetListData(1, "1n"); };
      break;
    case On::TIMER:
      s.fast = [rig] { rig->obj->SetIntData(1, 10); };
      s.slow = [rig] { rig->obj->SetIntData(1, 80); };
      break;
    case On::VOICE:
      s.fast = [rig] { rig->obj->SetIntData(1, 1); }; // less than a block
      s.slow = [rig] { rig->obj->SetIntData(1, 100); };
      s.slowSteps = static_cast<int>(0.1 * YSE::SAMPLERATE / YSE::STANDARD_BUFFERSIZE) + 1;
      if (std::string(type) == YSE::OBJ::G_METRO) {
        s.least = 2 * static_cast<int>(1000.0 * YSE::STANDARD_BUFFERSIZE / YSE::SAMPLERATE);
        s.most = s.least + 2;
      }
      break;
    }
    AddEvents(s);
    return s;
  }

  // What moves a .seq on: the beats of a clock, `tick` messages, or the blocks.
  enum class By { CLOCK, TICKS, BLOCKS };

  // A byte per step.
  void Tape(Rig& rig, By by, int bytes) {
    rig.obj->SetListData(0, "record");
    for (int i = 0; i < bytes; i++) {
      rig.obj->SetIntData(0, i);
      rig.patcher->Calculate(YSE::T_DSP);
    }
    rig.obj->SetListData(0, "stop");
    if (by != By::BLOCKS) rig.obj->SetListData(0, "hook 125"); // 2 ms is 250 ms, half a beat
  }

  Subject Seq(By by) {
    Subject s;
    s.rig = std::make_unique<Rig>(On::BEATS, YSE::OBJ::G_SEQ, "");
    Rig* rig = s.rig.get();
    Tape(*rig, by, 16);
    s.counts = true;
    s.start = [rig, by] {
      if (by == By::TICKS) rig->obj->SetListData(0, "clock");
      rig->obj->SetListData(0, by == By::BLOCKS ? "start" : "start -1");
    };
    s.stop = [rig] { rig->obj->SetListData(0, "stop"); };
    s.wake = s.start;
    s.catchesUp = by != By::BLOCKS;
    if (by == By::TICKS) s.wakeups = 0;
    s.fast = [] {};
    s.slow = [] {};
    if (by == By::TICKS) {
      rig->run = [rig] {
        for (int i = 0; i < 12; i++)
          rig->obj->SetListData(0, "tick");
      };
    }
    s.events.push_back({"tick", [rig] { rig->Run(); }});
    s.events.push_back({"start", s.start});
    s.events.push_back({"stop", s.stop});
    s.events.push_back({"tempo", [rig] { rig->obj->SetListData(0, "tempo 120"); }});
    if (by != By::CLOCK) return s;
    s.events.push_back({"same clock", [rig] { rig->obj->SetListData(0, "clock hit.behind"); }});
    s.events.push_back({"new clock", [rig] { rig->obj->SetListData(0, "clock hit.ahead"); }});
    s.events.push_back({"no clock", [rig] { rig->obj->SetListData(0, "clock"); }});
    return s;
  }

  // What a stop, a start and a `clock` without a name leave behind, for an object that
  // follows a new clock at once.
  After Follows(const Event& a, const Event& b) {
    if (Is(a, b, {"stop"})) return Is(a, b, {"start"}) ? After::EITHER : After::STANDS;
    if (Is(a, b, {"no clock"}))
      return Is(a, b, {"same clock", "new clock"}) ? After::EITHER : After::STANDS;
    return After::RUNS;
  }

  // And for .metro, where it waits for the next start.
  After Waits(const Event& a, const Event& b) {
    if (Is(a, b, {"stop"})) return Is(a, b, {"start"}) ? After::EITHER : After::STANDS;
    if (Is(a, b, {"no clock"}) && Is(a, b, {"start"})) return After::EITHER;
    return After::RUNS;
  }

} // namespace

TEST_SUITE("clock") {

  TEST_CASE("metro: no message or tick is lost when two of them collide (#1700)") {
    const std::vector<std::pair<On, std::string>> clocks{
        {On::BEATS, "metro beats"}, {On::TIMER, "metro timer"}, {On::VOICE, "metro voice"}};
    for (const auto& [on, name] : clocks) {
      Subject s = MetroOrClocker(YSE::OBJ::G_METRO, on);
      Collide(s, name, Pairs(s, Waits));
      Collide(s, name, InOrder(s, {"same interval", s.fast}));
    }
  }

  TEST_CASE("clocker: no message or tick is lost when two of them collide (#1700)") {
    const std::vector<std::pair<On, std::string>> clocks{
        {On::BEATS, "clocker beats"}, {On::TIMER, "clocker timer"}, {On::VOICE, "clocker voice"}};
    for (const auto& [on, name] : clocks) {
      Subject s = MetroOrClocker(YSE::OBJ::G_CLOCKER, on);
      Collide(s, name, Pairs(s, Follows));
      Collide(s, name, InOrder(s, {"same interval", s.fast}));
    }
  }

  TEST_CASE("tempo: no message or tick is lost when two of them collide (#1700)") {
    Subject s;
    s.rig = std::make_unique<Rig>(On::BEATS, YSE::OBJ::G_TEMPO, "hit.behind 120 1 8");
    s.fast = [rig = s.rig.get()] { rig->obj->SetIntData(2, 1); };
    s.slow = [rig = s.rig.get()] { rig->obj->SetIntData(2, 8); };
    s.counts = true;
    AddEvents(s);
    Collide(s, "tempo", Pairs(s, Follows));
    Collide(s, "tempo", InOrder(s, {"same interval", s.fast}));
  }

  TEST_CASE("seq: no message or step is lost when two of them collide (#1700)") {
    const std::vector<std::pair<By, std::string>> clocks{
        {By::CLOCK, "seq clock"}, {By::TICKS, "seq ticks"}, {By::BLOCKS, "seq blocks"}};
    for (const auto& [by, name] : clocks) {
      Subject s = Seq(by);
      Rig* rig = s.rig.get();
      const Event tempo{"tempo", [rig] { rig->obj->SetListData(0, "tempo 120"); }};
      Collide(s, name, Pairs(s, Follows));
      Collide(s, name, InOrder(s, tempo));

      // What changes the tape stops it as well. A new one for every round.
      s.start = [rig, by, start = s.start] {
        rig->obj->SetListData(0, "clear");
        Tape(*rig, by, 6);
        start();
      };
      const Event tick = s.events.front();
      Collide(s, name,
              {{tick, {"record", [rig] { rig->obj->SetListData(0, "record"); }}, After::STANDS},
               {tick, {"append", [rig] { rig->obj->SetListData(0, "append"); }}, After::STANDS},
               {tick, {"clear", [rig] { rig->obj->SetListData(0, "clear"); }}, After::STANDS}});
    }
  }

  TEST_CASE("metro: a start keeps the clock and the interval it came with (#1700)") {
    // The two messages after it are for the next start, also when a wakeup is in the way of
    // this one.
    auto& mgr = YSE::CLOCK::Manager();
    Subject s = MetroOrClocker(YSE::OBJ::G_METRO, On::BEATS);
    Rig& rig = *s.rig;
    int wrong = 0;
    TestHelpers::Together together([&rig] { rig.Run(); });
    for (int round = 0; round < ROUNDS; round++) {
      s.stop();
      rig.obj->SetListData(0, "clock hit.behind");
      s.fast();
      s.start();
      rig.Step();
      rig.Pass(1);
      together(round % 256, [&] {
        s.start();
        rig.obj->SetListData(0, "clock hit.ahead");
        rig.obj->SetIntData(1, 1000);
      });
      mgr.setTempo("hit.ahead", 0.f, 0.f);
      rig.Step();
      if (rig.Step() + rig.Step() != 2) wrong++;
      mgr.setTempo("hit.ahead", kTempo, 0.f);
    }
    CHECK(wrong == 0);
  }

  TEST_CASE("metro, clocker: a start on beats and one on milliseconds leave one run (#1700)") {
    // One after the other the second replaces the first, so together there is one as well.
    for (const char* type : {YSE::OBJ::G_METRO, YSE::OBJ::G_CLOCKER}) {
      for (const On on : {On::BEATS, On::VOICE}) {
        CAPTURE(type);
        const bool voice = on == On::VOICE;
        CAPTURE(voice);
        Subject s = MetroOrClocker(type, on);
        Rig& rig = *s.rig;
        // Both clocks go on: half a beat, and 10 ms or a block.
        const auto step = [&rig] {
          rig.out.count = 0;
          YSE::CLOCK::Manager().update(kStepSeconds);
          rig.patcher->Calculate(YSE::T_DSP);
          YSE::PATCHER::TimerThread().AdvanceOffline(static_cast<int>(YSE::SAMPLERATE / 100));
          return rig.out.count.load();
        };
        int wrong = 0;
        TestHelpers::Together together([&] {
          rig.obj->SetListData(1, "8n");
          rig.obj->SetIntData(0, 1);
        });
        for (int round = 0; round < ROUNDS; round++) {
          together(round % 256, [&] {
            rig.obj->SetIntData(1, voice ? 1 : 10);
            rig.obj->SetIntData(0, 1);
          });
          step();
          const int outputs = step() + step();
          const bool beats = outputs == 2;
          const bool millis = outputs >= s.least && outputs <= s.most;
          if (!beats && !millis) wrong++;
          rig.obj->SetIntData(0, 0);
          if (step() != 0 || rig.patcher->Scheduler()->PendingCount() != 0 ||
              !YSE::PATCHER::TimerThread().empty())
            wrong++;
        }
        CHECK(wrong == 0);
      }
    }
  }

} // TEST_SUITE
