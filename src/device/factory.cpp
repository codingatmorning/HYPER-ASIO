#include "device/factory.h"

namespace hyperasio {

std::unique_ptr<Device> createDevice(const Settings& settings, std::string& error) {
    if (settings.backend == "sim") return createSimDevice();
#if defined(_WIN32)
    if (settings.backend == "wavert") return createWaveRtDevice(settings, error);
#endif
    error = "Unknown backend \"" + settings.backend + "\"";
    return nullptr;
}

}  // namespace hyperasio
