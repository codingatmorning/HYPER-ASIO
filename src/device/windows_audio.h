// Devices as Windows itself presents them, and streams that go through its audio service (WASAPI).
// Slower than the direct path by a few milliseconds, but there for every device that Windows can use.
#pragma once

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
// clang-format off
#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
// clang-format on

#include <memory>
#include <string>
#include <vector>

#include "device/com_ptr.h"
#include "device/line.h"

namespace hyperasio {

struct Endpoint {
    std::wstring id;
    std::string name;  // as in the Windows sound settings
    bool render = false;
    bool isDefault = false;
    std::uint32_t channels = 0;
    double rate = 0;
    // Paths of the kernel-streaming filters behind it, nearest first. Empty if Windows does not tell.
    std::vector<std::wstring> filters;
};

// What this backend needs from Windows, apart from the COM interfaces of the stream.
class AudioSystem {
public:
    virtual ~AudioSystem() = default;
    virtual std::vector<Endpoint> endpoints() = 0;  // those that are plugged in and enabled
    virtual HRESULT activate(const std::wstring& id, REFIID iid, void** client) = 0;
};
AudioSystem& systemAudio();

// Keeps COM available to every thread of the process, whatever the host has done about it. Unlike
// CoInitializeEx this may end on another thread than it began, as hosts do with their drivers.
class ComScope {
public:
    ComScope();
    ~ComScope();
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

private:
    void* cookie_ = nullptr;
};

// `format` and `channels` are what the driver sees. They need not be what the device uses. Without
// `exclusive` only the Windows mixer is used.
std::unique_ptr<Line> createWindowsLine(AudioSystem& system, const Endpoint& endpoint, SampleFormat format, std::uint32_t channels,
                                        bool exclusive);

// The part of a device's text that the ANSI world of ASIO can show.
std::string narrow(const wchar_t* text);

}  // namespace hyperasio

#endif
