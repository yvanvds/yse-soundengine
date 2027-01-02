// Regression coverage for issue #660: a zero-length update tick must not
// poison the doppler playback rate with NaN and freeze the playhead.
//
// INTERNAL::Time()'s delta came from std::clock(), which is millisecond
// quantised on the MSVC / MSYS2 runtimes. Two engine update ticks inside the
// same millisecond therefore reported delta == 0 (issue #667 has since moved
// the clock to a monotonic steady_clock, which makes that rare rather than
// routine — the guard under test here is the backstop either way), and
// implementationObject::update() divided by it unconditionally:
//
//   velocityVec = (newPos - lastPos) * (1 / 0)   ->   (0,0,0) * inf   ->   NaN
//
// The stationary source is the case that breaks, which is what made the bug
// look arbitrary. From there nothing rejects the NaN — the "did anything move"
// guard, computeDopplerRatio's clamps and abstractSoundFile::read()'s playhead
// recalibration are all ordinary comparisons, and every one of them is false
// for NaN. So `pos += speed` latched filePtr at NaN permanently and the render
// loop kept indexing the source with (UInt)NaN on the audio thread.
//
// This is the user-visible level: a real sound on a real channel, rendered
// offline through the whole mix path, with doppler left ON (the default — the
// #658 coverage had to set doppler(false) to get a deterministic playhead,
// which is precisely this bug in its workaround form). The pure guards are
// unit-tested in Tests/dsp/test_panner.cpp; the listener's identical divide in
// Tests/listener/test_listener.cpp.
//
// Fail-without-fix: after a zero-length tick s.time() is NaN — std::isfinite
// fails and the playhead never advances again.
//
// An offline render has no zero-length ticks since #1681: its time goes by the
// samples it rendered. So the case makes them itself.

#include <doctest/doctest.h>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

#include "yse.hpp"
#include "channel/channelInterface.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "implementations/listenerImplementation.h"
#include "internal/global.h"
#include "internal/time.h"
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

namespace {

  // Long enough that the render loop below cannot reach the end of a
  // non-looping sound, so "the playhead advanced and did not wrap" stays an
  // unambiguous readout.
  const UInt kDopplerFrames = 65536;

  // File scope on purpose: soundInterface.hpp's buffer overloads require the
  // buffer to outlive the sound, and SOUND::Manager keeps the soundFile (which
  // holds a raw MULTICHANNELBUFFER*) in its dedup list well past the end of the
  // test case. Same reasoning as test_sound_multichannel_buffer.cpp.
  MULTICHANNELBUFFER g_dopplerSource(1);

  // For the speed of a sound (#1548), as above.
  YSE::DSP::buffer g_speedSource(kDopplerFrames);

  // For the pitch of a sound that moves (#1681), as above.
  YSE::DSP::buffer g_movingSource(kDopplerFrames);

  // A hash over every sample of its channel.
  class HashInsert : public YSE::DSP::dspObject {
  public:
    void create() override {}
    void process(MULTICHANNELBUFFER& buffer) override {
      createIfNeeded();
      for (auto& b : buffer) {
        const Flt* p = b.getPtr();
        for (UInt i = 0; i < b.getLength(); ++i) {
          U32 bits = 0;
          std::memcpy(&bits, &p[i], sizeof(bits));
          hash = (hash ^ bits) * 1099511628211ULL; // FNV-1a, by the word
        }
      }
    }
    U64 value() const {
      return hash;
    }

