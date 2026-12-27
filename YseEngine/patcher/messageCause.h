#pragma once
#include <cstdint>

namespace YSE {
  namespace PATCHER {

    /** @brief What a message in a patcher comes from, for work that is finished
     *         later: the result carries on what the message began. */
    struct messageCause {
      /** @brief 0, or in a synth voice how often a message that was passed on to
       *         the voices went round (issue #1480). */
      int depth = 0;
      /** @brief The host's message to a patcher that has synth voices. The
       *         patcher and every voice give the same one the same number, and a
       *         later one a higher number. 0 for anything else. */
      std::uint64_t message = 0;
    };

  } // namespace PATCHER
} // namespace YSE
