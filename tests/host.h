// A minimal ASIO host used by the tests and the benchmark. Works through IASIO only.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

#include "hyperasio/asio_abi.h"
#include "hyperasio/hyper_ext.h"

namespace hyperasio::test {

using namespace hyperasio::asio;

// ASIO callbacks carry no context pointer, hence the globals.
struct Host {
    inline static Host* active = nullptr;

    IASIO* driver = nullptr;
    Long block = 1;
    std::vector<BufferInfo> infos;
    Callbacks callbacks{};
    bool timeInfo = true;

    // Loopback check on channel 0: writes a counter, expects it back a fixed distance later.
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> matched{0};
    std::atomic<std::uint64_t> dropouts{0};
    std::atomic<std::int64_t> roundTrip{-1};
    std::atomic<std::uint64_t> latencyChanges{0};
    std::int32_t next = 1;
    std::int32_t expected = 0;
    void (*extra)(Host&, Long index) = nullptr;
    std::function<void()> onReset;  // set: the host supports reset requests
    std::atomic<int> resets{0};

    bool create(IASIO* d, Long frames, std::vector<Long> inputs, std::vector<Long> outputs) {
        driver = d;
        block = frames;
        infos.clear();
        for (Long c : inputs) infos.push_back({True, c, {}});
        for (Long c : outputs) infos.push_back({False, c, {}});
        callbacks = {&Host::bufferSwitch, &Host::rateChanged, &Host::message, &Host::bufferSwitchTimeInfo};
        active = this;
        return driver->createBuffers(infos.data(), static_cast<Long>(infos.size()), block, &callbacks) == ASE_OK;
    }

    std::int32_t* buffer(bool input, Long index) {
        for (BufferInfo& b : infos)
            if ((b.isInput != 0) == input) return static_cast<std::int32_t*>(b.buffers[index]);
        return nullptr;
    }

    void process(Long index) {
        const std::int32_t* in = buffer(true, index);
        std::int32_t* out = buffer(false, index);
        for (Long i = 0; i < block; ++i) {
            if (in) {
                const std::int32_t v = in[i];
                if (v && v == expected) {
                    matched.store(matched.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                    roundTrip.store(next - v, std::memory_order_relaxed);
                } else if (expected) {
                    dropouts.store(dropouts.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                }
                expected = v ? v + 1 : expected ? expected + 1 : 0;
            }
            if (out) out[i] = next;
            if (++next == 0x7fffffff) next = 1;
        }
        if (extra) extra(*this, index);
        blocks.store(blocks.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    HyperStats stats() const {
        HyperStats s{};
        s.structSize = sizeof s;
        driver->future(kHyperGetStats, &s);
        return s;
    }

    static void HYPER_ASIO_CALLBACK bufferSwitch(Long index, Bool) { active->process(index); }
    static Time* HYPER_ASIO_CALLBACK bufferSwitchTimeInfo(Time* t, Long index, Bool) {
        active->process(index);
        return t;
    }
    static void HYPER_ASIO_CALLBACK rateChanged(SampleRate) {}
    static Long HYPER_ASIO_CALLBACK message(Long selector, Long value, void*, double*) {
        switch (selector) {
            case kSelectorSupported:
                return value == kLatenciesChanged || value == kEngineVersion || value == kOverload ||
                       (value == kSupportsTimeInfo && active->timeInfo) || (value == kResetRequest && active->onReset);
            case kSupportsTimeInfo: return active->timeInfo;
            case kEngineVersion: return 2;
            case kLatenciesChanged: ++active->latencyChanges; return 1;
            case kResetRequest:
                ++active->resets;
                active->onReset();
                return 1;
            default: return 0;
        }
    }
};

}  // namespace hyperasio::test
