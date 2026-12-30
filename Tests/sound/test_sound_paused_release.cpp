// ~sound() on a sound that is silent, but not stopped (issue #1535).
//
// A destroyed file or buffer sound got one more block to fade out in, also when
// it was paused. For a buffer sound that block is the last rendered one played
// backwards, so the end of the pause's fade was heard again.
//
// Oracle: what the sound's channel plays after ~sound() is silent, and the
// engine releases the sound in the first update that sees it.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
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
#include "internal/threadPool.h"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "support/null_device.hpp"
#include "support/temp_root.hpp"
#include "support/timer_pacing.hpp"
#ifdef PORTAUDIO_BACKEND
#include "device/portaudioDeviceManager.h"
#endif

namespace {

  constexpr UInt kFrames = 20000;
  constexpr Flt kLevel = 0.5f;

  // Keeps the highest level its channel played.
  struct Peak : YSE::DSP::dspObject {
    Flt most = 0.f;
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      for (auto& b : buffer) {
        const Flt* p = b.getPtr();
        for (UInt i = 0; i < b.getLength(); ++i)
          most = std::max(most, std::fabs(p[i]));
      }
    }
  };

  struct PassThrough : YSE::DSP::dspObject {
    void create() override {}
    void process(MULTICHANNELBUFFER&) override {}
  };

  // Keeps the one worker of the slow pool busy, so that no stream is read until
  // finish(). What was asked for in that time is read when finish() returns.
  struct HeldSlowPool {
    struct Job : YSE::INTERNAL::threadPoolJob {
      std::atomic<bool> running{false};
      std::atomic<bool> release{false};
      void run() override {
        running.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire))
          std::this_thread::yield();
      }
    };
    Job hold, last;

    HeldSlowPool() {
      last.release.store(true, std::memory_order_release);
      YSE::INTERNAL::Global().addSlowJob(&hold);
      REQUIRE(TestHelpers::pacedUntil(
          5000, [&] { return hold.running.load(std::memory_order_acquire); }));
    }
    ~HeldSlowPool() {
      finish();
    }
    void finish() {
      hold.release.store(true, std::memory_order_release);
      hold.join();
      YSE::INTERNAL::Global().addSlowJob(&last);
      last.join();
    }
  };

  enum Kind { BUFFER, MULTICHANNEL, STREAM, STREAM_WITH_INSERT };

  struct Scene {
    // What the sound plays and runs outlives it.
    YSE::DSP::buffer buffer{kFrames};
    MULTICHANNELBUFFER channels{2};
    PassThrough insert;
    Peak out;
    YSE::channel channel;
    std::unique_ptr<YSE::sound> sound = std::make_unique<YSE::sound>();

    explicit Scene(Kind kind) {
      channel.create("pausedrelease", YSE::ChannelMaster());
      channel.setVirtual(false);
      if (kind == BUFFER) {
        buffer = kLevel;
        sound->create(buffer, &channel, true, 0.8f);
      } else if (kind == MULTICHANNEL) {
        for (auto& b : channels) {
          b.resize(kFrames);
          b = kLevel;
        }
        sound->create(channels, &channel, true, 0.8f);
      } else {
        const std::string file = (TestHelpers::tempRoot() / "yse_paused_release.wav").string();
        {
          const std::vector<Flt> wave(kFrames, kLevel);
          SndfileHandle h(file, SFM_WRITE, SF_FORMAT_WAV | SF_FORMAT_FLOAT, 1,
                          static_cast<int>(YSE::SAMPLERATE));
          REQUIRE(h.writef(wave.data(), kFrames) == static_cast<sf_count_t>(kFrames));
        }
        sound->create(file.c_str(), &channel, true, 0.8f, true);
        if (kind == STREAM_WITH_INSERT) sound->setDSP(&insert);
      }
      REQUIRE(sound->isValid());
      sound->doppler(false);
      sound->pos(YSE::Pos(0.f, 0.f, 3.f));
      sound->play();
      channel.setDSP(&out);
      REQUIRE(TestHelpers::pacedPump(
          5000, [&] { return sound->isPlaying() && out.most > 0.01f; }, [&] { run(1); }, 1));
      run(10);
      REQUIRE(sound->isPlaying());
    }
    ~Scene() {
      channel.setDSP(nullptr);
    }

    // The highest level of these blocks.
    Flt run(int blocks) {
      out.most = 0.f;
      for (int i = 0; i < blocks; ++i) {
        YSE::System().update();
        YSE::System().renderOffline(1);
      }
      return out.most;
    }

#ifdef PORTAUDIO_BACKEND
    // The same as a device does it: that never waits for the slow pool, which an
    // offline render does (issue #1683).
    Flt runAsDevice(int blocks) {
      out.most = 0.f;
      auto& device = YSE::DEVICE::Manager();
      for (int i = 0; i < blocks; ++i) {
        YSE::System().update();
        if (device.doOnCallback(YSE::STANDARD_BUFFERSIZE)) device.renderOneBlock();
      }
      return out.most;
    }
#endif

    void pause() {
      sound->pause();
      REQUIRE(TestHelpers::pacedPump(5000, [&] { return sound->isPaused(); }, [&] { run(1); }, 1));
      REQUIRE(run(20) == 0.f);
    }

    void destroyedInSilence() {
      auto& manager = YSE::SOUND::Manager();
      const std::size_t before = manager.implementationCount();
      sound.reset();
      CHECK(run(1) == 0.f);
      CHECK(TestHelpers::pacedPump(
          5000, [&] { return manager.implementationCount() < before; },
          [&] { CHECK(run(1) == 0.f); }, 1));
      CHECK(run(10) == 0.f);
    }
  };

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: a paused sound is destroyed in silence (#1535)") {
    if (!TestHelpers::engineInit()) return;
    Kind kind = BUFFER;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a multichannel buffer") {
      kind = MULTICHANNEL;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    SUBCASE("a stream with an insert") {
      kind = STREAM_WITH_INSERT;
    }
    enum { PAUSED, PLAY_NOT_RENDERED, RENDER_BEFORE_UPDATE };
    for (int how : {PAUSED, PLAY_NOT_RENDERED, RENDER_BEFORE_UPDATE}) {
      CAPTURE(how);
      Scene s(kind);
      s.pause();
      if (how == PLAY_NOT_RENDERED) s.sound->play();
      if (how == RENDER_BEFORE_UPDATE) {
        // The engine has not seen ~sound() yet in this block.
        s.sound.reset();
        s.out.most = 0.f;
        YSE::System().renderOffline(1);
        CHECK(s.out.most == 0.f);
        CHECK(s.run(20) == 0.f);
      } else {
        s.destroyedInSilence();
      }
    }
  }

