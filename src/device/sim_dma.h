// A model of an audio controller: fetches frames from the render ring, delivers frames to the
// capture ring and updates position registers, all on an ideal sample clock.
//
// It takes the pessimistic view the engine has to survive: render frames are fetched a full FIFO
// (or register step) before the position says so, and captured frames reach memory a full FIFO
// after it does. Its output is wired to its input, so round trips can be measured to the sample.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include "core/device.h"

namespace hyperasio {

struct SimConfig {
    std::uint32_t inputs = 2;
    std::uint32_t outputs = 2;
    SampleFormat format = SampleFormat::Int32;
    std::uint32_t ringFrames = 1024;
    std::uint32_t outFifo = 0;
    std::uint32_t inFifo = 0;
    std::uint32_t outStep = 1;  // frames per position register update
    std::uint32_t inStep = 1;
    double capturePhase = 0.0;     // frames the capture clock runs behind the render clock
    double captureDriftPpm = 0.0;  // speed difference between the two
    bool freeRunningRegister = false;
};

class SimDma {
public:
    using FetchHook = void (*)(void* ctx, std::uint64_t frame, const std::byte* data, std::uint64_t tick);

    void configure(const SimConfig& c) {
        cfg_ = c;
        outFrameBytes_ = c.outputs * bytesPerSample(c.format);
        inFrameBytes_ = c.inputs * bytesPerSample(c.format);
        outRing_.assign(std::size_t{c.ringFrames} * outFrameBytes_ + 64, std::byte{0});
        inRing_.assign(std::size_t{c.ringFrames} * inFrameBytes_ + 64, std::byte{0});
        analog_.assign(kAnalog * std::size_t{outFrameBytes_}, std::byte{0});
        outStream_ = makeStream(outRing_, c.outputs, outFrameBytes_, c.outFifo, &outReg_);
        inStream_ = makeStream(inRing_, c.inputs, inFrameBytes_, c.inFifo, &inReg_);
    }

    void start(std::uint64_t tick, double ticksPerFrame) {
        t0_ = tick;
        outTpf_ = ticksPerFrame;
        inTpf_ = ticksPerFrame * (1.0 + cfg_.captureDriftPpm * 1e-6);
        fetched_ = outPos_ = delivered_ = inPos_ = 0;
        store(&outReg_, 0);
        store(&inReg_, 0);
    }

    void onFetch(FetchHook hook, void* ctx) { hook_ = hook, hookCtx_ = ctx; }

    // Performs everything the hardware does up to `tick`, in order.
    void advanceTo(std::uint64_t tick) {
        const double now = static_cast<double>(static_cast<std::int64_t>(tick - t0_));
        for (;;) {
            const double fetch = cfg_.outputs ? fetchTime(fetched_) : kNever;
            const double outEdge = cfg_.outputs ? static_cast<double>(outPos_ + cfg_.outStep) * outTpf_ : kNever;
            const double deliver = cfg_.inputs ? inTime(static_cast<double>(delivered_ + 1 + cfg_.inFifo)) : kNever;
            const double inEdge = cfg_.inputs ? inTime(static_cast<double>(inPos_ + cfg_.inStep)) : kNever;
            const double next = std::min(std::min(fetch, outEdge), std::min(deliver, inEdge));
            if (next > now) break;
            if (next == fetch) {
                doFetch(tick);
            } else if (next == deliver) {  // data before the register that announces it
                doDeliver();
            } else if (next == outEdge) {
                outPos_ += cfg_.outStep;
            } else {
                inPos_ += cfg_.inStep;
            }
        }
        // Published once: after a gap the position jumps to where it should be, as it would if a
        // real controller had kept going, instead of racing through the missed values.
        if (cfg_.outputs) store(&outReg_, reg(outPos_, outFrameBytes_));
        if (cfg_.inputs) store(&inReg_, reg(inPos_, inFrameBytes_));
    }

    // Exact instant frame k is fetched, in ticks after start().
    double fetchTime(std::uint64_t k) const {
        const double burst = static_cast<double>(k - k % cfg_.outStep);
        return (burst - static_cast<double>(cfg_.outFifo)) * outTpf_;
    }

    const DmaStream& output() const { return outStream_; }
    const DmaStream& input() const { return inStream_; }
    const SimConfig& config() const { return cfg_; }
    std::uint64_t startTick() const { return t0_; }

private:
    static constexpr std::size_t kAnalog = 8192;
    static constexpr double kNever = 1e300;

    double inTime(double frame) const { return (frame + cfg_.capturePhase) * inTpf_; }

    std::uint32_t reg(std::uint64_t frame, std::uint32_t frameBytes) const {
        return static_cast<std::uint32_t>((cfg_.freeRunningRegister ? frame : frame % cfg_.ringFrames) * frameBytes);
    }

    static void store(std::uint32_t* r, std::uint32_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
        _ReadWriteBarrier();
        *static_cast<volatile std::uint32_t*>(r) = v;
#else
        __atomic_store_n(r, v, __ATOMIC_RELEASE);
#endif
    }

    void doFetch(std::uint64_t tick) {
        const std::byte* src = outStream_.ring + (fetched_ % cfg_.ringFrames) * outFrameBytes_;
        std::byte* dac = analog_.data() + (fetched_ % kAnalog) * outFrameBytes_;
        std::memcpy(dac, src, outFrameBytes_);
        if (hook_) hook_(hookCtx_, fetched_, dac, tick);
        ++fetched_;
    }

    void doDeliver() {
        std::byte* dst = inStream_.ring + (delivered_ % cfg_.ringFrames) * inFrameBytes_;
        // What the output played while the converter sampled this frame.
        const double played = inTime(static_cast<double>(delivered_)) / outTpf_ + 1e-9;
        if (cfg_.outputs && played >= 0) {
            const auto k = static_cast<std::uint64_t>(played);
            const std::byte* src = analog_.data() + (k % kAnalog) * outFrameBytes_;
            const std::uint32_t common = std::min(inFrameBytes_, outFrameBytes_);
            std::memcpy(dst, src, common);
            std::memset(dst + common, 0, inFrameBytes_ - common);
        } else {
            std::memset(dst, 0, inFrameBytes_);
        }
        ++delivered_;
    }

    DmaStream makeStream(std::vector<std::byte>& mem, std::uint32_t channels, std::uint32_t frameBytes, std::uint32_t fifo,
                         std::uint32_t* reg) {
        DmaStream s;
        if (!channels) return s;
        s.ring = mem.data() + (64 - reinterpret_cast<std::uintptr_t>(mem.data()) % 64) % 64;
        s.ringFrames = cfg_.ringFrames;
        s.channels = channels;
        s.frameBytes = frameBytes;
        s.format = cfg_.format;
        s.position.reg = reg;
        s.fifoFrames = fifo;
        return s;
    }

    SimConfig cfg_;
    std::vector<std::byte> outRing_, inRing_, analog_;
    std::uint32_t outFrameBytes_ = 0, inFrameBytes_ = 0;
    DmaStream outStream_, inStream_;
    FetchHook hook_ = nullptr;
    void* hookCtx_ = nullptr;
    std::uint64_t t0_ = 0;
    double outTpf_ = 1, inTpf_ = 1;
    std::uint64_t fetched_ = 0, outPos_ = 0, delivered_ = 0, inPos_ = 0;
    alignas(kCacheLine) std::uint32_t outReg_ = 0;
    alignas(kCacheLine) std::uint32_t inReg_ = 0;
};

}  // namespace hyperasio
