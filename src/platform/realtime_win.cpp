#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0A00
#endif
// clang-format off
#include <windows.h>
#include <avrt.h>
#include <mmsystem.h>
// clang-format on

#include <atomic>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

#include "core/cpu.h"
#include "platform/realtime.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#  define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace hyperasio::rt {

namespace {

// Newer than some SDKs this builds with, and than some systems it runs on.
template <class Fn>
Fn kernelFunction(const char* name) {
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name)));
}

struct CpuSetInfo {  // SYSTEM_CPU_SET_INFORMATION
    DWORD size;
    DWORD type;  // 0: CpuSetInformation
    DWORD id;
    WORD group;
    BYTE logicalProcessor;
    BYTE core;
    BYTE lastLevelCache;
    BYTE numaNode;
    BYTE efficiencyClass;
    BYTE flags;
    DWORD reserved;
    DWORD64 allocationTag;
};
static_assert(sizeof(CpuSetInfo) == 32);

struct PowerThrottling {  // THREAD_POWER_THROTTLING_STATE
    ULONG version;
    ULONG controlMask;
    ULONG stateMask;
};

// The fastest class of core on hybrid CPUs, and the highest-numbered one in it: core 0 takes most
// interrupts and DPCs.
int pickCore() {
    const auto query = kernelFunction<BOOL(WINAPI*)(void*, ULONG, ULONG*, HANDLE, ULONG)>("GetSystemCpuSetInformation");
    if (!query) return -1;
    ULONG bytes = 0;
    query(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    if (bytes == 0) return -1;
    std::vector<DWORD64> buf((bytes + 7) / 8);
    if (!query(buf.data(), bytes, &bytes, GetCurrentProcess(), 0)) return -1;
    DWORD_PTR processMask = 0, systemMask = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask);
    int best = -1, bestClass = -1;
    bool seen[256] = {};  // physical cores
    for (ULONG at = 0; at < bytes;) {
        const auto* info = reinterpret_cast<const CpuSetInfo*>(reinterpret_cast<const unsigned char*>(buf.data()) + at);
        if (info->size == 0) break;
        at += info->size;
        if (info->type != 0 || info->group != 0) continue;
        const int core = info->logicalProcessor;
        const int cls = info->efficiencyClass;
        // Only the first hardware thread of each physical core is a candidate.
        if (std::exchange(seen[info->core], true)) continue;
        if (core == 0 || core >= static_cast<int>(8 * sizeof(DWORD_PTR)) || !(processMask >> core & 1)) continue;
        if (cls >= bestClass) best = core, bestClass = cls;
    }
    return best;
}

HANDLE threadTimer() {
    struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Timer() {
            if (h) CloseHandle(h);
        }
    };
    thread_local Timer t;
    return t.h;
}

}  // namespace

namespace {
std::atomic<DWORD_PTR> g_audioCores{0}, g_nextCore{0};
}

void announceAudioCore(int core) {
    if (core < 0) core = pickCore();
    g_nextCore = core >= 0 && core < static_cast<int>(8 * sizeof(DWORD_PTR)) ? DWORD_PTR{1} << core : 0;
}

void avoidAudioCores() {
    thread_local DWORD_PTR avoided = 0;
    const DWORD_PTR audio = g_audioCores.load(std::memory_order_relaxed) | g_nextCore.load(std::memory_order_relaxed);
    if (audio == avoided) return;
    avoided = audio;
    DWORD_PTR process = 0, system = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system)) return;
    SetThreadAffinityMask(GetCurrentThread(), process & ~audio ? process & ~audio : process);
}

struct RealtimeScope::Impl {
    HANDLE thread = GetCurrentThread();
    int oldPriority = THREAD_PRIORITY_NORMAL;
    DWORD_PTR oldAffinity = 0;
    HANDLE mmcss = nullptr;
    int core = -1;
    bool elevated = false;
    FlushDenormals ftz;
};

