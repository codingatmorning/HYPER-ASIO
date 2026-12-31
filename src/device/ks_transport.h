#pragma once

#if defined(_WIN32)

#include <memory>

#include "core/device.h"
#include "device/ks.h"
#include "driver/settings.h"

namespace hyperasio {

namespace ks {
Transport& systemTransport();
}

std::unique_ptr<Device> createWaveRtDevice(ks::Transport& transport, const Settings& settings, std::string& error);
std::vector<DeviceDescription> listWaveRtDevices(ks::Transport& transport);

}  // namespace hyperasio

#endif
