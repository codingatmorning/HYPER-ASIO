// HYPER-ASIO extensions, reached through the standard IASIO::future() entry point.
//
// ASIO's bufferSize is an integer, so "0.1 samples" cannot be expressed through createBuffers().
// What can be fractional is the *lead*: how long before the hardware fetches a sample the driver
// still accepts it. These selectors expose that value. Hosts that do not know them lose nothing.
#pragma once

#include "hyperasio/asio_abi.h"

namespace hyperasio::asio {

enum : Long {
    kHyperSetLeadSamples = 0x48590001,  // opt: const double*, takes effect at the next start()
    kHyperGetLeadSamples = 0x48590002,  // opt: double*, the lead in use right now
    kHyperGetStats = 0x48590003,        // opt: HyperStats* with structSize filled in
};

struct HyperStats {
    std::uint32_t structSize;
    std::uint32_t running;
    std::uint64_t blocks;           // bufferSwitch calls so far
    std::uint64_t lateBlocks;       // blocks committed after the hardware fetched them
    std::uint64_t slips;            // frames inserted or dropped to keep the lead
    std::uint64_t resyncs;          // stalls too long to catch up with
    double leadSamples;             // current lead, in fractional samples
    double outputDistanceSamples;   // callback to hardware fetch, including FIFO allowance
    double meanProcessMicros;       // input available -> output committed, smoothed
    double maxProcessMicros;
    double sampleRate;              // as measured against the CPU clock
};

}  // namespace hyperasio::asio
