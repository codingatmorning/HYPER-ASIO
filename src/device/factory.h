#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core/device.h"
#include "driver/settings.h"

namespace hyperasio {

// Null, with a readable reason in `error`, if the configured hardware is not available. There is no
// silent fallback to the simulated device: a driver that seems to work but plays nothing is worse.
std::unique_ptr<Device> createDevice(const Settings& settings, std::string& error);

std::unique_ptr<Device> createSimDevice();

#if defined(_WIN32)
std::unique_ptr<Device> createWaveRtDevice(const Settings& settings, std::string& error);
std::vector<DeviceDescription> listWaveRtDevices();
#endif

}  // namespace hyperasio
