// Sample format and channel count conversion for devices whose buffers belong to Windows.
#pragma once

#include <cstddef>
#include <cstdint>

#include "core/device.h"

namespace hyperasio {

// Channels that only one side has are dropped or filled with silence.
void convertFrames(std::byte* dst, SampleFormat dstFormat, std::uint32_t dstChannels, const std::byte* src, SampleFormat srcFormat,
                   std::uint32_t srcChannels, std::size_t frames);

}  // namespace hyperasio
