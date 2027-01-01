// Kernel-streaming declarations and the seam between the WaveRT backend and the kernel.
//
// MinGW's ksmedia.h predates WaveRT, so the few structures needed are declared here under their own
// names. Layouts follow Microsoft's KSRTAUDIO_* documentation.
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
#include <winioctl.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
// clang-format on

#include <string>
#include <vector>

namespace hyperasio::ks {

enum RtAudioProperty : ULONG {
    kRtAudioBuffer = 1,
    kRtAudioHwLatency = 2,
    kRtAudioPositionRegister = 3,
};

struct RtBufferRequest {
    KSPROPERTY property;
    void* baseAddress;
    ULONG requestedSize;
};

struct RtBuffer {
    void* address;
    ULONG actualSize;
    BOOL callMemoryBarrier;  // the mapping is write-combined; the engine fences every block anyway
};

struct RtHwLatency {
    ULONG fifoSize;      // bytes
    ULONG chipsetDelay;  // 100 ns
    ULONG codecDelay;    // 100 ns
};

struct RtRegisterRequest {
    KSPROPERTY property;
    void* baseAddress;
};

struct RtRegister {
    void* address;
    ULONG width;  // bits
    ULONGLONG numerator;
    ULONGLONG denominator;
    ULONG accuracy;  // bytes between updates, for a position register
};

static_assert(sizeof(RtBufferRequest) == sizeof(KSPROPERTY) + 2 * sizeof(void*));
static_assert(sizeof(RtBuffer) == sizeof(void*) + 8);
static_assert(sizeof(RtHwLatency) == 12);
static_assert(offsetof(RtRegister, numerator) == 16 || sizeof(void*) == 4);

struct Filter {
    std::wstring path;
    std::wstring deviceInstance;  // filters of one piece of hardware share it, and its clock
    std::string name;
    bool realtime = true;  // registered as real-time capable, which not every driver bothers to do
};

// Everything the backend asks of the kernel. Errors are Win32 codes.
class Transport {
public:
    virtual ~Transport() = default;
    virtual std::vector<Filter> filters() = 0;  // all audio filters present in the system
    virtual HANDLE openFilter(const std::wstring& path, DWORD& error) = 0;
    virtual DWORD createPin(HANDLE filter, KSPIN_CONNECT* connect, HANDLE& pin) = 0;
    virtual DWORD property(HANDLE object, const void* request, ULONG requestSize, void* value, ULONG valueSize,
                           ULONG* returned) = 0;
    virtual void close(HANDLE object) = 0;
};

}  // namespace hyperasio::ks

#endif
