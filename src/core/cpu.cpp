#include "core/cpu.h"

#include <mutex>
#include <thread>

namespace hyperasio {

bool TickClock::useTsc_ = false;
double TickClock::ticksPerSecond_ = 1e9;

namespace {

#if HYPER_X86
bool hasInvariantTsc() {
    unsigned r[4]{};
#  if defined(_MSC_VER)
    __cpuid(reinterpret_cast<int*>(r), static_cast<int>(0x80000000u));
    if (r[0] < 0x80000007u) return false;
    __cpuid(reinterpret_cast<int*>(r), static_cast<int>(0x80000007u));
#  else
    if (!__get_cpuid(0x80000007u, &r[0], &r[1], &r[2], &r[3])) return false;
#  endif
    return (r[3] >> 8) & 1u;
}

struct ClockPair {
    std::uint64_t tsc, ns;
};

// Brackets the OS clock read with TSC reads and keeps the tightest bracket, so an interrupt in the
// middle of one attempt cannot skew the calibration.
ClockPair samplePair() {
    ClockPair best{};
    std::uint64_t bestWidth = ~0ull;
    for (int i = 0; i < 64; ++i) {
        const std::uint64_t a = __rdtsc();
        const std::uint64_t ns = TickClock::steadyNs();
        const std::uint64_t b = __rdtsc();
        if (b - a < bestWidth) {
            bestWidth = b - a;
            best = {a + (b - a) / 2, ns};
        }
    }
    return best;
}
#endif

}  // namespace

void TickClock::calibrate() {
    static std::once_flag once;
    std::call_once(once, [] {
#if HYPER_X86
        if (!hasInvariantTsc()) return;
        const ClockPair a = samplePair();
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        const ClockPair b = samplePair();
        if (b.ns <= a.ns || b.tsc <= a.tsc) return;
        ticksPerSecond_ = static_cast<double>(b.tsc - a.tsc) * 1e9 / static_cast<double>(b.ns - a.ns);
        useTsc_ = true;
#endif
    });
}

}  // namespace hyperasio
