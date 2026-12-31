// Two threads that send to one of the objects that build a MIDI message (issue #1707), for
// example the host and a sequencer in the patch. A number that comes in goes out once: not twice
// with the number of the other thread lost, and not with a velocity, controller or channel that
// the other one stored. A note-off that goes wrong is a note that hangs. And when a number is
// more than one message, as in .rpnout, these stay together (issue #1715).
//
// An outlet delivers on the thread that sends. So each thread can hold what it hears against
// what the object sends for the same number when it is alone. Where a number waits for the other
// thread, that thread can send it. Then the order over both threads is what counts.

#include <doctest/doctest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "headers/enums.hpp"
#include "patcher/inlet.h"
#include "patcher/midi/mMidiFlush.h"
#include "patcher/midi/mMidiRpnOut.h"
#include "patcher/midi/mMidiXOut.h"
#include "patcher/midi/mMpe.h"
#include "patcher/midi/mSysEx.h"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcherImplementation.h"
#include "patcher/sinks.hpp"
#include "support/alloc_probe.hpp"
#include "support/together.hpp"

namespace {

  using YSE::PATCHER::messageEventScope;

  // What arrives on the calling thread, one "144 60 100;" for each message in either spelling.
  struct Heard : TestHelpers::SinkBase {
    Heard() : SinkBase(false) {
      inputs.emplace_back(this, false, 0);
      inputs.back().RegisterList([this](const std::string& message, int, YSE::THREAD) {
        if (keep) {
          const std::string text = Text(message);
          Mine() += text;
          if (inOrder) {
            const std::scoped_lock lock(mutex_);
            order_ += text;
          }
        }
        if (const auto first = std::exchange(During(), nullptr)) first();
      });
    }
    const char* Type() const override {
      return "midi_senders_sink";
    }
    void Calculate(YSE::THREAD) override {}
    void SetMessage(const std::string&, float) override {}

