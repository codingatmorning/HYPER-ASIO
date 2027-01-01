#include "device/factory.h"

#if defined(_WIN32)
#  include "device/hardware.h"
#endif

namespace hyperasio {

std::unique_ptr<Device> createDevice(const Settings& settings, std::string& error) {
    if (settings.backend == "sim") return createSimDevice();
#if defined(_WIN32)
    const bool any = settings.backend == "auto", direct = any || settings.backend == "wavert", windows = any || settings.backend == "windows";
    if (direct || windows)
        return createHardwareDevice(direct ? &ks::systemTransport() : nullptr, windows ? &systemAudio() : nullptr, settings, error);
#endif
    error = "Unknown backend \"" + settings.backend + "\"";
    return nullptr;
}

#if defined(_WIN32)
std::vector<DeviceDescription> listDevices() { return listHardware(&ks::systemTransport(), &systemAudio()); }
std::string deviceReport() { return describeHardware(&ks::systemTransport(), &systemAudio()); }
#endif

}  // namespace hyperasio
