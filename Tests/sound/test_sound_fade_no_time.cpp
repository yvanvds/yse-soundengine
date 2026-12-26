// fadeAndStop(0) does not click (issue #1541).
//
// It ended the sound between two samples, at the level it had. Now one last
// block fades out.
//
// Oracle: the largest step between two samples. The sources are steady, or rise
// and fall slowly, so a cut is a step of about the level that was heard.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <sndfile.hh>
#include <string>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "patcher/patcher.hpp"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "sound/soundInterface.hpp"
#include "support/null_device.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"

namespace {

  constexpr UInt kFrames = 200000;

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

  enum Kind { BUFFER, STREAM, SOURCE, SYNTH, PATCHER };

  struct Scene {
    const Kind kind;
    // What plays outlives the sound and the channel below.
    YSE::DSP::buffer buffer{kFrames};
    SteadySource source;
    YSE::SYNTH::sineVoice voice;
    YSE::synth synth;
    YSE::patcher patcher;
    LastBlock out;
    YSE::channel channel;
    YSE::sound sound;
    Flt level = 0.f; // the highest while the sound plays
    Flt last = 0.f; // the last sample that was heard
    Flt peak = 0.f; // since it was set to 0
    Flt largestStep = 0.f; // between two samples, since it was set to 0

    explicit Scene(Kind kind) : kind(kind) {
      channel.create("fadenotime", YSE::ChannelMaster());
      switch (kind) {
      case BUFFER:
        std::fill_n(buffer.getPtr(), kFrames, 0.5f);
        sound.create(buffer, &channel, true, 0.8f);
        break;
      case STREAM: {
        const std::string file = (TestHelpers::tempRoot() / "yse_fade_no_time.wav").string();
        {
          const std::vector<Flt> wave(kFrames, 0.5f);
          SndfileHandle h(file, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                          static_cast<int>(YSE::SAMPLERATE));
          REQUIRE(h.writef(wave.data(), kFrames) == static_cast<sf_count_t>(kFrames));
        }
        sound.create(file.c_str(), &channel, true, 0.8f, true);
        break;
      }
      case SOURCE:
        sound.create(source, &channel, 0.8f);
        break;
      case SYNTH:
        synth.create();
        synth.addVoices(voice, 2, 0);
        sound.create(synth, &channel, 0.8f);
        break;
      case PATCHER: {
        patcher.create(1);
        YSE::pHandle* sine = patcher.CreateObject(YSE::OBJ::D_SINE, "30");
        YSE::pHandle* dac = patcher.CreateObject(YSE::OBJ::D_DAC);
        REQUIRE(sine != nullptr);
        REQUIRE(dac != nullptr);
        patcher.Connect(sine, 0, dac, 0);
        sound.create(patcher, &channel, 0.8f);
        break;
      }
      }
      REQUIRE(sound.isValid());
      sound.doppler(false);
      sound.pos(YSE::Pos(0.f, 0.f, 3.f));
      channel.setDSP(&out);
      REQUIRE(
          pump([&] { return sound.isReady() && (kind != SYNTH || synth.getNumVoices() == 2); }));
      play();
      level = peak;
    }
    ~Scene() {
      channel.setDSP(nullptr);
    }

    void block() {
      // A channel without sounds does not run its insert.
      std::fill(out.data.begin(), out.data.end(), 0.f);
      YSE::System().update();
      YSE::System().renderOffline(1);
      for (Flt sample : out.data) {
        largestStep = std::max(largestStep, std::fabs(sample - last));
        peak = std::max(peak, std::fabs(sample));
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
    // Play, and past every fade-in.
    void play() {
      peak = 0.f;
      sound.play();
      // Low, so that its own steps are small.
      if (kind == SYNTH) synth.noteOn(1, 24, 1.f);
      REQUIRE(pump([&] { return peak > 0.f; }));
      run(40);
      REQUIRE(sound.isPlaying());
      REQUIRE(peak > 0.01f);
    }
    // To where the level is high, so that a cut there is a large step.
    void runToHigh() {
      REQUIRE(pump([&] { return std::fabs(last) > 0.4f * level; }));
    }
    // Stopped, with nothing heard any more.
    void checkStopped() {
      CHECK(sound.isStopped());
      CHECK(sound.time() == 0.f);
      peak = 0.f;
      run(20);
      CHECK(peak == 0.f);
      CHECK(sound.isStopped());
    }
  };

  // One group of subcases for each test case, the rest are loops.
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
    SUBCASE("a patcher") {
      kind = PATCHER;
    }
    return kind;
  }

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: fadeAndStop(0) ends without a click (#1541)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    // IN_FADE: it ends a longer fade that is under way.
    enum How { PLAYING, IN_FADE, IN_VOLUME_FADE };
    for (How how : {PLAYING, IN_FADE, IN_VOLUME_FADE}) {
      CAPTURE(static_cast<int>(how));
      if (how == IN_FADE) s.sound.fadeAndStop(1000);
      if (how == IN_VOLUME_FADE) s.sound.volume(0.4f, 1000);
      s.run(how == PLAYING ? 0 : 20);
      s.runToHigh();
      s.largestStep = 0.f;
      s.sound.fadeAndStop(0);
      CHECK(s.sound.volume() == 0.f);
      s.run(1); // the last block that is heard
      CHECK(std::fabs(s.last) < s.level / 40.f);
      s.run(1);
      s.checkStopped();
      CHECK(s.largestStep < s.level / 40.f);

      // The volume is 0 now, and that alone does not stop the next play.
      s.sound.play();
      s.run(20);
      CHECK(s.sound.isPlaying());
      CHECK(s.last == 0.f);
      s.sound.stop();
      s.run(20);

      // A synth has freed its voices: only a new note is heard.
      s.sound.volume(0.8f);
      if (kind == SYNTH) {
        s.peak = 0.f;
        s.sound.play();
        s.run(20);
        CHECK(s.peak == 0.f);
      }
      s.play();
      CHECK(s.peak == doctest::Approx(s.level).epsilon(0.05));
    }
  }

  TEST_CASE("sound: fadeAndStop(0) stops a sound that pauses in the same update (#1541)") {
    if (!TestHelpers::engineInit()) return;
    // Not a patcher: it pauses at once, and stops when it plays again.
    for (Kind kind : {BUFFER, STREAM, SOURCE, SYNTH}) {
      CAPTURE(static_cast<int>(kind));
      Scene s(kind);
      s.sound.pause();
      s.sound.fadeAndStop(0);
      s.run(2);
      s.checkStopped();
    }
  }

  TEST_CASE("sound: fadeAndStop(0) lets nothing be heard of a silent sound (#1541)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    enum How { STOPPED, PAUSED };
    for (How how : {STOPPED, PAUSED}) {
      CAPTURE(static_cast<int>(how));
      if (how == PAUSED)
        s.sound.pause();
      else
        s.sound.stop();
      s.run(20);
      REQUIRE(s.last == 0.f);
      s.peak = 0.f;
      if (kind == SYNTH) s.synth.noteOn(1, 24, 1.f);
      s.sound.play();
      s.sound.fadeAndStop(0);
      s.run(20);
      CHECK(s.peak == 0.f);
      CHECK(s.sound.isStopped());
      if (kind == SYNTH) s.synth.allNotesOff(0);
      s.run(20);
      s.sound.volume(0.8f);
      s.play();
    }
  }
}
