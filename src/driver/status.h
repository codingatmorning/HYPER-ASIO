// What the running driver is doing right now, visible to the control panel in another process.
#pragma once

#include <cstdint>
#include <optional>

namespace hyperasio {

// Shared between 32-bit and 64-bit programs, hence the fixed layout.
struct LiveStatus {
    char program[64];
    char device[160];
    double rate;
    double lead;  // samples
    std::uint64_t blocks;
    std::uint64_t late;
    std::uint64_t beat;  // system uptime of the last update, ms
    std::uint32_t process;
    std::uint32_t blockFrames;
    std::uint32_t inputLatency;  // samples
    std::uint32_t outputLatency;
    std::uint32_t settingsPending;  // settings were changed, but the program has not restarted its audio
    std::uint32_t reserved;
};
static_assert(sizeof(LiveStatus) == 288 && sizeof(LiveStatus) % 8 == 0);

// Fills in `program`, `process` and `beat`. Not for the audio thread.
void publishStatus(LiveStatus status);
void withdrawStatus();

// Empty unless a driver published something within the last second.
std::optional<LiveStatus> readStatus();

}  // namespace hyperasio