#ifdef PORTAUDIO_BACKEND
  TEST_CASE("sound: a stream that waits for its restart is destroyed in silence (#1535)") {
    if (!TestHelpers::engineInit()) return;
    for (bool paused : {false, true}) {
      CAPTURE(paused);
      Scene s(STREAM);
      if (paused) s.pause();
      // The restart drops what was read, and the slow pool cannot read the start.
      HeldSlowPool pool;
      s.sound->restart();
      s.runAsDevice(1); // a sound that is heard fades out first (issue #1549)
      REQUIRE(s.runAsDevice(4) == 0.f);
      // The start of the file is ready when the engine sees ~sound().
      pool.finish();
      s.destroyedInSilence();
    }
  }
#endif

  // The fade-out stays for a sound that is heard.
  TEST_CASE("sound: a playing sound still fades out when it is destroyed (#1535)") {
    if (!TestHelpers::engineInit()) return;
    Kind kind = BUFFER;
    SUBCASE("a buffer") {
      kind = BUFFER;
    }
    SUBCASE("a stream") {
      kind = STREAM;
    }
    Scene s(kind);
    const Flt playing = s.run(1);
    REQUIRE(playing > 0.01f);
    s.sound.reset();
    CHECK(s.run(1) > playing * 0.5f);
    s.run(4);
    CHECK(s.run(4) == 0.f);
  }
}
