#include "device/convert.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hyperasio {

namespace {

// A double holds every sample of every format exactly.
template <SampleFormat F>
double load(const std::byte* p) {
    if constexpr (F == SampleFormat::Float32) {
        float v;
        std::memcpy(&v, p, 4);
        return v;
    } else if constexpr (F == SampleFormat::Int32) {
        std::int32_t v;
        std::memcpy(&v, p, 4);
        return v / 2147483648.0;
    } else if constexpr (F == SampleFormat::Int24) {
        std::uint32_t v = 0;
        std::memcpy(&v, p, 3);
        return static_cast<std::int32_t>(v << 8) / 2147483648.0;
    } else {
        std::int16_t v;
        std::memcpy(&v, p, 2);
        return v / 32768.0;
    }
}

template <SampleFormat F>
void store(std::byte* p, double v) {
    if constexpr (F == SampleFormat::Float32) {
        const float f = static_cast<float>(v);
        std::memcpy(p, &f, 4);
    } else {
        constexpr double kScale = F == SampleFormat::Int32 ? 2147483648.0 : F == SampleFormat::Int24 ? 8388608.0 : 32768.0;
        // Written so that a NaN becomes silence.
        const double s = v * kScale;
        const auto n = static_cast<std::int32_t>(s >= kScale - 1 ? kScale - 1 : s > -kScale ? std::nearbyint(s) : s <= -kScale ? -kScale : 0.0);
        std::memcpy(p, &n, bytesPerSample(F));
    }
}

template <SampleFormat D, SampleFormat S>
void run(std::byte* dst, std::uint32_t dstChannels, const std::byte* src, std::uint32_t srcChannels, std::size_t frames) {
    const std::uint32_t shared = std::min(dstChannels, srcChannels);
    for (std::size_t i = 0; i < frames; ++i) {
        for (std::uint32_t c = 0; c < shared; ++c) store<D>(dst + c * bytesPerSample(D), load<S>(src + c * bytesPerSample(S)));
        std::memset(dst + shared * bytesPerSample(D), 0, std::size_t{dstChannels - shared} * bytesPerSample(D));
        dst += dstChannels * bytesPerSample(D);
        src += srcChannels * bytesPerSample(S);
    }
}

template <SampleFormat D, class... Args>
void from(SampleFormat s, Args... args) {
    switch (s) {
        case SampleFormat::Int16: return run<D, SampleFormat::Int16>(args...);
        case SampleFormat::Int24: return run<D, SampleFormat::Int24>(args...);
        case SampleFormat::Int32: return run<D, SampleFormat::Int32>(args...);
        case SampleFormat::Float32: return run<D, SampleFormat::Float32>(args...);
    }
}

}  // namespace

void convertFrames(std::byte* dst, SampleFormat dstFormat, std::uint32_t dstChannels, const std::byte* src, SampleFormat srcFormat,
                   std::uint32_t srcChannels, std::size_t frames) {
    if (dstFormat == srcFormat && dstChannels == srcChannels) {
        std::memcpy(dst, src, frames * dstChannels * bytesPerSample(dstFormat));
        return;
    }
    switch (dstFormat) {
        case SampleFormat::Int16: return from<SampleFormat::Int16>(srcFormat, dst, dstChannels, src, srcChannels, frames);
        case SampleFormat::Int24: return from<SampleFormat::Int24>(srcFormat, dst, dstChannels, src, srcChannels, frames);
        case SampleFormat::Int32: return from<SampleFormat::Int32>(srcFormat, dst, dstChannels, src, srcChannels, frames);
        case SampleFormat::Float32: return from<SampleFormat::Float32>(srcFormat, dst, dstChannels, src, srcChannels, frames);
    }
}

}  // namespace hyperasio