    static std::string Text(const std::string& message) {
      std::string text;
      if (!message.empty() && static_cast<unsigned char>(message.front()) >= 0x80)
        for (const char byte : message)
          text += std::to_string(static_cast<unsigned char>(byte)) + " ";
      else
        text = message + " ";
      text.back() = ';';
      return text;
    }
    // What arrived on every thread, in the order in which it did. With `inOrder`.
    std::string TakeOrder() {
      const std::scoped_lock lock(mutex_);
      return std::exchange(order_, std::string());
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
    bool inOrder = false; // takes a lock, and that keeps threads apart that have to meet

  private:
    std::mutex mutex_;
    std::string order_;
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
        {YSE::OBJ::M_SXFORMAT, "240 67 $i1 $i2 247", 0, 127, {1}, {{{0}, {100}}}},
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

  // How many messages the object sends for one number.
  int MessagesOf(SenderRig& rig) {
    const std::string sent = Sent([&rig] { rig.Play(0, 5); });
    return static_cast<int>(std::count(sent.begin(), sent.end(), ';'));
  }

  // Numbers that a sender of more than one message did not send.
  std::uint64_t Dropped(const SenderRig& rig) {
    const YSE::PATCHER::pObject* const obj = rig.obj.get();
    if (const auto* rpn = dynamic_cast<const YSE::PATCHER::mRpnOutBase*>(obj))
      return rpn->Dropped();
    if (const auto* xctl = dynamic_cast<const YSE::PATCHER::mXCtlOut*>(obj)) return xctl->Dropped();
    const auto* mpe = dynamic_cast<const YSE::PATCHER::mMpeConfig*>(obj);
    REQUIRE(mpe != nullptr);
    return mpe->Dropped();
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
      if (MessagesOf(rig) > 1) continue; // below: the other thread can send a number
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
  TEST_CASE(
      "midi senders: a number that comes in while another is sent goes out after it (#1715)") {
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      const bool waits = MessagesOf(rig) > 1;
      const std::string mine = Sent([&] { rig.Play(0, 5); });
      const std::string others = Sent([&] { rig.Play(1, 60); });
      rig.out.inOrder = true;
      std::string came;
      const std::string here = Sent([&] {
        Heard::During() = [&] { OnAnotherThread([&] { came = Sent([&] { rig.Play(1, 60); }); }); };
        rig.Play(0, 5);
      });
      CHECK(here == (waits ? mine + others : mine));
      CHECK(came == (waits ? "" : others));
      CHECK(rig.out.TakeOrder() == mine + others);
    }
  }

  TEST_CASE("midi senders: the messages of a number stay together when two threads send (#1715)") {
    constexpr int ROUNDS = 2000;
    constexpr int BURST = 8; // of each thread, so that there is room for all that has to wait
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      const int messages = MessagesOf(rig);
      if (messages == 1) continue;
      std::array<std::vector<std::string>, 2> alone;
      for (int who = 0; who < 2; who++)
        for (int n = 0; n < NUMBERS; n++)
          alone[who].push_back(Sent([&] { rig.Play(who, n); }));
      rig.out.inOrder = true;

      int first = 0;
      const auto burst = [&](int who) {
        for (int n = first; n < first + BURST; n++)
          rig.Play(who, n % NUMBERS);
        Heard::Mine().clear();
      };
      TestHelpers::Together together([&burst] { burst(1); });
      int wrong = 0; // numbers of which the messages are not in one piece
      int missing = 0;
      std::string example;
      for (int round = 0; round < ROUNDS; round++) {
        first = round * BURST;
        together(round % 64, [&burst] { burst(0); });
        const std::string order = rig.out.TakeOrder();
        std::array<int, 2> next{first, first}; // each thread keeps its own order
        for (std::size_t at = 0; at < order.size();) {
          std::size_t end = at;
          for (int i = 0; i < messages && end < order.size(); i++)
            end = order.find(';', end) + 1;
          const std::string piece = order.substr(at, end - at);
          at = end;
          bool right = false;
          for (int who = 0; who < 2 && !right; who++) {
            right = next[who] < first + BURST && piece == alone[who][next[who] % NUMBERS];
            if (right) next[who]++;
          }
          if (right) continue;
          if (wrong++ == 0) example = piece;
        }
        missing += 2 * (first + BURST) - next[0] - next[1];
      }
      CAPTURE(example);
      CHECK(wrong == 0);
      CHECK(missing == 0);
      CHECK(Dropped(rig) == 0);
    }
  }

  TEST_CASE("midi senders: the last of more numbers than can wait are sent (#1715)") {
    constexpr int COUNT = 200;
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      if (MessagesOf(rig) == 1) continue;
      std::string expected = Sent([&] { rig.Play(0, 5); });
      std::vector<std::string> others;
      others.reserve(COUNT);
      for (int n = 0; n < COUNT; n++)
        others.push_back(Sent([&] { rig.Play(1, n); }));
      const std::string came = Sent([&] {
        Heard::During() = [&] {
          OnAnotherThread([&] {
            for (int n = 0; n < COUNT; n++)
              rig.Play(1, n);
          });
        };
        rig.Play(0, 5);
      });
      const int dropped = static_cast<int>(Dropped(rig));
      REQUIRE(dropped > 0);
      CHECK(dropped <= COUNT - 16);
      for (int n = dropped; n < COUNT; n++)
        expected += others[n];
      CHECK(came == expected);
    }
  }

