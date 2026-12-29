// An insert belongs to the caller. Once setDSP() has taken it out of its sound or
// channel, or its destructor has run, the engine does not touch it any more, also
// when no update has run since (issue #1636). setDSP() used to send the pointer to
// the audio thread in a message, which attached the insert when it got there, also
// one that was detached and destroyed by then.
//
// What the engine still writes to an insert that is gone shows in its memory, which
// has a pattern then. AddressSanitizer reports the same (python yse.py test
// --sanitizer asan). In the cases with two threads an insert that takes some time
// tells whether a block is inside it; for TSan they also show that the engine and
// the thread that frees the insert are in order.

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include <sndfile.hh>

#include "channel/channelInterface.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "internal/global.h"
#include "sound/soundInterface.hpp"
#include "support/null_device.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "yse.hpp"

namespace {

  // What an insert did. It outlives the insert.
  struct Log {
    std::atomic<int> calls{0};
    std::atomic<int> width{0};
    std::atomic<int> inside{0};
    std::atomic<int> overlaps{0};
  };

  struct Insert : YSE::DSP::dspObject {
    explicit Insert(Log& l, std::chrono::microseconds t = std::chrono::microseconds(0))
      : log(l), time(t) {}
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      if (log.inside.fetch_add(1) != 0) ++log.overlaps;
      log.width = static_cast<int>(buffer.size());
      ++log.calls;
      if (time.count() > 0) std::this_thread::sleep_for(time);
      --log.inside;
    }
    Log& log;
    std::chrono::microseconds time;
  };

  // The place of an insert that is destroyed before its memory is gone.
  class Grave {
  public:
    Insert* make(Log& log) {
      return new (memory.data()) Insert(log);
    }
    void bury(Insert* fx) {
      fx->~Insert();
      memory.fill(pattern);
    }
    bool undisturbed() const {
      return std::all_of(memory.begin(), memory.end(), [](std::byte b) { return b == pattern; });
    }

  private:
    static constexpr std::byte pattern{0xA5};
    alignas(Insert) std::array<std::byte, sizeof(Insert)> memory{};
  };

  // Silent, and plays until it is told to stop.
  struct Source : YSE::DSP::dspSourceObject {
    explicit Source(int channels = 1) : dspSourceObject(channels) {}
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_WANTSTORESTART)
        intent = YSE::SS_PLAYING;
      if (intent == YSE::SS_WANTSTOSTOP) intent = YSE::SS_STOPPED;
      if (intent == YSE::SS_WANTSTOPAUSE) intent = YSE::SS_PAUSED;
    }
    void frequency(Flt) override {}
  };

  // The test thread is the audio thread, or a thread of the test is: no stream may
  // render beside it.
  bool ready() {
    if (!TestHelpers::engineInit()) return false;
    if (YSE::System().getActiveSampleRate() != 0.0) {
      MESSAGE("skipped: an audio stream is live in this process");
      return false;
    }
    // Updates are counted: each block takes one of those that wait.
    while (YSE::INTERNAL::Global().needsUpdate())
      YSE::System().renderOffline(1);
    return true;
  }

  void block(bool update = true) {
    if (update) YSE::System().update();
    YSE::System().renderOffline(1);
  }

  bool renderUntil(const std::function<bool()>& done) {
    return TestHelpers::pacedPump(3000, done, [] { block(); }, 2);
  }

  struct Playing {
    Source source;
    YSE::sound sound;
    explicit Playing(YSE::channel& ch, int channels = 1) : source(channels) {
      sound.create(source, &ch);
      sound.relative(true);
      sound.doppler(false);
      sound.size(10.f);
      sound.pos(YSE::Pos(0.f, 0.f, 1.f));
      sound.play();
    }
  };

  // Renders all the time, on a thread of its own.
  class Renderer {
  public:
    Renderer()
      : thread([this] {
          while (!stop) {
            YSE::System().renderOffline(1);
            std::this_thread::yield();
          }
        }) {}
    ~Renderer() {
      stop = true;
      thread.join();
    }
    static bool updateUntil(const std::function<bool()>& done) {
      return TestHelpers::pacedPump(3000, done, [] { YSE::System().update(); }, 1);
    }

  private:
    std::atomic<bool> stop{false};
    std::thread thread;
  };

  // Set an insert, destroy it before a block has run, and let the owner go on until
  // it runs another insert, so that it has had all that was sent to it.
  template <typename Owner>
  void destroyBeforeUpdate(Owner& owner, Grave& grave, Insert& next, bool detach) {
    Log log;
    Insert* fx = grave.make(log);
    owner.setDSP(fx);
    if (detach) owner.setDSP(nullptr);
    grave.bury(fx);
    const int before = next.log.calls;
    owner.setDSP(&next);
    REQUIRE(renderUntil([&] { return next.log.calls > before; }));
    CHECK(log.calls.load() == 0);
    CHECK(grave.undisturbed());
    owner.setDSP(nullptr);
    CHECK(owner.getDSP() == nullptr);
  }

  // Take an insert out while blocks run it, and free it at once.
  template <typename Owner> void freeWhileRendering(Owner& owner, bool replace) {
    using namespace std::chrono_literals;
    Log otherLog;
    Insert other(otherLog);
    for (int n = 0; n < 20; ++n) {
      CAPTURE(n);
      Log log;
      auto fx = std::make_unique<Insert>(log, 500us);
      owner.setDSP(fx.get());
      REQUIRE(Renderer::updateUntil([&] { return log.calls > 0; }));
      // Not only between two blocks.
      for (int i = 0; i < 100000 && log.inside == 0; ++i)
        std::this_thread::yield();
      owner.setDSP(replace ? &other : nullptr);
      const int inside = log.inside;
      const int calls = log.calls;
      fx.reset();
      CHECK(inside == 0);
      std::this_thread::sleep_for(1ms);
      CHECK(log.calls.load() == calls);
      if (replace) CHECK(Renderer::updateUntil([&] { return otherLog.calls > 0; }));
    }
    owner.setDSP(nullptr);
  }

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("insert: one that is destroyed before the next update is never attached (#1636)") {
    if (!ready()) return;
    Grave grave;
    Log log;
    Insert next(log);
    const Playing company(YSE::ChannelMaster()); // or the engine skips its blocks

    for (bool detach : {true, false}) {
      CAPTURE(detach);
      // First while it is still being set up, and then when it is there.
      YSE::channel ch;
      ch.create("detach1636", YSE::ChannelMaster());
      const Playing inside(ch); // or the channel does not run its insert
      destroyBeforeUpdate(ch, grave, next, detach);
      destroyBeforeUpdate(ch, grave, next, detach);

      Playing s(ch);
      destroyBeforeUpdate(s.sound, grave, next, detach);
      destroyBeforeUpdate(s.sound, grave, next, detach);
    }
  }

  TEST_CASE("insert: setDSP returns when no block runs the old insert any more (#1636)") {
    if (!ready()) return;
    YSE::channel ch;
    ch.create("detach1636r", YSE::ChannelMaster());
    Playing s(ch);
    REQUIRE(renderUntil([&] { return s.sound.isReady() && s.sound.isPlaying(); }));
    const Renderer renderer;
    for (bool replace : {false, true}) {
      CAPTURE(replace);
      freeWhileRendering(ch, replace);
      freeWhileRendering(s.sound, replace);
    }
  }

  TEST_CASE("insert: a new one starts with the next update, a change of it at once (#1636)") {
    if (!ready()) return;
    YSE::channel ch;
    ch.create("detach1636u", YSE::ChannelMaster());
    Playing s(ch);
    Log probe;
    Insert fence(probe);
    ch.setDSP(&fence);
    REQUIRE(renderUntil([&] { return probe.calls > 0; }));
    ch.setDSP(nullptr);
    block();

    const auto check = [](auto& owner) {
      Log one;
      Log two;
      Insert first(one);
      Insert second(two);
      // Together with the other changes.
      owner.setDSP(&first);
      block(false);
      CHECK(one.calls.load() == 0);
      block();
      CHECK(one.calls.load() == 1);
      // No block without an insert, and none with both.
      owner.setDSP(&second);
      block(false);
      CHECK(one.calls.load() == 1);
      CHECK(two.calls.load() == 1);
      block();
      CHECK(one.calls.load() == 1);
      CHECK(two.calls.load() == 2);
      owner.setDSP(nullptr);
      block(false);
      block();
      CHECK(two.calls.load() == 2);
    };
    check(ch);
    check(s.sound);
  }

  TEST_CASE("insert: one that moves runs for its new owner only (#1636)") {
    if (!ready()) return;
    YSE::channel ch;
    ch.create("detach1636m", YSE::ChannelMaster());
    Playing mono(ch, 1);
    Playing quad(ch, 4);
    REQUIRE(renderUntil([&] { return mono.sound.isPlaying() && quad.sound.isPlaying(); }));

    Log log;
    auto fx = std::make_unique<Insert>(log);
    const auto runsFor = [&](int width) {
      block();
      const int before = log.calls;
      block();
      CHECK(log.calls.load() == before + 1);
      CHECK(log.width.load() == width);
    };
    mono.sound.setDSP(fx.get());
    runsFor(1);
    quad.sound.setDSP(fx.get());
    runsFor(4);
    mono.sound.setDSP(fx.get()); // and back, though it was here before
    runsFor(1);
    ch.setDSP(fx.get());
    runsFor(2);

    // None of them has it when it is gone.
    fx.reset();
    const int calls = log.calls;
    block(false);
    block();
    CHECK(log.calls.load() == calls);
  }

  TEST_CASE("insert: one that moves while blocks run is never in two of them (#1636)") {
    if (!ready()) return;
    YSE::channel a;
    YSE::channel b;
    a.create("detach1636a", YSE::ChannelMaster());
    b.create("detach1636b", YSE::ChannelMaster());
    const Playing inA(a);
    const Playing inB(b);
    Log log;
    Insert fx(log, std::chrono::microseconds(200));
    const Renderer renderer;
    for (int n = 0; n < 50; ++n) {
      const int before = log.calls;
      (n % 2 == 0 ? a : b).setDSP(&fx);
      REQUIRE(Renderer::updateUntil([&] { return log.calls > before + 1; }));
    }
    CHECK(log.overlaps.load() == 0);
    b.setDSP(nullptr);
  }

  TEST_CASE("insert: a new one at the address of the old one is attached (#1636)") {
    if (!ready()) return;
    YSE::channel ch;
    ch.create("detach1636n", YSE::ChannelMaster());
    Playing s(ch);
    Grave grave;
    const auto check = [&](auto& owner) {
      for (int n = 0; n < 2; ++n) {
        CAPTURE(n);
        Log log;
        Insert* fx = grave.make(log);
        owner.setDSP(fx);
        CHECK(renderUntil([&] { return log.calls > 0; }));
        grave.bury(fx); // not detached: no block is under way
        const int calls = log.calls;
        block(false);
        block();
        CHECK(log.calls.load() == calls);
      }
      CHECK(grave.undisturbed());
      owner.setDSP(nullptr);
    };
    check(ch);
    check(s.sound);
  }

  TEST_CASE("insert: a sound that is destroyed is not heard without its insert") {
    // ~sound() lets go of the insert, and the sound still has a block to fade out.
    if (!ready()) return;
    struct Mute : YSE::DSP::dspObject {
      void create() override {}
      void process(MULTICHANNELBUFFER& buffer) override {
        for (YSE::DSP::buffer& b : buffer)
          b = 0.f;
      }
    };
    YSE::channel ch;
    ch.create("detach1636f", YSE::ChannelMaster());
    const std::string path =
        (std::filesystem::path(TestHelpers::tempRoot()) / "detach1636.wav").string();
    {
      SndfileHandle file(path, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1, 48000);
      const std::vector<float> samples(48000, 0.5f);
      REQUIRE(file.writef(samples.data(), 48000) == 48000);
    }
    auto s = std::make_unique<YSE::sound>();
    s->create(path.c_str(), &ch, /*loop=*/true); // the engine's own: only the insert is borrowed
    REQUIRE(s->isValid());
    s->relative(true);
    s->play();
    REQUIRE(renderUntil([&] { return ch.getPeakLinearPre() > 0.01f; }));
    Mute mute;
    s->setDSP(&mute);
    REQUIRE(renderUntil([&] { return ch.getPeakLinearPre() == 0.f; }));
    for (int i = 0; i < 100; ++i)
      block();
    s.reset();
    for (int i = 0; i < 6; ++i) {
      block(i > 0);
      CHECK(ch.getPeakLinearPre() == 0.f);
    }
  }

} // TEST_SUITE("sound")
