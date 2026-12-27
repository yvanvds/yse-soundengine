// Tests for YSE::scale (YseEngine/music/scale/).
//
// Coverage:
//   - Construction and empty state
//   - add() with step=0 (single pitch) and step>0 (all-octave transpositions)
//   - has(): membership query
//   - size(): cardinality
//   - getNearest(): snap-to-scale behaviour
//   - remove(): pitch removal
//   - clear(): full reset
//   - Copy constructor and assignment operator
//   - SCALE::Manager().update() pump (drives impl update)
//   - Direct SCALE::implementationObject calls with nullptr head
// How long an implementation lives is in test_scale_motif_lifetime.cpp.
//
// No engine initialisation is required — scale maintains its own pitch vector
// in the interface; SCALE::Manager() is a standalone static singleton with no
// PortAudio dependency.

#include <doctest/doctest.h>
#include "music/scale/scaleInterface.hpp"
#include "music/scale/scaleImplementation.h"
#include "music/scale/scaleManager.h"

TEST_SUITE("music") {

  // ─── Construction ─────────────────────────────────────────────────────────────

  TEST_CASE("scale: default construction produces empty scale") {
    YSE::scale s;
    CHECK(s.size() == 0u);
  }

  // ─── add / has / size with single pitches (step=0) ───────────────────────────

  TEST_CASE("scale: add single pitch increments size") {
    YSE::scale s;
    s.add(60.f, 0);
    CHECK(s.size() == 1u);
  }

  TEST_CASE("scale: added pitch is found by has()") {
    YSE::scale s;
    s.add(60.f, 0);
    CHECK(s.has(60.f));
  }

  TEST_CASE("scale: pitch not in scale returns has() false") {
    YSE::scale s;
    s.add(60.f, 0);
    CHECK(!s.has(61.f));
  }

  TEST_CASE("scale: multiple distinct pitches all found by has()") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    CHECK(s.size() == 3u);
    CHECK(s.has(60.f));
    CHECK(s.has(64.f));
    CHECK(s.has(67.f));
  }

  TEST_CASE("scale: duplicate pitch is not added twice") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(60.f, 0);
    CHECK(s.size() == 1u);
  }

  // ─── Major scale: known semitone distances ────────────────────────────────────

  TEST_CASE("scale: C major has seven pitches and excludes chromatic semitones") {
    YSE::scale s;
    // C major: C=60, D=62, E=64, F=65, G=67, A=69, B=71
    s.add(60.f, 0);
    s.add(62.f, 0);
    s.add(64.f, 0);
    s.add(65.f, 0);
    s.add(67.f, 0);
    s.add(69.f, 0);
    s.add(71.f, 0);
    CHECK(s.size() == 7u);
    // All seven degrees present (whole-tone and half-tone intervals)
    CHECK(s.has(60.f));
    CHECK(s.has(62.f));
    CHECK(s.has(64.f));
    CHECK(s.has(65.f));
    CHECK(s.has(67.f));
    CHECK(s.has(69.f));
    CHECK(s.has(71.f));
    // Chromatic semitones absent
    CHECK(!s.has(61.f)); // C#
    CHECK(!s.has(63.f)); // Eb
    CHECK(!s.has(66.f)); // F#
    CHECK(!s.has(68.f)); // Ab
    CHECK(!s.has(70.f)); // Bb
  }

  TEST_CASE("scale: minor scale semitone pattern 2-1-2-2-1-2-2") {
    YSE::scale s;
    // A natural minor: A=69, B=71, C=72, D=74, E=76, F=77, G=79
    s.add(69.f, 0);
    s.add(71.f, 0);
    s.add(72.f, 0);
    s.add(74.f, 0);
    s.add(76.f, 0);
    s.add(77.f, 0);
    s.add(79.f, 0);
    CHECK(s.size() == 7u);
    CHECK(s.has(69.f)); // A (tonic)
    CHECK(s.has(72.f)); // C (minor third, 3 semitones from A)
    CHECK(s.has(76.f)); // E (perfect fifth, 7 semitones from A)
    CHECK(!s.has(70.f)); // A# not in A minor
    CHECK(!s.has(73.f)); // C# not in A minor
  }

  // ─── getNearest ───────────────────────────────────────────────────────────────

  TEST_CASE("scale: getNearest returns exact pitch when present") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    CHECK(s.getNearest(60.f) == doctest::Approx(60.f));
    CHECK(s.getNearest(64.f) == doctest::Approx(64.f));
    CHECK(s.getNearest(67.f) == doctest::Approx(67.f));
  }

  TEST_CASE("scale: getNearest snaps to closer lower neighbour") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    // 61 is 1 away from 60 and 3 away from 64 → nearest is 60
    CHECK(s.getNearest(61.f) == doctest::Approx(60.f));
  }

  TEST_CASE("scale: getNearest snaps to closer upper neighbour") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    // 63 is 3 away from 60 and 1 away from 64 → nearest is 64
    CHECK(s.getNearest(63.f) == doctest::Approx(64.f));
  }

  TEST_CASE("scale: getNearest returns only pitch when queried from below") {
    YSE::scale s;
    s.add(60.f, 0);
    CHECK(s.getNearest(50.f) == doctest::Approx(60.f));
  }

  // Regression tests for issue #31 (getNearest dereferenced end()).
  TEST_CASE("scale: getNearest snaps to last pitch when query is above all") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    CHECK(s.getNearest(80.f) == doctest::Approx(67.f));
  }

  TEST_CASE("scale: getNearest returns query unchanged on empty scale") {
    YSE::scale s;
    CHECK(s.getNearest(60.f) == doctest::Approx(60.f));
  }

  // ─── remove ───────────────────────────────────────────────────────────────────

  TEST_CASE("scale: remove existing pitch removes it") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    s.remove(64.f, 0);
    CHECK(!s.has(64.f));
    CHECK(s.size() == 2u);
    CHECK(s.has(60.f));
    CHECK(s.has(67.f));
  }

  TEST_CASE("scale: remove non-existing pitch leaves scale unchanged") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.remove(62.f, 0);
    CHECK(s.size() == 2u);
  }

  // ─── clear ────────────────────────────────────────────────────────────────────

  TEST_CASE("scale: clear removes all pitches") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    s.clear();
    CHECK(s.size() == 0u);
    CHECK(!s.has(60.f));
  }

  TEST_CASE("scale: pitches can be re-added after clear") {
    YSE::scale s;
    s.add(60.f, 0);
    s.clear();
    s.add(64.f, 0);
    CHECK(s.size() == 1u);
    CHECK(s.has(64.f));
    CHECK(!s.has(60.f));
  }

  // ─── add with step (all-octave transpositions) ────────────────────────────────

  TEST_CASE("scale: add with step=12 adds pitch at multiple octaves") {
    YSE::scale s;
    s.add(60.f, 12.f); // C at every octave
    CHECK(s.has(60.f)); // C4
    CHECK(s.has(72.f)); // C5
    CHECK(s.has(48.f)); // C3
    CHECK(!s.has(61.f)); // C# not added
    CHECK(!s.has(59.f)); // B not added
  }

  // ─── Copy semantics ───────────────────────────────────────────────────────────

  TEST_CASE("scale: copy constructor creates copy with same pitches") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    YSE::scale s2(s);
    CHECK(s2.size() == 3u);
    CHECK(s2.has(60.f));
    CHECK(s2.has(64.f));
    CHECK(s2.has(67.f));
  }

  TEST_CASE("scale: copy constructor creates independent copy") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    YSE::scale s2(s);
    s2.clear();
    CHECK(s.size() == 2u); // original unaffected
    CHECK(s2.size() == 0u);
  }

  TEST_CASE("scale: assignment operator copies pitches") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    YSE::scale s2;
    s2 = s;
    CHECK(s2.size() == 3u);
    CHECK(s2.has(60.f));
    CHECK(s2.has(64.f));
    CHECK(s2.has(67.f));
  }

  TEST_CASE("scale: assigning a scale to itself keeps its pitches") {
    YSE::scale s;
    s.add(60.f, 0);
    const YSE::scale& same = s;
    s = same;
    CHECK(s.size() == 1u);
  }

  // ─── Implementation pump via SCALE::Manager().update() ───────────────────────
  //
  // The scale interface hands its pitches to its implementation (a
  // SCALE::implementationObject held by SCALE::Manager()) after every change, and
  // SCALE::Manager().update() takes them over. The implementation is private, so
  // these cases only assert that the pump does not crash and that the manager
  // survives multiple iterations. That a player gets the pitches is checked end
  // to end in test_player_synth.cpp.

  TEST_CASE("scale impl: Manager().update() takes added pitches") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    YSE::SCALE::Manager().update();
    // Second pump finds nothing new.
    YSE::SCALE::Manager().update();
    CHECK(s.size() == 3u);
  }

  TEST_CASE("scale impl: Manager().update() takes removed pitches") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    s.add(67.f, 0);
    YSE::SCALE::Manager().update();
    s.remove(64.f, 0);
    YSE::SCALE::Manager().update();
    CHECK(s.size() == 2u);
  }

  TEST_CASE("scale impl: Manager().update() takes a cleared scale") {
    YSE::scale s;
    s.add(60.f, 0);
    s.add(64.f, 0);
    YSE::SCALE::Manager().update();
    s.clear();
    YSE::SCALE::Manager().update();
    CHECK(s.size() == 0u);
  }

  TEST_CASE("scale impl: Manager().update() pumps transposing add (step=12)") {
    YSE::scale s;
    s.add(60.f, 12.f); // C at every octave
    YSE::SCALE::Manager().update();
    // Many C's in [0, 128).
    CHECK(s.has(60.f));
    CHECK(s.has(72.f));
  }

  TEST_CASE("scale impl: Manager().update() pumps transposing remove (step=12)") {
    YSE::scale s;
    s.add(60.f, 12.f);
    YSE::SCALE::Manager().update();
    s.remove(60.f, 12.f);
    YSE::SCALE::Manager().update();
    CHECK(s.size() == 0u);
  }

  TEST_CASE("scale impl: removeInterface() runs at ~scale and update() prunes") {
    // Construct a scale in its own scope, then drive update() afterwards.
    // ~scale() calls pimpl->removeInterface() which nulls head; the next
    // Manager().update() observes head==nullptr and lets go of the impl.
    {
      YSE::scale s;
      s.add(60.f, 0);
      YSE::SCALE::Manager().update();
    }
    YSE::SCALE::Manager().update(); // lets go of the now-headless impl
    // A fresh scale still works — manager is intact after the prune.
    YSE::scale s2;
    s2.add(64.f, 0);
    YSE::SCALE::Manager().update();
    CHECK(s2.size() == 1u);
  }

  // ─── Direct SCALE::implementationObject — head=nullptr is safe ──────────────
  //
  // The impl's destructor null-checks head before writing to it, and nothing else
  // reads it but update(). So the cases below drive one without an interface.

  TEST_CASE("scale impl: update() returns false when head is null and nothing uses it") {
    YSE::SCALE::implementationObject impl(nullptr);
    CHECK(impl.update() == false);

    impl.retain(); // as player::setScale() does (issue #1566)
    CHECK(impl.update() == true);
    impl.release();
    CHECK(impl.update() == false);
  }

  TEST_CASE("scale impl: sync() takes the pitches published last") {
    YSE::SCALE::implementationObject impl(nullptr);
    impl.publish({60.f});
    impl.publish({60.f, 64.f, 67.f});
    CHECK(impl.size() == 0u); // not before the audio thread takes them
    impl.sync();
    CHECK(impl.size() == 3u);
    CHECK(impl.getNearest(65.f) == doctest::Approx(64.f));

    impl.publish({});
    impl.sync();
    CHECK(impl.size() == 0u);
  }

  TEST_CASE("scale impl: update() takes the last pitches after the interface is gone (#1566)") {
    YSE::SCALE::implementationObject impl(nullptr);
    impl.retain();
    impl.publish({60.f});
    CHECK(impl.update());
    CHECK(impl.size() == 1u);
    impl.release();
  }

  TEST_CASE("scale impl: getNearest snaps to the closest pitch") {
    YSE::SCALE::implementationObject impl(nullptr);
    impl.publish({60.f, 72.f});
    impl.sync();
    CHECK(impl.getNearest(60.f) == doctest::Approx(60.f));
    CHECK(impl.getNearest(72.f) == doctest::Approx(72.f));
    CHECK(impl.getNearest(61.f) == doctest::Approx(60.f));
    CHECK(impl.getNearest(71.f) == doctest::Approx(72.f));
    CHECK(impl.getNearest(50.f) == doctest::Approx(60.f)); // below all
    CHECK(impl.getNearest(100.f) == doctest::Approx(72.f)); // above all, issue #31
  }

  TEST_CASE("scale impl: getNearest returns query unchanged on empty scale") {
    YSE::SCALE::implementationObject impl(nullptr);
    CHECK(impl.getNearest(60.f) == doctest::Approx(60.f));
  }

} // TEST_SUITE("music")
