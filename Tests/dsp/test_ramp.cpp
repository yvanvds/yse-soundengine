// Tests for YSE::DSP::ramp, YSE::DSP::lint, and YSE::DSP::drawableBuffer
// (YseEngine/dsp/ramp.hpp/.cpp and drawableBuffer.hpp/.cpp).

#include <doctest/doctest.h>
#include <algorithm>
#include "dsp/ramp.hpp"
#include "dsp/drawableBuffer.hpp"
#include "headers/constants.hpp"
#include "support/audio_helpers.hpp"

// Matches ramp::update()'s own nTicks formula so the convergence tests remain
// correct if SAMPLERATE ever changes.
static int rampTicks(float ms) {
  int n = static_cast<int>(ms * static_cast<float>(YSE::SAMPLERATE) /
                           (1000.0f * static_cast<float>(YSE::STANDARD_BUFFERSIZE)));
  return n > 0 ? n : 1;
}

TEST_SUITE("dsp") {

  // ─── ramp ────────────────────────────────────────────────────────────────────

  TEST_CASE("ramp: default construction starts at zero") {
    YSE::DSP::ramp r;
    CHECK(r.getValue() == doctest::Approx(0.0f));
    CHECK(r.isSilent());
  }

  TEST_CASE("ramp: set with time=0 snaps to target immediately") {
    YSE::DSP::ramp r;
    r.set(1.0f, 0);
    CHECK(r.getValue() == doctest::Approx(1.0f));
  }

  TEST_CASE("ramp: update fills buffer with constant when already at target") {
    YSE::DSP::ramp r;
    r.set(0.75f, 0);
    r.update();
    const float* ptr = r.getPtr();
    for (unsigned i = 0; i < r.getLength(); ++i)
      CHECK(ptr[i] == doctest::Approx(0.75f));
  }

  TEST_CASE("ramp: ramp up converges to target within expected ticks") {
    YSE::DSP::ramp r;
    const int ticks = rampTicks(100.0f);
    r.set(1.0f, 100);
    for (int i = 0; i < ticks; ++i)
      r.update();
    CHECK(r.getValue() == doctest::Approx(1.0f).epsilon(1e-4f));
  }

  TEST_CASE("ramp: ramp down converges to target within expected ticks") {
    YSE::DSP::ramp r;
    r.set(1.0f, 0); // snap to 1.0
    r.set(0.0f, 100); // 100 ms ramp down
    const int ticks = rampTicks(100.0f);
    for (int i = 0; i < ticks; ++i)
      r.update();
    CHECK(r.getValue() == doctest::Approx(0.0f).epsilon(1e-4f));
  }

  TEST_CASE("ramp: getValue stays within [0, 1] throughout ramp up") {
    YSE::DSP::ramp r;
    r.set(1.0f, 100);
    const int ticks = rampTicks(100.0f);
    for (int i = 0; i < ticks; ++i) {
      r.update();
      CHECK(r.getValue() >= -1e-5f);
      CHECK(r.getValue() <= 1.0f + 1e-5f);
    }
  }

  TEST_CASE("ramp: buffer samples are monotonically non-decreasing during ramp up") {
    YSE::DSP::ramp r;
    r.set(1.0f, 100);
    r.update(); // first tick — buffer shows the within-buffer slope
    const float* ptr = r.getPtr();
    for (unsigned i = 1; i < r.getLength(); ++i)
      CHECK(ptr[i] >= ptr[i - 1] - 1e-6f);
  }

  TEST_CASE("ramp: setIfNew does not restart ramp when target is unchanged") {
    YSE::DSP::ramp r;
    r.set(1.0f, 100);
    r.update();
    float after_first = r.getValue();
    r.setIfNew(1.0f, 100); // same target — must be a no-op
    r.update();
    float after_second = r.getValue();
    // If setIfNew had restarted the ramp, after_second would equal after_first.
    CHECK(after_second > after_first);
  }

  TEST_CASE("ramp: stop halts ramp at current value") {
    YSE::DSP::ramp r;
    r.set(1.0f, 100);
    r.update();
    float stopped_at = r.getValue();
    r.stop();
    r.update();
    CHECK(r.getValue() == doctest::Approx(stopped_at).epsilon(1e-5f));
  }

  TEST_CASE("ramp: fade time follows the live rate after a sample-rate change (issue #637)") {
    // A ramp constructed in one session used to keep its ms->tick factor
    // (derived from SAMPLERATE in the constructor) forever, so gain fades on
    // long-lived channels skewed by the rate ratio after a close()/init()
    // cycle. The factor is now re-derived on every retarget.
    const UInt constructRate = 44100;
    const UInt runRate = 88200;

    TestHelpers::ScopedSampleRate atConstruct(constructRate);
    YSE::DSP::ramp r; // ms->tick factor would be baked for 44100 here

    TestHelpers::ScopedSampleRate atRun(runRate);
    r.set(1.0f, 100); // 100 ms fade, now at 88200 Hz
    int ticks = 0;
    while (r.getValue() < 1.0f - 1e-4f && ticks < 1000) {
      r.update();
      ++ticks;
    }
    // 100 ms at the *run* rate: 100 * 88200 / (1000 * 128) ≈ 69 ticks. The
    // stale factor would finish in ~34 ticks (the construction-rate count).
    const int expected = rampTicks(100.0f); // computed at runRate via SAMPLERATE
    CHECK(ticks >= expected - 1);
    CHECK(ticks <= expected + 1);
    CHECK(ticks > 50); // far above the stale-rate count
  }

  TEST_CASE("ramp: skip advances exactly as update does (#1530)") {
    YSE::DSP::ramp updated;
    YSE::DSP::ramp skipped;
    int blocks = 0;
    auto step = [&](int count) {
      for (int i = 0; i < count; ++i) {
        // Every seventh block is written, as when a sound is real for a moment.
        updated.update();
        if (++blocks % 7 == 0) {
          skipped.update();
          for (unsigned s = 0; s < updated.getLength(); ++s)
            REQUIRE(skipped.getPtr()[s] == updated.getPtr()[s]);
        } else {
          skipped.skip();
        }
        REQUIRE(skipped.getValue() == updated.getValue());
      }
    };
    for (auto* r : {&updated, &skipped})
      r->set(0.8f);
    step(3);
    for (auto* r : {&updated, &skipped})
      r->set(0.f, 100);
    step(20);
    for (auto* r : {&updated, &skipped})
      r->set(0.3f, 50); // from the middle of the ramp
    step(rampTicks(50.f) + 1);
    CHECK(skipped.getValue() == 0.3f);
    for (auto* r : {&updated, &skipped})
      r->set(0.f, 1); // shorter than a block
    step(2);
    CHECK(skipped.getValue() == 0.f);
  }

  // ─── lint ────────────────────────────────────────────────────────────────────

  TEST_CASE("lint: default construction starts at zero") {
    YSE::DSP::lint l;
    CHECK(l() == doctest::Approx(0.0f));
  }

  TEST_CASE("lint: set with time=0 snaps to target immediately") {
    YSE::DSP::lint l;
    l.set(1.0f, 0);
    CHECK(l() == doctest::Approx(1.0f));
  }

  TEST_CASE("lint: converges to target within expected update steps") {
    YSE::DSP::lint l;
    l.set(1.0f, 100); // 100 ms ramp

    // stepSecond = SAMPLERATE / STANDARD_BUFFERSIZE.
    float step_size = 1.0f / (static_cast<float>(YSE::SAMPLERATE) /
                              static_cast<float>(YSE::STANDARD_BUFFERSIZE) * 0.1f);
    int steps = static_cast<int>(1.0f / step_size) + 2;
    for (int i = 0; i < steps; ++i)
      l.update();

    CHECK(l() == 1.0f);
  }

  // It stopped at the first value at or past the target, so up to one step off.
  TEST_CASE("lint: ends exactly at its target (issue #1548)") {
    TestHelpers::ScopedSampleRate rate(48000);
    YSE::DSP::lint l;
    auto run = [&l](Flt target, Int time) {
      const Flt from = l();
      l.set(target, time);
      int outside = 0;
      for (int i = 0; i < 1000; ++i) {
        l.update();
        if (l() < std::min(from, target) || l() > std::max(from, target)) ++outside;
      }
      CHECK(outside == 0);
      CHECK(l() == target);
      CHECK(l.target() == target);
    };
    run(1.f, 30); // 11.25 steps
    run(0.3f, 30); // down
    run(-0.7f, 100);
    run(0.9f, 1); // less than one step
    run(0.1f, 1);

    // The same target again does not move it.
    l.setIfNew(0.1f, 30);
    l.update();
    CHECK(l() == 0.1f);
  }

  TEST_CASE("lint: stop halts interpolation at current value") {
    YSE::DSP::lint l;
    l.set(1.0f, 100);
    l.update();
    float mid = l();
    l.stop();
    l.update();
    CHECK(l() == doctest::Approx(mid).epsilon(1e-6f));
  }

  TEST_CASE("lint: ramp time follows the live rate after a sample-rate change (issue #637)") {
    // Same lifecycle bug as ramp above: stepSecond (updates per second) was
    // derived once in the constructor. It is now re-derived on every set().
    const UInt constructRate = 44100;
    const UInt runRate = 88200;

    TestHelpers::ScopedSampleRate atConstruct(constructRate);
    YSE::DSP::lint l; // stepSecond would be baked for 44100 here

    TestHelpers::ScopedSampleRate atRun(runRate);
    l.set(1.0f, 100); // 100 ms ramp, now at 88200 Hz
    int steps = 0;
    while (l() < 1.0f - 1e-4f && steps < 1000) {
      l.update();
      ++steps;
    }
    // 100 ms at the *run* rate: 88200 / 128 * 0.1 ≈ 69 update steps. The
    // stale factor would finish in ~34.
    const int expected = static_cast<int>(static_cast<float>(YSE::SAMPLERATE) /
                                          static_cast<float>(YSE::STANDARD_BUFFERSIZE) * 0.1f);
    CHECK(steps >= expected - 2);
    CHECK(steps <= expected + 2);
    CHECK(steps > 50); // far above the stale-rate count
  }

  // ─── drawableBuffer ──────────────────────────────────────────────────────────

  TEST_CASE("drawableBuffer: drawLine horizontal fills range with constant") {
    YSE::DSP::drawableBuffer db(16);
    db = 0.0f;
    db.drawLine(4, 12, 0.5f);
    const float* ptr = db.getPtr();
    for (int i = 0; i < 4; ++i)
      CHECK(ptr[i] == doctest::Approx(0.0f));
    for (int i = 4; i < 12; ++i)
      CHECK(ptr[i] == doctest::Approx(0.5f));
    for (int i = 12; i < 16; ++i)
      CHECK(ptr[i] == doctest::Approx(0.0f));
  }

  TEST_CASE("drawableBuffer: drawLine slope creates linear ramp and leaves outside unchanged") {
    // drawLine(2, 7, 0.0f, 1.0f): frac = (1-0)/(7-2) = 0.2
    // ptr[2]=0.0, ptr[3]=0.2, ptr[4]=0.4, ptr[5]=0.6, ptr[6]=0.8
    YSE::DSP::drawableBuffer db(10);
    db = 0.0f;
    db.drawLine(2, 7, 0.0f, 1.0f);
    const float* ptr = db.getPtr();
    CHECK(ptr[1] == doctest::Approx(0.0f)); // outside range — unchanged
    CHECK(ptr[2] == doctest::Approx(0.0f).epsilon(1e-5f));
    CHECK(ptr[3] == doctest::Approx(0.2f).epsilon(1e-5f));
    CHECK(ptr[4] == doctest::Approx(0.4f).epsilon(1e-5f));
    CHECK(ptr[5] == doctest::Approx(0.6f).epsilon(1e-5f));
    CHECK(ptr[6] == doctest::Approx(0.8f).epsilon(1e-5f));
    CHECK(ptr[7] == doctest::Approx(0.0f)); // outside range — unchanged
  }

} // TEST_SUITE("dsp")
