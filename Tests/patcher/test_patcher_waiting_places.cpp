// Where a message waits when two threads meet in an object that passes notes on: in places that
// all objects of the process share (issue #1713). So an object that gets more than it can handle
// must leave places for the others, no place may stay taken, and when every place is taken a
// note-off still has to go through.
//
// What the objects do with the messages is in test_patcher_either_order.cpp.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "patcher/genericObjects/gBondo.h"
#include "patcher/meeting.hpp"
#include "patcher/midi/byteTurns.h"
#include "patcher/midi/controlTurns.h"
#include "patcher/midi/mBorax.h"
#include "patcher/midi/mFlush.h"
#include "patcher/midi/mMidiCodec.h"
#include "patcher/midi/mMidiFlush.h"
#include "patcher/midi/mMidiRpnOut.h"
#include "patcher/midi/mPoly.h"
#include "patcher/midi/mSustain.h"
#include "patcher/midi/noteTurns.h"
#include "patcher/sendTexts.h"
#include "patcher/time/gLine.h"
#include "patcher/waitingQueue.h"

namespace {

  using TestHelpers::meeting::During;
  using TestHelpers::meeting::Rig;
  using YSE::PATCHER::largePlace;
  using YSE::PATCHER::smallPlace;
  using YSE::PATCHER::waitingQueue;

  // Every place of one size that was free, for as long as this lives.
  template <typename Place> struct TakenPlaces {
    std::vector<Place*> all;

    TakenPlaces() {
      while (Place* const place = Place::Take())
        all.push_back(place);
    }
    ~TakenPlaces() {
      for (Place* const place : all)
        place->Release();
    }
    TakenPlaces(const TakenPlaces&) = delete;
    TakenPlaces& operator=(const TakenPlaces&) = delete;
    TakenPlaces(TakenPlaces&&) = delete;
    TakenPlaces& operator=(TakenPlaces&&) = delete;
  };

  bool AllFree() {
    return TakenPlaces<smallPlace>().all.size() == smallPlace::COUNT &&
           TakenPlaces<largePlace>().all.size() == largePlace::COUNT;
  }

  // Sends `message`, and `others` from another thread in the middle of it, while there is no
  // place to wait in.
  template <typename Object>
  void DuringWithoutPlaces(Rig<Object>& rig, const std::string& message,
                           const std::vector<std::string>& others) {
    const TakenPlaces<smallPlace> small;
    const TakenPlaces<largePlace> large;
    During(rig, {0, message}, [&] {
      for (const std::string& text : others)
        rig.Send({0, text});
    });
  }

} // namespace

