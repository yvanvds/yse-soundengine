// time(value) on a sound without a file (issue #1533).
//
// A DSP source, a synth and a patcher have no file, so there is no position to
// set. The audio thread read the length of the file anyway and crashed, in the
// first block that rendered after the call.
//
// Oracle: a second sound with the same source, place and commands, but without
// the time() calls. Both must sound the same.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "dsp/dspObject.hpp"
#include "patcher/patcher.hpp"
#include "patcher/pHandle.hpp"
#include "patcher/pObjectList.hpp"
#include "sound/soundInterface.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"
#include "synth/sineVoice.hpp"
#include "synth/synthInterface.hpp"
#include "yse_c/yse_all.h"

namespace {

  // Another level in each block, so that a skipped or repeated block shows.
  struct RisingSource : YSE::DSP::dspSourceObject {
    int blocks = 0;
    void process(YSE::SOUND_STATUS& intent) override {
      if (intent == YSE::SS_WANTSTOSTOP) {
        intent = YSE::SS_STOPPED;
      } else if (intent == YSE::SS_WANTSTOPAUSE) {
        intent = YSE::SS_PAUSED;
      } else {
        intent = YSE::SS_PLAYING;
      }
      ++blocks;
      for (auto& b : samples)
        b = 0.1f + 0.001f * static_cast<Flt>(blocks % 500);
    }
    void frequency(Flt) override {}
  };

  // Keeps what its channel plays in one block.
  struct LastBlock : YSE::DSP::dspObject {
    std::vector<Flt> data = std::vector<Flt>(YSE::STANDARD_BUFFERSIZE, 0.f);
    bool ran = false;
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      ran = true;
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

  enum Kind { SOURCE, SYNTH, PATCHER };

  // One sound, on a channel of its own.
  struct Player {
    // What the sound plays outlives it.
    RisingSource source;
    YSE::SYNTH::sineVoice voice;
    YSE::synth synth;
    YSE::patcher patcher;
    LastBlock out;
    YSE::channel channel;
    YSE::sound sound;

    Player(Kind kind, const char* name) {
      channel.create(name, YSE::ChannelMaster());
      switch (kind) {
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
        YSE::pHandle* sine = patcher.CreateObject(YSE::OBJ::D_SINE, "440");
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
    }
    ~Player() {
      channel.setDSP(nullptr);
    }
  };

  struct Scene {
    const Kind kind;
    RisingSource nearSource[3];
    YSE::sound nearby[3];
    std::unique_ptr<Player> subject, twin;
    const int maxSounds = YSE::System().maxSounds();
    Flt peak = 0.f; // of the subject, over the last run()
    bool same = true; // whether the two sounded the same, over the last run()

    explicit Scene(Kind kind) : kind(kind) {
      YSE::System().maxSounds(1000);
      for (int i = 0; i < 3; ++i) {
        nearby[i].create(nearSource[i], &YSE::ChannelMaster(), 0.8f);
        nearby[i].play();
      }
      subject = std::make_unique<Player>(kind, "timenofile.subject");
      twin = std::make_unique<Player>(kind, "timenofile.twin");
      subject->channel.setDSP(&subject->out);
      twin->channel.setDSP(&twin->out);
      // A sound can be ready before its channel, and is not rendered until the
      // channel is ready too. So wait until both channels have run their insert,
      // or one sound can start a block after the other (issue #1542).
      REQUIRE(TestHelpers::pacedPump(
          5000,
          [&] {
            return subject->out.ran && twin->out.ran && nearby[0].isPlaying() &&
                   nearby[1].isPlaying() && nearby[2].isPlaying() && subject->sound.isReady() &&
                   twin->sound.isReady() &&
                   (kind != SYNTH ||
                    (subject->synth.getNumVoices() == 2 && twin->synth.getNumVoices() == 2));
          },
          [&] { block(); }, 1));
      play();
      run(20);
      REQUIRE(subject->sound.isPlaying());
      REQUIRE(peak > 0.01f);
      REQUIRE(same);
    }
    ~Scene() {
      YSE::System().maxSounds(maxSounds);
      for (YSE::sound& s : nearby)
        s.stop();
      run(20);
    }

    void block() {
      subject->out.clear();
      twin->out.clear();
      YSE::System().update();
      YSE::System().renderOffline(1);
      peak = std::max(peak, subject->out.peak());
      for (size_t i = 0; i < subject->out.data.size(); ++i)
        if (std::fabs(subject->out.data[i] - twin->out.data[i]) > 1e-5f) same = false;
    }
    void run(int blocks) {
      peak = 0.f;
      same = true;
      for (int i = 0; i < blocks; ++i)
        block();
    }
    void both(const std::function<void(Player&)>& f) {
      f(*subject);
      f(*twin);
    }
    void play() {
      both([this](Player& p) {
        p.sound.play();
        if (kind == SYNTH) p.synth.noteOn(1, 60, 1.f);
      });
    }
    // Every kind of position, and one block after each of them.
    void setTimes() {
      peak = 0.f;
      same = true;
      for (Flt value : {100.f, 0.f, -1.f, 1e9f}) {
        subject->sound.time(value);
        block();
        block();
      }
    }
    void checkNoPosition() {
      CHECK(subject->sound.time() == 0.f);
      CHECK(subject->sound.length() == 0);
    }
  };