  private:
    U64 hash = 14695981039346656037ULL;
  };

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: a zero-length update tick leaves the playhead finite and moving (#660)") {
    if (!TestHelpers::engineInit()) return;

    g_dopplerSource[0].resize(kDopplerFrames);
    {
      Flt* p = g_dopplerSource[0].getPtr();
      for (UInt n = 0; n < kDopplerFrames; n++)
        p[n] = 0.5f; // constant DC — the channel peak is a clean "is it rendering"
    }

    // Dedicated child channel so the peak below reflects only this sound.
    YSE::channel ch;
    ch.create("doppler660", YSE::ChannelMaster());

    YSE::sound s;
    s.create(g_dopplerSource, &ch, /*loop=*/false, /*volume=*/0.8f);
    if (!s.isValid()) return;
    s.relative(true); // pan straight from position, listener orientation ignored
    s.size(10.f); // near field: rolloff clamps to 1
    s.pos(YSE::Pos(0.f, 0.f, 1.f)); // stationary — the case a zero tick NaNs
    // doppler() is deliberately left at its default (on): it is the path under test.
    s.play();

    // Settle with waits so the async slow-pool setup can promote the sound.
    // These ticks are milliseconds apart, so the velocity divide is well fed.
    // The budget for the setup itself is counted in ticks of the suite's pacing
    // reference rather than in wall clock, so a loaded box stretches it along
    // with the pool it is waiting on (issue #753).
    TestHelpers::pacedPump(
        3000, [&] { return s.isReady(); },
        [] {
          YSE::System().update();
          YSE::System().renderOffline(2);
        },
        5);
    REQUIRE(s.isReady());
    REQUIRE(s.length() == kDopplerFrames);

    // A few fed ticks first, so the playhead is demonstrably moving before the
    // zero-length ticks start.
    for (int i = 0; i < 4; i++) {
      YSE::System().update();
      YSE::System().renderOffline(2);
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    const float before = s.time();
    REQUIRE(std::isfinite(before));

    // The repro: control ticks that measure no time. Nothing is rendered between
    // the two updateOffline() calls, so the second one is 0.
    for (int i = 0; i < 60; i++) {
      YSE::INTERNAL::Time().updateOffline();
      YSE::INTERNAL::Time().updateOffline();
      REQUIRE(YSE::INTERNAL::Time().delta() == 0.f);
      YSE::INTERNAL::ListenerImpl().update();
      YSE::SOUND::Manager().update();
      YSE::System().renderOffline(2);
    }

    const float after = s.time();
    CHECK(std::isfinite(after)); // pre-fix: NaN, latched for the rest of playback
    CHECK(after > before); // pre-fix: frozen — NaN is not > anything
    CHECK(after < static_cast<float>(kDopplerFrames)); // no wrap: still the first pass
    CHECK(s.isPlaying());
    CHECK(ch.getPeakLinearPre(0) > 0.01f);

    s.stop();
  }

  // The slew of the doppler ratio began at 0 and stopped at 1.0667, where it
  // stayed: a sound without any doppler shift began too slow and went on more
  // than a semitone sharp. The place where a sound was put before play() was a
  // very fast movement, which shifted its start.
  TEST_CASE("sound: a sound that does not move plays at its own speed (#1548)") {
    if (!TestHelpers::engineInit()) return;
    bool doppler = true;
    YSE::Pos pos(0.f);
    Flt speed = 1.f;
    SUBCASE("a default sound") {}
    SUBCASE("without doppler") {
      doppler = false;
    }
    SUBCASE("at a distance") {
      pos = YSE::Pos(0.f, 0.f, 100.f);
    }
    SUBCASE("at another speed") {
      speed = 1.5f;
    }

    YSE::sound s;
    s.create(g_speedSource, nullptr, /*loop=*/true, /*volume=*/0.8f);
    REQUIRE(s.isValid());
    s.doppler(doppler);
    s.size(1000.f);
    s.pos(pos);
    s.speed(speed);
    s.play();
    auto block = [] {
      YSE::System().update();
      YSE::System().renderOffline(1);
    };
    REQUIRE(TestHelpers::pacedPump(5000, [&] { return s.time() > 0.f; }, block, 1));

    // Every block, from the first one on. These are whole frames, so exact.
    const Flt advance = speed * static_cast<Flt>(YSE::STANDARD_BUFFERSIZE);
    auto checkSpeed = [&] {
      CHECK(s.time() == advance);
      int wrong = 0;
      for (int i = 0; i < 200; ++i) {
        const Flt before = s.time();
        block();
        if (s.time() - before != advance) ++wrong;
      }
      CHECK(wrong == 0);
    };
    checkSpeed();

    // The same sound again, at another place.
    s.stop();
    REQUIRE(
        TestHelpers::pacedPump(5000, [&] { return s.isStopped() && s.time() == 0.f; }, block, 1));
    s.pos(YSE::Pos(50.f, 0.f, 200.f));
    s.play();
    REQUIRE(TestHelpers::pacedPump(5000, [&] { return s.time() > 0.f; }, block, 1));
    checkSpeed();

    // A real movement away from the listener still slows it down.
    const Flt before = s.time();
    for (int i = 1; i <= 50; ++i) {
      s.pos(YSE::Pos(50.f, 0.f, 200.f + 10.f * static_cast<Flt>(i)));
      block();
    }
    const Flt moved = s.time() - before;
    if (doppler)
      CHECK(moved < 50.f * advance);
    else
      CHECK(moved == 50.f * advance);
  }

  // The velocities went by the wall clock, also offline. So the pitch of what moves
  // depended on how fast the machine rendered, and was far off.
  TEST_CASE("sound: offline, doppler goes by the time that was rendered (#1681)") {
    if (!TestHelpers::engineInit()) return;
    int blocksPerUpdate = 1;
    bool listenerMoves = false;
    SUBCASE("the sound moves") {}
    SUBCASE("the sound moves, with fewer updates") {
      blocksPerUpdate = 4;
    }
    SUBCASE("the listener moves") {
      listenerMoves = true;
    }

    for (UInt i = 0; i < kDopplerFrames; ++i)
      g_movingSource.getPtr()[i] = 0.5f * std::sin(static_cast<Flt>(i) * 0.05f);

    // At a tenth of the speed of sound: the sound goes away, or the listener comes to it.
    constexpr Flt kSpeedOfSound = 344.f;
    constexpr Flt kVelocity = 34.4f;
    constexpr int kUpdates = 200;
    constexpr int kSettled = 100; // the pitch has reached its place
    const Flt step = kVelocity * static_cast<Flt>(blocksPerUpdate) *
                     static_cast<Flt>(YSE::STANDARD_BUFFERSIZE) / static_cast<Flt>(YSE::SAMPLERATE);
    const Flt ratio = listenerMoves ? (kSpeedOfSound + kVelocity) / kSpeedOfSound
                                    : kSpeedOfSound / (kSpeedOfSound + kVelocity);

    auto block = [&] {
      YSE::System().update();
      YSE::System().renderOffline(blocksPerUpdate);
    };
    const YSE::Pos listenerBefore = YSE::Listener().pos();

    // Renders the same movement, on a machine that needs this much longer per update.
    auto render = [&](std::chrono::microseconds delay) {
      YSE::Listener().pos(YSE::Pos(0.f));
      for (int i = 0; i < 4; ++i)
        block(); // the listener stands still
      HashInsert insert;
      YSE::channel ch;
      ch.create("doppler1681", YSE::ChannelMaster());
      ch.setDSP(&insert);
      YSE::sound s;
      s.create(g_movingSource, &ch, /*loop=*/true, /*volume=*/0.8f);
      REQUIRE(s.isValid());
      s.size(1000.f);
      s.pos(YSE::Pos(0.f, 0.f, 200.f));
      s.play();
      block();

      Flt settled = 0.f;
      for (int i = 1; i <= kUpdates; ++i) {
        const Flt moved = step * static_cast<Flt>(i);
        if (listenerMoves)
          YSE::Listener().pos(YSE::Pos(0.f, 0.f, moved));
        else
          s.pos(YSE::Pos(0.f, 0.f, 200.f + moved));
        std::this_thread::sleep_for(delay);
        block();
        if (i == kSettled) settled = s.time();
      }
      REQUIRE(s.isPlaying());
      // The place in the file wraps, as it loops.
      Flt played = s.time() - settled;
      while (played < 0.f)
        played += static_cast<Flt>(kDopplerFrames);
      const Flt rendered = static_cast<Flt>(kUpdates - kSettled) *
                           static_cast<Flt>(blocksPerUpdate) *
                           static_cast<Flt>(YSE::STANDARD_BUFFERSIZE);
      CHECK(played / rendered == doctest::Approx(ratio).epsilon(0.001));
      ch.setDSP(nullptr);
      return insert.value();
    };

    const U64 reference = render(std::chrono::microseconds(0));
    CHECK(render(std::chrono::microseconds(0)) == reference);
    CHECK(render(std::chrono::microseconds(500)) == reference);

    // A host that loads, or a test that waits, calls update() and renders nothing. Each
    // of those calls gave a later block a tick of its own, in which nothing had moved.
    for (int i = 0; i < 306; ++i)
      YSE::System().update();
    CHECK(render(std::chrono::microseconds(0)) == reference);
    YSE::Listener().pos(listenerBefore);
    block();
  }

  TEST_CASE("sound: the update() calls since the last block are one tick (#1733)") {
    if (!TestHelpers::engineInit()) return;
    for (int i = 0; i < 20; ++i)
      YSE::System().update();
    CHECK(YSE::INTERNAL::Global().needsUpdate());
    YSE::System().renderOffline(1);
    CHECK_FALSE(YSE::INTERNAL::Global().needsUpdate());

    // The next call counts again.
    YSE::System().update();
    CHECK(YSE::INTERNAL::Global().needsUpdate());
    YSE::System().renderOffline(1);
    CHECK_FALSE(YSE::INTERNAL::Global().needsUpdate());
  }

} // TEST_SUITE("sound")
