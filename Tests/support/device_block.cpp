// See device_block.hpp. In a file of its own because the device manager's header needs the define
// of the backend, which Tests/CMakeLists.txt gives to this one.

#include "support/device_block.hpp"

#include "yse.hpp"
#include "headers/constants.hpp"
#if YSE_ANDROID
#include "device/androidDeviceManager.h"
#else
#include "device/portaudioDeviceManager.h"
#endif

void TestHelpers::renderAsDevice(int blocks) {
  auto& device = YSE::DEVICE::Manager();
  for (int i = 0; i < blocks; ++i) {
    YSE::System().update();
    if (device.doOnCallback(YSE::STANDARD_BUFFERSIZE)) device.renderOneBlock();
  }
}
