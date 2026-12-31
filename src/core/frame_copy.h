// Moves samples between the interleaved DMA ring and the host's per-channel buffers.
//
// Host buffers use the hardware's own sample format, so nothing is converted, only transposed. The
// single-frame case has dedicated kernels: a gather and one store, with no loop over frames.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "core/cpu.h"

namespace hyperasio {

struct ChannelSlot {
    std::uint32_t byteOffset = 0;  // of this channel inside a hardware frame
    std::byte* half[2] = {nullptr, nullptr};
};

inline constexpr std::uint32_t kMaxFrameBytes = 512;

struct CopyPlan {
    const ChannelSlot* slots = nullptr;
    std::uint32_t slotCount = 0;
    std::byte* ring = nullptr;
    std::uint32_t ringFrames = 0;
    std::uint32_t frameBytes = 0;
    std::uint32_t blockFrames = 0;
};

using CopyFn = void (*)(const CopyPlan&, std::uint32_t ringFrame, unsigned half);

namespace detail {

template <std::size_t Bytes>
HYPER_INLINE void copyFixed(void* dst, const void* src) {
    std::memcpy(dst, src, Bytes);  // a constant size compiles to plain moves
}

template <std::size_t SampleBytes>
void pullOne(const CopyPlan& p, std::uint32_t ringFrame, unsigned half) {
    const std::byte* frame = p.ring + std::size_t{ringFrame} * p.frameBytes;
    for (std::uint32_t c = 0; c < p.slotCount; ++c)
        copyFixed<SampleBytes>(p.slots[c].half[half], frame + p.slots[c].byteOffset);
}

// The frame is assembled in a register-sized scratch area and committed with a single store when it
// fits one, so the hardware can never fetch a frame with only some of its channels updated.
template <std::size_t SampleBytes, std::size_t FrameBytes>
void pushOne(const CopyPlan& p, std::uint32_t ringFrame, unsigned half) {
    constexpr std::size_t kScratch = FrameBytes ? FrameBytes : kMaxFrameBytes;
    alignas(16) std::byte scratch[kScratch];
    const std::size_t bytes = FrameBytes ? FrameBytes : p.frameBytes;
    if constexpr (FrameBytes)
        std::memset(scratch, 0, FrameBytes);
    else
        std::memset(scratch, 0, bytes);
    for (std::uint32_t c = 0; c < p.slotCount; ++c)
        copyFixed<SampleBytes>(scratch + p.slots[c].byteOffset, p.slots[c].half[half]);
    std::byte* frame = p.ring + std::size_t{ringFrame} * p.frameBytes;
    if constexpr (FrameBytes == 4) {
        std::uint32_t v;
        std::memcpy(&v, scratch, 4);
        *reinterpret_cast<volatile std::uint32_t*>(frame) = v;
    } else if constexpr (FrameBytes == 8) {
        std::uint64_t v;
        std::memcpy(&v, scratch, 8);
        *reinterpret_cast<volatile std::uint64_t*>(frame) = v;
#if HYPER_X86
    } else if constexpr (FrameBytes == 16) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(frame), _mm_load_si128(reinterpret_cast<const __m128i*>(scratch)));
#endif
    } else {
        std::memcpy(frame, scratch, bytes);
    }
}

// Splits a block at the end of the ring and hands each contiguous piece to `body`.
template <class Body>
HYPER_INLINE void forEachSegment(const CopyPlan& p, std::uint32_t ringFrame, Body&& body) {
    std::uint32_t done = 0;
    while (done < p.blockFrames) {
        const std::uint32_t room = p.ringFrames - ringFrame;
        const std::uint32_t left = p.blockFrames - done;
        const std::uint32_t n = left < room ? left : room;
        body(p.ring + std::size_t{ringFrame} * p.frameBytes, done, n);
        done += n;
        ringFrame = 0;
    }
}

template <std::size_t SampleBytes>
void pullBlock(const CopyPlan& p, std::uint32_t ringFrame, unsigned half) {
    forEachSegment(p, ringFrame, [&](std::byte* base, std::uint32_t done, std::uint32_t n) {
        for (std::uint32_t c = 0; c < p.slotCount; ++c) {
            const std::byte* src = base + p.slots[c].byteOffset;
            std::byte* dst = p.slots[c].half[half] + std::size_t{done} * SampleBytes;
            for (std::uint32_t i = 0; i < n; ++i, src += p.frameBytes, dst += SampleBytes)
                copyFixed<SampleBytes>(dst, src);
        }
    });
}

template <std::size_t SampleBytes>
void pushBlock(const CopyPlan& p, std::uint32_t ringFrame, unsigned half) {
    forEachSegment(p, ringFrame, [&](std::byte* base, std::uint32_t done, std::uint32_t n) {
        for (std::uint32_t c = 0; c < p.slotCount; ++c) {
            const std::byte* src = p.slots[c].half[half] + std::size_t{done} * SampleBytes;
            std::byte* dst = base + p.slots[c].byteOffset;
            for (std::uint32_t i = 0; i < n; ++i, src += SampleBytes, dst += p.frameBytes)
                copyFixed<SampleBytes>(dst, src);
        }
    });
}

template <std::size_t SampleBytes>
CopyFn pickPushOne(std::uint32_t frameBytes) {
    if (frameBytes == 4) return &pushOne<SampleBytes, 4>;
    if (frameBytes == 8) return &pushOne<SampleBytes, 8>;
    if (frameBytes == 16) return &pushOne<SampleBytes, 16>;
    return &pushOne<SampleBytes, 0>;
}

}  // namespace detail

inline CopyFn selectPull(std::uint32_t sampleBytes, std::uint32_t blockFrames) {
    const bool one = blockFrames == 1;
    switch (sampleBytes) {
        case 2: return one ? &detail::pullOne<2> : &detail::pullBlock<2>;
        case 3: return one ? &detail::pullOne<3> : &detail::pullBlock<3>;
        default: return one ? &detail::pullOne<4> : &detail::pullBlock<4>;
    }
}

inline CopyFn selectPush(std::uint32_t sampleBytes, std::uint32_t blockFrames, std::uint32_t frameBytes) {
    if (blockFrames == 1) {
        switch (sampleBytes) {
            case 2: return detail::pickPushOne<2>(frameBytes);
            case 3: return detail::pushOne<3, 0>;
            default: return detail::pickPushOne<4>(frameBytes);
        }
    }
    switch (sampleBytes) {
        case 2: return &detail::pushBlock<2>;
        case 3: return &detail::pushBlock<3>;
        default: return &detail::pushBlock<4>;
    }
}

}  // namespace hyperasio
