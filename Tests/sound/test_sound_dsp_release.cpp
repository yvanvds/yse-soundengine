// Regression coverage for issue #1340: a sound kept calling two caller-owned
// objects after ~sound(), the same window #1337 closed for buffer sources.
//
//   1. A DSP::dspSourceObject passed to sound::create(). ~sound() only nulled the
//      impl's head, so the render before the next update still called
//      src->process(), and toChannels() read its `samples`. A caller that
//      destroyed the sound and then the source (plain C++ scoping) had that
//      render call into a freed object.
//   2. A post-DSP insert set with sound::setDSP(). It stayed attached until the
//      release transition an update later, so a file- or buffer-backed sound
//      ran it in the render before the next update and again in its fade-out
//      render. Its `calledfrom` back-reference into the impl was severed only
//      then too.
//
// The fix extends #1337's handshake: ~sound() returns only once the audio
// thread has stopped using the source and the insert and cannot start again,
// and it severs the insert's back-reference itself.
//
// Oracle: the source and the insert count their process() calls. After ~sound()
// the count must not move, in the render before the next update or after it.
// Before the fix both moved in the very next block, and the insert's
// back-reference was still set. Then the objects are freed and more blocks are
// rendered: an ASan build reports any use of them (python yse.py test
// --sanitizer asan). A case renders on a second thread while the test
// thread destroys sounds and frees their source and insert at once.
//
// Issue #1342: the back-reference ~sound() severs is shared. The last case
// attaches the insert to a second sound on one thread while the first sound is
// destroyed on another; TSan flagged the plain accesses (python yse.py test
// --sanitizer tsan).

#include <doctest/doctest.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "yse.hpp"
#include "dsp/buffer.hpp"
#include "dsp/dspObject.hpp"
#include "channel/channelInterface.hpp"
#include "sound/soundInterface.hpp"
#include "sound/soundImplementation.h"
#include "support/null_device.hpp"
#include "support/timer_pacing.hpp"

#ifndef YSE_TEST_FIXTURES_DIR
#define YSE_TEST_FIXTURES_DIR "../../Tests/support/fixtures"
#endif

// Test seam for issue #1364 (friend of SOUND::implementationObject): runs
// removeInterface()'s two steps apart, so a case can stop between them.
struct SoundRemoveInterfaceTester {
  using Impl = YSE::SOUND::implementationObject;
  // removeInterface()'s first step: release the caller's source and insert.
  static void releaseSource(Impl& impl) {
    impl.releaseBorrowedSource();
  }
  // Its last step: detach the interface. removeInterface() has returned.
  static void detachHead(Impl& impl) {
    impl.head.store(nullptr);
  }
  static YSE::OBJECT_IMPLEMENTATION_STATE status(const Impl& impl) {
    return impl.objectStatus.load();
  }
};

namespace {

  constexpr Flt kPlayLevel = 0.1f;

  // A DC source that counts its process() calls and follows the play intent.
  struct CountingSource : YSE::DSP::dspSourceObject {
    std::atomic<int> calls{0};
    void process(YSE::SOUND_STATUS& intent) override {
      calls.fetch_add(1, std::memory_order_relaxed);
      for (auto& b : samples) {
        Flt* p = b.getPtr();
        for (UInt i = 0; i < b.getLength(); i++)
          p[i] = kPlayLevel;
      }
      switch (intent) {
      case YSE::SS_WANTSTOPLAY:
      case YSE::SS_WANTSTORESTART:
        intent = YSE::SS_PLAYING;
        break;
      case YSE::SS_WANTSTOPAUSE:
        intent = YSE::SS_PAUSED;
        break;
      case YSE::SS_WANTSTOSTOP:
        intent = YSE::SS_STOPPED;
        break;
      default:
        break;
      }
    }
    void frequency(Flt) override {}
  };

  // A pass-through insert that counts its process() calls.
  struct CountingInsert : YSE::DSP::dspObject {
    std::atomic<int> calls{0};
    void create() override {}
    void process(std::vector<YSE::DSP::buffer>&) override {
      calls.fetch_add(1, std::memory_order_relaxed);
    }
  };

  void block(bool update) {
    if (update) YSE::System().update();
    YSE::System().renderOffline(1);
  }

  // Play `s` until it is ready and playing, and until `ready` holds.
  void playUntil(YSE::sound& s, const std::function<bool()>& ready) {
    s.relative(true);
    s.doppler(false);
    s.size(10.f);
    s.pos(YSE::Pos(0.f, 0.f, 1.f));
    s.play();
    TestHelpers::pacedPump(
        3000, [&] { return s.isReady() && s.isPlaying() && ready(); }, [] { block(true); }, 5);
    REQUIRE(s.isReady());
    REQUIRE(s.isPlaying());
    REQUIRE(ready());
  }