  // One group of subcases for each test case: the rest are separate cases, as
  // doctest does not take a second group next to it.
  Kind anyKind() {
    Kind kind = SOURCE;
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

  TEST_CASE("sound: time() does nothing on a playing sound without a file (#1533)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    s.setTimes();
    CHECK(s.peak > 0.01f);
    CHECK(s.same);
    CHECK(s.subject->sound.isPlaying());
    s.checkNoPosition();
  }

  TEST_CASE("sound: time() does nothing on a paused sound without a file (#1533)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    // Once in the same block as the pause, and then while it is paused.
    s.both([](Player& p) { p.sound.pause(); });
    s.subject->sound.time(100.f);
    s.run(20);
    CHECK(s.same);
    REQUIRE(s.subject->sound.isPaused());
    s.setTimes();
    CHECK(s.peak == 0.f);
    CHECK(s.subject->sound.isPaused());
    s.checkNoPosition();

    s.both([](Player& p) { p.sound.play(); });
    s.run(20);
    CHECK(s.subject->sound.isPlaying());
    CHECK(s.peak > 0.01f);
    CHECK(s.same);
    s.checkNoPosition();
  }

  TEST_CASE("sound: time() does nothing on a stopped sound without a file (#1533)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    Scene s(kind);
    s.both([](Player& p) { p.sound.stop(); });
    s.subject->sound.time(100.f);
    s.run(100);
    CHECK(s.same);
    REQUIRE(s.subject->sound.isStopped());
    s.setTimes();
    CHECK(s.peak == 0.f);
    CHECK(s.subject->sound.isStopped());
    s.checkNoPosition();

    s.play();
    s.run(20);
    CHECK(s.subject->sound.isPlaying());
    CHECK(s.peak > 0.01f);
    CHECK(s.same);
    s.checkNoPosition();
  }

  TEST_CASE("sound: time() does nothing on a virtual sound without a file (#1533)") {
    if (!TestHelpers::engineInit()) return;
    const Kind kind = anyKind();
    CAPTURE(static_cast<int>(kind));
    // What the sound does after time(), while it is still virtual.
    enum { PLAYS_ON, PAUSES, STOPS };
    for (int how : {PLAYS_ON, PAUSES, STOPS}) {
      CAPTURE(how);
      Scene s(kind);
      YSE::System().maxSounds(1);
      s.run(4);
      s.run(1);
      REQUIRE(s.peak == 0.f);
      REQUIRE(s.subject->sound.isPlaying());
      s.setTimes();
      CHECK(s.peak == 0.f);
      s.subject->sound.time(100.f);
      if (how == PAUSES) s.both([](Player& p) { p.sound.pause(); });
      if (how == STOPS) s.both([](Player& p) { p.sound.stop(); });
      s.run(4);
      CHECK(s.subject->sound.isPlaying() == (how == PLAYS_ON));
      CHECK(s.subject->sound.isPaused() == (how == PAUSES));
      CHECK(s.subject->sound.isStopped() == (how == STOPS));
      s.checkNoPosition();

      // Room again.
      YSE::System().maxSounds(1000);
      if (how == PAUSES) s.both([](Player& p) { p.sound.play(); });
      if (how == STOPS) s.play();
      s.run(20);
      CHECK(s.subject->sound.isPlaying());
      CHECK(s.peak > 0.01f);
      CHECK(s.same);
      s.checkNoPosition();
    }
  }

  TEST_CASE("c-api sound: set_time does nothing on a sound without a file (#1533)") {
    if (!TestHelpers::engineInit()) return;
    YseSound* sound = yse_sound_create();
    REQUIRE(sound != nullptr);
    YseSynth* synth = nullptr;
    YsePatcher* patcher = nullptr;
    SUBCASE("a synth") {
      synth = yse_synth_create();
      REQUIRE(synth != nullptr);
      REQUIRE(yse_synth_add_voices_sine(synth, 2, 0, 0, 127, 0.01f, 0.1f, 0.8f, 0.1f) == YSE_OK);
      REQUIRE(yse_synth_attach_to_sound(synth, sound, yse_channel_master(), 0.5f) == YSE_OK);
    }
    SUBCASE("a patcher") {
      patcher = yse_patcher_create();
      REQUIRE(patcher != nullptr);
      REQUIRE(yse_patcher_init(patcher, 1) == YSE_OK);
      REQUIRE(yse_sound_load_patcher(sound, patcher, yse_channel_master(), 0.5f) == YSE_OK);
    }
    auto block = [] {
      YSE::System().update();
      YSE::System().renderOffline(1);
    };
    yse_sound_play(sound);
    REQUIRE(
        TestHelpers::pacedPump(5000, [&] { return yse_sound_is_playing(sound) != 0; }, block, 1));
    yse_sound_set_time(sound, 100.f);
    for (int i = 0; i < 4; ++i)
      block();
    CHECK(yse_sound_is_playing(sound) != 0);
    CHECK(yse_sound_get_time(sound) == 0.f);
    CHECK(yse_sound_length(sound) == 0u);
    yse_sound_destroy(sound);
    for (int i = 0; i < 4; ++i)
      block();
    if (synth != nullptr) yse_synth_destroy(synth);
    if (patcher != nullptr) yse_patcher_destroy(patcher);
  }
}
