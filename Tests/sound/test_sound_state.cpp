// Tests for the YSE sound subsystem (YseEngine/sound/).
// Covers: soundMessage accessors, sound default interface state, DSP-source
// lifecycle, parameter getter/setter round-trips, and file loading via a small
// WAV fixture.
//
// Engine-dependent tests guard on TestHelpers::engineInit().  If System().init()
// fails (e.g. no PortAudio host APIs), those cases return without asserting,
// which doctest counts as a pass.  Engine state is initialised once and shared
// across all test cases in this process (static singletons).
//
// Sounds created from a DSP source do not require file I/O or a live audio
// device.  They remain in the sound manager's implementation list until process
// exit; their destructor paths are safe because the interface calls
// removeInterface() (setting head = nullptr) before going out of scope.

#include <doctest/doctest.h>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "sound/soundInterface.hpp"
#include "sound/soundManager.h"
#include "sound/soundMessage.h"
#include "patcher/patcher.hpp"
#include "dsp/dspObject.hpp"
#include "internal/time.h"
#include "log.hpp"
#include "support/null_device.hpp"
#include "support/log_sink_mutex.hpp"
#include "support/timer_pacing.hpp"

// Minimal no-op DSP source used to create sounds without file I/O.
namespace {
  struct SilentSource : YSE::DSP::dspSourceObject {
    void process(YSE::SOUND_STATUS&) override {}
    void frequency(float) override {}
  };

  // Records every log line so "create() reported this path" is an assertion
  // rather than an inference. A counting sink rather than a throwing one, so it
  // is safe in the shared test process; cases match on a substring so an
  // unrelated line cannot fail them.
  //
  // Locked (#948): the engine serialises AddMessage() calls against each
  // other, not against this test reading the vector. Slow-pool file loads log
  // from a pool thread while the handler is installed, so the reader needs
  // the same lock as the writer.
  class RecordingHandler : public YSE::logHandler {
  public:
    void AddMessage(const std::string& message) override {
      const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
      messages.push_back(message);
    }
    bool sawSubstring(const std::string& needle) const {
      const std::lock_guard<TestHelpers::LogSinkMutex> lock(mutex);
      for (const std::string& m : messages) {
        if (m.find(needle) != std::string::npos) return true;
      }
      return false;
    }

  private:
    mutable TestHelpers::LogSinkMutex mutex; // not std::mutex: see log_sink_mutex.hpp (#1308)
    std::vector<std::string> messages;
  };

  // Installs a sink and a level that lets warnings through for one case, and
  // restores both even if an assertion unwinds.
  class ScopedSink {
  public:
    explicit ScopedSink(YSE::logHandler* handler) : previousLevel(YSE::Log().getLevel()) {
      YSE::Log().setLevel(YSE::EL_WARNING);
      YSE::Log().setHandler(handler);
    }
    ~ScopedSink() {
      YSE::Log().setHandler(nullptr);
      YSE::Log().setLevel(previousLevel);
    }
    ScopedSink(const ScopedSink&) = delete;
    ScopedSink& operator=(const ScopedSink&) = delete;

  private:
    YSE::ERROR_LEVEL previousLevel;
  };
} // namespace

// Absolute path to the WAV fixture injected by CMake; falls back to a
// relative path that works when the test binary runs from build-X/bin/.
#ifndef YSE_TEST_FIXTURES_DIR
#define YSE_TEST_FIXTURES_DIR "../../Tests/support/fixtures"
#endif
static const char* const WAV_FIXTURE = YSE_TEST_FIXTURES_DIR "/test_mono_44100.wav";

