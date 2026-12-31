// The control panel window.
#pragma once

#if defined(_WIN32)

#include <vector>

#include "core/device.h"
#include "driver/driver.h"

namespace hyperasio::panel {

inline constexpr wchar_t kWindowClass[] = L"HyperAsioPanel";

// Where the panel gets its devices from; tests supply their own.
struct Hardware {
    std::vector<DeviceDescription> (*list)();
    Driver::DeviceFactory create;
};

// Shows the window and returns when it is closed.
int run(HINSTANCE instance, const Hardware& hardware);

}  // namespace hyperasio::panel

#endif
