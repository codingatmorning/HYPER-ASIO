// Audio hardware opened directly through kernel streaming.
#pragma once

#if defined(_WIN32)

#include <memory>
#include <string>
#include <vector>

#include "device/ks.h"
#include "device/line.h"

namespace hyperasio {

namespace ks {
Transport& systemTransport();
}

class FilterHandle;

// A filter whose DMA buffer can be mapped into this process.
struct DirectDevice {
    std::string name;  // unique
    std::wstring path;
    std::wstring hardware;  // filters of one piece of hardware share it, and its clock
    std::uint32_t inputs = 0, outputs = 0;
    std::shared_ptr<FilterHandle> filter;
};

// With `log`, also describes every audio filter and why it can or cannot be used.
std::vector<DirectDevice> directDevices(ks::Transport& transport, std::string* log = nullptr);

// Null if the device has no usable format in that direction, or if `onlyIfFree` and something else
// is using it right now.
std::unique_ptr<Line> createDirectLine(ks::Transport& transport, const DirectDevice& device, bool render, double rate, bool onlyIfFree);

}  // namespace hyperasio

#endif
