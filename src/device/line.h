// One direction of a device, however it is reached. A device pairs an input line and an output line,
// which need not be the same kind or even belong to the same hardware.
#pragma once

#include <cstdint>
#include <string>

#include "core/device.h"

namespace hyperasio {

class Line {
public:
    virtual ~Line() = default;

    virtual const std::string& name() const = 0;
    virtual std::uint32_t channels() const = 0;
    virtual SampleFormat format() const = 0;
    virtual bool accepts(double rate) = 0;

    virtual bool open(double rate, std::uint32_t minRingFrames, std::string& error) = 0;
    virtual void close() = 0;
    // Starting is split so that two lines begin almost together: everything slow, the start itself,
    // and then the wait until the position can be relied on.
    virtual bool prepare(std::string& error) = 0;
    virtual bool run(std::string& error) = 0;
    virtual bool settle(std::string& error) = 0;
    virtual void stop() = 0;

    virtual const DmaStream& stream() const = 0;  // valid after open()
};

}  // namespace hyperasio
