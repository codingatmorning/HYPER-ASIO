// Makes a stream that moves in periods look like hardware with a cyclic buffer.
//
// Windows hands audio over in periods of a few milliseconds: an event fires and a thread copies one
// period. The engine wants a ring and a position that moves sample by sample. This class has both:
// the copying thread reports each period, and position() interpolates between them.
//
// The reports jitter, because threads wake up late by a varying amount. Passed on, that would make
// input and output wander against each other and cost samples, so a second-order loop smooths it. It
// starts out as a straight-line fit through all reports and turns into a slow filter.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

#include "core/device.h"

namespace hyperasio {

class PacedRing {
public:
    // Reports needed before the position is worth following.
    static constexpr std::uint32_t kSettled = 16;

    struct Layout {
        std::uint32_t fifoFrames;
        std::uint32_t ringFrames;
        std::uint32_t behind;  // how far the position trails the copying right after a report
        std::uint32_t period;
    };

    // How many frames a report may be early or late without harm.
    //
    // Render: a whole period is taken at once, so the position trails the copying by that much, and by
    // `late` more so that a late report does not let it overtake. Capture: a period is there only when
    // it is complete, and the position counts on that `late` frames after it should be.
    static Layout layout(bool render, std::uint32_t period, std::uint32_t early, std::uint32_t late, std::uint32_t minRingFrames) {
        const std::uint32_t behind = render ? period + late : 0;
        const std::uint32_t fifo = render ? behind + early : period + late;
        return {fifo, minRingFrames + 2 * (period + fifo), behind, period};
    }

    // `jitter`: seconds by which reports may be off without meaning anything.
    void reset(bool render, const Layout& layout, double rate, double ticksPerSecond, double jitter = 0.25e-3) {
        behind_ = layout.behind;
        limit_ = render ? 0.0 : layout.fifoFrames;
        ringFrames_ = layout.ringFrames;
        period_ = layout.period;
        nominal_ = ticksPerFrame_ = ticksPerSecond / rate;
        outlier_ = jitter * ticksPerSecond;
        earliest_ = latest_ = 0;
        interruption_ = 20e-3 * ticksPerSecond;
        reports_ = outliers_ = 0;
        // Far enough from zero that the render position, which trails the copying, is never negative.
        frames_ = std::uint64_t{ringFrames_} * 4;
        tick_ = 0;
        last_ = 0;
        publish();
    }

    // Copying thread: where the next frame is taken from or put, as an index into the ring.
    std::uint32_t index() const { return static_cast<std::uint32_t>(frames_ % ringFrames_); }

    // Copying thread: `n` more frames were copied, woken up at `now`.
    void advance(std::uint64_t now, std::uint32_t n) {
        frames_ += n;
        if (reports_ == 0) {
            restart(now);
            return;
        }
        const double step = n * ticksPerFrame_;
        double error = static_cast<double>(static_cast<std::int64_t>(now - tick_)) - step;
        if (std::abs(error) > 2 * step + interruption_) {
            restart(now);  // the stream was interrupted
            return;
        }
        const double k = ++reports_;
        if (reports_ > kSettled / 4) {
            earliest_ = std::max(earliest_.load(std::memory_order_relaxed), -error);
            // A report for two periods may be in time for the second, but the first had to wait.
            const double gap = static_cast<double>(static_cast<std::int64_t>(now - previous_)) - period_ * ticksPerFrame_;
            latest_ = std::max({latest_.load(std::memory_order_relaxed), error, gap});
        }
        previous_ = now;
        // Gains of a least-squares line fit, until the fixed ones of the slow filter are larger.
        const double phase = std::max(kPhaseGain, 2 * (2 * k - 1) / (k * (k + 1)));
        const double frequency = std::max(kPhaseGain * kPhaseGain / 2, 6 / (k * (k + 1)));
        // From then on a single wake-up that is far off says little about the clock. Several in a row
        // mean that a period was lost or came twice, so the stream now runs at another moment.
        if (std::abs(error) <= outlier_) {
            outliers_ = 0;
        } else if (reports_ > kSettled) {
            if (++outliers_ >= (std::abs(error) > step / 2 ? 2u : 4u)) {
                restart(now);
                return;
            }
            error = std::clamp(error, -outlier_, outlier_);
        }
        fraction_ += step + phase * error;
        const double whole = std::floor(fraction_);
        tick_ += static_cast<std::uint64_t>(static_cast<std::int64_t>(whole));
        fraction_ -= whole;
        ticksPerFrame_ = std::clamp(ticksPerFrame_ + frequency * error / n, 0.998 * nominal_, 1.002 * nominal_);
        publish();
    }

    bool settled() const { return settled_.load(std::memory_order_acquire); }
    // The furthest that reports were off so far, in ticks.
    double earliest() const { return earliest_; }
    double latest() const { return latest_; }

    // Engine thread: frames since the start of the ring, never going back.
    std::uint64_t position(std::uint64_t now) {
        std::uint32_t seq;
        std::uint64_t tick, frames;
        double rate;
        do {
            seq = seq_.load(std::memory_order_acquire);
            tick = pTick_.load(std::memory_order_relaxed);
            frames = pFrames_.load(std::memory_order_relaxed);
            rate = pRate_.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
        } while ((seq & 1) || seq_.load(std::memory_order_relaxed) != seq);
        // Without a new report the position stops where nothing is lost yet.
        const double moved = static_cast<double>(static_cast<std::int64_t>(now - tick)) * rate - behind_;
        const double at = std::min(moved, limit_);
        last_ = std::max(last_, frames + static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(at))));
        return last_;
    }

    std::uint32_t ringFrames() const { return ringFrames_; }

private:
    static constexpr double kPhaseGain = 0.01;

    void restart(std::uint64_t now) {
        reports_ = 1;
        outliers_ = 0;
        previous_ = tick_ = now;
        fraction_ = 0;
        publish();
    }

    void publish() {
        const std::uint32_t seq = seq_.load(std::memory_order_relaxed);
        seq_.store(seq + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        pTick_.store(tick_, std::memory_order_relaxed);
        pFrames_.store(frames_, std::memory_order_relaxed);
        pRate_.store(reports_ ? 1.0 / ticksPerFrame_ : 0.0, std::memory_order_relaxed);
        seq_.store(seq + 2, std::memory_order_release);
        settled_.store(reports_ >= kSettled, std::memory_order_release);
    }

    // Copying thread.
    std::uint64_t frames_ = 0;  // copied so far
    std::uint64_t tick_ = 0;    // smoothed time of the last report
    std::uint64_t previous_ = 0;  // and its actual time
    double fraction_ = 0;       // of a tick
    double ticksPerFrame_ = 1, nominal_ = 1;
    std::uint32_t reports_ = 0, outliers_ = 0;

    // Fixed while streaming.
    double behind_ = 0;
    double limit_ = 0;  // how far the position may get past the copying
    std::uint32_t ringFrames_ = 1, period_ = 1;
    double outlier_ = 0, interruption_ = 0;  // ticks

    std::uint64_t last_ = 0;  // engine thread

    alignas(kCacheLine) std::atomic<std::uint32_t> seq_{0};
    std::atomic<std::uint64_t> pTick_{0}, pFrames_{0};
    std::atomic<double> pRate_{0};
    std::atomic<bool> settled_{false};
    std::atomic<double> earliest_{0}, latest_{0};
};

}  // namespace hyperasio
