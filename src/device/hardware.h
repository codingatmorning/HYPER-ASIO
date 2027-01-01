// Chooses between the two ways to reach real devices, and pairs an input with an output.
//
// Direct access has the lowest latency but needs hardware that can share its buffer and is not in
// use. Windows' audio service reaches everything else. Left to itself, the driver takes the devices
// that are the default in Windows, directly if it can.
#pragma once

#if defined(_WIN32)

#include <memory>
#include <string>
#include <vector>

#include "device/ks_transport.h"
#include "device/windows_audio.h"
#include "driver/settings.h"

namespace hyperasio {

// Either way may be null: it is then left out.
std::unique_ptr<Device> createHardwareDevice(ks::Transport* direct, AudioSystem* windows, const Settings& settings, std::string& error);
std::vector<DeviceDescription> listHardware(ks::Transport* direct, AudioSystem* windows);
std::string describeHardware(ks::Transport* direct, AudioSystem* windows);

}  // namespace hyperasio

#endif
