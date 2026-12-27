#pragma once
// A patcher in the middle of a render run, for the cases that call Calculate
// themselves to stand for the audio thread.
//
// A patcher that nothing renders delivers what the host sends at once, on the
// thread that sends it (issue #1573). A bare patcherImplementation is such a
// patcher, also between two calls to its Calculate. So a case that wants a
// message to wait for the block, and to be handled inside it, needs one that a
// sound has mounted and has started to play. This is that: from here on
// PassBang, PassData and a live SetParams wait for the next Calculate.
//
// The block that starts the run is rendered while the patch is still empty, so a
// case does not notice it.

#include <doctest/doctest.h>

#include "patcher/patcherImplementation.h"

namespace TestHelpers {

  class RenderedPatcher : public YSE::PATCHER::patcherImplementation {
  public:
    explicit RenderedPatcher(int mainOutputs) : patcherImplementation(mainOutputs, nullptr) {
      REQUIRE(Mount());
      Calculate(YSE::T_DSP);
    }
  };

} // namespace TestHelpers