  // As before #1715: the ones that send more than one message do not wait for themselves.
  TEST_CASE("midi senders: a number that comes back from the outlet is sent at once (#1715)") {
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      if (MessagesOf(rig) == 1) continue;
      const std::string mine = Sent([&] { rig.Play(0, 5); });
      const std::string others = Sent([&] { rig.Play(1, 60); });
      const std::string came = Sent([&] {
        Heard::During() = [&] { rig.Play(1, 60); };
        rig.Play(0, 5);
      });
      const std::size_t first = mine.find(';') + 1;
      CHECK(came == mine.substr(0, first) + others + mine.substr(first));
      CHECK(Dropped(rig) == 0);
    }
  }

  // The device behind `.rpnout` has one parameter selected at a time.
  TEST_CASE("rpnout: two threads in one patch each write to their own parameter (#1715)") {
    struct Device : TestHelpers::SinkBase {
      Device() : SinkBase(false) {
        inputs.emplace_back(this, false, 0);
        inputs.back().RegisterList([this](const std::string& message, int, YSE::THREAD) {
          REQUIRE(message.size() == 3);
          const int number = static_cast<unsigned char>(message[2]);
          const std::scoped_lock lock(mutex);
          switch (message[1]) {
          case 101:
          case 99:
            parameter = number * 128;
            break;
          case 100:
          case 98:
            parameter += number;
            break;
          case 6:
            coarse = number;
            break;
          case 38:
            // Below, thread 0 writes low values to parameter 1, and thread 1 high ones to 2.
            writes++;
            if (parameter != (coarse < 64 ? 1 : 2)) wrong++;
            break;
          default:
            break;
          }
        });
      }
      const char* Type() const override {
        return "midi_senders_device";
      }
      void Calculate(YSE::THREAD) override {}
      void SetMessage(const std::string&, float) override {}
      std::mutex mutex;
      int parameter = 0;
      int coarse = 0;
      int writes = 0;
      int wrong = 0;
    };
    for (const char* type : {YSE::OBJ::M_RPNOUT, YSE::OBJ::M_NRPNOUT}) {
      CAPTURE(type);
      Device device; // before the patcher (#967)
      YSE::pHandle deviceHandle(&device);
      YSE::PATCHER::patcherImplementation patcher(1, nullptr);
      YSE::pHandle* sender = patcher.CreateObject(type, "");
      patcher.Connect(sender, 0, &deviceHandle, 0);
      const auto play = [&patcher, sender](int who) -> std::function<void()> {
        YSE::pHandle* from = patcher.CreateObject(YSE::OBJ::G_UNPACK, "0 0");
        patcher.Connect(from, 0, sender, 0);
        patcher.Connect(from, 1, sender, 1);
        return [from, who] {
          for (int i = 0; i < 20000; i++) {
            const int value = (i % 8000) + (who * 8192);
            from->SetListData(0, std::to_string(value) + (who == 0 ? " 1" : " 2"));
          }
        };
      };
      const auto low = play(0);
      const auto high = play(1);
      std::thread other(low);
      high();
      other.join();
      CHECK(device.wrong == 0);
      const auto* const obj =
          static_cast<const YSE::PATCHER::mRpnOutBase*>(patcher.GetObjectFromID(sender->GetID()));
      if (obj->Dropped() == 0) CHECK(device.writes == 40000);
    }
  }

  TEST_CASE("sxformat: a message has its own nine numbers when two threads send (#1715)") {
    YSE::PATCHER::mSxFormat obj;
    obj.SetParams("240 $i1 $i2 $i3 $i4 $i5 $i6 $i7 $i8 $i9 sum 247");
    Heard out;
    TestHelpers::Wire(obj, 0, out);
    const auto play = [&obj](int n, bool list) {
      if (list) {
        std::string text;
        for (int inlet = 0; inlet < 9; inlet++)
          text += std::to_string((n + inlet * 3) % 128) + " ";
        obj.GetInlet(0)->SetList(text, YSE::T_GUI);
        return;
      }
      const messageEventScope event;
      for (int inlet = 8; inlet >= 0; inlet--)
        obj.GetInlet(inlet)->SetInt((n + inlet * 3) % 128, YSE::T_GUI);
    };
    std::vector<std::string> alone;
    for (int n = 0; n < 128; n++) {
      alone.push_back(Sent([&] { play(n, true); }));
      REQUIRE(Sent([&] { play(n, false); }) == alone.back());
    }
    std::atomic<int> ready{0};
    std::array<int, 2> wrong{};
    const auto run = [&](int who) {
      ready++;
      while (ready < 2) {}
      for (int i = 0; i < 20000; i++) {
        const int n = (i + who * 64) % 128;
        if (Sent([&] { play(n, i % 2 == 0); }) != alone[n]) wrong[who]++;
      }
    };
    std::thread other(run, 1);
    run(0);
    other.join();
    CHECK(wrong[0] == 0);
    CHECK(wrong[1] == 0);
  }

  TEST_CASE("sxformat: what comes back from the outlet is stored and not sent (#1715)") {
    YSE::PATCHER::mSxFormat obj;
    obj.SetParams("240 $i1 $i2 247");
    Heard out;
    TestHelpers::Wire(obj, 0, out);
    TestHelpers::Wire(obj, 0, obj);
    CHECK(Sent([&] { obj.GetInlet(0)->SetList("3 4", YSE::T_GUI); }) == "240 3 4 247;");
    CHECK(obj.Dropped() == 1);
    CHECK(Sent([&] { obj.GetInlet(0)->SetBang(YSE::T_GUI); }) == "240 127 3 247;");
    CHECK(obj.Dropped() == 2);
  }

  TEST_CASE("sxformat: the longest message allocates nothing (#1715)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    std::string bytes;
    for (int i = 0; i < YSE::PATCHER::mSxFormat::MAX_BYTES; i++)
      bytes += i == 0 ? "255" : " 255";
    YSE::PATCHER::mSxFormat obj;
    obj.SetParams(bytes);
    Heard out;
    TestHelpers::Wire(obj, 0, out);
    CHECK(Sent([&] { obj.GetInlet(0)->SetBang(YSE::T_GUI); }) == bytes + ";");
    out.keep = false;
    const TestHelpers::ProbeScope probe;
    obj.GetInlet(0)->SetBang(YSE::T_GUI);
    CHECK(TestHelpers::g_alloc_count.load() == 0);
  }

  TEST_CASE("sxformat: a number stays with its event, however many messages that sends (#1715)") {
    // An address that is set once, and then a message for each byte of a dump: far more numbers
    // than a thread remembers.
    YSE::PATCHER::mSxFormat obj;
    obj.SetParams("$i1 $i2 $i3");
    Heard out;
    TestHelpers::Wire(obj, 0, out);
    const auto set = [&obj](int inlet, int value) {
      obj.GetInlet(inlet)->SetInt(value, YSE::T_GUI);
    };
    const messageEventScope event;
    set(2, 7);
    OnAnotherThread([&] { set(2, 99); });
    for (int n = 0; n < 100; n++) {
      set(1, n);
      CHECK(Sent([&] { set(0, n); }) == std::to_string(n) + " " + std::to_string(n) + " 7;");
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
      // `.sxformat` has no channel, and `.midiformat` and `.mpeformat` have it on an inlet.
      if (*sender.args == '\0' || std::string(sender.type) == YSE::OBJ::M_SXFORMAT) continue;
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

  TEST_CASE("midi senders: a message that finds another one allocates nothing (#1715)") {
    if (!TestHelpers::probeCountsAllocations()) return;
    for (const Sender& sender : Senders()) {
      const std::string name = Name(sender);
      CAPTURE(name);
      SenderRig rig(sender);
      rig.out.keep = false;
      std::atomic<bool> held{false};
      std::atomic<bool> go{false};
      int busy = -1;
      std::thread other([&] {
        Heard::During() = [&] {
          held = true;
          while (!go)
            std::this_thread::yield();
        };
        const TestHelpers::ProbeScope probe;
        rig.Play(0, 5);
        busy = TestHelpers::g_alloc_count.load(); // also of all that it sends for this thread
      });
      while (!held)
        std::this_thread::yield();
      int waits = -1;
      {
        const TestHelpers::ProbeScope probe;
        for (int n = 0; n < 200; n++)
          rig.Play(1, n);
        waits = TestHelpers::g_alloc_count.load();
      }
      go = true;
      other.join();
      CHECK(waits == 0);
      CHECK(busy == 0);
    }
  }

} // TEST_SUITE
