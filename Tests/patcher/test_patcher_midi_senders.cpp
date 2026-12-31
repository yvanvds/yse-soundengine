// Two threads that send to one of the objects that build a MIDI message (issue #1707), for
// example the host and a sequencer in the patch. A number that comes in goes out once: not twice
// with the number of the other thread lost, and not with a velocity, controller or channel that
// the other one stored. A note-off that goes wrong is a note that hangs.
//
// An outlet delivers on the thread that sends. So each thread can hold what it hears against
// what the object sends for the same number when it is alone.

#include <doctest/doctest.h>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/inlet.h"
#include "patcher/midi/mMidiFlush.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"

namespace {

  using YSE::PATCHER::messageEventScope;

  // What arrives on the calling thread, one "144 60 100;" for each message in either spelling.
  struct Heard : TestHelpers::SinkBase {
    Heard() : SinkBase(false) {
      inputs.emplace_back(this, false, 0);
      inputs.back().RegisterList([this](const std::string& message, int, YSE::THREAD) {
        if (keep) {
          const bool binary =
              !message.empty() && static_cast<unsigned char>(message.front()) >= 0x80;
          if (binary)
            for (const char byte : message)
              Mine() += std::to_string(static_cast<unsigned char>(byte)) + " ";
          else
            Mine() += message + " ";
          Mine().back() = ';';
        }
        if (const auto first = std::exchange(During(), nullptr)) first();
      });
    }
    const char* Type() const override {
      return "midi_senders_sink";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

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

  struct Sender {
    const char* type;
    const char* args;
    int hot; // the inlet that sends
    int top; // and its highest number
    std::vector<int> cold; // the inlets that store
    std::array<std::vector<int>, 2> stored; // and what each of two threads stores there
  };

  std::vector<Sender> Senders() {
    std::vector<Sender> all{
        {YSE::OBJ::M_NOTEON, "3", 0, 127, {1}, {{{0}, {100}}}},
        {YSE::OBJ::M_NOTEOFF, "3", 0, 127, {1}, {{{0}, {100}}}},
        {YSE::OBJ::M_XNOTEOUT, "3", 0, 127, {1, 2}, {{{0, 10}, {100, 90}}}},
        {YSE::OBJ::M_POLYPRESS, "3", 0, 127, {1}, {{{0}, {100}}}},
        {YSE::OBJ::M_CONTROL, "3 7", 0, 127, {}, {}},
        {YSE::OBJ::M_CHANPRESS, "3", 0, 127, {}, {}},
        {YSE::OBJ::M_PROGCHANGE, "3", 0, 127, {}, {}},
        {YSE::OBJ::M_BENDOUT, "3", 0, 127, {}, {}},
        {YSE::OBJ::M_XBENDOUT, "3", 0, 16383, {}, {}},
        {YSE::OBJ::M_XBENDOUT2, "3", 0, 127, {1}, {{{5}, {99}}}},
        {YSE::OBJ::M_XCTLOUT, "3", 0, 16383, {1}, {{{3}, {20}}}},
        {YSE::OBJ::M_RPNOUT, "3", 0, 16383, {1}, {{{130}, {1000}}}},
        {YSE::OBJ::M_NRPNOUT, "3", 0, 16383, {1}, {{{130}, {1000}}}},
        {YSE::OBJ::M_MPECONFIG, "1", 0, 15, {}, {}},
    };
    for (int inlet = 0; inlet < 6; inlet++)
      all.push_back({YSE::OBJ::M_FORMAT, "", inlet, 127, {6}, {{{1}, {10}}}});
    for (int inlet = 0; inlet < 4; inlet++)
      all.push_back(
          {YSE::OBJ::M_MPEFORMAT, "", inlet, inlet == 1 ? 16383 : 127, {4}, {{{1}, {10}}}});
    return all;
  }

  constexpr int NUMBERS = 64; // that each thread sends

  struct SenderRig {
    Heard out;
    Sender sender;
    std::unique_ptr<YSE::PATCHER::pObject> obj;

    explicit SenderRig(const Sender& what)
      : sender(what), obj(YSE::PATCHER::Register().Get(what.type)) {
      REQUIRE(obj != nullptr);
      if (*what.args != '\0') obj->SetParams(what.args);
      TestHelpers::Wire(*obj, 0, out);
    }

    void Store(int who) {
      for (std::size_t i = 0; i < sender.cold.size(); i++)
        obj->GetInlet(sender.cold[i])->SetInt(sender.stored[who][i], YSE::T_GUI);
    }
    // The numbers of the two threads differ.
    void Number(int who, int n) {
      const int number = (n % NUMBERS + who * NUMBERS) * sender.top / 127;
      obj->GetInlet(sender.hot)->SetInt(number, YSE::T_GUI);
    }
    // All of it, as `.unpack` and `.notein` send it. `between` is what happens after the values
    // that are stored.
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

  std::string Name(const Sender& sender) {
    return std::string(sender.type) + ", inlet " + std::to_string(sender.hot);
  }

} // namespace

TEST_SUITE("patcher") {

  TEST_CASE("midi senders: a number goes out once when two threads send (#1707)") {
    constexpr int ROUNDS = 250;
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      std::array<std::vector<std::string>, 2> alone;
      for (int who = 0; who < 2; who++)
        for (int n = 0; n < NUMBERS; n++)
          alone[who].push_back(Sent([&] { rig.Play(who, n); }));
      REQUIRE(alone[0] != alone[1]);

      std::atomic<int> ready{0};
      std::array<int, 2> wrong{};
      std::array<std::string, 2> example;
      const auto run = [&](int who) {
        ready++;
        while (ready < 2) {}
        for (int i = 0; i < ROUNDS * NUMBERS; i++) {
          const int n = i % NUMBERS;
          const std::string came = Sent([&] { rig.Play(who, n); });
          if (came == alone[who][n]) continue;
          if (wrong[who]++ == 0) example[who] = alone[who][n] + " became " + came;
        }
      };
      std::thread other(run, 1);
      run(0);
      other.join();
      CAPTURE(example[0]);
      CAPTURE(example[1]);
      CHECK(wrong[0] == 0);
      CHECK(wrong[1] == 0);
    }
  }

  TEST_CASE("midi senders: a number keeps what was stored in its own event (#1707)") {
    for (const Sender& sender : Senders()) {
      if (sender.cold.empty()) continue;
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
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

  TEST_CASE("midi senders: what is stored on its own is for every thread (#1707)") {
    for (const Sender& sender : Senders()) {
      if (sender.cold.empty()) continue;
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      const std::string low = Sent([&] {
        rig.Store(0);
        rig.Number(0, 5);
      });
      const std::string high = Sent([&] {
        rig.Store(1);
        rig.Number(0, 5);
      });
      REQUIRE(low != high);
      // A slider on another thread, also after this thread stored something itself.
      OnAnotherThread([&] { rig.Store(0); });
      CHECK(Sent([&] { rig.Number(0, 5); }) == low);
      rig.Store(0);
      OnAnotherThread([&] { rig.Store(1); });
      CHECK(Sent([&] { rig.Number(0, 5); }) == high);
    }
  }

  // `.xctlout`, `.rpnout`, `.nrpnout` and `.mpeconfig` send more than one message for a number.
  TEST_CASE("midi senders: all messages of a number are of that number (#1707)") {
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      const std::string mine = Sent([&] { rig.Play(0, 5); });
      const std::string others = Sent([&] { rig.Play(1, 60); });
      std::string came;
      CHECK(Sent([&] {
              Heard::During() = [&] {
                OnAnotherThread([&] { came = Sent([&] { rig.Play(1, 60); }); });
              };
              rig.Play(0, 5);
            }) == mine);
      CHECK(came == others);
    }
  }

  TEST_CASE("midi senders: two threads that play into one patch leave no note (#1707)") {
    // Each thread has an `.unpack`, or a `.midiparse`, that sends a note over more than one inlet.
    for (const bool channels : {false, true}) {
      CAPTURE(channels);
      YSE::PATCHER::patcherImplementation patcher(1, nullptr);
      YSE::pHandle* sender =
          patcher.CreateObject(channels ? YSE::OBJ::M_FORMAT : YSE::OBJ::M_XNOTEOUT, "");
      YSE::pHandle* flush = patcher.CreateObject(YSE::OBJ::M_MIDIFLUSH, "");
      patcher.Connect(sender, 0, flush, 0);
      const auto play = [&patcher, sender, channels](int who) -> std::function<void()> {
        YSE::pHandle* from = patcher.CreateObject(channels ? YSE::OBJ::M_PARSE : YSE::OBJ::G_UNPACK,
                                                  channels ? "" : "0 0");
        patcher.Connect(from, 0, sender, 0);
        patcher.Connect(from, channels ? 6 : 1, sender, channels ? 6 : 1);
        const std::string status = channels ? std::to_string(144 + who) + " " : "";
        return [from, status, who] {
          for (int note = 0; note < 10000; note++) {
            const std::string pitch = std::to_string((note % 50) + (who * 50));
            from->SetListData(0, status + pitch + " 100");
            from->SetListData(0, status + pitch + " 0");
          }
        };
      };
      const auto low = play(0);
      const auto high = play(1);
      std::thread other(low);
      high();
      other.join();
      CHECK(
          static_cast<YSE::PATCHER::mMidiFlush*>(patcher.GetObjectFromID(flush->GetID()))->Held() ==
          0);
    }
  }

  TEST_CASE("midi senders: the channel can change while another thread sends (#1707)") {
    for (const Sender& sender : Senders()) {
      if (*sender.args == '\0') continue;
      const std::string name = Name(sender);
      CAPTURE(name);
      Heard out; // before the patcher (#967)
      YSE::PATCHER::patcherImplementation patcher(1, nullptr);
      YSE::pHandle* obj = patcher.CreateObject(sender.type, "0");
      TestHelpers::Wire(*patcher.GetObjectFromID(obj->GetID()), 0, out);
      patcher.CreateObject(YSE::OBJ::M_NOTEON, ""); // publishes the cord
      const auto send = [&] { obj->SetIntData(0, 5); };
      const std::string first = Sent(send);
      obj->SetParams("1");
      const std::string second = Sent(send);
      REQUIRE(first != second);
      std::atomic<bool> stop{false};
      std::thread other([&] {
        for (int i = 0; !stop; i++)
          obj->SetParams(i % 2 == 0 ? "0" : "1");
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

  TEST_CASE("midi senders: a message allocates nothing (#1707)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      rig.out.keep = false;
      int allocations = -1;
      OnAnotherThread([&] {
        const TestHelpers::ProbeScope probe;
        for (int n = 0; n < 100; n++)
          rig.Play(n % 2, n);
        allocations = TestHelpers::g_alloc_count.load();
      });
      CHECK(allocations == 0);
    }
  }

} // TEST_SUITE