RealtimeScope::RealtimeScope(const ThreadOptions& options) : impl_(std::make_unique<Impl>()) {
    Impl& s = *impl_;
    s.oldPriority = GetThreadPriority(s.thread);
    s.core = options.core >= 0 ? options.core : pickCore();
    if (s.core >= 0 && s.core < static_cast<int>(8 * sizeof(DWORD_PTR)))
        s.oldAffinity = SetThreadAffinityMask(s.thread, DWORD_PTR{1} << s.core);
    if (!s.oldAffinity) s.core = -1;
    if (s.core >= 0) g_audioCores |= DWORD_PTR{1} << s.core;

    // MMCSS is right for threads that sleep and wrong for ones that spin: it reserves part of every
    // period for other work and drops a thread that never yields to a low priority to enforce it.
    // A spinning engine therefore takes the highest priority available outside MMCSS.
    if (options.willSleep) {
        DWORD task = 0;
        s.mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (s.mmcss) s.elevated = AvSetMmThreadPriority(s.mmcss, AVRT_PRIORITY_CRITICAL) != 0;
    }
    if (!s.mmcss) s.elevated = SetThreadPriority(s.thread, THREAD_PRIORITY_TIME_CRITICAL) != 0;
    SetThreadPriorityBoost(s.thread, TRUE);

    // Opt out of EcoQoS, which would clock the core down or move the thread to an E-core.
    if (const auto set = kernelFunction<BOOL(WINAPI*)(HANDLE, int, void*, DWORD)>("SetThreadInformation")) {
        PowerThrottling power{1, 1, 0};  // version 1, control execution speed, throttling off
        set(s.thread, 3 /* ThreadPowerThrottling */, &power, sizeof power);
    }
}

RealtimeScope::~RealtimeScope() {
    Impl& s = *impl_;
    if (s.mmcss) AvRevertMmThreadCharacteristics(s.mmcss);
    SetThreadPriority(s.thread, s.oldPriority);
    if (s.core >= 0) g_audioCores &= ~(DWORD_PTR{1} << s.core);
    if (s.oldAffinity) SetThreadAffinityMask(s.thread, s.oldAffinity);
}

int RealtimeScope::core() const { return impl_->core; }
bool RealtimeScope::elevated() const { return impl_->elevated; }

unsigned coreCount() {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors;
}

void sleepNs(std::uint64_t ns) {
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>(ns / 100);
    HANDLE t = threadTimer();
    if (t && SetWaitableTimer(t, &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(t, INFINITE);
    else
        SwitchToThread();
}

std::uint64_t systemNs() {
    // steady_clock has the resolution, timeGetTime the origin. Tie them together once.
    static const std::uint64_t offset = [] {
        const DWORD first = timeGetTime();
        DWORD ms;
        while ((ms = timeGetTime()) == first) cpuRelax();  // right after a tick it is exact
        return std::uint64_t{ms} * 1'000'000u - TickClock::steadyNs();
    }();
    return TickClock::steadyNs() + offset;
}

PinnedMemory::PinnedMemory(std::size_t bytes) : n_(bytes) {
    p_ = static_cast<std::byte*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!p_) throw std::bad_alloc();
    if (!VirtualLock(p_, bytes)) {
        SIZE_T lo = 0, hi = 0;
        if (GetProcessWorkingSetSize(GetCurrentProcess(), &lo, &hi) &&
            SetProcessWorkingSetSize(GetCurrentProcess(), lo + bytes, hi + bytes))
            VirtualLock(p_, bytes);
    }
    std::memset(p_, 0, bytes);
}

PinnedMemory::~PinnedMemory() {
    if (p_) VirtualFree(p_, 0, MEM_RELEASE);
}

PinnedMemory& PinnedMemory::operator=(PinnedMemory&& o) noexcept {
    if (this != &o) {
        if (p_) VirtualFree(p_, 0, MEM_RELEASE);
        p_ = o.p_, n_ = o.n_;
        o.p_ = nullptr, o.n_ = 0;
    }
    return *this;
}

}  // namespace hyperasio::rt

#endif
