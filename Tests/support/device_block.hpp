// Updates and blocks as an engine with a device has them, in an offline session. A device never
// waits for the background pool, and renderOffline() does (issues #1680, #1683, #1684), so a test
// that parks the pool (support/pool_blocker.hpp) and renders has to do it with this: with
// renderOffline() it hangs.

#ifndef YSE_TESTS_SUPPORT_DEVICE_BLOCK_HPP
#define YSE_TESTS_SUPPORT_DEVICE_BLOCK_HPP

#include "patcher/time/TimerThread.h"

namespace TestHelpers {

  // System::update() and one block, `blocks` times.
  void renderAsDevice(int blocks = 1);

  // While one exists in an offline session, .metro and the like tick on the timer
  // thread and in real time, as they do with a device. Without it they tick in
  // renderOffline(), by what it renders (issue #1685).
  struct DeviceTime {
    const bool wasOffline = YSE::PATCHER::TimerThread().StopOffline();
    DeviceTime() = default;
    ~DeviceTime() {
      if (wasOffline) YSE::PATCHER::TimerThread().StartOffline();
    }
    DeviceTime(const DeviceTime&) = delete;
    DeviceTime& operator=(const DeviceTime&) = delete;
    DeviceTime(DeviceTime&&) = delete;
    DeviceTime& operator=(DeviceTime&&) = delete;
  };

} // namespace TestHelpers

#endif // YSE_TESTS_SUPPORT_DEVICE_BLOCK_HPP
