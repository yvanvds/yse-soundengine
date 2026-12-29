#include "whiteSource.hpp"
#include "../../utils/misc.hpp"

namespace YSE {
  namespace DSP {
    namespace detail {

      std::uint32_t NewWhiteSeed() {
        return static_cast<std::uint32_t>(RANDOM::Next() >> 32);
      }

      std::uint32_t CloneSeed(std::uint32_t parent, std::uint32_t index) {
        return static_cast<std::uint32_t>(RANDOM::Mix((static_cast<U64>(parent) << 32) | index) >>
                                          32);
      }

    } // namespace detail
  } // namespace DSP
} // namespace YSE
