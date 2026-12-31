// What the engine costs and what this machine can sustain, using the real-time simulated device.
//   latency_bench [seconds per configuration]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "driver/driver.h"
#include "host.h"

using namespace hyperasio;
using namespace hyperasio::asio;
using hyperasio::test::Host;

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? std::atof(argv[1]) : 2.0;
    std::puts("  block    rate  adapt |  lead   round trip        | in->out committed | late blocks");
    std::puts("  smp      Hz          |  smp    smp       us      | mean us   max us  |");
    for (const bool adaptive : {false, true})
        for (const double rate : {48000.0, 96000.0, 192000.0, 384000.0})
            for (const Long block : {1, 16}) {
                if (block > 1 && rate != 48000) continue;
                Settings s;
                s.backend = "sim";
                s.adaptive = adaptive;
                IASIO* d = new Driver(s, &createDevice);
                if (!d->init(nullptr)) return 1;
                d->setSampleRate(rate);
                Host h;
                if (!h.create(d, block, {0, 1}, {0, 1}) || d->start() != ASE_OK) return 1;
                std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
                d->stop();
                const HyperStats st = h.stats();
                const auto trip = static_cast<double>(h.roundTrip.load());
                std::printf("  %-5d %6.0f  %-5s | %5.2f   %-5.0f %8.1f     | %6.3f  %8.1f  | %.3f %%\n", static_cast<int>(block), rate,
                            adaptive ? "yes" : "no", st.leadSamples, trip, trip * 1e6 / rate, st.meanProcessMicros, st.maxProcessMicros,
                            100.0 * static_cast<double>(st.lateBlocks) / static_cast<double>(st.blocks ? st.blocks : 1));
                d->disposeBuffers();
                d->Release();
            }
    return 0;
}