  // Attach a counting insert to the sound `create` makes, destroy the sound, and
  // check that the insert is never run again and its back-reference is gone at
  // once. Then free the insert and render on (the ASan half).
  void insertStopsAtOnce(const char* name,
                         const std::function<void(YSE::sound&, YSE::channel&)>& create) {
    YSE::channel ch;
    ch.create(name, YSE::ChannelMaster());

    auto fx = std::make_unique<CountingInsert>();
    auto s = std::make_unique<YSE::sound>();
    create(*s, ch);
    REQUIRE(s->isValid());
    s->setDSP(fx.get());
    playUntil(*s, [&] { return fx->calls.load() > 2; });
    for (int i = 0; i < 5; i++)
      block(true);

    s.reset();
    // ~sound() severed the insert's back-reference itself: destroying the
    // insert now must not write into the engine's sound.
    CHECK(fx->calledfrom == nullptr);
    const int before = fx->calls.load();

    // The render straight after ~sound(), before any update, then the renders
    // around the release (a file sound's fade-out used to run the insert).
    block(false);
    CHECK(fx->calls.load() == before);
    for (int i = 0; i < 4; i++) {
      block(true);
      CHECK(fx->calls.load() == before);
    }

    // Free the insert at once and render on: ASan reports any use of it.
    auto fx2 = std::make_unique<CountingInsert>();
    auto s2 = std::make_unique<YSE::sound>();
    create(*s2, ch);
    s2->setDSP(fx2.get());
    playUntil(*s2, [&] { return fx2->calls.load() > 2; });
    s2.reset();
    fx2.reset();
    for (int i = 0; i < 10; i++)
      block(i % 2 == 0);
  }

} // namespace

