// A virtual sound's fade goes on (issue #1530).
//
// A virtual sound (one over the maxSounds limit) renders nothing. It did not
// run its fader either: after fadeAndStop() it never stopped, and a volume fade
// waited until the sound was real again.
//
// Oracle: a second sound with the same source, place and commands, on a channel
// whose sounds are never virtual. Both must stop in the same block, and once the
// first one is real again, both must sound the same.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "dsp/dspObject.hpp"
#include "sound/soundInterface.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // A constant signal, so that a jump in the output is a jump in the gain.
  struct SteadySource : YSE::DSP::dspSourceObject {
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOSTOP) {
        intent = YSE::SS_STOPPED;
      } else if (intent == YSE::SS_WANTSTOPAUSE) {
        intent = YSE::SS_PAUSED;
      } else {
        intent = YSE::SS_PLAYING;
      }
      for (auto& b : samples)
        b = 1.f;
    }
    void frequency(Flt) override {}
  };

  // Keeps the last block of its channel's first output.
  struct LastBlock : YSE::DSP::dspObject {
    std::vector<Flt> data = std::vector<Flt>(YSE::STANDARD_BUFFERSIZE, 0.f);
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      std::copy_n(buffer[0].getPtr(), data.size(), data.begin());
    }
  };

  void block() {
    YSE::System().update();
    YSE::System().renderOffline(1);
  }

  struct Pair {
    // The sources and inserts outlive the sounds and channels below them.
    SteadySource subjectSource, twinSource, nearSource[3];
    LastBlock subjectOut, twinOut;
    YSE::channel subjectChannel, twinChannel;
    YSE::sound subject, twin, near[3];
    int maxSounds = YSE::System().maxSounds();
    Flt last = 0.f; // the subject's last sample
    Flt largestStep = 0.f; // between two samples of the subject

    Pair() {
      subjectChannel.create("virtualfade.subject", YSE::ChannelMaster());
      twinChannel.create("virtualfade.twin", YSE::ChannelMaster());
      twinChannel.setVirtual(false);
      subject.create(subjectSource, &subjectChannel, 0.8f);
      twin.create(twinSource, &twinChannel, 0.8f);
      for (YSE::sound* s : {&subject, &twin})
        s->pos(YSE::Pos(0.f, 0.f, 3.f));
      for (int i = 0; i < 3; ++i) {
        near[i].create(nearSource[i], &YSE::ChannelMaster(), 0.8f);
        near[i].play();
      }
      subject.play();
      twin.play();
      real();
      REQUIRE(TestHelpers::pacedPump(
          2000,
          [&] {
            return subject.isPlaying() && twin.isPlaying() && near[0].isPlaying() &&
                   near[1].isPlaying() && near[2].isPlaying();
          },
          [] { block(); }, 2));
      subjectChannel.setDSP(&subjectOut);
      twinChannel.setDSP(&twinOut);
      run(50);
      REQUIRE(last > 0.01f);
      REQUIRE(same());
      largestStep = 0.f;
    }
    ~Pair() {
      YSE::System().maxSounds(maxSounds);
      subjectChannel.setDSP(nullptr);
      twinChannel.setDSP(nullptr);
      for (YSE::sound* s : {&subject, &twin, &near[0], &near[1], &near[2]})
        s->stop();
      run(20);
    }

    void run(int blocks) {
      for (int i = 0; i < blocks; ++i) {
        block();
        for (Flt sample : subjectOut.data) {
          largestStep = std::max(largestStep, std::fabs(sample - last));
          last = sample;
        }
      }
    }
    void makeVirtual() {
      YSE::System().maxSounds(1);
      run(3);
      REQUIRE(last == 0.f);
    }
    // Real, and past the ramp from silence in the first block.
    void real() {
      YSE::System().maxSounds(1000);
      run(3);
    }
    bool same() const {
      for (size_t i = 0; i < subjectOut.data.size(); ++i)
        if (std::fabs(subjectOut.data[i] - twinOut.data[i]) > 1e-6f) return false;
      return true;
    }
    template <typename F> void both(F f) {
      f(subject);
      f(twin);
    }
    // Blocks until each has stopped, at most `limit`.
    void runUntilStopped(int limit, int& subjectBlocks, int& twinBlocks) {
      subjectBlocks = twinBlocks = -1;
      for (int i = 0; i < limit; ++i) {
        run(1);
        if (subjectBlocks < 0 && subject.isStopped()) subjectBlocks = i;
        if (twinBlocks < 0 && twin.isStopped()) twinBlocks = i;
      }
    }
  };

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: fadeAndStop() stops a virtual sound when the fade ends (#1530)") {
    if (!TestHelpers::engineInit()) return;
    Pair p;
    int subjectBlocks = 0, twinBlocks = 0;

    SUBCASE("virtual before the fade") {
      p.makeVirtual();
      p.both([](YSE::sound& s) { s.fadeAndStop(200); });
      p.runUntilStopped(200, subjectBlocks, twinBlocks);
    }
    SUBCASE("virtual from the middle of the fade") {
      p.both([](YSE::sound& s) { s.fadeAndStop(200); });
      p.run(20);
      p.makeVirtual();
      p.runUntilStopped(200, subjectBlocks, twinBlocks);
    }
    SUBCASE("real again before the fade ends") {
      p.makeVirtual();
      p.both([](YSE::sound& s) { s.fadeAndStop(200); });
      p.run(30);
      p.real();
      CHECK(p.last > 0.01f);
      CHECK(p.same());
      p.runUntilStopped(200, subjectBlocks, twinBlocks);
    }
    SUBCASE("no fade time") {
      p.makeVirtual();
      p.both([](YSE::sound& s) { s.fadeAndStop(0); });
      p.runUntilStopped(10, subjectBlocks, twinBlocks);
    }
    CHECK(twinBlocks >= 0);
    CHECK(subjectBlocks == twinBlocks);

    // Nothing of the old fade is heard later.
    p.real();
    CHECK(p.last == 0.f);
    p.both([](YSE::sound& s) {
      s.volume(0.8f);
      s.play();
    });
    p.run(10);
    CHECK(p.last > 0.01f);
    CHECK(p.same());
    p.run(200);
    CHECK(p.subject.isPlaying());
  }

  TEST_CASE("sound: a volume fade goes on while the sound is virtual (#1530)") {
    if (!TestHelpers::engineInit()) return;
    Pair p;
    const Flt full = p.last;
    Flt target = 0.f;

    SUBCASE("down") {
      target = 0.2f;
    }
    SUBCASE("up") {
      p.both([](YSE::sound& s) { s.volume(0.2f); });
      p.run(3);
      target = 0.8f;
    }
    CAPTURE(target);
    p.largestStep = 0.f;
    p.both([target](YSE::sound& s) { s.volume(target, 400); });
    p.run(20);
    p.makeVirtual();
    p.run(30);

    // Back in the middle: at the level of the twin, and without a click. The
    // gain takes 50 samples to come up from silence.
    p.real();
    CHECK(p.same());
    CHECK(std::fabs(p.last - full * target / 0.8f) > 0.1f * full);
    CHECK(p.largestStep < full / 40.f);

    p.makeVirtual();
    p.run(200);
    p.real();
    CHECK(p.last == doctest::Approx(full * target / 0.8f).epsilon(0.001));
    CHECK(p.same());
    CHECK(p.largestStep < full / 40.f);
  }

  TEST_CASE("sound: a volume set while the sound is virtual cancels fadeAndStop() (#1530)") {
    if (!TestHelpers::engineInit()) return;
    Pair p;
    p.makeVirtual();
    p.both([](YSE::sound& s) { s.fadeAndStop(200); });
    p.run(20);
    p.both([](YSE::sound& s) { s.volume(0.4f); });
    p.run(200);
    CHECK_FALSE(p.subject.isStopped());
    p.real();
    CHECK(p.subject.isPlaying());
    CHECK(p.last > 0.01f);
    CHECK(p.same());
  }

  TEST_CASE("sound: a pause holds the fade of a virtual sound (#1530)") {
    if (!TestHelpers::engineInit()) return;
    Pair p;
    p.makeVirtual();
    p.both([](YSE::sound& s) { s.fadeAndStop(200); });
    p.run(20);
    p.both([](YSE::sound& s) { s.pause(); });
    p.run(200);
    CHECK_FALSE(p.subject.isStopped());
    p.both([](YSE::sound& s) { s.play(); });
    int subjectBlocks = 0, twinBlocks = 0;
    p.runUntilStopped(200, subjectBlocks, twinBlocks);
    CHECK(twinBlocks > 20);
    // The twin rendered one more block to pause.
    CHECK(std::abs(subjectBlocks - twinBlocks) <= 1);
  }
}