TEST_SUITE("patcher") {

  // ─── the queue ────────────────────────────────────────────────────────────

  TEST_CASE("waiting places: an object has none of its own (#1713)") {
    CHECK(sizeof(YSE::PATCHER::noteTurns) <= 64);
    CHECK(sizeof(YSE::PATCHER::byteTurns) == sizeof(YSE::PATCHER::noteTurns));
    CHECK(AllFree());
  }

  TEST_CASE("waiting places: a full queue takes nothing, or the newest for the oldest (#1713)") {
    waitingQueue<int> queue(3);
    CHECK(queue.empty());
    CHECK_FALSE(queue.ready());
    for (const int item : {1, 2, 3})
      CHECK(queue.try_push(item));
    CHECK(queue.ready());
    CHECK_FALSE(queue.try_push(4));
    int item = 5;
    CHECK_FALSE(queue.try_push_newest(item));
    CHECK(item == 1); // the one that was lost, and no other
    for (const int next : {2, 3, 5}) {
      CHECK_FALSE(queue.empty());
      REQUIRE(queue.try_pop(item));
      CHECK(item == next);
    }
    CHECK_FALSE(queue.try_pop(item));
    CHECK(queue.empty());

    item = 6;
    CHECK(queue.try_push_newest(item));
    REQUIRE(queue.try_pop(item));
    CHECK(item == 6);
    CHECK(AllFree());
  }

  TEST_CASE(
      "waiting places: the newest keeps a place of its own queue when all are taken (#1713)") {
    waitingQueue<int> queue(3);
    REQUIRE(queue.try_push(1));
    int item = 2;
    {
      const TakenPlaces<smallPlace> small;
      CHECK_FALSE(queue.try_push(item));
      CHECK_FALSE(queue.try_push_newest(item));
      CHECK(item == 1);
      REQUIRE(queue.try_pop(item)); // which gives the place back
      CHECK(item == 2);
      const TakenPlaces<smallPlace> last;
      CHECK(last.all.size() == 1);
      item = 3;
      CHECK_FALSE(queue.try_push_newest(item)); // nothing of this queue to give way
      CHECK(item == 3);
      CHECK(queue.empty());
    }
    CHECK(AllFree());
  }

  TEST_CASE("waiting places: every message comes out once or is lost once (#1713)") {
    constexpr int THREADS = 3;
    constexpr int MESSAGES = 40000;
    struct Numbered {
      int thread;
      int number;
    };
    waitingQueue<Numbered> queue(4);
    std::vector<std::atomic<int>> seen(static_cast<std::size_t>(THREADS) * MESSAGES);
    const auto see = [&seen](const Numbered& message) {
      seen[(static_cast<std::size_t>(message.thread) * MESSAGES) +
           static_cast<std::size_t>(message.number)]++;
    };
    std::atomic<int> busy{THREADS};
    std::vector<std::thread> threads;
    threads.reserve(THREADS);
    for (int thread = 0; thread < THREADS; thread++) {
      threads.emplace_back([&, thread] {
        for (int number = 0; number < MESSAGES; number++) {
          Numbered message{thread, number};
          if (!queue.try_push_newest(message)) see(message);
        }
        busy--;
      });
    }
    std::vector<int> last(THREADS, -1);
    int wrong = 0;
    const auto drain = [&] {
      Numbered message{};
      while (queue.try_pop(message)) {
        see(message);
        int& before = last[static_cast<std::size_t>(message.thread)];
        if (message.number <= before) wrong++;
        before = message.number;
      }
    };
    while (busy > 0)
      drain();
    for (std::thread& thread : threads)
      thread.join();
    drain();
    CHECK(queue.empty());
    CHECK(wrong == 0); // the order of each thread
    for (const auto& times : seen)
      if (times != 1) wrong++;
    CHECK(wrong == 0);
    CHECK(AllFree());
  }

  TEST_CASE("waiting places: an object that goes gives its places back (#1713)") {
    {
      YSE::PATCHER::noteTurns notes(8);
      YSE::PATCHER::byteTurns bytes(8);
      for (int i = 0; i < 4; i++) {
        REQUIRE(notes.Push({YSE::PATCHER::noteMessage::KIND::PLAY, 60, 0}));
        REQUIRE(bytes.Push(YSE::PATCHER::midiBytes()));
      }
      CHECK_FALSE(AllFree());
    }
    CHECK(AllFree());
  }

  // ─── the objects ──────────────────────────────────────────────────────────

  TEST_CASE("waiting places: an object that gets too much leaves places for the others (#1713)") {
    constexpr int FLOOD = 5000;
    Rig<YSE::PATCHER::mFlush> flooded("", 2);
    Rig<YSE::PATCHER::mFlush> flush("", 2);
    Rig<YSE::PATCHER::mMidiParse> dump("");
    Rig<YSE::PATCHER::mMidiParse> parse("");
    std::string notes;
    std::string pairs;
    for (int pitch = 0; pitch < 50; pitch++) {
      notes += "b90 a" + std::to_string(pitch) + " b0 a" + std::to_string(pitch) + " ";
      if (pitch < 25)
        pairs += "a(" + std::to_string(pitch) + " 90) a(" + std::to_string(pitch) + " 0) ";
    }
    During(flooded, {0, "60 100"}, [&] {
      for (int note = 0; note < FLOOD; note++)
        flooded.Send({0, "61 90"});
      During(dump, {0, "144 60 100"}, [&] {
        for (int note = 0; note < FLOOD; note++)
          dump.Send({0, "144 61 90"});
        During(flush, {0, "60 100"}, [&] {
          for (int pitch = 0; pitch < 50; pitch++) {
            flush.Send({0, std::to_string(pitch) + " 90"});
            flush.Send({0, std::to_string(pitch) + " 0"});
          }
        });
        During(parse, {0, "144 60 100"}, [&] {
          for (int pitch = 0; pitch < 25; pitch++) {
            parse.Send({0, "144 " + std::to_string(pitch) + " 90"});
            parse.Send({0, "128 " + std::to_string(pitch) + " 0"});
          }
        });
      });
    });
    CHECK(flooded.obj.Dropped() > 0);
    CHECK(dump.obj.Dropped() > 0);
    CHECK(flush.obj.Dropped() == 0);
    CHECK(parse.obj.Dropped() == 0);
    CHECK(flush.out.Take() == "b100 a60 " + notes);
    CHECK(parse.out.Take() == "a(60 100) " + pairs);
    CHECK(AllFree());
  }

  TEST_CASE("waiting places: a note-off goes through when every place is taken (#1713)") {
    {
      Rig<YSE::PATCHER::mFlush> rig("", 2);
      rig.Send({0, "50 100"});
      DuringWithoutPlaces(rig, "60 100", {"61 90", "50 0"});
      CHECK(rig.out.Take() == "b100 a50 b100 a60 b0 a50 ");
      CHECK(rig.obj.Dropped() == 1); // the note-on
    }
    {
      Rig<YSE::PATCHER::mSustain> rig("", 2);
      rig.Send({0, "50 100"});
      DuringWithoutPlaces(rig, "60 100", {"61 90", "50 0"});
      CHECK(rig.out.Take() == "b100 a50 b100 a60 b0 a50 ");
      CHECK(rig.obj.Dropped() == 1);
    }
    {
      Rig<YSE::PATCHER::mPoly> rig("4", 3);
      rig.Send({0, "50 100"});
      DuringWithoutPlaces(rig, "60 100", {"61 90", "50 0"});
      CHECK(rig.out.Take() == "c100 b50 a1 c100 b60 a2 c0 b50 a1 ");
      CHECK(rig.obj.Dropped() == 1);
    }
    {
      Rig<YSE::PATCHER::mBorax> rig("", 1);
      rig.Send({0, "50 100"});
      DuringWithoutPlaces(rig, "60 100", {"61 90", "50 0"});
      CHECK(rig.out.Take() == "a1 a2 a1 ");
      CHECK(rig.obj.Dropped() == 1);
    }
    // A stream of bytes: every note ends.
    {
      Rig<YSE::PATCHER::mMidiFlush> rig("");
      rig.Send({0, "144 50 100"});
      DuringWithoutPlaces(rig, "144 60 100", {"128 50 0"});
      CHECK(rig.out.Take() == "a(144 50 100) a(144 60 100) a(128 50 0) a(128 60 0) ");
      CHECK(rig.obj.Dropped() == 1);
    }
    {
      Rig<YSE::PATCHER::mMidiParse> rig("");
      rig.Send({0, "144 50 100"});
      DuringWithoutPlaces(rig, "144 60 100", {"128 50 0"});
      CHECK(rig.out.Take() == "a(50 100) a(60 100) a(50 0) a(60 0) ");
      CHECK(rig.obj.Dropped() == 1);
    }
    CHECK(AllFree());
  }

  TEST_CASE("waiting places: what counts by its last value is counted when it is lost (#1713)") {
    {
      Rig<YSE::PATCHER::mRpnOut> rig("1");
      rig.Send({0, "5", TestHelpers::meeting::as::INT});
      const std::string alone = rig.out.Take();
      const TakenPlaces<smallPlace> small;
      During(rig, {0, "5", TestHelpers::meeting::as::INT},
             [&] { rig.Send({0, "6", TestHelpers::meeting::as::INT}); });
      CHECK(rig.out.Take() == alone);
      CHECK(rig.obj.Dropped() == 1);
    }
    {
      Rig<YSE::PATCHER::gBondo> rig("1");
      DuringWithoutPlaces(rig, "5", {"6"});
      CHECK(rig.out.Take() == "a5 ");
      CHECK(rig.obj.Dropped() == 1);
    }
    {
      Rig<YSE::PATCHER::gLine> rig("0");
      DuringWithoutPlaces(rig, "5", {"6"});
      CHECK(rig.out.Take() == "a5 ");
      CHECK(rig.obj.Dropped() == 1);
    }
    CHECK(AllFree());
  }

  TEST_CASE("rpnout: every number is sent or counted, however many threads send (#1713)") {
    constexpr int THREADS = 4;
    constexpr int NUMBERS = 20000;
    TestHelpers::meeting::Counter out;
    YSE::PATCHER::mRpnOut obj;
    TestHelpers::Wire(obj, 0, out, 0);
    obj.GetInlet(0)->SetInt(1, YSE::T_GUI);
    const int each = out.count.exchange(0); // the messages of one number
    std::vector<std::thread> threads;
    threads.reserve(THREADS);
    for (int thread = 0; thread < THREADS; thread++) {
      threads.emplace_back([&obj] {
        for (int number = 0; number < NUMBERS; number++)
          obj.GetInlet(0)->SetInt(number % 128, YSE::T_GUI);
      });
    }
    for (std::thread& thread : threads)
      thread.join();
    CHECK(out.count + (each * static_cast<int>(obj.Dropped())) == each * THREADS * NUMBERS);
    CHECK(AllFree());
  }

  // ─── the texts of .midiformat ─────────────────────────────────────────────

  TEST_CASE("midiformat: a raw note-off needs none of the texts that all share (#1713)") {
    using YSE::PATCHER::sendTexts;
    sendTexts& texts = YSE::PATCHER::ProcessTexts<YSE::PATCHER::mMidiFormat::RAW_TEXT>();
    Rig<YSE::PATCHER::mMidiFormat> rig("");
    {
      std::vector<std::unique_ptr<sendTexts::lease>> taken;
      do {
        taken.push_back(std::make_unique<sendTexts::lease>(texts));
      } while (taken.back()->Get() != nullptr);
      rig.Send({7, "128 60 0"});
      CHECK(rig.out.Take() == "a(128 60 0) ");
      rig.Send({7, "143 127 127"});
      CHECK(rig.out.Take() == "a(143 127 127) ");
      CHECK(rig.obj.Dropped() == 0);
      rig.Send({7, "240 1 2 247"});
      CHECK(rig.out.Take().empty());
      CHECK(rig.obj.Dropped() == 1);
    }
    rig.Send({7, "240 1 2 247"});
    CHECK(rig.out.Take() == "a(240 1 2 247) ");
    CHECK(rig.obj.Dropped() == 1);
  }

} // TEST_SUITE
