// Regression coverage for issue #1337: a sound created from a caller-owned
// DSP::buffer (or MULTICHANNELBUFFER) kept reading that buffer after ~sound().
//
// The soundFile keeps a pointer to the caller's buffer, not a copy, and ~sound()
// only nulled the impl's `head`. The impl noticed at the next update, faded a
// playing sound out over the render after it (still reading the buffer), and was
// released an update later. So the buffer was read for one render before the next
// update and one more after it. Freeing the buffer right after the sound, which is
// what plain C++ scoping does, was a heap use-after-free on the audio thread.
//
// The fix is a handshake in ~sound(): it returns only once the audio thread has
// stopped reading the buffer and cannot start again. The fade-out a destroyed
// sound gets now comes from the block the engine rendered last.
//
// Oracle: after ~sound() the test writes a much louder value into the buffer.
// Any block that still reads the buffer shows it on the channel meter. Before the
// fix the next two blocks came out at 8x the playing level (the issue's repro
// measured the same). Then the buffer is freed and more blocks are rendered: an
// ASan build reports any read of it (python yse.py test --sanitizer asan).
//
// A third case renders on a second thread while the test thread destroys sounds
// and frees their buffers at once, so the handshake itself runs against a
// concurrent audio thread (ASan / TSan).

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include "yse.hpp"
#include "dsp/buffer.hpp"
#include "channel/channelInterface.hpp"
#include "sound/soundInterface.hpp"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

namespace {

  constexpr UInt kFrames = 4096;
  constexpr Flt kPlayLevel = 0.1f;
  constexpr Flt kAfterLevel = 0.8f; // 8x: a read after ~sound() cannot hide

  void fill(YSE::DSP::buffer& b, Flt v) {
    Flt* p = b.getPtr();
    for (UInt i = 0; i < b.getLength(); i++)
      p[i] = v;
  }

  void fill(MULTICHANNELBUFFER& mb, Flt v) {
    for (auto& b : mb)
      fill(b, v);
  }

  void block(bool update) {
    if (update) YSE::System().update();
    YSE::System().renderOffline(1);
  }

  // Play `src` on its own channel, destroy the sound, write kAfterLevel into the
  // source and check that no later block plays it. Then free the source and
  // render on (the ASan half). `Source` is a DSP::buffer or a MULTICHANNELBUFFER.
  template <typename Source>
  void destroyThenRewrite(std::unique_ptr<Source> src, const char* name) {
    fill(*src, kPlayLevel);

    YSE::channel ch;
    ch.create(name, YSE::ChannelMaster());

    auto s = std::make_unique<YSE::sound>();
    s->create(*src, &ch, /*loop=*/true, /*volume=*/1.f);
    REQUIRE(s->isValid());
    s->relative(true);
    s->doppler(false);
    s->size(10.f);
    s->pos(YSE::Pos(0.f, 0.f, 1.f));
    s->play();

    TestHelpers::pacedPump(3000, [&] { return s->isReady(); }, [] { block(true); }, 5);
    REQUIRE(s->isReady());
    for (int i = 0; i < 20; i++)
      block(true);
    REQUIRE(s->isPlaying());
    const float playing = ch.getPeakLinearPre();
    REQUIRE(playing > 0.01f);

    // ~sound(), then a new value in the source, as the issue's repro does.
    s.reset();
    fill(*src, kAfterLevel);

    // The block straight after ~sound(), before any update: before the fix it
    // read the source at full gain (8x `playing`). Now it fades out from the
    // block rendered last, so it starts at the playing level.
    block(false);
    const float first = ch.getPeakLinearPre();
    CHECK(first <= playing * 1.01f);
    CHECK(first > playing * 0.5f); // a fade, not a cut to silence

    // Update + render: before the fix the fade-out read the source here too.
    // (The meter holds its last reading once the channel has nothing left to
    // render, so it is not checked for silence: a block that reads the source
    // would update it, and that is what these checks catch.)
    for (int i = 0; i < 4; i++) {
      block(true);
      CHECK(ch.getPeakLinearPre() <= playing * 1.01f);
    }

    // Free the source and render on. Under ASan any read of it is reported.
    src.reset();
    for (int i = 0; i < 10; i++) {
      block(true);
      CHECK(ch.getPeakLinearPre() <= playing * 1.01f);
    }
  }

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: ~sound stops reading a DSP::buffer source at once (#1337)") {
    if (!TestHelpers::engineInit()) return;
    destroyThenRewrite(std::make_unique<YSE::DSP::buffer>(kFrames), "bufrelease1337");
  }

  TEST_CASE("sound: ~sound stops reading a MULTICHANNELBUFFER source at once (#1337)") {
    if (!TestHelpers::engineInit()) return;
    auto mb = std::make_unique<MULTICHANNELBUFFER>(2);
    for (auto& b : *mb)
      b.resize(kFrames);
    destroyThenRewrite(std::move(mb), "mbufrelease1337");
  }

  TEST_CASE("sound: buffer freed right after ~sound while another thread renders (#1337)") {
    if (!TestHelpers::engineInit()) return;

    YSE::channel ch;
    ch.create("bufrace1337", YSE::ChannelMaster());

    // The "audio thread": renders blocks back to back for the whole case.
    std::atomic<bool> stop{false};
    std::thread renderer([&] {
      while (!stop.load(std::memory_order_acquire)) {
        YSE::System().renderOffline(1);
        std::this_thread::yield();
      }
    });

    int played = 0;
    for (int n = 0; n < 30; n++) {
      auto buf = std::make_unique<YSE::DSP::buffer>(kFrames);
      fill(*buf, 0.25f);
      auto s = std::make_unique<YSE::sound>();
      s->create(*buf, &ch, /*loop=*/true, /*volume=*/1.f);
      s->play();
      const bool ready = TestHelpers::pacedPump(
          3000, [&] { return s->isReady(); }, [] { YSE::System().update(); }, 1);
      if (ready) {
        played++;
        // Let it play a few blocks so the destroy lands mid-playback.
        for (int i = 0; i < 3; i++) {
          YSE::System().update();
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      // The order plain scoping gives: the sound, then its buffer, with the
      // renderer still running.
      s.reset();
      buf.reset();
    }

    for (int i = 0; i < 10; i++) {
      YSE::System().update();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop.store(true, std::memory_order_release);
    renderer.join();
    CHECK(played > 0);
  }

} // TEST_SUITE("sound")
