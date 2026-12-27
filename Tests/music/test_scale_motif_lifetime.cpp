// How long the implementations of YSE::scale and YSE::motif live (issue #1566).
//
// The audio thread used to delete them, in the list the host's thread added to,
// while a player or a motif still held a pointer to one. Now a player or motif
// holds a reference on what it is given, the audio thread only lets go of an
// implementation that has neither an interface nor a user, and the background
// pool frees it.
//
// These cases drive the managers from the test thread, without an engine. The
// slow pool runs from the start of the process. The whole path, with the notes a
// player plays, is in test_player_synth.cpp.

#include <doctest/doctest.h>

#include <cstddef>
#include <memory>
#include <vector>

#include "support/alloc_probe.hpp"
#include "support/inflight_delete.hpp"
#include "support/pool_blocker.hpp"
#include "support/timer_pacing.hpp"

#include "yse.hpp"
#include "music/pNote.hpp"
#include "music/motif/motifInterface.hpp"
#include "music/motif/motifManager.h"
#include "music/scale/scaleInterface.hpp"
#include "music/scale/scaleManager.h"
#include "player/playerInterface.hpp"
#include "player/playerMessage.h"
#include "player/playerManager.h"
#include "synth/synthInterface.hpp"

namespace {

  constexpr float TICK = 0.01f; // seconds

  // What a device callback does for scales, motifs and players, in its order.
  void tick() {
    YSE::SCALE::Manager().update();
    YSE::MOTIF::Manager().update();
    YSE::PLAYER::Manager().update(TICK);
  }

  // Tick until everything that is let go of has been deleted. The marker job runs
  // after the delete jobs queued so far, as the pool has one worker. A motif lets
  // go of its scale one round after the player lets go of the motif.
  bool settle() {
    for (int i = 0; i < 4; ++i) {
      tick();
      tick();
      TestHelpers::PoolBlocker marker;
      if (!marker.Park()) return false;
    }
    return true;
  }

  std::size_t scales() {
    return YSE::SCALE::Manager().implementationCount();
  }
  std::size_t motifs() {
    return YSE::MOTIF::Manager().implementationCount();
  }

  std::unique_ptr<YSE::scale> makeScale() {
    auto s = std::make_unique<YSE::scale>();
    s->add(60.f, 12.f);
    return s;
  }
  std::unique_ptr<YSE::motif> makeMotif() {
    auto m = std::make_unique<YSE::motif>();
    m->add(YSE::MUSIC::pNote(0.f, 60.f, 1.f, 0.1f)).setLength();
    return m;
  }

  // The #992 case of the other managers: a release that comes while the previous
  // delete job is running must not get lost. See support/inflight_delete.hpp.
  template <class Object, class Manager> bool reclaimsDuringInFlightDelete(Manager& mgr) {
    constexpr int kBulk = 2000;
    constexpr int kRounds = 5;
    const auto update = [&mgr] { mgr.update(); };
    for (int round = 0; round < kRounds; ++round) {
      const std::size_t before = mgr.implementationCount();
      std::vector<std::unique_ptr<Object>> bulk;
      bulk.reserve(kBulk);
      for (int i = 0; i < kBulk; ++i)
        bulk.push_back(std::make_unique<Object>());
      auto x = std::make_unique<Object>(); // last: heads the canonical list
      update(); // takes all of them in
      if (!TestHelpers::releaseDuringInFlightDelete(
              update, [&] { bulk.clear(); }, [&] { x.reset(); }))
        return false;
      if (!TestHelpers::pacedPump(
              5000, [&mgr, before] { return mgr.implementationCount() <= before; }, update, 2))
        return false;
    }
    return true;
  }

} // namespace

