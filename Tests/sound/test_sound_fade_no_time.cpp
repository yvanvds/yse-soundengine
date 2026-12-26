// fadeAndStop(0) does not click (issue #1541).
//
// It ended the sound between two samples, at the level it had. Now one last
// block fades out.
//
// stop() and pause() did the same with a synth and a patcher (issue #1550). They
// now have that last block too. The first block after a pause fades in (issue
// #1553). The other kinds cut off what their insert still gave (issue #1554), and
// started it with a click (issue #1558).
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

  // An insert that is still heard when its input is silent.
  struct Ringing : YSE::DSP::dspObject {
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      for (auto& b : buffer)
        b += 0.3f;
    }
  };

  // A voice without an attack.
  struct SteadyVoice : YSE::SYNTH::dspVoice {
    SteadyVoice() : dspVoice(1) {}
    YSE::SYNTH::dspVoice* clone() override {
      return new SteadyVoice(*this);
    }
    void process(YSE::SOUND_STATUS& intent) override {
      intent = intent == YSE::SS_WANTSTOPLAY || intent == YSE::SS_PLAYING ? YSE::SS_PLAYING
                                                                          : YSE::SS_STOPPED;
      samples[0] = intent == YSE::SS_PLAYING ? 0.5f : 0.f;
    }
  };

  enum Kind { BUFFER, STREAM, SOURCE, SYNTH, PATCHER };

  struct Scene {
    const Kind kind;
    // What plays outlives the sound and the channel below.
    YSE::DSP::buffer buffer{kFrames};
    SteadySource source;
    YSE::SYNTH::sineVoice voice;
    SteadyVoice steadyVoice;
    YSE::synth synth;
    YSE::patcher patcher;
    LastBlock out;
    Ringing insert;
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
        synth.addVoices(voice, 2, 1);
        synth.addVoices(steadyVoice, 1, 2);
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
          pump([&] { return sound.isReady() && (kind != SYNTH || synth.getNumVoices() == 3); }));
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
    // A stream that was rewound or moved waits for the slow pool, for as long as
    // that takes, and does not count as playing until then (issue #1557).
    void waitUntilPlaying() {
      REQUIRE(pump([&] { return sound.isPlaying(); }));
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
      s.waitUntilPlaying();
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
    for (Kind kind : {BUFFER, STREAM, SOURCE, SYNTH, PATCHER}) {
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

  TEST_CASE("sound: stop() and pause() end without a click (#1550)") {
    if (!TestHelpers::engineInit()) return;
    // Not a DSP source: it fades by itself.
    Kind kind = SYNTH;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    SUBCASE("a synth") {
      kind = SYNTH;
    }
    SUBCASE("a patcher") {
      kind = PATCHER;
    }
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    enum How { STOP, PAUSE, TOGGLE, STOP_IN_FADE, PAUSE_IN_VOLUME_FADE };
    for (How how : {STOP, PAUSE, TOGGLE, STOP_IN_FADE, PAUSE_IN_VOLUME_FADE}) {
      CAPTURE(static_cast<int>(how));
      const bool stops = how == STOP || how == STOP_IN_FADE;
      // A note that is held is softer than its attack, which `level` has.
      s.run(400);
      s.runToHigh(); // more than a buffer of the stream, which may wait for the next
      s.peak = 0.f;
      s.run(40);
      const Flt held = s.peak;
      if (how == STOP_IN_FADE) s.sound.fadeAndStop(1000);
      if (how == PAUSE_IN_VOLUME_FADE) s.sound.volume(0.4f, 1000);
      s.run(20);
      s.runToHigh();
      s.largestStep = 0.f;
      if (stops)
        s.sound.stop();
      else if (how == TOGGLE)
        s.sound.toggle();
      else
        s.sound.pause();
      // Too late to be heard before the next play.
      if (kind == SYNTH && how == PAUSE) {
        s.synth.noteOn(1, 100, 1.f);
        s.synth.noteOff(1, 100);
      }
      s.run(4);
      CHECK(s.last == 0.f);
      CHECK(s.largestStep < s.level / 40.f);
      CHECK(s.sound.isStopped() == stops);
      CHECK(s.sound.isPaused() == !stops);
      s.peak = 0.f;
      s.run(20);
      CHECK(s.peak == 0.f);

      // The volume is still there. A synth has freed its voices after a stop,
      // and holds its note over a pause.
      s.sound.volume(0.8f);
      s.sound.play();
      s.waitUntilPlaying();
      s.run(400);
      CHECK(s.sound.isPlaying());
      if (kind == SYNTH && stops) {
        CHECK(s.peak == 0.f);
        s.play();
        CHECK(s.peak == doctest::Approx(s.level).epsilon(0.05));
      } else {
        CHECK(s.peak == doctest::Approx(held).epsilon(0.05));
      }
    }
  }

  TEST_CASE("sound: stop() and pause() fade the insert of the sound too (#1550, #1554)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    enum How { STOP, PAUSE, PAUSE_AND_TIME };
    for (How how : {STOP, PAUSE, PAUSE_AND_TIME}) {
      CAPTURE(static_cast<int>(how));
      Scene s(kind);
      s.sound.setDSP(&s.insert);
      s.run(20);
      s.largestStep = 0.f;
      if (how == STOP)
        s.sound.stop();
      else
        s.sound.pause();
      if (how == PAUSE_AND_TIME) s.sound.time(1000.f);
      s.run(4);
      CHECK(s.last == 0.f);
      CHECK(s.largestStep < 0.03f);
      CHECK(s.sound.isStopped() == (how == STOP));
    }
  }

  TEST_CASE("sound: the end of a file sound fades its insert too (#1554)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(BUFFER);
    // The source itself ends in silence.
    constexpr UInt kTail = 4000;
    for (UInt i = 0; i < kTail; ++i)
      s.buffer.getPtr()[kFrames - 1 - i] = 0.5f * static_cast<Flt>(i) / static_cast<Flt>(kTail);
    s.sound.setDSP(&s.insert);
    s.sound.looping(false);
    s.sound.time(static_cast<Flt>(kFrames - 2 * kTail));
    s.run(20);
    REQUIRE(s.sound.isPlaying());
    s.largestStep = 0.f;
    s.run(60);
    CHECK(s.sound.isStopped());
    CHECK(s.last == 0.f);
    CHECK(s.largestStep < 0.03f);
  }

  TEST_CASE("sound: play() after a pause starts without a click (#1553)") {
    if (!TestHelpers::engineInit()) return;
    // Not a DSP source: it fades by itself.
    Kind kind = SYNTH;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    SUBCASE("a synth") {
      kind = SYNTH;
    }
    SUBCASE("a patcher") {
      kind = PATCHER;
    }
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    enum How { PLAY, TOGGLE, RESTART, PLAY_IN_VOLUME_FADE, PLAY_AND_END, PLAY_AFTER_STOP };
    for (How how : {PLAY, TOGGLE, RESTART, PLAY_IN_VOLUME_FADE, PLAY_AND_END, PLAY_AFTER_STOP}) {
      CAPTURE(static_cast<int>(how));
      if (how == PLAY_IN_VOLUME_FADE) s.sound.volume(0.4f, 1000);
      s.run(20);
      s.runToHigh();
      if (how == PLAY_AFTER_STOP)
        s.sound.stop();
      else
        s.sound.pause();
      // One block: the sound is silent in the next, but has only just faded out.
      s.run(how == PLAY_AND_END ? 1 : 6);
      s.largestStep = 0.f;
      s.peak = 0.f;
      if (how == TOGGLE)
        s.sound.toggle();
      else if (how == RESTART)
        s.sound.restart();
      else
        s.sound.play();
      if (how == PLAY_AND_END) {
        s.sound.fadeAndStop(0);
        s.run(20);
        CHECK(s.largestStep < s.level / 40.f);
        s.sound.volume(0.8f);
        s.play();
        continue;
      }
      if (kind == SYNTH && how == PLAY_AFTER_STOP) {
        s.run(20);
        CHECK(s.peak == 0.f); // its voices are free
        continue;
      }
      REQUIRE(s.pump([&] { return s.peak > 0.f; }));
      s.run(400);
      CHECK(s.sound.isPlaying());
      CHECK(s.peak > 0.3f * s.level); // a held note is softer than its attack
      CHECK(s.largestStep < s.level / 40.f);
      s.sound.volume(0.8f);
    }
  }

  TEST_CASE("sound: play() after a silence fades the insert of the sound in (#1553, #1558)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    // AT_ONCE: in the block after the last one that was heard.
    enum How { PAUSE, PAUSE_AT_ONCE, PAUSE_AND_END, STOP, STOP_AT_ONCE };
    for (How how : {PAUSE, PAUSE_AT_ONCE, PAUSE_AND_END, STOP, STOP_AT_ONCE}) {
      CAPTURE(static_cast<int>(how));
      const bool stops = how == STOP || how == STOP_AT_ONCE;
      // Not faded in, to keep the attack of a new note.
      if (kind == SYNTH && stops) continue;
      Scene s(kind);
      s.sound.setDSP(&s.insert);
      s.run(20);
      if (stops)
        s.sound.stop();
      else
        s.sound.pause();
      // The fade of a file takes two blocks, that of the other kinds one.
      if (how == PAUSE || how == STOP)
        s.run(6);
      else
        s.run(kind == BUFFER || kind == STREAM ? 2 : 1);
      REQUIRE(std::fabs(s.last) < 0.01f);
      s.largestStep = 0.f;
      s.peak = 0.f;
      s.sound.play();
      if (how == PAUSE_AND_END) {
        s.sound.fadeAndStop(0);
        s.run(20);
        CHECK(s.sound.isStopped());
        CHECK(s.last == 0.f);
      } else {
        s.waitUntilPlaying();
        s.run(20);
        CHECK(s.peak > 0.1f);
      }
      CHECK(s.largestStep < 0.03f);
    }
  }

  TEST_CASE("sound: a new note after a stop keeps its attack (#1553)") {
    if (!TestHelpers::engineInit()) return;
    Scene s(SYNTH);
    s.sound.stop();
    s.run(6);
    REQUIRE(s.last == 0.f);
    s.sound.play();
    s.synth.noteOn(2, 60, 1.f);
    s.run(1);
    // Past the gain ramp of the mix. A fade of the block is at half here.
    const Flt middle = s.out.data[s.out.data.size() / 2];
    s.run(4);
    CHECK(s.last > 0.f);
    CHECK(middle == doctest::Approx(s.last).epsilon(0.01));
  }
}
