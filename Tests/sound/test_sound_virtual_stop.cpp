// stop(), pause() and ~sound() on a virtual sound (issue #1532).
//
// A virtual sound (one over the maxSounds limit) renders nothing, and only a
// rendered block completed a stop or a pause. So a virtual sound did not stop
// or pause, and a destroyed one that plays a buffer or a file was never
// released. When there was room again it got a block, and that was heard.
//
// Oracle: a second sound with the same source, place and commands, on a channel
// whose sounds are never virtual.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <sndfile.hh>
#include <string>
#include <thread>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "internal/global.h"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "support/null_device.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"

namespace {

  constexpr UInt kFrames = 20000;

  // Rises over the whole source, so that the level tells the position.
  Flt sampleAt(UInt frame) {
    return 0.1f + 0.8f * static_cast<Flt>(frame) / static_cast<Flt>(kFrames);
  }

  struct SteadySource : YSE::DSP::dspSourceObject {
    // Whether a stop or a pause completes. A source can also take its time.
    bool settles = true;
    int stops = 0, pauses = 0;
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOSTOP) {
        ++stops;
        if (settles) intent = YSE::SS_STOPPED;
      } else if (intent == YSE::SS_WANTSTOPAUSE) {
        ++pauses;
        if (settles) intent = YSE::SS_PAUSED;
      } else {
        intent = YSE::SS_PLAYING;
      }
      for (auto& b : samples)
        b = 0.5f;
    }
    void frequency(Flt) override {}
  };

  // Keeps what its channel plays in one block.
  struct LastBlock : YSE::DSP::dspObject {
    std::vector<Flt> data = std::vector<Flt>(YSE::STANDARD_BUFFERSIZE, 0.f);
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      std::copy_n(buffer[0].getPtr(), data.size(), data.begin());
    }
    // A channel without sounds does not run its insert.
    void clear() {
      std::fill(data.begin(), data.end(), 0.f);
    }
    Flt peak() const {
      Flt most = 0.f;
      for (Flt sample : data)
        most = std::max(most, std::fabs(sample));
      return most;
    }
  };

  enum Kind { BUFFER, STREAM, SOURCE, SYNTH };

  // One sound, on a channel of its own.
  struct Player {
    // What the sound plays outlives it.
    YSE::DSP::buffer buffer{kFrames};
    SteadySource source;
    YSE::SYNTH::sineVoice voice;
    YSE::synth synth;
    LastBlock out;
    YSE::channel channel;
    std::unique_ptr<YSE::sound> sound = std::make_unique<YSE::sound>();

    Player(Kind kind, const char* name, const std::string& file) {
      channel.create(name, YSE::ChannelMaster());
      switch (kind) {
      case BUFFER:
        for (UInt i = 0; i < kFrames; ++i)
          buffer.getPtr()[i] = sampleAt(i);
        sound->create(buffer, &channel, true, 0.8f);
        break;
      case STREAM:
        sound->create(file.c_str(), &channel, true, 0.8f, true);
        break;
      case SOURCE:
        sound->create(source, &channel, 0.8f);
        break;
      case SYNTH:
        synth.create();
        synth.addVoices(voice, 2, 0);
        sound->create(synth, &channel, 0.8f);
        break;
      }
      REQUIRE(sound->isValid());
      sound->doppler(false);
      sound->pos(YSE::Pos(0.f, 0.f, 3.f));
      sound->play();
    }
    ~Player() {
      channel.setDSP(nullptr);
    }
  };

  struct Scene {
    const Kind kind;
    std::string file;
    SteadySource nearSource[3];
    YSE::sound near[3];
    std::unique_ptr<Player> subject, twin;
    const int maxSounds = YSE::System().maxSounds();
    Flt peak = 0.f; // of the subject, over the last run()

    explicit Scene(Kind kind) : kind(kind) {
      if (kind == STREAM) {
        file = (TestHelpers::tempRoot() / "yse_virtual_stop.wav").string();
        std::vector<Flt> wave(kFrames);
        for (UInt i = 0; i < kFrames; ++i)
          wave[i] = sampleAt(i);
        SndfileHandle h(file, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                        static_cast<int>(YSE::SAMPLERATE));
        REQUIRE(h.writef(wave.data(), kFrames) == static_cast<sf_count_t>(kFrames));
      }
      YSE::System().maxSounds(1000);
      for (int i = 0; i < 3; ++i) {
        near[i].create(nearSource[i], &YSE::ChannelMaster(), 0.8f);
        near[i].play();
      }
      subject = std::make_unique<Player>(kind, "virtualstop.subject", file);
      twin = std::make_unique<Player>(kind, "virtualstop.twin", file);
      twin->channel.setVirtual(false);
      REQUIRE(pump([&] {
        return subject->sound->isPlaying() && twin->sound->isPlaying() && near[0].isPlaying() &&
               near[1].isPlaying() && near[2].isPlaying() &&
               (kind != SYNTH ||
                (subject->synth.getNumVoices() == 2 && twin->synth.getNumVoices() == 2));
      }));
      subject->channel.setDSP(&subject->out);
      twin->channel.setDSP(&twin->out);
      if (kind == SYNTH) both([](Player& p) { p.synth.noteOn(1, 60, 1.f); });
      // Well into the source, so that a rewind shows.
      if (kind == BUFFER || kind == STREAM)
        REQUIRE(pump([&] { return subject->sound->time() > 10000.f; }));
      else
        run(50);
      run(4);
      REQUIRE(peak > 0.01f);
    }
    ~Scene() {
      YSE::System().maxSounds(maxSounds);
      for (YSE::sound& s : near)
        s.stop();
      run(20);
    }

    void block() {
      subject->out.clear();
      twin->out.clear();
      YSE::System().update();
      YSE::System().renderOffline(1);
      peak = std::max(peak, subject->out.peak());
    }
    void run(int blocks) {
      peak = 0.f;
      for (int i = 0; i < blocks; ++i)
        block();
    }
    template <typename P> bool pump(P until) {
      return TestHelpers::pacedPump(5000, until, [&] { block(); }, 1);
    }
    void both(const std::function<void(Player&)>& f) {
      f(*subject);
      f(*twin);
    }
    void makeVirtual() {
      YSE::System().maxSounds(1);
      run(3);
      run(1);
      REQUIRE(peak == 0.f);
      REQUIRE(subject->sound->isPlaying());
    }
    void room() {
      YSE::System().maxSounds(1000);
    }
    bool same() const {
      for (size_t i = 0; i < subject->out.data.size(); ++i)
        if (std::fabs(subject->out.data[i] - twin->out.data[i]) > 1e-5f) return false;
      return true;
    }
  };

  // One group of subcases for each test case: the rest are loops, as doctest does
  // not take a second group next to it.
  Kind anyKind() {
    Kind kind = BUFFER;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    SUBCASE("a dsp source") {
      kind = SOURCE;
    }
    SUBCASE("a synth") {
      kind = SYNTH;
    }
    return kind;
  }

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: stop() stops a virtual sound (#1532)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    s.makeVirtual();
    // A new position and a stop: the stop rewinds the sound.
    s.both([kind](Player& p) {
      if (kind == BUFFER || kind == STREAM) p.sound->time(5000.f);
      p.sound->stop();
    });
    s.run(4);
    // The twin's stream first reads from its new position.
    CHECK(s.pump([&] { return s.twin->sound->isStopped(); }));
    CHECK(s.subject->sound->isStopped());
    CHECK(s.subject->sound->time() == s.twin->sound->time());
    CHECK(s.subject->source.stops == s.twin->source.stops);

    // Room again: nothing is heard until play().
    s.room();
    s.run(20);
    CHECK(s.peak == 0.f);
    CHECK(s.subject->sound->isStopped());

    s.both([](Player& p) { p.sound->play(); });
    if (kind == SYNTH) {
      s.run(20);
      CHECK(s.peak == 0.f); // the note ended with the stop
      s.both([](Player& p) { p.synth.noteOn(1, 60, 1.f); });
    }
    if (kind == STREAM) {
      // The two streams are read at their own pace.
      REQUIRE(s.pump([&] { return s.subject->sound->time() > 0.f; }));
      s.run(4);
      CHECK(s.subject->sound->time() < 2000.f);
      CHECK(s.peak > 0.01f);
    } else {
      s.run(10);
      CHECK(s.peak > 0.01f);
      CHECK(s.same());
    }
  }

  TEST_CASE("sound: pause() pauses a virtual sound (#1532)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    const bool hasTime = kind == BUFFER || kind == STREAM;
    enum { PAUSE, TOGGLE, MOVED };
    for (int how : {PAUSE, TOGGLE, MOVED}) {
      if (how == MOVED && !hasTime) continue;
      CAPTURE(how);
      Scene s(kind);
      s.makeVirtual();
      Flt from = s.subject->sound->time();
      if (how == MOVED) {
        s.both([](Player& p) { p.sound->time(5000.f); });
        // A stream counts from where it was moved to.
        from = kind == STREAM ? 0.f : 5000.f;
      }
      s.both([how](Player& p) {
        if (how == TOGGLE)
          p.sound->toggle();
        else
          p.sound->pause();
      });
      s.run(4);
      CHECK(s.pump([&] { return s.twin->sound->isPaused(); }));
      CHECK(s.subject->sound->isPaused());
      CHECK(s.subject->sound->time() == from);
      CHECK(s.subject->source.pauses == s.twin->source.pauses);

      s.room();
      s.run(20);
      CHECK(s.peak == 0.f);
      CHECK(s.subject->sound->isPaused());
      CHECK(s.subject->sound->time() == from);

      // It goes on from where it was.
      s.both([](Player& p) { p.sound->play(); });
      if (hasTime) REQUIRE(s.pump([&] { return s.subject->sound->time() != from; }));
      s.run(4);
      CHECK(s.subject->sound->isPlaying());
      CHECK(s.peak > 0.01f);
      if (hasTime) {
        CHECK(s.subject->sound->time() > from);
        CHECK(s.subject->sound->time() < from + 2000.f);
      }

      // A stop after a pause, both while virtual.
      s.makeVirtual();
      s.both([](Player& p) { p.sound->pause(); });
      s.run(4);
      s.both([](Player& p) { p.sound->stop(); });
      s.run(4);
      CHECK(s.subject->sound->isStopped());
    }
  }

  TEST_CASE("sound: a destroyed virtual sound is released and not heard again (#1532)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    // Whether there is room again in the block after ~sound(), and what the
    // sound did before that.
    enum { STAYS_VIRTUAL, ROOM, PAUSED_ROOM, STOPPED_ROOM };
    for (int how : {STAYS_VIRTUAL, ROOM, PAUSED_ROOM, STOPPED_ROOM}) {
      CAPTURE(how);
      Scene s(kind);
      s.makeVirtual();
      if (how == PAUSED_ROOM) s.subject->sound->pause();
      if (how == STOPPED_ROOM) s.subject->sound->stop();
      s.run(4);

      auto& manager = YSE::SOUND::Manager();
      const std::size_t before = manager.implementationCount();
      s.subject->sound.reset();
      if (how != STAYS_VIRTUAL) s.room();
      Flt heard = 0.f;
      CHECK(TestHelpers::pacedPump(
          2000, [&] { return manager.implementationCount() < before; },
          [&] {
            s.run(1);
            heard = std::max(heard, s.peak);
          },
          1));
      s.room();
      s.run(20);
      CHECK(std::max(heard, s.peak) == 0.f);
      CHECK(s.twin->sound->isPlaying());
    }
  }

  TEST_CASE("sound: a stopped virtual sound gives up its place (#1532)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(BUFFER);
    // As far away as the subject, so that both are virtual.
    Player other(SOURCE, "virtualstop.other", "");
    other.channel.setDSP(&other.out);
    REQUIRE(s.pump([&] { return other.sound->isPlaying(); }));
    s.makeVirtual();
    auto heard = [&] {
      other.out.clear();
      s.run(1);
      return other.out.peak();
    };
    REQUIRE(heard() == 0.f);
    YSE::System().maxSounds(6); // as many as there are: both stay virtual
    s.run(10);
    REQUIRE(heard() == 0.f);
    SUBCASE("after stop()") {
      s.subject->sound->stop();
    }
    SUBCASE("after pause()") {
      s.subject->sound->pause();
    }
    SUBCASE("destroyed") {
      s.subject->sound.reset();
    }
    s.run(10);
    CHECK(heard() > 0.01f);
  }

  TEST_CASE("sound: a virtual sound does not wait for a source that does not stop (#1532)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(SOURCE);
    s.subject->source.settles = false;
    s.makeVirtual();
    SUBCASE("stop") {
      s.subject->sound->stop();
      s.run(4);
      CHECK(s.subject->sound->isStopped());
      CHECK(s.subject->source.stops == 1);
    }
    SUBCASE("pause") {
      s.subject->sound->pause();
      s.run(4);
      CHECK(s.subject->sound->isPaused());
      CHECK(s.subject->source.pauses == 1);
    }
  }

  TEST_CASE("sound: a paused virtual sound's fade goes on where a real one's does (#1532)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(SOURCE);
    s.makeVirtual();
    s.both([](Player& p) { p.sound->volume(0.1f, 400); });
    s.run(20);
    // With the pause a new fade, which the last block before the pause starts.
    s.both([](Player& p) {
      p.sound->volume(0.7f, 400);
      p.sound->pause();
    });
    s.run(20);
    s.room();
    s.both([](Player& p) { p.sound->play(); });
    s.run(4);
    CHECK(s.peak > 0.01f);
    CHECK(s.same());
  }

  // ThreadSanitizer: the control thread stops, pauses and destroys virtual
  // sounds while another thread renders, and the slow pool frees them.
  TEST_CASE("sound: virtual sounds are stopped and destroyed during a render (#1532)") {
    if (!TestHelpers::engineInit()) return;
    auto& manager = YSE::SOUND::Manager();
    Scene s(BUFFER);
    s.makeVirtual();
    const std::size_t before = manager.implementationCount();

    std::atomic<bool> stop{false};
    std::thread renderer([&] {
      while (!stop.load(std::memory_order_acquire)) {
        YSE::System().renderOffline(1);
        std::this_thread::yield();
      }
    });
    auto tick = [] { YSE::System().update(); };
    int played = 0;
    for (int n = 0; n < 20; ++n) {
      auto buffer = std::make_unique<YSE::DSP::buffer>(kFrames);
      *buffer = 0.25f;
      auto sound = std::make_unique<YSE::sound>();
      sound->create(*buffer, &s.subject->channel, true, 0.8f);
      sound->pos(YSE::Pos(0.f, 0.f, 30.f));
      sound->play();
      if (TestHelpers::pacedPump(3000, [&] { return sound->isReady(); }, tick)) ++played;
      for (int i = 0; i < 3; ++i) {
        tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (n % 3 == 1) sound->stop();
      if (n % 3 == 2) sound->pause();
      if (n % 2 == 1) tick();
      sound.reset();
      buffer.reset();
    }
    const bool released =
        TestHelpers::pacedPump(3000, [&] { return manager.implementationCount() <= before; }, tick);
    stop.store(true, std::memory_order_release);
    renderer.join();
    CHECK(played == 20);
    CHECK(released);
  }
}