TEST_SUITE("music") {

  TEST_CASE("scale concurrency: a release during an in-flight delete job is reclaimed (#1566)") {
    REQUIRE(settle());
    CHECK(reclaimsDuringInFlightDelete<YSE::scale>(YSE::SCALE::Manager()));
  }

  TEST_CASE("motif concurrency: a release during an in-flight delete job is reclaimed (#1566)") {
    REQUIRE(settle());
    CHECK(reclaimsDuringInFlightDelete<YSE::motif>(YSE::MOTIF::Manager()));
  }

  TEST_CASE("scale and motif: the update allocates nothing and frees nothing (#1566)") {
    REQUIRE(settle());
    const std::size_t scalesBefore = scales();
    const std::size_t motifsBefore = motifs();

    auto s = makeScale();
    auto m = makeMotif();
    m->setFirstPitch(*s);
    int allocations = 0;
    const auto probedTick = [&allocations] {
      {
        TestHelpers::ProbeScope probe;
        tick();
      }
      allocations += TestHelpers::g_alloc_count.load();
    };

    probedTick(); // takes in both
    for (int i = 0; i < 100; ++i) { // far more than either had room for
      s->add(0.5f * static_cast<float>(i), 0.f);
      m->add(YSE::MUSIC::pNote(static_cast<float>(i), 60.f, 1.f, 0.1f));
    }
    m->transpose(1.f);
    probedTick();
    s->remove(60.f);
    m->clear();
    probedTick();

    // With the pool parked, whatever is freed is freed by the update.
    TestHelpers::PoolBlocker blocker;
    REQUIRE(blocker.Park());
    m.reset();
    s.reset();
    for (int i = 0; i < 5; ++i)
      probedTick();
    CHECK(allocations == 0);
    CHECK(scales() == scalesBefore + 1);
    CHECK(motifs() == motifsBefore + 1);
    blocker.Unpark();

    REQUIRE(settle());
    CHECK(scales() == scalesBefore);
    CHECK(motifs() == motifsBefore);
  }

  TEST_CASE("player: keeps the scale it uses, and no other one (#1566)") {
    YSE::synth instrument;
    auto pl = std::make_unique<YSE::player>();
    pl->create(instrument);
    REQUIRE(settle());
    const std::size_t before = scales();
    auto a = makeScale();
    auto b = makeScale();

    SUBCASE("replaced at once") {
      pl->setScale(*a);
      a.reset();
      REQUIRE(settle());
      CHECK(scales() == before + 2); // a and b

      pl->setScale(*b);
      REQUIRE(settle());
      CHECK(scales() == before + 1);
      pl->setScale(*b); // the same one again
      b.reset();
      REQUIRE(settle());
      CHECK(scales() == before + 1);
    }

    SUBCASE("replaced by a fade") {
      pl->setScale(*a);
      pl->setScale(*b, 100.f * TICK);
      a.reset();
      b.reset();
      REQUIRE(settle()); // 8 ticks
      CHECK(scales() == before + 2); // both in use

      for (int i = 0; i < 100; ++i)
        tick();
      REQUIRE(settle());
      CHECK(scales() == before + 1);
    }

    SUBCASE("replaced during a fade") {
      pl->setScale(*a);
      pl->setScale(*b, 1000.f * TICK);
      b.reset();
      auto c = makeScale();
      pl->setScale(*c, 1000.f * TICK); // a goes on, b is out
      REQUIRE(settle());
      CHECK(scales() == before + 2);

      pl->setScale(*c); // and now a too
      a.reset();
      c.reset();
      REQUIRE(settle());
      CHECK(scales() == before + 1);
    }

    SUBCASE("given to a player that goes before it reads its messages") {
      pl->setScale(*a);
      pl->setScale(*b, 1.f);
      a.reset();
      b.reset();
    }

    pl.reset();
    REQUIRE(settle());
    CHECK(scales() == before);
  }

  TEST_CASE("player: keeps the motifs it has, with their first-pitch scale (#1566)") {
    YSE::synth instrument;
    auto pl = std::make_unique<YSE::player>();
    pl->create(instrument);
    REQUIRE(settle());
    const std::size_t scalesBefore = scales();
    const std::size_t motifsBefore = motifs();
    auto s = makeScale();
    auto m = makeMotif();
    m->setFirstPitch(*s);

    SUBCASE("until the player goes") {
      pl->addMotif(*m);
      s.reset();
      m.reset();
      REQUIRE(settle());
      CHECK(scales() == scalesBefore + 1);
      CHECK(motifs() == motifsBefore + 1);
    }

    SUBCASE("until the player lets go of it") {
      pl->addMotif(*m);
      REQUIRE(settle());
      pl->removeMotif(*m);
      s.reset();
      m.reset();
      REQUIRE(settle());
      CHECK(scales() == scalesBefore);
      CHECK(motifs() == motifsBefore);
    }

    SUBCASE("until the motif gets another scale") {
      pl->addMotif(*m);
      s.reset();
      REQUIRE(settle());
      CHECK(scales() == scalesBefore + 1);
      s = makeScale();
      m->setFirstPitch(*s);
      m.reset();
      REQUIRE(settle());
      CHECK(scales() == scalesBefore + 1); // the new one
      s.reset();
      REQUIRE(settle());
      CHECK(scales() == scalesBefore + 1);
    }

    SUBCASE("not one that the player has no room for") {
      std::vector<std::unique_ptr<YSE::motif>> many;
      for (UInt i = 0; i < YSE::PLAYER::MAX_MOTIFS; ++i) {
        many.push_back(makeMotif());
        pl->addMotif(*many.back());
      }
      pl->addMotif(*m);
      s.reset();
      m.reset();
      REQUIRE(settle());
      CHECK(motifs() == motifsBefore + YSE::PLAYER::MAX_MOTIFS);
      many.clear();
      REQUIRE(settle());
      CHECK(motifs() == motifsBefore + YSE::PLAYER::MAX_MOTIFS);
    }

    SUBCASE("given to a player that goes before it reads its messages") {
      pl->addMotif(*m);
      s.reset();
      m.reset();
    }

    pl.reset();
    REQUIRE(settle());
    CHECK(scales() == scalesBefore);
    CHECK(motifs() == motifsBefore);
  }

} // TEST_SUITE("music")
