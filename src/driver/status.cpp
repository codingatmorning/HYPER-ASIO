#include "driver/status.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace hyperasio {

namespace {

constexpr std::size_t kWords = sizeof(LiveStatus) / 4;

// Odd sequence number: being written.
struct Board {
    std::atomic<std::uint32_t> sequence;
    std::atomic<std::uint32_t> words[kWords];
};
static_assert(std::atomic<std::uint32_t>::is_always_lock_free && sizeof(Board) == 4 + sizeof(LiveStatus));

#if defined(_WIN32)
Board* board() {
    // Never closed: it lives as long as the program that loaded the driver.
    static Board* const shared = [] {
        HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Board), L"Local\\HYPER-ASIO-Status-1");
        return h ? static_cast<Board*>(MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Board))) : nullptr;
    }();
    return shared;
}
std::uint64_t uptimeMs() { return GetTickCount64(); }
std::uint32_t processId() { return GetCurrentProcessId(); }
void programName(char (&out)[64]) {
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH - 1);
    const char* slash = std::strrchr(path, '\\');
    std::snprintf(out, sizeof out, "%s", slash ? slash + 1 : path);
}
#else
Board* board() {
    static Board local{};
    return &local;
}
std::uint64_t uptimeMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
std::uint32_t processId() { return 1; }
void programName(char (&out)[64]) { std::snprintf(out, sizeof out, "program"); }
#endif

void write(Board& b, const LiveStatus& status) {
    std::uint32_t words[kWords];
    std::memcpy(words, &status, sizeof status);
    const std::uint32_t s = b.sequence.load(std::memory_order_relaxed) | 1;
    b.sequence.store(s, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kWords; ++i) b.words[i].store(words[i], std::memory_order_release);
    b.sequence.store(s + 1, std::memory_order_release);
}

std::optional<LiveStatus> read(const Board& b) {
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::uint32_t s = b.sequence.load(std::memory_order_acquire);
        std::uint32_t words[kWords];
        for (std::size_t i = 0; i < kWords; ++i) words[i] = b.words[i].load(std::memory_order_acquire);
        if ((s & 1) || b.sequence.load(std::memory_order_relaxed) != s) continue;
        LiveStatus status;
        std::memcpy(&status, words, sizeof status);
        status.program[sizeof status.program - 1] = status.device[sizeof status.device - 1] = 0;
        return status;
    }
    return std::nullopt;
}

}  // namespace

void publishStatus(LiveStatus status) {
    Board* b = board();
    if (!b) return;
    programName(status.program);
    status.process = processId();
    status.beat = uptimeMs();
    write(*b, status);
}

void withdrawStatus() {
    Board* b = board();
    if (!b) return;
    const auto current = read(*b);
    if (current && current->process == processId()) write(*b, LiveStatus{});
}

std::optional<LiveStatus> readStatus() {
    const Board* b = board();
    if (!b) return std::nullopt;
    auto status = read(*b);
    if (!status || status->beat == 0 || uptimeMs() - status->beat > 1000) return std::nullopt;
    return status;
}

}  // namespace hyperasio
