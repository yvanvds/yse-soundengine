// Where a message waits when two threads meet in an object that passes notes on: in places that
// all objects of the process share (issue #1713). So an object that gets more than it can handle
// must leave places for the others, no place may stay taken, and when every place is taken a
// note-off still has to go through.
// Also what a message that waited still knows: whether it is of a note of the synth voice, or one
// that the patch passed on to its voices (issue #1718).
//
// What the objects do with the messages is in test_patcher_either_order.cpp.

#include <doctest/doctest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "patcher/genericObjects/gAffix.h"
#include "patcher/genericObjects/gBondo.h"
#include "patcher/genericObjects/gDict.h"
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
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "patcher/patcherImplementation.h"
#include "patcher/sendTexts.h"
#include "patcher/time/gLine.h"
#include "patcher/voiceSource.h"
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

  using YSE::PATCHER::messageCause;
  using YSE::PATCHER::voiceSource;
  using Texts = std::vector<std::string>;

  // What the patch did and passed on to its voices, and what comes from a note of the voice
  // (pObject::LeavesToSource).
  constexpr messageCause PASSED_ON{1, 7, 5};
  constexpr messageCause OF_A_NOTE{};

  // An object in a patcher, that tells of what comes out of it what it came from.
  struct CauseRig {
    TestHelpers::meeting::Log out{1};
    YSE::pHandle outHandle{&out};
    YSE::PATCHER::patcherImplementation patcher{1, nullptr};
    YSE::pHandle* obj = nullptr;

    CauseRig(const std::string& type, const std::string& args) {
      obj = patcher.CreateObject(type, args);
      REQUIRE(obj != nullptr);
      patcher.Connect(obj, 0, &outHandle, 0);
      if (type != YSE::OBJ::D_POLY) return;
      // Its voices send what they get.
      YSE::pHandle* const in = patcher.CreateObject(YSE::OBJ::G_VOICE_IN, "0");
      YSE::pHandle* const send = patcher.CreateObject(YSE::OBJ::G_VOICE_OUT, "0");
      patcher.SetObjectContainer(in, obj);
      patcher.SetObjectContainer(send, obj);
      patcher.Connect(in, 0, send, 0);
    }
    void Send(const Texts& texts) {
      for (const std::string& text : texts) {
        if (text == "block")
          patcher.Calculate(YSE::T_DSP);
        else if (text == "bang")
          obj->SetBang(0);
        else if (text.find_first_not_of("0123456789") == std::string::npos)
          obj->SetIntData(0, std::stoi(text));
        else
          obj->SetListData(0, text);
      }
    }
    // Sends `one`, and `two` on another thread as soon as the first of it comes out. A 1 for what
    // comes out with the cause of `one`, a 2 for the other cause, and each once in a row.
    std::string Causes(const Texts& one, const messageCause& by, const Texts& two,
                       const messageCause& otherBy) {
      const auto same = [](const messageCause& a, const messageCause& b) {
        return a.depth == b.depth && a.message == b.message && a.start == b.start;
      };
      std::string causes;
      bool first = true;
      out.onAdd = [&] {
        const messageCause& now = voiceSource::Cause();
        const char cause = same(now, by) ? '1' : same(now, otherBy) ? '2' : '?';
        if (causes.empty() || causes.back() != cause) causes += cause;
        if (!std::exchange(first, false)) return;
        std::thread([&] {
          const voiceSource::causing scope(otherBy);
          Send(two);
        }).join();
      };
      {
        const voiceSource::causing scope(by);
        Send(one);
      }
      out.onAdd = nullptr;
      return causes;
    }
    // For each of the two as the one that waits.
    void CheckCauses(const Texts& before, const Texts& one, const Texts& two) {
      for (const bool noteWaits : {true, false}) {
        CAPTURE(noteWaits);
        Send(before);
        CHECK(Causes(one, noteWaits ? PASSED_ON : OF_A_NOTE, two,
                     noteWaits ? OF_A_NOTE : PASSED_ON) == "12");
      }
    }
  };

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

  // ─── in a synth voice ─────────────────────────────────────────────────────

  TEST_CASE("waiting places: a message that waited comes out as what it was (#1718)") {
    struct Object {
      std::string type;
      std::string args;
      Texts one;
      Texts two;
    };
    for (const Object& object :
         {Object{YSE::OBJ::G_BONDO, "1", {"5"}, {"6"}}, Object{YSE::OBJ::G_LINE, "0", {"5"}, {"6"}},
          Object{YSE::OBJ::G_BLINE, "0", {"5", "bang"}, {"6", "bang"}},
          Object{YSE::OBJ::G_QUICKTHRESH, "1000", {"5", "bang"}, {"6", "bang"}},
          Object{YSE::OBJ::D_POLY, "v 8 1 0 1", {"midinote 60 90"}, {"midinote 61 90"}},
          Object{YSE::OBJ::M_FLUSH, "", {"60 90"}, {"61 90"}},
          Object{YSE::OBJ::M_SUSTAIN, "", {"60 90"}, {"61 90"}},
          Object{YSE::OBJ::M_POLY, "4", {"60 90"}, {"61 90"}},
          Object{YSE::OBJ::M_BORAX, "", {"60 90"}, {"61 90"}},
          Object{YSE::OBJ::M_MIDIFLUSH, "", {"144 60 90"}, {"144 61 90"}},
          Object{YSE::OBJ::M_PARSE, "", {"144 60 90"}, {"144 61 90"}},
          Object{YSE::OBJ::M_MPEPARSE, "", {"144 60 90"}, {"144 61 90"}},
          Object{YSE::OBJ::M_RPNOUT, "1", {"5"}, {"6"}},
          Object{YSE::OBJ::M_NRPNOUT, "1", {"5"}, {"6"}},
          Object{YSE::OBJ::M_XCTLOUT, "1", {"5"}, {"6"}},
          Object{YSE::OBJ::M_MPECONFIG, "", {"5"}, {"6"}},
          Object{YSE::OBJ::G_ITER, "", {"5"}, {"6"}}}) {
      CAPTURE(object.type);
      CauseRig rig(object.type, object.args);
      rig.CheckCauses({}, object.one, object.two);
    }
    CHECK(AllFree());
  }

  TEST_CASE("waiting places: so does a note-off that found no place (#1718)") {
    struct Object {
      std::string type;
      std::string args;
      std::string on; // before the pitch
      std::string off;
    };
    const TakenPlaces<smallPlace> small;
    const TakenPlaces<largePlace> large;
    for (const Object& object :
         {Object{YSE::OBJ::D_POLY, "v 8 1 0 1", "midinote ", "midinote "},
          Object{YSE::OBJ::M_FLUSH, "", "", ""}, Object{YSE::OBJ::M_SUSTAIN, "", "", ""},
          Object{YSE::OBJ::M_POLY, "4", "", ""}, Object{YSE::OBJ::M_BORAX, "", "", ""},
          Object{YSE::OBJ::M_MIDIFLUSH, "", "144 ", "128 "},
          Object{YSE::OBJ::M_PARSE, "", "144 ", "128 "},
          Object{YSE::OBJ::M_MPEPARSE, "", "144 ", "128 "}}) {
      CAPTURE(object.type);
      CauseRig rig(object.type, object.args);
      rig.CheckCauses({object.on + "50 90"}, {object.on + "60 90"}, {object.off + "50 0"});
    }
  }

  TEST_CASE("bondo: a release that comes due during a send is of its own patcher (#1718)") {
    CauseRig rig(YSE::OBJ::G_BONDO, "1 1"); // a block
    rig.Send({"5"});
    CHECK(rig.Causes({"bang"}, PASSED_ON, {"block", "block"}, OF_A_NOTE) == "12");
  }

  TEST_CASE("bondo: a voice writes for its own note and not for the patch when they meet (#1718)") {
    YSE::PATCHER::patcherImplementation patcher(1, nullptr);
    YSE::PATCHER::gDict dict;
    dict.SetParent(&patcher);
    dict.SetParams("d");
    dict.EnterVoiceCopy();
    YSE::PATCHER::gPrepend prepend;
    prepend.SetParams("set");
    TestHelpers::Wire(prepend, 0, dict, 0);
    Rig<YSE::PATCHER::gBondo> rig("1 0 n");
    TestHelpers::Wire(rig.obj, 0, prepend, 0);
    {
      const voiceSource::causing by(PASSED_ON);
      During(rig, {0, "a 70"}, [&rig] { rig.Send({0, "a 64"}); });
    }
    CHECK(dict.Lookup("a") == "64");
    During(rig, {0, "a 65"}, [&rig] {
      const voiceSource::causing by(PASSED_ON);
      rig.Send({0, "a 70"});
    });
    CHECK(rig.out.Take() == "a(a 70) a(a 64) a(a 65) a(a 70) ");
    CHECK(dict.Lookup("a") == "65");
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