TEST_SUITE("sound") {

  TEST_CASE("sound: ~sound stops calling a dspSourceObject at once (#1340)") {
    if (!TestHelpers::engineInit()) return;

    YSE::channel ch;
    ch.create("dsprelease1340", YSE::ChannelMaster());

    auto src = std::make_unique<CountingSource>();
    auto s = std::make_unique<YSE::sound>();
    s->create(*src, &ch, /*volume=*/1.f);
    REQUIRE(s->isValid());
    playUntil(*s, [&] { return ch.getPeakLinearPre() > 0.01f; });

    s.reset();
    const int before = src->calls.load();

    // Before the fix this block called src->process() and mixed its samples.
    block(false);
    CHECK(src->calls.load() == before);
    for (int i = 0; i < 4; i++) {
      block(true);
      CHECK(src->calls.load() == before);
    }

    // Destroy the sound, then its source, then render: the issue's repro.
    auto src2 = std::make_unique<CountingSource>();
    auto s2 = std::make_unique<YSE::sound>();
    s2->create(*src2, &ch, /*volume=*/1.f);
    playUntil(*s2, [&] { return src2->calls.load() > 2; });
    s2.reset();
    src2.reset();
    for (int i = 0; i < 10; i++)
      block(i % 2 == 0);
  }

  // Only a synth hears of a stop that finds its sound paused (#1528): any other
  // source is called for the blocks it renders, as before.
  TEST_CASE("sound: a paused dspSourceObject is not called for a stop") {
    if (!TestHelpers::engineInit()) return;
    CountingSource src;
    YSE::sound s;
    s.create(src, &YSE::ChannelMaster(), /*volume=*/1.f);
    playUntil(s, [&] { return src.calls.load() > 2; });
    s.pause();
    for (int i = 0; i < 4; i++)
      block(true);
    REQUIRE(s.isPaused());
    const int before = src.calls.load();
    s.stop();
    for (int i = 0; i < 4; i++)
      block(true);
    CHECK(s.isStopped());
    CHECK(src.calls.load() == before);
  }

  TEST_CASE("sound: ~sound stops calling a post-DSP insert at once, buffer source (#1340)") {
    if (!TestHelpers::engineInit()) return;
    YSE::DSP::buffer buf(4096);
    Flt* p = buf.getPtr();
    for (UInt i = 0; i < buf.getLength(); i++)
      p[i] = kPlayLevel;
    insertStopsAtOnce("fxrelease1340buf", [&](YSE::sound& s, YSE::channel& ch) {
      s.create(buf, &ch, /*loop=*/true, /*volume=*/1.f);
    });
  }

  TEST_CASE("sound: ~sound stops calling a post-DSP insert at once, file source (#1340)") {
    if (!TestHelpers::engineInit()) return;
    // An engine-owned file: the sound borrows only its insert.
    const std::string path = std::string(YSE_TEST_FIXTURES_DIR) + "/test_mono_44100.wav";
    insertStopsAtOnce("fxrelease1340file", [&](YSE::sound& s, YSE::channel& ch) {
      s.create(path.c_str(), &ch, /*loop=*/true, /*volume=*/1.f);
    });
  }

  TEST_CASE("sound: ~sound stops calling a post-DSP insert at once, DSP source (#1340)") {
    if (!TestHelpers::engineInit()) return;
    CountingSource src; // outlives every sound below
    insertStopsAtOnce("fxrelease1340dsp",
                      [&](YSE::sound& s, YSE::channel& ch) { s.create(src, &ch, /*volume=*/1.f); });
  }

  TEST_CASE("sound: setup() keeps an impl whose ~sound is still inside removeInterface (#1364)") {
    if (!TestHelpers::engineInit()) return;

    // removeInterface() releases a DSP source first and stores `head` last, and
    // a setup job that claims the impl in between finds the source released.
    // Before #1364 that parked the impl at OBJECT_DELETE_PENDING, which the next
    // update() promotes to OBJECT_DELETE for the delete job: the impl was freed
    // while ~sound() still read post_dsp and stored `head` (TSan, in
    // "setup-failure impls unlink before becoming deletable"). Stopping
    // removeInterface() between its steps makes that window deterministic.
    using Tester = SoundRemoveInterfaceTester;
    CountingSource src;
    YSE::sound iface; // the interface the impl points at; never created
    {
      YSE::SOUND::implementationObject impl(&iface);
      impl.create(src, &YSE::ChannelMaster(), /*volume=*/1.f);
      impl.setStatus(YSE::OBJECT_CREATED);

      Tester::releaseSource(impl); // ~sound() is between its two steps
      REQUIRE(impl.tryClaimForSetup());
      impl.setup();
      // Not deletable: it goes back to be claimed again.
      CHECK(Tester::status(impl) == YSE::OBJECT_CREATED);

      Tester::detachHead(impl); // removeInterface() has returned
      REQUIRE(impl.tryClaimForSetup());
      impl.setup();
      // Now the setup-failure path retires it.
      CHECK(Tester::status(impl) == YSE::OBJECT_DELETE_PENDING);
    }
  }

  TEST_CASE(
      "sound: source and insert freed right after ~sound while another thread renders (#1340)") {
    if (!TestHelpers::engineInit()) return;

    YSE::channel ch;
    ch.create("dsprace1340", YSE::ChannelMaster());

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
      auto src = std::make_unique<CountingSource>();
      auto fx = std::make_unique<CountingInsert>();
      auto s = std::make_unique<YSE::sound>();
      s->create(*src, &ch, /*volume=*/1.f);
      s->setDSP(fx.get());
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
      // The order plain scoping gives: the sound, then what it borrowed, with
      // the renderer still running.
      s.reset();
      fx.reset();
      src.reset();
    }

    for (int i = 0; i < 10; i++) {
      YSE::System().update();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop.store(true, std::memory_order_release);
    renderer.join();
    CHECK(played > 0);
  }

  TEST_CASE("sound: an insert moved to another sound while the first is destroyed (#1342)") {
    if (!TestHelpers::engineInit()) return;

    // ~sound() severs the insert's `calledfrom` back-reference on the thread
    // that destroys the sound, while the audio thread applies a setDSP() of the
    // same insert to a second sound and writes the field too. Before #1342 both
    // were plain accesses: a data race (python yse.py test --sanitizer tsan),
    // and a check-then-clear that could wipe the second sound's fresh
    // back-reference. Whichever lands first, the insert must end up owned by
    // the second sound.
    //
    // One thread destroys the first sound. Another attaches the insert to the
    // second sound and then runs the update and the render that apply the
    // attach, so it also stands in for the audio thread. In even rounds the
    // attacher starts at once and the two overlap freely. In odd rounds it
    // waits for the destroy through a relaxed flag, which gives the two
    // threads no happens-before edge, so TSan flags the unfixed plain accesses
    // in every run. The second sound is promoted after the first, so the
    // update syncs it (and attaches) before it syncs the destroyed first
    // sound, which would order the two.
    YSE::channel ch;
    ch.create("fxmove1342", YSE::ChannelMaster());
    CountingSource src; // outlives every sound below

    int moved = 0;
    for (int n = 0; n < 20; n++) {
      auto fx = std::make_unique<CountingInsert>();
      auto first = std::make_unique<YSE::sound>();
      first->create(src, &ch, /*volume=*/1.f);
      first->setDSP(fx.get());
      playUntil(*first, [&] { return fx->calls.load() > 2; });
      auto second = std::make_unique<YSE::sound>();
      second->create(src, &ch, /*volume=*/1.f);
      // No setter on `second` from this thread: a sound's messages must all
      // come from one thread (#193), and the attacher sends them below.
      TestHelpers::pacedPump(3000, [&] { return second->isReady(); }, [] { block(true); }, 1);
      REQUIRE(second->isReady());

      std::atomic<bool> destroyed{false};
      const bool waitForDestroy = (n % 2) == 1;
      std::thread destroyer([&] {
        first.reset();
        destroyed.store(true, std::memory_order_relaxed);
      });
      std::thread attacher([&] {
        while (waitForDestroy && !destroyed.load(std::memory_order_relaxed)) {
          std::this_thread::yield();
        }
        second->setDSP(fx.get());
        second->play();
        for (int i = 0; i < 4; i++)
          block(true);
      });
      destroyer.join();
      attacher.join();

      // ~sound() returned, so the first sound never runs the insert again: a
      // new call is the second sound's, after its attach.
      const int before = fx->calls.load();
      if (TestHelpers::pacedPump(
              3000, [&] { return fx->calls.load() > before; }, [] { block(true); }, 1)) {
        moved++;
        CHECK(fx->calledfrom != nullptr); // the second sound's back-reference survived
      }
      second.reset();
      CHECK(fx->calledfrom == nullptr);
      fx.reset();
    }
    CHECK(moved > 0);
  }

} // TEST_SUITE("sound")
