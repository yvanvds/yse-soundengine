// What still has a patcher in it when the process exits (issue #1578).
//
// The static destructor of SYNTH::Manager() frees a synth that was destroyed
// just before System::close(), with the patches of its voices. A host can keep a
// patcher in a static of its own as well. Both go after every function-local
// singleton that was made later, so nothing that a patcher object needs in its
// destructor may be destroyed by then.
//
// The one case only sets that up. What it tests happens after main(), where a
// crash fails the ctest entry (yse_tests_exitorder). It has a process of its own
// because the order in which the singletons are made is the point.

#include <doctest/doctest.h>

#include <cstddef>
#include <memory>
#include <string>

#include "yse.hpp"
#include "patcher/pHandle.hpp"
#include "patcher/pRegistry.h"
#include "patcher/patcherImplementation.h"
#include "support/timer_pacing.hpp"
#include "synth/patcherVoice.hpp"
#include "synth/synthManager.h"

TEST_SUITE("exitorder") {

  TEST_CASE("exitorder: patches that go after main() find what their objects need (#1578)") {
    using YSE::PATCHER::patcherImplementation;

    YSE::System().close();
    REQUIRE(YSE::System().initOffline());

    // Before anything that a patcher object makes, so destroyed after it.
    REQUIRE(YSE::SYNTH::Manager().implementationCount() == 0);
    static YSE::patcher patch;
    patch.create(1);

    // One of every type, so that a new object is tested here too.
    for (const std::string& type : YSE::PATCHER::Register().AllNames()) {
      CAPTURE(type);
      CHECK(patch.CreateObject(type) != nullptr);
    }
    // These have more to give back when they have a name.
    CHECK(patch.CreateObject("~buffer", "exit") != nullptr);
    CHECK(patch.CreateObject("~polybuffer", "exits") != nullptr);

    const std::size_t patchers = patcherImplementation::LiveCount();
    auto synth = std::make_unique<YSE::synth>();
    {
      YSE::SYNTH::patcherVoice voice(patch);
      synth->create().addVoices(voice, 2);
      YSE::sound sound;
      sound.create(*synth);
      REQUIRE(TestHelpers::pacedPump(
          2000, [&] { return synth->getNumVoices() == 2; },
          [] {
            YSE::System().update();
            YSE::System().renderOffline(1);
          },
          2));
    }
    synth.reset();
    YSE::System().close();

    // Still there, or the exit has nothing to free and this tests nothing.
    CHECK(YSE::SYNTH::Manager().implementationCount() == 1);
    CHECK(patcherImplementation::LiveCount() >= patchers + 2);
  }

} // TEST_SUITE("exitorder")
