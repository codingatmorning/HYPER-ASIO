// What the engine needs to know about audio hardware: a cyclic DMA buffer per direction and a way
// to see where the hardware is inside it. Nothing else crosses this boundary on the real-time path,
// so there is no virtual call, copy or system call between the engine and the DMA memory.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/cpu.h"

namespace hyperasio {

enum class SampleFormat { Int16, Int24, Int32, Float32 };

constexpr std::uint32_t bytesPerSample(SampleFormat f) {
    return f == SampleFormat::Int16 ? 2u : f == SampleFormat::Int24 ? 3u : 4u;
}

// Byte position of the hardware. Either a register mapped into user memory (a plain load) or, for
// hardware without one, a function (a system call of one to two microseconds).
struct PositionSource {
    using PollFn = std::uint64_t (*)(void* ctx);

    const volatile void* reg = nullptr;
    bool reg64 = false;
    PollFn poll = nullptr;
    void* ctx = nullptr;

    HYPER_INLINE std::uint64_t read() const {
        if (reg) [[likely]] {
            if constexpr (sizeof(void*) == 8) {
                if (reg64) return loadHardwareRegister<std::uint64_t>(reg);
            }
            return loadHardwareRegister<std::uint32_t>(reg);
        }
        return poll(ctx);
    }
};

struct DmaStream {
    std::byte* ring = nullptr;
    std::uint32_t ringFrames = 0;
    std::uint32_t channels = 0;
    std::uint32_t frameBytes = 0;
    SampleFormat format = SampleFormat::Int32;
    PositionSource position;

    // Size of the hardware FIFO. The position counts frames on the converter side of it, so render
    // frames up to position + FIFO may already have been fetched from the ring, and capture frames
    // after position - FIFO may not have been written to it yet.
    std::uint32_t fifoFrames = 0;
    // Frames per position update, if the driver tells. Larger steps are also detected at run time.
    std::uint32_t registerStep = 1;
    // Fixed converter/bus delay. Software cannot shorten it; it is only reported to the host.
    std::uint32_t converterFrames = 0;
    // How far the position may be off for a while, if it is not read from hardware but estimated.
    std::uint32_t wanderFrames = 0;

    explicit operator bool() const { return ring != nullptr; }
};

struct DeviceCaps {
    std::string name;
    std::uint32_t inputs = 0;
    std::uint32_t outputs = 0;
    SampleFormat inputFormat = SampleFormat::Int32;
    SampleFormat outputFormat = SampleFormat::Int32;
};

class Device {
public:
    virtual ~Device() = default;

    virtual const DeviceCaps& caps() const = 0;
    virtual bool supportsRate(double rate) = 0;

    // Opens the requested directions. `minRingFrames` sizes the cyclic buffer; it has no influence
    // on latency, which only depends on how closely the engine follows the hardware cursor.
    virtual bool open(double rate, bool useInput, bool useOutput, std::uint32_t minRingFrames, std::string& error) = 0;
    virtual void close() = 0;

    virtual bool start(std::string& error) = 0;
    virtual void stop() = 0;

    virtual const DmaStream& input() const = 0;   // valid after open()
    virtual const DmaStream& output() const = 0;  // valid after open()
};

struct DeviceDescription {
    std::string id;
    std::string name;
    std::uint32_t inputs = 0;
    std::uint32_t outputs = 0;
    bool automaticInput = false;  // what the driver takes if the user leaves the choice to it
    bool automaticOutput = false;

    bool operator==(const DeviceDescription&) const = default;
};

}  // namespace hyperasio
