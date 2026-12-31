// CPU-level primitives for the real-time path: tick clock, spin hint, fences, FTZ.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#  define HYPER_X86 1
#  if defined(_MSC_VER)
#    include <intrin.h>
#  else
#    include <cpuid.h>
#    include <x86intrin.h>
#  endif
#  include <immintrin.h>
#else
#  define HYPER_X86 0
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#  define HYPER_INLINE __forceinline
#  define HYPER_NOINLINE __declspec(noinline)
#else
#  define HYPER_INLINE inline __attribute__((always_inline))
#  define HYPER_NOINLINE __attribute__((noinline))
#endif

namespace hyperasio {

inline constexpr std::size_t kCacheLine = 64;

HYPER_INLINE void cpuRelax() {
#if HYPER_X86
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

// DMA buffers are often mapped write-combining: a store can sit in a fill buffer for microseconds
// until something evicts it. The fence pushes it out to where the hardware can see it.
HYPER_INLINE void flushDmaWrites() {
#if HYPER_X86
    _mm_sfence();
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

// Position registers live in memory written by the hardware; the load must not be cached in a
// register or reordered after the sample reads that depend on it.
template <class T>
HYPER_INLINE T loadHardwareRegister(const volatile void* p) {
#if defined(_MSC_VER) && !defined(__clang__)
    const T v = *static_cast<const volatile T*>(p);
    _ReadWriteBarrier();
    return v;
#else
    return __atomic_load_n(static_cast<const volatile T*>(p), __ATOMIC_ACQUIRE);
#endif
}

// The engine's time base: the invariant TSC where there is one (sub-nanosecond resolution, no
// call), std::chrono::steady_clock otherwise. QueryPerformanceCounter alone only resolves 100 ns,
// which is a large part of a 0.1-sample lead at 192 kHz.
class TickClock {
public:
    static HYPER_INLINE std::uint64_t now() {
#if HYPER_X86
        if (useTsc_) [[likely]] return __rdtsc();
#endif
        return steadyNs();
    }

    static double ticksPerSecond() { return ticksPerSecond_; }
    static double nsPerTick() { return 1e9 / ticksPerSecond_; }

    static std::uint64_t steadyNs() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    // Measures the TSC frequency once per process (about 30 ms). Call before the first stream.
    static void calibrate();

private:
    static bool useTsc_;
    static double ticksPerSecond_;
};

// Denormals cost ~150 cycles each, an eternity inside a single-sample callback.
class FlushDenormals {
public:
#if HYPER_X86
    FlushDenormals() : saved_(_mm_getcsr()) { _mm_setcsr(saved_ | 0x8040u); }
    ~FlushDenormals() { _mm_setcsr(saved_); }

private:
    unsigned saved_;
#else
    FlushDenormals() = default;
#endif
public:
    FlushDenormals(const FlushDenormals&) = delete;
    FlushDenormals& operator=(const FlushDenormals&) = delete;
};

}  // namespace hyperasio
