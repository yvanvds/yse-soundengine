// Every stop rewinds (issue #1534).
//
// The stop at the end of fadeAndStop() left the playhead where the fade ended,
// so the next play() went on from there, and after pause() and stop() time()
// kept the position of the pause.
//
// Oracle: the source rises from its first frame to its last, so the level that
// is heard tells the frame that plays.
//
// restart() begins at the first frame too, also when a time() was still waiting
// (issue #1538), and when a play() or a pause() follows in the same update, which
// dropped the rewind (issue #1547).
//
// time() tells that same frame, also for a stream, where it counted from the
// buffer that plays or the last seek (issue #1539).
//
// A play() before the fade-out of a stop() or a pause() has ended goes on from
// the level that is heard, where it began at silence (issue #1540).
//
// A restart() or a time() that is heard fades out before it moves, where it cut
// off the sound (issue #1549).
//
// A time() at the end of the source does not read past it (issue #1552).
//
// A time() that is not a number is ignored (issue #1555).
//
// So is a speed() that is not finite, and a very large one does not keep the
// render busy or lose the position (issue #1561).

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <sndfile.hh>
#include <string>
#include <thread>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "support/null_device.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // More than one buffer of a stream.
  constexpr UInt kFrames = 200000;
  // Where the sound plays before the stop, and where a test moves it to. They
  // are never in one buffer of a stream with the start or with each other.
  constexpr Flt kFar = 150000.f;
  constexpr Flt kMoved = 80000.f;

  Flt sampleAt(Flt frame) {
    return 0.1f + 0.8f * frame / static_cast<Flt>(kFrames);
  }

  struct SteadySource : YSE::DSP::dspSourceObject {
    void process(YSE::SOUND_STATUS& intent) override {
      intent = intent == YSE::SS_WANTSTOSTOP    ? YSE::SS_STOPPED
               : intent == YSE::SS_WANTSTOPAUSE ? YSE::SS_PAUSED
                                                : YSE::SS_PLAYING;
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
  };

  enum Kind { BUFFER, WHOLE_FILE, STREAM, TWO_CHANNELS };

  struct Scene {
    // What plays outlives the sounds and the channel below.
    // One sample more than the sound may read (#1552).
    YSE::DSP::buffer buffer{kFrames, 1};
    MULTICHANNELBUFFER twoChannels;
    SteadySource nearSource[3];
    LastBlock out;
    YSE::channel channel;
    YSE::sound near[3];
    std::unique_ptr<YSE::sound> owned = std::make_unique<YSE::sound>();
    YSE::sound& sound = *owned;
    const int maxSounds = YSE::System().maxSounds();
    Flt gain = 0.f; // from a sample of the source to the output
    Flt last = 0.f; // the last sample that was heard
    Flt peak = 0.f; // since it was set to 0
    Flt largestStep = 0.f; // between two samples, since it was set to 0
    bool finite = true; // all that was heard

    explicit Scene(Kind kind) {
      std::vector<Flt> wave(kFrames);
      for (UInt i = 0; i < kFrames; ++i)
        wave[i] = sampleAt(static_cast<Flt>(i));
      // Heard as a NaN, also when it is multiplied by a volume of 0.
      buffer.getPtr()[kFrames] = std::numeric_limits<Flt>::infinity();
      YSE::System().maxSounds(1000);
      channel.create("stoprewind", YSE::ChannelMaster());
      if (kind == BUFFER) {
        std::copy(wave.begin(), wave.end(), buffer.getPtr());
        sound.create(buffer, &channel, true, 0.8f);
      } else if (kind == TWO_CHANNELS) {
        std::copy(wave.begin(), wave.end(), buffer.getPtr());
        twoChannels.assign(2, buffer);
        sound.create(twoChannels, &channel, true, 0.8f);
      } else {
        const std::string file = (TestHelpers::tempRoot() / "yse_stop_rewind.wav").string();
        {
          SndfileHandle h(file, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                          static_cast<int>(YSE::SAMPLERATE));
          REQUIRE(h.writef(wave.data(), kFrames) == static_cast<sf_count_t>(kFrames));
        }
        sound.create(file.c_str(), &channel, true, 0.8f, kind == STREAM);
      }
      REQUIRE(sound.isValid());
      sound.doppler(false);
      sound.pos(YSE::Pos(0.f, 0.f, 3.f));
      sound.play();
      for (int i = 0; i < 3; ++i) {
        near[i].create(nearSource[i], &YSE::ChannelMaster(), 0.8f);
        near[i].play();
      }
      channel.setDSP(&out);
      REQUIRE(pump([&] {
        return sound.time() > 1000.f && near[0].isPlaying() && near[1].isPlaying() &&
               near[2].isPlaying();
      }));
      // time() is one block behind, as it is published before the block.
      gain = last / sampleAt(sound.time() + static_cast<Flt>(YSE::STANDARD_BUFFERSIZE) - 1.f);
      REQUIRE(gain > 0.01f);
      playFrom(kFar);
    }
    ~Scene() {
      YSE::System().maxSounds(maxSounds);
      channel.setDSP(nullptr);
      for (YSE::sound& s : near)
        s.stop();
      // Not left to a later test: some count the files that are open.
      auto& manager = YSE::SOUND::Manager();
      const std::size_t before = manager.implementationCount();
      owned.reset();
      CHECK(pump([&] { return manager.implementationCount() < before; }));
    }

    void block() {
      // A channel without sounds does not run its insert.
      std::fill(out.data.begin(), out.data.end(), 0.f);
      YSE::System().update();
      YSE::System().renderOffline(1);
      for (Flt sample : out.data) {
        largestStep = std::max(largestStep, std::fabs(sample - last));
        peak = std::max(peak, std::fabs(sample));
        finite = finite && std::isfinite(sample);
        last = sample;
      }
    }
    void run(int blocks) {
      for (int i = 0; i < blocks; ++i)
        block();
    }
    template <typename P> bool pump(P until) {
      return TestHelpers::pacedPump(5000, until, [&] { block(); }, 1);
    }

    // The frame of the source that is heard.
    Flt frame() const {
      return (last / gain - 0.1f) / 0.8f * static_cast<Flt>(kFrames);
    }
    bool at(Flt from) const {
      return frame() > from && frame() < from + 2000.f;
    }
    void playFrom(Flt from) {
      sound.time(from);
      REQUIRE(pump([&] { return at(from); }));
      run(4);
    }

    void makeVirtual() {
      YSE::System().maxSounds(1);
      run(4);
      REQUIRE(last == 0.f);
      REQUIRE(sound.isPlaying());
    }
    void room() {
      YSE::System().maxSounds(1000);
      run(1);
    }
    // Play again, with room for the sound, until the fade-in is over.
    void playAgain() {
      sound.volume(0.8f);
      sound.play();
      peak = 0.f;
      REQUIRE(pump([&] { return peak > 0.f; }));
      run(6);
      CHECK(sound.isPlaying());
    }
  };

  enum How { STOP, PAUSE_STOP, FADE, FADE_NO_TIME, STOP_IN_FADE };

  // Ends the process when the render does not return: a thread in an endless
  // loop cannot be stopped, and the suite would wait for its ctest timeout.
  class HangGuard {
  public:
    HangGuard()
      : thread([this] {
          std::unique_lock lk(mutex);
          if (wake.wait_for(lk, std::chrono::seconds(60), [this] { return done; })) return;
          std::fputs("test_sound_stop_rewind: the render hangs (#1561)\n", stderr);
          std::fflush(nullptr);
          std::_Exit(1);
        }) {}
    ~HangGuard() {
      {
        std::scoped_lock lk(mutex);
        done = true;
      }
      wake.notify_one();
      thread.join();
    }
    HangGuard(const HangGuard&) = delete;
    HangGuard& operator=(const HangGuard&) = delete;

  private:
    std::mutex mutex;
    std::condition_variable wake;
    bool done = false;
    std::thread thread; // last: it uses the others
  };

  // One group of subcases for each test case, the rest are loops.
  Kind anyKind() {
    Kind kind = BUFFER;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a file") {
      kind = WHOLE_FILE;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    return kind;
  }

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: every stop rewinds (#1534)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    // When time(kMoved) is called.
    enum Move { NOT, BEFORE, WITH, AFTER };
    for (bool isVirtual : {false, true}) {
      CAPTURE(isVirtual);
      for (How how : {STOP, PAUSE_STOP, FADE, FADE_NO_TIME, STOP_IN_FADE}) {
        CAPTURE(static_cast<int>(how));
        Scene s(kind);
        for (Move move : {NOT, BEFORE, WITH, AFTER}) {
          CAPTURE(static_cast<int>(move));
          if (isVirtual) s.makeVirtual();
          if (how == PAUSE_STOP) {
            s.sound.pause();
            REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
          }
          if (how == STOP_IN_FADE) {
            s.sound.fadeAndStop(400);
            s.run(20);
          }
          if (move == BEFORE) s.sound.time(kMoved);
          if (how == FADE || how == FADE_NO_TIME)
            s.sound.fadeAndStop(how == FADE ? 20 : 0);
          else
            s.sound.stop();
          if (move == WITH) s.sound.time(kMoved);

          REQUIRE(s.pump([&] { return s.sound.isStopped(); }));
          CHECK(s.sound.time() == 0.f);
          s.room();
          s.peak = 0.f;
          s.run(20);
          CHECK(s.peak == 0.f);
          CHECK(s.sound.isStopped());
          CHECK(s.sound.time() == 0.f);

          if (move == AFTER) s.sound.time(kMoved);
          s.run(4);
          s.playAgain();
          // During a fade the sound still plays, so it moves at once and the
          // stop comes later.
          const bool counts = move == AFTER || (move == WITH && how != FADE);
          CAPTURE(s.frame());
          CHECK(s.at(counts ? kMoved : 0.f));
          s.playFrom(kFar);
        }
      }
    }
  }

  TEST_CASE("sound: the rewind after a fade is not heard (#1534)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    const Flt level = s.last;
    s.largestStep = 0.f;
    s.sound.fadeAndStop(200);
    REQUIRE(s.pump([&] { return s.sound.isStopped(); }));
    s.run(4);
    CHECK(s.last == 0.f);
    CHECK(s.largestStep < level / 1000.f);
    s.playAgain();
    CHECK(s.at(0.f));
    CHECK(s.largestStep < level / 40.f);
  }

  TEST_CASE("sound: a volume that cancels the fade leaves the position (#1534)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    s.sound.fadeAndStop(200);
    s.run(20);
    s.sound.volume(0.8f);
    s.run(4);
    CHECK(s.sound.isPlaying());
    CHECK(s.frame() > kFar);
  }

  TEST_CASE("sound: play() during a fade-out goes on from its level (#1540)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    const Flt level = s.last;
    for (bool paused : {false, true}) {
      CAPTURE(paused);
      for (bool toggled : {false, true}) {
        CAPTURE(toggled);
        // Not moved back between the rounds: a stream is silent after that.
        const Flt before = s.frame();
        s.largestStep = 0.f;
        // More than once, so also during the fade-in.
        for (int i = 0; i < 3; ++i) {
          CAPTURE(i);
          if (paused)
            s.sound.pause();
          else
            s.sound.stop();
          s.run(1); // the fade needs 200 samples
          CHECK(s.last < level * 0.9f);
          CHECK(s.last > level * 0.1f);
          if (toggled)
            s.sound.toggle();
          else
            s.sound.play();
          s.run(1);
        }
        s.run(4);
        CHECK(s.largestStep < level / 40.f);
        CHECK(s.sound.isPlaying());
        // It did not rewind, and it is at full volume again.
        CAPTURE(s.frame());
        CHECK(s.at(before));
      }
    }
  }

  TEST_CASE("sound: a play that was never heard leaves no level behind (#1540)") {
    if (!TestHelpers::engineInit()) return;
    // The stream is silent until it has read the start of the file, and the
    // stop() and the second play() come in that time.
    Scene s(STREAM);
    const Flt level = sampleAt(0.f) * s.gain;
    for (bool restarted : {false, true}) {
      CAPTURE(restarted);
      s.sound.volume(0.8f);
      s.sound.fadeAndStop(20);
      REQUIRE(s.pump([&] { return s.sound.isStopped(); }));
      s.run(4);
      REQUIRE(s.last == 0.f);
      s.largestStep = 0.f;
      s.peak = 0.f;
      s.sound.volume(0.8f);
      if (restarted)
        s.sound.restart();
      else {
        // Drops what the rewind read, so that the stream waits here too.
        s.sound.time(1.f);
        s.sound.play();
      }
      s.run(1);
      s.sound.stop();
      s.run(1);
      s.sound.play();
      REQUIRE(s.pump([&] { return s.peak > 0.f; }));
      s.run(6);
      CHECK(s.sound.isPlaying());
      CHECK(s.largestStep < level / 40.f);
      s.playFrom(kFar);
    }
  }

  TEST_CASE("sound: a position set after stop() counts when play() interrupts the stop (#1534)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    s.sound.stop();
    s.sound.time(kMoved);
    s.run(1); // the stop needs 200 samples
    s.sound.play();
    REQUIRE(s.pump([&] { return s.at(kMoved); }));
    CHECK(s.sound.isPlaying());
  }

  TEST_CASE("sound: a stop drops a position that waits for play() (#1534)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    s.sound.stop();
    REQUIRE(s.pump([&] { return s.sound.isStopped(); }));
    s.sound.time(kMoved);
    s.run(4);
    s.sound.stop();
    s.run(4);
    s.playAgain();
    CHECK(s.at(0.f));
  }

  TEST_CASE("sound: restart() drops a position set before it (#1538)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    enum State { PLAYING, PAUSED, STOPPED, STOPPING };
    // When time(kMoved) is called. EARLIER is some blocks before restart(), the
    // others are in the same update.
    enum Move { NOT, EARLIER, BEFORE, AFTER, BEFORE_AND_AFTER };
    for (bool isVirtual : {false, true}) {
      CAPTURE(isVirtual);
      Scene s(kind);
      for (State state : {PLAYING, PAUSED, STOPPED, STOPPING}) {
        CAPTURE(static_cast<int>(state));
        for (Move move : {NOT, EARLIER, BEFORE, AFTER, BEFORE_AND_AFTER}) {
          CAPTURE(static_cast<int>(move));
          if (isVirtual) s.makeVirtual();
          if (state == PAUSED) {
            s.sound.pause();
            REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
          }
          if (state == STOPPED) {
            s.sound.stop();
            REQUIRE(s.pump([&] { return s.sound.isStopped(); }));
          }
          if (state == STOPPING) {
            s.sound.stop();
            s.run(1); // the stop needs 200 samples
          }
          if (move == EARLIER) {
            s.sound.time(kMoved);
            if (state != STOPPING) s.run(4);
          }
          if (move == BEFORE) s.sound.time(kMoved);
          if (move == BEFORE_AND_AFTER) s.sound.time(kFar);
          s.sound.restart();
          if (move == AFTER || move == BEFORE_AND_AFTER) s.sound.time(kMoved);
          s.run(1);
          s.room();
          s.peak = 0.f;
          REQUIRE(s.pump([&] { return s.peak > 0.f; }));
          s.run(6);
          CHECK(s.sound.isPlaying());
          CAPTURE(s.frame());
          CHECK(s.at(move == AFTER || move == BEFORE_AND_AFTER ? kMoved : 0.f));
          s.playFrom(kFar);
        }
      }
    }
  }

  TEST_CASE("sound: restart() rewinds when another call follows it (#1547)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    enum State { PLAYING, PAUSED, STOPPED, STOPPING };
    enum Next { PLAY, PAUSE, PAUSE_PLAY, STOP_PLAY, TOGGLE, PAUSE_CUT_SHORT };
    // When time(kMoved) is called, all in the same update.
    enum Move { NOT, BEFORE, AFTER_RESTART, LAST };
    for (bool isVirtual : {false, true}) {
      CAPTURE(isVirtual);
      Scene s(kind);
      for (State state : {PLAYING, PAUSED, STOPPED, STOPPING}) {
        CAPTURE(static_cast<int>(state));
        for (Next next : {PLAY, PAUSE, PAUSE_PLAY, STOP_PLAY, TOGGLE, PAUSE_CUT_SHORT}) {
          CAPTURE(static_cast<int>(next));
          for (Move move : {NOT, BEFORE, AFTER_RESTART, LAST}) {
            CAPTURE(static_cast<int>(move));
            if (isVirtual) s.makeVirtual();
            if (state == PAUSED) {
              s.sound.pause();
              REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
            }
            if (state == STOPPED) {
              s.sound.stop();
              REQUIRE(s.pump([&] { return s.sound.isStopped(); }));
            }
            if (state == STOPPING) {
              s.sound.stop();
              s.run(1); // the stop needs 200 samples
            }
            if (move == BEFORE) s.sound.time(kMoved);
            s.sound.restart();
            if (move == AFTER_RESTART) s.sound.time(kMoved);
            if (next == PAUSE || next == PAUSE_PLAY || next == PAUSE_CUT_SHORT) s.sound.pause();
            if (next == STOP_PLAY) s.sound.stop();
            if (next == PLAY || next == PAUSE_PLAY || next == STOP_PLAY) s.sound.play();
            if (next == TOGGLE) s.sound.toggle();
            if (move == LAST) s.sound.time(kMoved);
            s.run(1);
            const bool pauses = next == PAUSE || (next == TOGGLE && state == PLAYING);
            if (pauses) {
              // A pause() leaves a stopped sound stopped.
              REQUIRE(s.pump([&] { return s.sound.isPaused() || s.sound.isStopped(); }));
              s.run(1); // time() is one block behind
              CHECK(s.sound.time() == 0.f);
            }
            s.room();
            s.peak = 0.f;
            if (pauses) {
              s.run(4);
              CHECK(s.peak == 0.f);
            }
            if (pauses || next == PAUSE_CUT_SHORT) s.sound.play();
            // Within some blocks that are heard, as the loop gets there by itself
            // too. Not in the first: a pause that is cut short was still heard.
            const Flt from = move == AFTER_RESTART || move == LAST ? kMoved : 0.f;
            int heard = 0;
            REQUIRE(s.pump([&] { return s.at(from) || (s.last != 0.f && ++heard > 8); }));
            s.run(4);
            CAPTURE(s.frame());
            CHECK(s.at(from));
            CHECK(s.sound.isPlaying());
            s.playFrom(kFar);
          }
        }
      }
    }
  }

  TEST_CASE("sound: a pause after restart() fades out where the sound was (#1547)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    const Flt level = s.last;
    s.largestStep = 0.f;
    s.sound.restart();
    s.sound.pause();
    REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
    s.run(4);
    CHECK(s.last == 0.f);
    CHECK(s.largestStep < level / 40.f);
    // The fade-out did not use up the start.
    s.sound.play();
    s.peak = 0.f;
    REQUIRE(s.pump([&] { return s.peak > 0.f; }));
    CHECK(s.sound.time() < static_cast<Flt>(YSE::STANDARD_BUFFERSIZE));
  }

  // A source without a position hears of the restart itself.
  TEST_CASE("sound: a DSP source hears of restart() when another call follows it (#1547)") {
    if (!TestHelpers::engineInit()) return;
    struct Counter : SteadySource {
      std::atomic<int> restarts{0};
      void process(YSE::SOUND_STATUS& intent) override {
        if (intent == YSE::SS_WANTSTORESTART) ++restarts;
        SteadySource::process(intent);
      }
    } source;
    YSE::sound sound;
    sound.create(source, &YSE::ChannelMaster(), 0.8f);
    sound.play();
    auto pump = [&](auto until) {
      return TestHelpers::pacedPump(
          5000, until,
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          1);
    };
    REQUIRE(pump([&] { return sound.isPlaying(); }));
    REQUIRE(source.restarts == 0);
    sound.restart();
    sound.play();
    CHECK(pump([&] { return source.restarts == 1; }));
    sound.restart();
    sound.pause();
    REQUIRE(pump([&] { return sound.isPaused(); }));
    CHECK(source.restarts == 1);
    sound.play();
    REQUIRE(pump([&] { return sound.isPlaying(); }));
    CHECK(source.restarts == 2);
    sound.stop();
    REQUIRE(pump([&] { return sound.isStopped(); }));
    sound.play();
    REQUIRE(pump([&] { return sound.isPlaying(); }));
    CHECK(source.restarts == 2);
  }

  TEST_CASE("sound: time() tells the frame that is heard (#1539)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    constexpr auto kLength = static_cast<Flt>(kFrames);
    // time() is the frame at the start of the last block, and the oracle is
    // exact to a part of a block. A block that is not full, as the stream waits
    // for its data, ends in silence.
    constexpr auto kBlock = static_cast<Flt>(YSE::STANDARD_BUFFERSIZE);
    int heard = 0, wrong = 0, outside = 0, wraps = 0;
    Flt before = 0.f;
    auto follow = [&](int blocks, Flt speed) {
      heard = wrong = outside = wraps = 0;
      before = s.sound.time();
      for (int i = 0; i < blocks; ++i) {
        s.block();
        const Flt now = s.sound.time();
        if (now < 0.f || now >= kLength) ++outside;
        if (now < before) ++wraps;
        before = now;
        if (s.last == 0.f) {
          TestHelpers::paceWindow(1);
          continue;
        }
        ++heard;
        const Flt last = std::fmod(now + speed * kBlock, kLength);
        const Flt off = std::fabs(s.frame() - last);
        if (std::min(off, kLength - off) > kBlock) ++wrong;
      }
      CHECK(heard > blocks / 2);
      CHECK(wrong == 0);
      CHECK(outside == 0);
    };

    // Over the end of the file more than once: the count of the stream is more
    // than a whole file past the end then.
    follow(4000, 1.f);
    CHECK(wraps >= 2);

    s.sound.speed(1.5f);
    s.run(4);
    follow(2000, 1.5f);
    CHECK(wraps >= 1);
    s.sound.speed(1.f);
    s.run(4);

    // A position is there at once, also while a stream still reads the data.
    s.sound.time(kMoved);
    s.run(2);
    CHECK(s.sound.time() >= kMoved);
    CHECK(s.sound.time() < kMoved + 1000.f);
    REQUIRE(s.pump([&] { return s.at(kMoved); }));

    s.sound.pause();
    REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
    const Flt paused = s.sound.time();
    CHECK(paused > kMoved);
    s.run(4);
    CHECK(s.sound.time() == paused);
    s.sound.play();
    REQUIRE(s.pump([&] { return s.sound.isPlaying(); }));
    s.run(8);
    follow(20, 1.f);

    // A pause of a sound that is virtual completes without a block of audio.
    s.playFrom(kFar);
    s.makeVirtual();
    s.sound.pause();
    REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
    CHECK(s.sound.time() > kFar);
    CHECK(s.sound.time() < kFar + 4000.f);
    s.room();

    s.sound.restart();
    s.run(2);
    CHECK(s.sound.time() < 1000.f);
  }

  TEST_CASE("sound: a jump of a sound that is heard does not click (#1549)") {
    if (!TestHelpers::engineInit()) return;
    Kind kind = STREAM;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a buffer with two channels") {
      kind = TWO_CHANNELS;
    }
    SUBCASE("a file") {
      kind = WHOLE_FILE;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    CAPTURE(static_cast<int>(kind));
    enum Jump {
      RESTART,
      RESTART_TIME,
      TIME,
      TIMES, // one in each update
      STOP_RESTART, // these four while it still fades out
      STOP_TIME_PLAY,
      PAUSE_TIME_PLAY,
      PAUSE_TIME,
      TIME_PAUSE, // these four in one update
      TIME_STOP,
      RESTART_STOP,
      RESTART_FADE_NO_TIME,
    };
    Scene s(kind);
    for (Jump jump :
         {RESTART, RESTART_TIME, TIME, TIMES, STOP_RESTART, STOP_TIME_PLAY, PAUSE_TIME_PLAY,
          PAUSE_TIME, TIME_PAUSE, TIME_STOP, RESTART_STOP, RESTART_FADE_NO_TIME}) {
      CAPTURE(static_cast<int>(jump));
      const Flt level = s.last;
      s.largestStep = 0.f;
      Flt to = kMoved;
      enum End { PLAYS, PAUSES, STOPS } end = PLAYS;
      switch (jump) {
      case RESTART:
        s.sound.restart();
        to = 0.f;
        break;
      case RESTART_TIME:
        s.sound.restart();
        s.sound.time(kMoved);
        break;
      case TIME:
        s.sound.time(kMoved);
        break;
      case TIMES:
        for (int i = 9; i >= 0; --i) {
          s.sound.time(kMoved + 3000.f * static_cast<Flt>(i));
          s.run(1);
        }
        break;
      case STOP_RESTART:
        s.sound.stop();
        s.run(1); // the stop needs 200 samples
        s.sound.restart();
        to = 0.f;
        break;
      case STOP_TIME_PLAY:
        s.sound.stop();
        s.sound.time(kMoved);
        s.run(1);
        s.sound.play();
        break;
      case PAUSE_TIME_PLAY:
        s.sound.pause();
        s.run(1);
        s.sound.time(kMoved);
        s.sound.play();
        break;
      case PAUSE_TIME:
        s.sound.pause();
        s.run(1);
        s.sound.time(kMoved);
        end = PAUSES;
        break;
      case TIME_PAUSE:
        s.sound.time(kMoved);
        s.sound.pause();
        end = PAUSES;
        break;
      case TIME_STOP:
        s.sound.time(kMoved);
        s.sound.stop();
        to = 0.f;
        end = STOPS;
        break;
      case RESTART_STOP:
        s.sound.restart();
        s.sound.stop();
        to = 0.f;
        end = STOPS;
        break;
      case RESTART_FADE_NO_TIME:
        s.sound.restart();
        s.sound.fadeAndStop(0);
        to = 0.f;
        end = STOPS;
        break;
      }
      s.run(1);
      if (end != PLAYS) {
        REQUIRE(s.pump([&] { return end == PAUSES ? s.sound.isPaused() : s.sound.isStopped(); }));
        s.run(4);
        CHECK(s.last == 0.f);
        CHECK(s.sound.time() == to);
        CHECK(s.largestStep < level / 40.f);
        s.playAgain();
      }
      REQUIRE(s.pump([&] { return s.at(to); }));
      s.run(4);
      CHECK(s.sound.isPlaying());
      CAPTURE(s.frame());
      CHECK(s.at(to));
      CHECK(s.largestStep < level / 40.f);
      s.playFrom(kFar);
    }
  }

  TEST_CASE("sound: a stream still plays while it waits after time() (#1549)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(STREAM);
    s.sound.time(kMoved);
    int notPlaying = 0;
    REQUIRE(s.pump([&] {
      if (!s.sound.isPlaying()) ++notPlaying;
      return s.at(kMoved);
    }));
    CHECK(notPlaying == 0);
  }

  TEST_CASE("sound: a jump in the last block of the source still counts (#1549)") {
    if (!TestHelpers::engineInit()) return;
    // Not a stream: when that reaches its end depends on the slow pool.
    Kind kind = BUFFER;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a file") {
      kind = WHOLE_FILE;
    }
    constexpr auto kBlock = static_cast<Flt>(YSE::STANDARD_BUFFERSIZE);
    Scene s(kind);
    s.sound.looping(false);
    for (bool restarted : {false, true}) {
      CAPTURE(restarted);
      // One block fades out, four play, and the source ends half way the next.
      s.sound.time(static_cast<Flt>(kFrames) - 4.5f * kBlock);
      s.run(5);
      REQUIRE(s.last > 0.f);
      REQUIRE(s.frame() > static_cast<Flt>(kFrames) - kBlock);
      if (restarted)
        s.sound.restart();
      else
        s.sound.time(kMoved);
      s.run(6);
      CHECK(s.sound.isPlaying());
      CHECK(s.at(restarted ? 0.f : kMoved));
    }
  }

  // One sample past the end was read, at a volume of 0. A buffer has an infinity
  // there, which is heard all the same. For a file it takes AddressSanitizer.
  TEST_CASE("sound: time() at the end of the source reads nothing past it (#1552)") {
    if (!TestHelpers::engineInit()) return;
    Kind kind = BUFFER;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a buffer with two channels") {
      kind = TWO_CHANNELS;
    }
    SUBCASE("a file") {
      kind = WHOLE_FILE;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    REQUIRE(s.sound.length() == kFrames);
    const auto end = static_cast<Flt>(kFrames);
    for (bool paused : {false, true}) {
      CAPTURE(paused);
      auto toEnd = [&] {
        if (paused) {
          s.sound.pause();
          REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
        }
        s.sound.time(end);
        if (paused) s.sound.play();
        s.run(2);
      };

      // Looping: goes on at the start, from the first frame.
      s.sound.looping(true);
      toEnd();
      REQUIRE(s.pump([&] { return s.at(0.f); }));
      s.run(4);
      CHECK(s.sound.isPlaying());
      CHECK(s.at(0.f));

      // Backward: from the last frame. A stream does not play backward.
      if (kind != STREAM) {
        s.playFrom(kFar);
        s.sound.speed(-1.f);
        toEnd();
        s.run(6);
        CHECK(s.sound.isPlaying());
        CHECK(s.at(end - 2000.f));
        s.sound.speed(1.f);
      }

      // Not looping: stops.
      s.playFrom(kFar);
      s.sound.looping(false);
      toEnd();
      REQUIRE(s.pump([&] { return s.sound.isStopped(); }));
      s.run(1);
      CHECK(s.last == 0.f);
      CHECK(s.sound.time() == 0.f);
      s.sound.looping(true);
      s.playAgain();
      s.playFrom(kFar);
    }
    CHECK(s.finite);
  }

  TEST_CASE("sound: a time() that is not a number is ignored (#1555)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    const Flt nan = std::numeric_limits<Flt>::quiet_NaN();

    // The sound plays on: no jump, and no fade around one.
    const Flt before = s.sound.time();
    s.largestStep = 0.f;
    s.sound.time(nan);
    s.run(8);
    CHECK(s.sound.time() == before + 8.f * static_cast<Flt>(YSE::STANDARD_BUFFERSIZE));
    CHECK(s.at(kFar));
    CHECK(s.largestStep < 0.001f);
    CHECK(s.finite);

    // It does not replace a position that waits for the next play.
    s.sound.pause();
    REQUIRE(s.pump([&] { return s.sound.isPaused(); }));
    s.sound.time(kMoved);
    s.sound.time(nan);
    s.playAgain();
    CHECK(s.at(kMoved));

    // A sound that does not loop still ends.
    s.sound.looping(false);
    s.playFrom(static_cast<Flt>(kFrames) - 4000.f);
    s.sound.time(nan);
    CHECK(s.pump([&] { return s.sound.isStopped(); }));
  }

  TEST_CASE("sound: a speed() that is not finite is ignored (#1561)") {
    if (!TestHelpers::engineInit()) return;
    HangGuard guard; // before the scene, which renders when it ends
    Scene s(anyKind());
    const Flt inf = std::numeric_limits<Flt>::infinity();
    for (bool looping : {true, false}) {
      CAPTURE(looping);
      s.sound.looping(looping);
      for (Flt value : {inf, -inf, std::numeric_limits<Flt>::quiet_NaN()}) {
        CAPTURE(value);
        const Flt before = s.sound.time();
        s.sound.speed(value);
        CHECK(s.sound.speed() == 1.f);
        s.run(8);
        CHECK(s.sound.time() == before + 8.f * static_cast<Flt>(YSE::STANDARD_BUFFERSIZE));
      }
    }
    CHECK(s.sound.isPlaying());
    CHECK(s.finite);
  }

  // The position was brought back into the source one length at a time, which
  // takes long from far away, and forever where a Flt is too coarse for it.
  TEST_CASE("sound: a very large speed() leaves a sound that plays on (#1561)") {
    if (!TestHelpers::engineInit()) return;
    Kind kind = BUFFER;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a buffer with two channels") {
      kind = TWO_CHANNELS;
    }
    SUBCASE("a file") {
      kind = WHOLE_FILE;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    CAPTURE(static_cast<int>(kind));
    HangGuard guard; // before the scene, which renders when it ends
    Scene s(kind);
    const Flt largest = std::numeric_limits<Flt>::max();
    auto playsOn = [&] {
      return s.pump([&] {
        const Flt before = s.sound.time();
        s.block();
        const Flt moved = s.sound.time() - before;
        return s.last > 0.f && std::fabs(moved - static_cast<Flt>(YSE::STANDARD_BUFFERSIZE)) < 1.f;
      });
    };
    for (Flt value : {1e6f, 1e12f, largest, -1e6f, -1e12f, -largest}) {
      CAPTURE(value);
      s.sound.speed(value);
      s.run(8);
      CHECK(s.sound.isPlaying());
      s.sound.speed(1.f);
      CHECK(playsOn());
    }

    // The doppler shift of a sound that comes closer makes it an infinity.
    s.sound.doppler(true);
    s.sound.speed(largest);
    for (int i = 0; i < 20; ++i) {
      s.sound.pos(YSE::Pos(0.f, 0.f, 203.f - 10.f * static_cast<Flt>(i)));
      s.block();
    }
    CHECK(s.sound.isPlaying());
    s.sound.doppler(false);
    s.sound.pos(YSE::Pos(0.f, 0.f, 3.f));
    s.sound.speed(1.f);
    CHECK(playsOn());

    // A sound that does not loop ends.
    s.sound.looping(false);
    s.sound.speed(largest);
    CHECK(s.pump([&] { return s.sound.isStopped(); }));
    CHECK(s.finite);
  }

  // ThreadSanitizer: the control thread stops, moves and plays a sound while
  // another thread renders, and the slow pool reads the stream.
  TEST_CASE("sound: a sound is stopped and rewound during a render (#1534)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(anyKind());
    s.channel.setDSP(nullptr);
    s.run(2);
    std::atomic<bool> stop{false};
    std::thread renderer([&] {
      while (!stop.load(std::memory_order_acquire)) {
        YSE::System().renderOffline(1);
        std::this_thread::yield();
      }
    });
    auto stopped = [&] {
      return TestHelpers::pacedPump(
          5000, [&] { return s.sound.isStopped(); }, [] { YSE::System().update(); }, 1);
    };
    int stops = 0, rewound = 0;
    for (int n = 0; n < 40; ++n) {
      if (n % 5 == 1) s.sound.time(kMoved);
      if (n % 5 == 3) s.sound.restart();
      if (n % 5 != 0) {
        YSE::System().update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (n % 4 == 1) s.sound.pause();
      if (n % 4 == 3)
        s.sound.stop();
      else
        s.sound.fadeAndStop(n % 4 == 2 ? 0 : 10);
      if (n % 4 == 1) {
        YSE::System().update();
        s.sound.stop();
      }
      if (stopped()) ++stops;
      if (s.sound.time() == 0.f) ++rewound;
      if (n % 3 == 1) s.sound.time(kMoved);
      s.sound.volume(0.8f);
      s.sound.play();
      TestHelpers::pacedPump(
          5000, [&] { return s.sound.isPlaying(); }, [] { YSE::System().update(); }, 1);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    stop.store(true, std::memory_order_release);
    renderer.join();
    CHECK(stops == 40);
    CHECK(rewound == 40);
  }
}
