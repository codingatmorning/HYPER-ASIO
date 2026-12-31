// The simulated controller running in real time on its own core, with its output looped back to its
// input. For testing hosts, the driver and the achievable latency of a machine without hardware.
#include <atomic>
#include <bit>
#include <thread>

#include "device/factory.h"
#include "device/sim_dma.h"
#include "platform/realtime.h"

namespace hyperasio {

namespace {

class SimDevice final : public Device {
public:
    SimDevice() {
        TickClock::calibrate();
        caps_.name = "Simulated loopback";
        caps_.inputs = caps_.outputs = 2;
    }
    ~SimDevice() override { stop(); }

    const DeviceCaps& caps() const override { return caps_; }
    bool supportsRate(double rate) override { return rate >= 8000 && rate <= 768000; }

    bool open(double rate, bool useInput, bool useOutput, std::uint32_t minRingFrames, std::string&) override {
        close();
        rate_ = rate;
        SimConfig c;
        c.inputs = useInput ? caps_.inputs : 0;
        c.outputs = useOutput ? caps_.outputs : 0;
        c.ringFrames = std::bit_ceil(minRingFrames);
        dma_.configure(c);
        return true;
    }
    void close() override { stop(); }

    bool start(std::string&) override {
        stop();
        run_ = true;
        dma_.start(TickClock::now(), TickClock::ticksPerSecond() / rate_);
        thread_ = std::thread([this] {
            // The engine takes the last core, so the "hardware" gets the one before it.
            const int cores = static_cast<int>(rt::coreCount());
            rt::RealtimeScope scope({cores > 2 ? cores - 2 : -1, false});
            while (run_.load(std::memory_order_relaxed)) dma_.advanceTo(TickClock::now());
        });
        return true;
    }

    void stop() override {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }

    const DmaStream& input() const override { return dma_.input(); }
    const DmaStream& output() const override { return dma_.output(); }

private:
    DeviceCaps caps_;
    SimDma dma_;
    double rate_ = 48000;
    std::atomic<bool> run_{false};
    std::thread thread_;
};

}  // namespace

std::unique_ptr<Device> createSimDevice() { return std::make_unique<SimDevice>(); }

}  // namespace hyperasio