TEST_SUITE("sound") {

  // ─── soundMessage: construction and field accessors ──────────────────────────

  TEST_CASE("soundMessage: VOLUME_VALUE message stores float value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::VOLUME_VALUE;
    m.floatValue = 0.75f;
    CHECK(m.ID == YSE::SOUND::VOLUME_VALUE);
    CHECK(m.floatValue == doctest::Approx(0.75f));
  }

  TEST_CASE("soundMessage: SPEED message stores float value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::SPEED;
    m.floatValue = 2.0f;
    CHECK(m.ID == YSE::SOUND::SPEED);
    CHECK(m.floatValue == doctest::Approx(2.0f));
  }

  TEST_CASE("soundMessage: SIZE message stores float value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::SIZE;
    m.floatValue = 5.0f;
    CHECK(m.ID == YSE::SOUND::SIZE);
    CHECK(m.floatValue == doctest::Approx(5.0f));
  }

  TEST_CASE("soundMessage: SPREAD message stores float value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::SPREAD;
    m.floatValue = 0.3f;
    CHECK(m.ID == YSE::SOUND::SPREAD);
    CHECK(m.floatValue == doctest::Approx(0.3f));
  }

  TEST_CASE("soundMessage: LOOP message stores bool value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::LOOP;
    m.boolValue = true;
    CHECK(m.ID == YSE::SOUND::LOOP);
    CHECK(m.boolValue == true);
  }

  TEST_CASE("soundMessage: INTENT message stores SI_PLAY") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::INTENT;
    m.intentValue = YSE::SI_PLAY;
    CHECK(m.ID == YSE::SOUND::INTENT);
    CHECK(m.intentValue == YSE::SI_PLAY);
  }

  TEST_CASE("soundMessage: INTENT message stores SI_STOP") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::INTENT;
    m.intentValue = YSE::SI_STOP;
    CHECK(m.intentValue == YSE::SI_STOP);
  }

  TEST_CASE("soundMessage: INTENT message stores SI_PAUSE") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::INTENT;
    m.intentValue = YSE::SI_PAUSE;
    CHECK(m.intentValue == YSE::SI_PAUSE);
  }

  TEST_CASE("soundMessage: INTENT message stores SI_RESTART") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::INTENT;
    m.intentValue = YSE::SI_RESTART;
    CHECK(m.intentValue == YSE::SI_RESTART);
  }

  TEST_CASE("soundMessage: INTENT message stores SI_TOGGLE") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::INTENT;
    m.intentValue = YSE::SI_TOGGLE;
    CHECK(m.intentValue == YSE::SI_TOGGLE);
  }

  TEST_CASE("soundMessage: POSITION message stores vec3 values") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::POSITION;
    m.vecValue[0] = 1.0f;
    m.vecValue[1] = 2.0f;
    m.vecValue[2] = 3.0f;
    CHECK(m.ID == YSE::SOUND::POSITION);
    CHECK(m.vecValue[0] == doctest::Approx(1.0f));
    CHECK(m.vecValue[1] == doctest::Approx(2.0f));
    CHECK(m.vecValue[2] == doctest::Approx(3.0f));
  }

  TEST_CASE("soundMessage: DSP message stores pointer value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::DSP;
    void* sentinel = &m;
    m.ptrValue = sentinel;
    CHECK(m.ID == YSE::SOUND::DSP);
    CHECK(m.ptrValue == sentinel);
  }

  TEST_CASE("soundMessage: MOVE message stores pointer value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::MOVE;
    void* sentinel = &m;
    m.ptrValue = sentinel;
    CHECK(m.ID == YSE::SOUND::MOVE);
    CHECK(m.ptrValue == sentinel);
  }

  TEST_CASE("soundMessage: VOLUME_TIME message stores uint value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::VOLUME_TIME;
    m.uintValue = 500u;
    CHECK(m.ID == YSE::SOUND::VOLUME_TIME);
    CHECK(m.uintValue == 500u);
  }

  TEST_CASE("soundMessage: FADE_AND_STOP message stores uint value") {
    YSE::SOUND::messageObject m;
    m.ID = YSE::SOUND::FADE_AND_STOP;
    m.uintValue = 250u;
    CHECK(m.ID == YSE::SOUND::FADE_AND_STOP);
    CHECK(m.uintValue == 250u);
  }

  TEST_CASE("soundMessage: bool union field round-trips correctly") {
    YSE::SOUND::messageObject m;
    m.boolValue = true;
    CHECK(m.boolValue == true);
    m.boolValue = false;
    CHECK(m.boolValue == false);
  }

  TEST_CASE("soundMessage: MESSAGE IDs are all distinct") {
    CHECK(YSE::SOUND::POSITION != YSE::SOUND::SPREAD);
    CHECK(YSE::SOUND::SPREAD != YSE::SOUND::VOLUME_VALUE);
    CHECK(YSE::SOUND::VOLUME_VALUE != YSE::SOUND::SPEED);
    CHECK(YSE::SOUND::SPEED != YSE::SOUND::SIZE);
    CHECK(YSE::SOUND::SIZE != YSE::SOUND::LOOP);
    CHECK(YSE::SOUND::LOOP != YSE::SOUND::INTENT);
    CHECK(YSE::SOUND::INTENT != YSE::SOUND::DSP);
    CHECK(YSE::SOUND::DSP != YSE::SOUND::MOVE);
    CHECK(YSE::SOUND::MOVE != YSE::SOUND::FADE_AND_STOP);
    CHECK(YSE::SOUND::FADE_AND_STOP != YSE::SOUND::VOLUME_TIME);
  }

  // ─── Sound default interface state (no engine init required) ─────────────────

  TEST_CASE("sound: default-constructed sound is not valid") {
    YSE::sound s;
    CHECK_FALSE(s.isValid());
  }

  TEST_CASE("sound: default volume is 0.0") {
    YSE::sound s;
    CHECK(s.volume() == doctest::Approx(0.0f));
  }

  TEST_CASE("sound: default speed is 1.0") {
    YSE::sound s;
    CHECK(s.speed() == doctest::Approx(1.0f));
  }

  TEST_CASE("sound: default size is 0.0") {
    YSE::sound s;
    CHECK(s.size() == doctest::Approx(0.0f));
  }

  TEST_CASE("sound: default spread is 0.0") {
    YSE::sound s;
    CHECK(s.spread() == doctest::Approx(0.0f));
  }

  TEST_CASE("sound: default looping is false") {
    YSE::sound s;
    CHECK(s.looping() == false);
  }

  TEST_CASE("sound: default relative is false") {
    YSE::sound s;
    CHECK(s.relative() == false);
  }

  TEST_CASE("sound: default doppler is true") {
    YSE::sound s;
    CHECK(s.doppler() == true);
  }

  TEST_CASE("sound: default pan2D is false") {
    YSE::sound s;
    CHECK(s.pan2D() == false);
  }

  TEST_CASE("sound: default occlusion is false") {
    YSE::sound s;
    CHECK(s.occlusion() == false);
  }

  // Regression for issue #579: before create() the interface has no
  // implementation, and every setter / transport call / implementation-backed
  // query used to dereference the null pimpl. They are no-ops now — the cached
  // interface state stays at its defaults and the queries report zero / false.
  // Without the fix this case segfaults on the first setter.
  TEST_CASE("sound: an un-created sound no-ops instead of dereferencing a null pimpl (#579)") {
    YSE::sound s;
    REQUIRE_FALSE(s.isValid());

    s.pos(YSE::Pos(1.f, 2.f, 3.f));
    s.volume(0.75f);
    s.volume(0.5f, 100u);
    s.speed(2.f);
    s.size(4.f);
    s.spread(0.6f);
    s.looping(true);
    s.relative(true);
    s.doppler(false);
    s.pan2D(true);
    s.occlusion(true);
    s.time(128.f);
    s.setDSP(nullptr);
    s.play();
    s.pause();
    s.stop();
    s.toggle();
    s.restart();
    s.fadeAndStop(100u);

    // Nothing was applied: the cached values are still the constructor defaults.
    CHECK(s.pos().x == doctest::Approx(0.0f));
    CHECK(s.volume() == doctest::Approx(0.0f));
    CHECK(s.speed() == doctest::Approx(1.0f));
    CHECK(s.size() == doctest::Approx(0.0f));
    CHECK(s.spread() == doctest::Approx(0.0f));
    CHECK(s.looping() == false);
    CHECK(s.relative() == false);
    CHECK(s.doppler() == true);
    CHECK(s.pan2D() == false);
    CHECK(s.occlusion() == false);
    CHECK(s.getDSP() == nullptr);

    // Implementation-backed queries answer without touching the implementation.
    CHECK_FALSE(s.isPlaying());
    CHECK_FALSE(s.isPaused());
    CHECK_FALSE(s.isStopped());
    CHECK_FALSE(s.isStreaming());
    CHECK_FALSE(s.isReady());
    CHECK(s.time() == doctest::Approx(0.0f));
    CHECK(s.length() == 0u);
    CHECK_FALSE(s.isValid());
  }

  // A sound is still usable after the no-op window: create() takes effect on a
  // sound that was driven while un-created (issue #579).
  TEST_CASE("sound: create still works after calls on the un-created sound (#579)") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.volume(0.9f); // dropped — no implementation yet
    s.play();
    CHECK(s.volume() == doctest::Approx(0.0f));

    s.create(src);
    REQUIRE(s.isValid());
    s.volume(0.9f);
    CHECK(s.volume() == doctest::Approx(0.9f));
  }

  // ─── create() seeds the interface state (issue #583) ─────────────────────────
  // create() hands `loop` / `volume` to the implementation, which applies them,
  // but used to leave the interface's cached copies at their constructor
  // defaults — so looping() reported false for a looping sound and volume()
  // reported 0 for one playing at 0.5. Pre-fix every CHECK below reads the
  // default instead of the argument.

  TEST_CASE("sound: create() seeds looping() and volume() from its arguments (#583)") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound s;
    s.create(WAV_FIXTURE, nullptr, /*loop=*/true, /*volume=*/0.5f);
    if (!s.isValid()) return; // file missing in this environment
    CHECK(s.looping() == true);
    CHECK(s.volume() == doctest::Approx(0.5f));
  }

  TEST_CASE("sound: create() seeds a non-looping sound too (#583)") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound s;
    s.create(WAV_FIXTURE, nullptr, /*loop=*/false, /*volume=*/0.25f);
    if (!s.isValid()) return;
    CHECK(s.looping() == false);
    CHECK(s.volume() == doctest::Approx(0.25f));
  }

  // Issue #1537: isStreaming() read a flag nothing wrote, so it was false for
  // every sound. It answers from the moment create() returns, before loading.
  TEST_CASE("sound: isStreaming() reports create()'s streaming argument (#1537)") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound streamed;
    streamed.create(WAV_FIXTURE, nullptr, false, 1.0f, /*streaming=*/true);
    if (!streamed.isValid()) return; // file missing in this environment
    CHECK(streamed.isStreaming());

    YSE::sound loaded;
    loaded.create(WAV_FIXTURE, nullptr, false, 1.0f, /*streaming=*/false);
    REQUIRE(loaded.isValid());
    CHECK_FALSE(loaded.isStreaming());

    SilentSource src;
    YSE::sound generated;
    generated.create(src);
    REQUIRE(generated.isValid());
    CHECK_FALSE(generated.isStreaming());
  }

  TEST_CASE("sound: DSP-source create() seeds volume() (#583)") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src, nullptr, /*volume=*/0.4f);
    REQUIRE(s.isValid());
    CHECK(s.volume() == doctest::Approx(0.4f));
    CHECK(s.looping() == false); // the DSP overload never loops
  }

  // The seeded value is a starting point, not a lock: the setter still moves it.
  TEST_CASE("sound: a setter overrides the value create() seeded (#583)") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src, nullptr, /*volume=*/0.4f);
    REQUIRE(s.isValid());
    s.volume(0.8f);
    CHECK(s.volume() == doctest::Approx(0.8f));
    s.looping(true);
    CHECK(s.looping() == true);
  }

  // A create() that failed nulls pimpl again, so nothing is seeded — the sound
  // keeps the defaults the null-pimpl contract (#579) promises.
  TEST_CASE("sound: a failed create() seeds nothing (#583)") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound s;
    s.create("definitely_not_here.wav", nullptr, /*loop=*/true, /*volume=*/0.5f);
    REQUIRE_FALSE(s.isValid());
    CHECK(s.looping() == false);
    CHECK(s.volume() == doctest::Approx(0.0f));
  }

  // create() resolves a relative file name against the working directory, and
  // the path it builds is not private: it reaches the user verbatim in the
  // E_FILE_ERROR line their log handler receives, and it is the key the sound
  // manager shares loaded files by. #693: the separator was picked by
  // `#ifdef __WINDOWS_`, one underscore short of the `__WINDOWS__` defines.hpp
  // actually defines, so the guard never fired and every platform joined with
  // "/". Win32 opens forward-slash paths happily, which is why no test noticed;
  // what escaped was the mixed-separator string itself. Assert the join uses
  // the platform's own separator, as fileScheduler's ResolvePath already does
  // for this identical prologue.
  TEST_CASE("sound: a relative file name is joined with the native delimiter (#693)") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound s;
    {
      RecordingHandler handler;
      ScopedSink sink(&handler);
      s.create("definitely_not_here_693.wav", nullptr, /*loop=*/true, /*volume=*/0.5f);
      REQUIRE_FALSE(s.isValid());
      REQUIRE(handler.sawSubstring("definitely_not_here_693.wav"));
#if defined(_WIN32) || defined(_WIN64)
      CHECK(handler.sawSubstring("\\definitely_not_here_693.wav"));
      CHECK_FALSE(handler.sawSubstring("/definitely_not_here_693.wav"));
#else
      CHECK(handler.sawSubstring("/definitely_not_here_693.wav"));
#endif
    }
  }

  // ─── DSP sound lifecycle ─────────────────────────────────────────────────────

  TEST_CASE("sound: valid after create with DSP source") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    CHECK(s.isValid());
  }

  TEST_CASE("sound: initial playback status is stopped after DSP create") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    CHECK(s.isStopped());
    CHECK_FALSE(s.isPlaying());
    CHECK_FALSE(s.isPaused());
  }

  TEST_CASE("sound: isReady does not crash immediately after DSP create") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    // Setup is dispatched asynchronously; we only verify the call is safe.
    (void)s.isReady();
  }

  TEST_CASE("sound: intent methods do not crash on a valid DSP sound") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.play();
    s.pause();
    s.toggle();
    s.restart();
    s.stop();
    s.fadeAndStop(100u);
    CHECK(s.isValid());
  }

  TEST_CASE("sound: destructor of a DSP sound does not crash") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    {
      YSE::sound s;
      s.create(src);
      CHECK(s.isValid());
    } // ~sound() fires here
  }

  // ─── Parameter getter / setter round-trips ───────────────────────────────────

  TEST_CASE("sound: volume setter/getter round-trip") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.volume(0.75f);
    CHECK(s.volume() == doctest::Approx(0.75f));
  }

  TEST_CASE("sound: volume clamped to 1.0 when set above 1.0") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.volume(2.5f);
    CHECK(s.volume() == doctest::Approx(1.0f));
  }

  TEST_CASE("sound: volume clamped to 0.0 when set below 0.0") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.volume(-1.0f);
    CHECK(s.volume() == doctest::Approx(0.0f));
  }

  TEST_CASE("sound: volume 0.0 is accepted") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.volume(0.0f);
    CHECK(s.volume() == doctest::Approx(0.0f));
  }

  TEST_CASE("sound: speed setter/getter round-trip") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.speed(2.0f);
    CHECK(s.speed() == doctest::Approx(2.0f));
  }

  TEST_CASE("sound: looping setter/getter round-trip - true") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.looping(true);
    CHECK(s.looping() == true);
  }

  TEST_CASE("sound: looping setter/getter round-trip - false") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.looping(true);
    s.looping(false);
    CHECK(s.looping() == false);
  }

  TEST_CASE("sound: size setter/getter round-trip") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.size(5.0f);
    CHECK(s.size() == doctest::Approx(5.0f));
  }

  TEST_CASE("sound: spread setter/getter round-trip") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.spread(0.5f);
    CHECK(s.spread() == doctest::Approx(0.5f));
  }

  TEST_CASE("sound: spread clamped to 1.0 when set above 1.0") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.spread(2.0f);
    CHECK(s.spread() == doctest::Approx(1.0f));
  }

  TEST_CASE("sound: relative setter/getter round-trip") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.relative(true);
    CHECK(s.relative() == true);
  }

  TEST_CASE("sound: doppler setter/getter round-trip - false") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.doppler(false);
    CHECK(s.doppler() == false);
  }

  TEST_CASE("sound: occlusion setter/getter round-trip") {
    if (!TestHelpers::engineInit()) return;
    SilentSource src;
    YSE::sound s;
    s.create(src);
    s.occlusion(true);
    CHECK(s.occlusion() == true);
  }

  // ─── File loading via WAV fixture ────────────────────────────────────────────
  // abstractSoundFile loading is async (dispatched to the thread pool by
  // soundFile::create()); we only verify the sound is created successfully
  // (pimpl != nullptr) without waiting for the READY state.

  TEST_CASE("sound: valid after create with WAV fixture") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound s;
    s.create(WAV_FIXTURE);
    CHECK(s.isValid());
  }

  TEST_CASE("sound: initial status is stopped after WAV file create") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound s;
    s.create(WAV_FIXTURE);
    if (!s.isValid()) return; // file missing in this environment
    CHECK(s.isStopped());
  }

  TEST_CASE("sound: WAV file sound destructs cleanly") {
    if (!TestHelpers::engineInit()) return;
    {
      YSE::sound s;
      s.create(WAV_FIXTURE);
    } // ~sound() fires here
  }

  // Regression: issue #46. The slow-pool's soundFile load runs on every desktop
  // build, but a stale __WINDOWS__ guard around lsfSoundfile.cpp's loadStreaming
  // / loadNonStreaming bodies meant the function did nothing on Linux/macOS —
  // `state` stayed at LOADING forever, the impl never reached OBJECT_SETUP, and
  // isReady() never became true. This test guarantees a WAV-loaded sound
  // actually transitions to READY after the manager pumps the inbox and the
  // slow-pool finishes the load.
  TEST_CASE("sound: WAV file reaches OBJECT_READY after manager updates") {
    if (!TestHelpers::engineInit()) return;
    YSE::sound s;
    s.create(WAV_FIXTURE);
    if (!s.isValid()) return; // fixture missing in this environment

    // Pump the manager directly (test thread drives update; audio is paused).
    // Budget: 1000 ticks of the suite's pacing reference rather than ~1 s of
    // wall clock (issue #753) — loading a 244-byte WAV through the single
    // slow-pool worker normally completes within a couple of update ticks, and
    // a box slow enough to need more of them gets proportionally more.
    TestHelpers::pacedPump(
        1000, [&] { return s.isReady(); },
        [] {
          YSE::INTERNAL::Time().update();
          YSE::SOUND::Manager().update();
        },
        5);
    CHECK(s.isReady());
  }

  // ─── one-patcher-per-sound enforcement (issue #287) ──────────────────────────

  // Two sounds must never share a patcher: they would call Calculate() on the
  // same graph concurrently from two render threads (heap corruption / UAF).
  // create() must refuse the second sound and leave it invalid, while the first
  // keeps ownership.
  TEST_CASE("sound: second sound from the same patcher is refused (#287)") {
    if (!TestHelpers::engineInit()) return;

    YSE::patcher p;
    p.create(1);

    YSE::sound first;
    first.create(p);
    CHECK(first.isValid());

    YSE::sound second;
    second.create(p);
    CHECK_FALSE(second.isValid());
  }

  // A patcher that was never create()-d has a null impl; building a sound from
  // it must be refused rather than dereference null.
  TEST_CASE("sound: sound from an uncreated patcher is refused (#287)") {
    if (!TestHelpers::engineInit()) return;

    YSE::patcher p; // no p.create()
    YSE::sound s;
    s.create(p);
    CHECK_FALSE(s.isValid());
  }

} // TEST_SUITE("sound")
