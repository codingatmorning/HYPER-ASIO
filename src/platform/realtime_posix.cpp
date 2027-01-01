// Linux version, used to run the tests and benchmarks natively. The driver itself is Windows-only.
#if !defined(_WIN32)

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <new>

#include "core/cpu.h"
#include "platform/realtime.h"

namespace hyperasio::rt {

namespace {

// By default Linux stops real-time threads that never sleep for 50 ms in every second.
bool realtimeIsThrottled() {
    long runtime = 950000;
    if (std::FILE* f = std::fopen("/proc/sys/kernel/sched_rt_runtime_us", "r")) {
        if (std::fscanf(f, "%ld", &runtime) != 1) runtime = 950000;
        std::fclose(f);
    }
    return runtime >= 0;
}

}  // namespace

struct RealtimeScope::Impl {
    int core = -1;
    bool elevated = false;
    bool niced = false;
    cpu_set_t oldMask;
    int oldPolicy = SCHED_OTHER;
    sched_param oldParam{};
    FlushDenormals ftz;
};

RealtimeScope::RealtimeScope(const ThreadOptions& options) : impl_(std::make_unique<Impl>()) {
    Impl& s = *impl_;
    const pthread_t self = pthread_self();
    pthread_getschedparam(self, &s.oldPolicy, &s.oldParam);
    pthread_getaffinity_np(self, sizeof s.oldMask, &s.oldMask);
    s.core = options.core;
    for (int c = CPU_SETSIZE - 1; s.core < 0 && c > 0; --c)
        if (CPU_ISSET(c, &s.oldMask)) s.core = c;
    if (s.core >= 0) {
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(s.core, &one);
        if (pthread_setaffinity_np(self, sizeof one, &one) != 0) s.core = -1;
    }
    if (options.willSleep || !realtimeIsThrottled()) {
        sched_param p{};
        p.sched_priority = 80;
        s.elevated = pthread_setschedparam(self, SCHED_FIFO, &p) == 0;
    } else {
        s.elevated = setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), -20) == 0;
        s.niced = s.elevated;
    }
}

RealtimeScope::~RealtimeScope() {
    const pthread_t self = pthread_self();
    if (impl_->niced) setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 0);
    pthread_setschedparam(self, impl_->oldPolicy, &impl_->oldParam);
    pthread_setaffinity_np(self, sizeof impl_->oldMask, &impl_->oldMask);
}

int RealtimeScope::core() const { return impl_->core; }
bool RealtimeScope::elevated() const { return impl_->elevated; }

void announceAudioCore(int) {}

unsigned coreCount() { return static_cast<unsigned>(sysconf(_SC_NPROCESSORS_ONLN)); }

void sleepNs(std::uint64_t ns) {
    timespec ts{static_cast<time_t>(ns / 1'000'000'000u), static_cast<long>(ns % 1'000'000'000u)};
    nanosleep(&ts, nullptr);
}

std::uint64_t systemNs() { return TickClock::steadyNs(); }

PinnedMemory::PinnedMemory(std::size_t bytes) : n_(bytes) {
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) throw std::bad_alloc();
    p_ = static_cast<std::byte*>(p);
    (void)mlock(p_, bytes);
    std::memset(p_, 0, bytes);
}

PinnedMemory::~PinnedMemory() {
    if (p_) munmap(p_, n_);
}

PinnedMemory& PinnedMemory::operator=(PinnedMemory&& o) noexcept {
    if (this != &o) {
        if (p_) munmap(p_, n_);
        p_ = o.p_, n_ = o.n_;
        o.p_ = nullptr, o.n_ = 0;
    }
    return *this;
}

}  // namespace hyperasio::rt

#endif
