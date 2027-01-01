// Operating-system side of the real-time path. Everything here runs before or after streaming,
// except sleepNs(), which the engine only calls when its next deadline is milliseconds away.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace hyperasio::rt {

struct ThreadOptions {
    int core = -1;         // -1 picks one: the last performance core, never core 0
    bool willSleep = false;  // the thread sleeps between blocks instead of spinning throughout
};

// Turns the calling thread into the audio thread for the lifetime of the object.
class RealtimeScope {
public:
    explicit RealtimeScope(const ThreadOptions& options);
    ~RealtimeScope();
    RealtimeScope(const RealtimeScope&) = delete;
    RealtimeScope& operator=(const RealtimeScope&) = delete;

    int core() const;
    bool elevated() const;  // false if the OS refused real-time priority

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Tells avoidAudioCores() which core the next audio thread will take, before it exists. `core` is as
// in ThreadOptions.
void announceAudioCore(int core);

#if defined(_WIN32)
// Keeps the calling thread off the cores that audio threads spin on, where it would either wait for
// them or hold them up. Cheap enough to call every time such a thread wakes up.
void avoidAudioCores();
#endif

unsigned coreCount();
void sleepNs(std::uint64_t ns);

// Nanoseconds on the clock ASIO hosts compare time stamps with (timeGetTime() on Windows).
std::uint64_t systemNs();

// Page-aligned, zeroed, faulted-in memory that is pinned in RAM if the OS allows it, so the
// real-time thread never takes a page fault on it.
class PinnedMemory {
public:
    PinnedMemory() = default;
    explicit PinnedMemory(std::size_t bytes);
    ~PinnedMemory();
    PinnedMemory(PinnedMemory&& o) noexcept : p_(o.p_), n_(o.n_) { o.p_ = nullptr, o.n_ = 0; }
    PinnedMemory& operator=(PinnedMemory&& o) noexcept;

    std::byte* data() const { return p_; }
    std::size_t size() const { return n_; }

private:
    std::byte* p_ = nullptr;
    std::size_t n_ = 0;
};

}  // namespace hyperasio::rt
