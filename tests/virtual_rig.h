// Runs the production engine against the simulated controller on a virtual time line, so timing can
// be checked to a hundredth of a sample and every run is identical.
#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#include "core/engine.h"
#include "device/sim_dma.h"

namespace hyperasio::test {

struct ManualClock {
    inline static std::uint64_t tick = 0;
    inline static void (*onRead)() = nullptr;  // lets time pass while the engine waits
    static std::uint64_t now() {
        if (onRead) onRead();
        return tick;
    }
    static double ticksPerSecond() { return kTicksPerFrame * 48000.0; }
    static constexpr double kTicksPerFrame = 50000.0;
};

struct Fetch {
    std::uint64_t frame;
    std::int32_t value;  // first channel
    double time;         // exact fetch time, in frames since the hardware started
};

class Rig {
public:
    static constexpr double kFrame = ManualClock::kTicksPerFrame;

    SimDma dma;
    BasicEngine<ManualClock> engine;
    std::vector<Fetch> fetches;
    // Called for each block with (time in frames, sample position, inputs, outputs of channel 0).
    std::function<void(double, std::uint64_t, const std::int32_t*, std::int32_t*)> host;
    double callbackCost = 0.0;  // frames of CPU time spent in the callback

    Rig(const SimConfig& sim, EngineConfig cfg) : N(cfg.blockFrames) {
        ManualClock::tick = 1'000'000'000;
        dma.configure(sim);
        dma.onFetch(&Rig::onFetch, this);
        const std::uint32_t bytes = bytesPerSample(sim.format);
        setup(in_, inMem_, sim.inputs, bytes);
        setup(out_, outMem_, sim.outputs, bytes);
        cfg.rate = 48000.0;
        HostPort port{this, &Rig::process, &Rig::ns};
        engine.configure(cfg, port, dma.input(), in_.data(), sim.inputs, dma.output(), out_.data(), sim.outputs);
        dma.start(ManualClock::tick, kFrame);
        engine.begin();
    }

    double now() const { return static_cast<double>(ManualClock::tick - dma.startTick()) / kFrame; }

    void pass(double frames) {
        ManualClock::tick += static_cast<std::uint64_t>(frames * kFrame);
        dma.advanceTo(ManualClock::tick);
    }

    // Runs for `frames`, polling `pollsPerFrame` times per sample.
    void run(double frames, double pollsPerFrame = 100) {
        const double end = now() + frames;
        while (now() < end) {
            pass(1.0 / pollsPerFrame);
            engine.step();
        }
    }

    std::uint32_t N;

private:
    void setup(std::vector<ChannelSlot>& slots, std::vector<std::int32_t>& mem, std::uint32_t channels, std::uint32_t bytes) {
        slots.resize(channels);
        mem.assign(std::size_t{channels} * 2 * N + 1, 0);
        for (std::uint32_t c = 0; c < channels; ++c) {
            slots[c].byteOffset = c * bytes;
            for (int h = 0; h < 2; ++h) slots[c].half[h] = reinterpret_cast<std::byte*>(mem.data() + (c * 2 + h) * N);
        }
    }

    static std::uint64_t ns() { return static_cast<std::uint64_t>(static_cast<double>(ManualClock::tick) * 1e9 / ManualClock::ticksPerSecond()); }

    static void process(void* ctx, unsigned half, const BlockTime& t) {
        auto& r = *static_cast<Rig*>(ctx);
        const double at = r.now();
        if (r.callbackCost > 0) r.pass(r.callbackCost);
        const auto* in = r.in_.empty() ? nullptr : reinterpret_cast<const std::int32_t*>(r.in_[0].half[half]);
        auto* out = r.out_.empty() ? nullptr : reinterpret_cast<std::int32_t*>(r.out_[0].half[half]);
        if (r.host) r.host(at, t.samplePosition, in, out);
    }

    static void onFetch(void* ctx, std::uint64_t frame, const std::byte* data, std::uint64_t) {
        auto& r = *static_cast<Rig*>(ctx);
        std::int32_t v;
        std::memcpy(&v, data, sizeof v);
        r.fetches.push_back({frame, v, r.dma.fetchTime(frame) / kFrame});
    }

    std::vector<ChannelSlot> in_, out_;
    std::vector<std::int32_t> inMem_, outMem_;
};

}  // namespace hyperasio::test
