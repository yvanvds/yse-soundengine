// Updates and blocks as an engine with a device has them, in an offline session. A device never
// waits for the background pool, and renderOffline() does (issues #1680, #1683, #1684), so a test
// that parks the pool (support/pool_blocker.hpp) and renders has to do it with this: with
// renderOffline() it hangs.

#ifndef YSE_TESTS_SUPPORT_DEVICE_BLOCK_HPP
#define YSE_TESTS_SUPPORT_DEVICE_BLOCK_HPP

namespace TestHelpers {

  // System::update() and one block, `blocks` times.
  void renderAsDevice(int blocks = 1);

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_DEVICE_BLOCK_HPP
