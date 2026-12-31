// Binary interface of an ASIO 2.x driver, declared independently of the Steinberg SDK.
//
// Only the ABI is described here (constants, struct layouts and the vtable order that every ASIO
// host relies on). The static_asserts at the bottom pin the layouts, so a compiler or flag that
// would break compatibility with real hosts fails the build instead of corrupting a stream.
//
// "ASIO" is a trademark of Steinberg Media Technologies GmbH.
#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <unknwn.h>
#  define HYPER_ASIO_CALLBACK __cdecl
#else
// Enough of COM to build and test the driver object on non-Windows machines.
#  include <cstring>
using HRESULT = std::int32_t;
using ULONG = std::uint32_t;
struct GUID {
    std::uint32_t Data1;
    std::uint16_t Data2, Data3;
    std::uint8_t Data4[8];
};
using REFIID = const GUID&;
inline bool operator==(const GUID& a, const GUID& b) { return std::memcmp(&a, &b, sizeof a) == 0; }
#  define STDMETHODCALLTYPE
#  define S_OK HRESULT(0)
#  define E_NOINTERFACE HRESULT(0x80004002)
#  define E_POINTER HRESULT(0x80004003)
struct IUnknown {
    virtual HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) = 0;
    virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
    virtual ULONG STDMETHODCALLTYPE Release() = 0;
};
inline constexpr GUID IID_IUnknown{0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
#  define HYPER_ASIO_CALLBACK
#endif

namespace hyperasio::asio {

// The ABI is specified in terms of the 32-bit Windows `long`.
#if defined(_WIN32)
using Long = long;
using ULong = unsigned long;
#else
using Long = std::int32_t;
using ULong = std::uint32_t;
#endif

using Bool = Long;
using SampleRate = double;
using Error = Long;
using SampleType = Long;

inline constexpr Bool False = 0;
inline constexpr Bool True = 1;

enum : Error {
    ASE_OK = 0,
    ASE_SUCCESS = 0x3f4847a0,  // the "yes" answer of future()
    ASE_NotPresent = -1000,
    ASE_HWMalfunction = -999,
    ASE_InvalidParameter = -998,
    ASE_InvalidMode = -997,
    ASE_SPNotAdvancing = -996,
    ASE_NoClock = -995,
    ASE_NoMemory = -994,
};

enum : SampleType {
    Int16LSB = 16,
    Int24LSB = 17,  // packed, 3 bytes
    Int32LSB = 18,
    Float32LSB = 19,
    Float64LSB = 20,
};

// Selectors of Callbacks::asioMessage (driver -> host).
enum : Long {
    kSelectorSupported = 1,
    kEngineVersion = 2,
    kResetRequest = 3,
    kBufferSizeChange = 4,
    kResyncRequest = 5,
    kLatenciesChanged = 6,
    kSupportsTimeInfo = 7,
    kSupportsTimeCode = 8,
    kOverload = 15,
};

// Selectors of IASIO::future (host -> driver).
enum : Long {
    kEnableTimeCodeRead = 1,
    kDisableTimeCodeRead = 2,
    kCanInputMonitor = 9,
    kCanTimeInfo = 10,
    kCanTimeCode = 11,
    kCanTransport = 12,
    kCanReportOverload = 0x24042012,
    kGetInternalBufferSamples = 0x25042012,
};

enum : ULong {
    kSystemTimeValid = 1,
    kSamplePositionValid = 1 << 1,
    kSampleRateValid = 1 << 2,
    kSpeedValid = 1 << 3,
    kSampleRateChanged = 1 << 4,
    kClockSourceChanged = 1 << 5,
};

#pragma pack(push, 4)

// 64-bit quantities travel as two 32-bit halves, high half first.
struct Int64 {
    ULong hi;
    ULong lo;
};
using Samples = Int64;
using TimeStamp = Int64;

struct TimeInfo {
    double speed;
    TimeStamp systemTime;  // ns, same origin as timeGetTime()
    Samples samplePosition;
    SampleRate sampleRate;
    ULong flags;
    char reserved[12];
};

struct TimeCode {
    double speed;
    Samples timeCodeSamples;
    ULong flags;
    char future[64];
};

struct Time {
    Long reserved[4];
    TimeInfo timeInfo;
    TimeCode timeCode;
};

struct Callbacks {
    void(HYPER_ASIO_CALLBACK* bufferSwitch)(Long doubleBufferIndex, Bool directProcess);
    void(HYPER_ASIO_CALLBACK* sampleRateDidChange)(SampleRate rate);
    Long(HYPER_ASIO_CALLBACK* asioMessage)(Long selector, Long value, void* message, double* opt);
    Time*(HYPER_ASIO_CALLBACK* bufferSwitchTimeInfo)(Time* params, Long doubleBufferIndex, Bool directProcess);
};

struct ClockSource {
    Long index;
    Long associatedChannel;
    Long associatedGroup;
    Bool isCurrentSource;
    char name[32];
};

struct ChannelInfo {
    Long channel;
    Bool isInput;
    Bool isActive;
    Long channelGroup;
    SampleType type;
    char name[32];
};

struct BufferInfo {
    Bool isInput;
    Long channelNum;
    void* buffers[2];
};

struct InternalBufferInfo {
    Long inputSamples;
    Long outputSamples;
};

#pragma pack(pop)

constexpr Int64 split64(std::uint64_t v) {
    return {static_cast<ULong>(v >> 32), static_cast<ULong>(v & 0xffffffffu)};
}
constexpr std::uint64_t join64(Int64 v) {
    return (static_cast<std::uint64_t>(v.hi) << 32) | static_cast<std::uint32_t>(v.lo);
}

// vtable order is the contract. There is deliberately no virtual destructor: it would add slots.
struct IASIO : public IUnknown {
    virtual Bool init(void* sysHandle) = 0;
    virtual void getDriverName(char* name) = 0;
    virtual Long getDriverVersion() = 0;
    virtual void getErrorMessage(char* string) = 0;
    virtual Error start() = 0;
    virtual Error stop() = 0;
    virtual Error getChannels(Long* numInputChannels, Long* numOutputChannels) = 0;
    virtual Error getLatencies(Long* inputLatency, Long* outputLatency) = 0;
    virtual Error getBufferSize(Long* minSize, Long* maxSize, Long* preferredSize, Long* granularity) = 0;
    virtual Error canSampleRate(SampleRate sampleRate) = 0;
    virtual Error getSampleRate(SampleRate* sampleRate) = 0;
    virtual Error setSampleRate(SampleRate sampleRate) = 0;
    virtual Error getClockSources(ClockSource* clocks, Long* numSources) = 0;
    virtual Error setClockSource(Long reference) = 0;
    virtual Error getSamplePosition(Samples* sPos, TimeStamp* tStamp) = 0;
    virtual Error getChannelInfo(ChannelInfo* info) = 0;
    virtual Error createBuffers(BufferInfo* bufferInfos, Long numChannels, Long bufferSize, Callbacks* callbacks) = 0;
    virtual Error disposeBuffers() = 0;
    virtual Error controlPanel() = 0;
    virtual Error future(Long selector, void* opt) = 0;
    virtual Error outputReady() = 0;

protected:
    ~IASIO() = default;
};

static_assert(sizeof(Long) == 4);
static_assert(sizeof(TimeInfo) == 48);
static_assert(offsetof(TimeInfo, samplePosition) == 16 && offsetof(TimeInfo, flags) == 32);
static_assert(sizeof(TimeCode) == 84);
static_assert(sizeof(Time) == 148 && offsetof(Time, timeInfo) == 16 && offsetof(Time, timeCode) == 64);
static_assert(sizeof(ClockSource) == 48);
static_assert(sizeof(ChannelInfo) == 52);
static_assert(offsetof(BufferInfo, buffers) == 8 && sizeof(BufferInfo) == 8 + 2 * sizeof(void*));
static_assert(sizeof(Callbacks) == 4 * sizeof(void*));

}  // namespace hyperasio::asio
