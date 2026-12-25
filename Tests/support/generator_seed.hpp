#pragma once

#include <cstdint>
#include "dsp/generators/whiteSource.hpp"
#include "utils/misc.hpp"

namespace TestHelpers {

  /** The seed the next random DSP generator built on this thread will take
      (issue #1493). A generator picks its seed when it is built, so a test
      that compares a patcher object with a reference DSP class calls this
      right before it builds the object, and seeds the reference with it. */
  inline std::uint32_t nextGeneratorSeed() {
    constexpr unsigned int ENGINE_SEED = 1493;
    YSE::RandomSeed(ENGINE_SEED);
    const std::uint32_t seed = YSE::DSP::detail::NewWhiteSeed();
    YSE::RandomSeed(ENGINE_SEED);
    return seed;
  }

} // namespace TestHelpers
