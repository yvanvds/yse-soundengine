#include "whiteSource.hpp"
#include "../../utils/misc.hpp"

namespace YSE {
  namespace DSP {
    namespace detail {

      std::uint32_t NewWhiteSeed() {
        return static_cast<std::uint32_t>(RANDOM::Next() >> 32);
      }

    } // namespace detail
  } // namespace DSP
} // namespace YSE
