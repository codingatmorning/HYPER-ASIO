// Sub-sample estimate of the hardware cursor.
//
// The position register only ever says "frame p". To act 0.1 samples before a frame is fetched the
// engine has to know *when* the cursor reaches it, so this model maps CPU ticks to fractional
// frames.
//
// Every register change is bracketed by the last poll that still saw the old value and the first
// that saw the new one. The true edge lies in that interval, so the prediction is projected into
// it: inside, it is left alone; outside, it moves to the nearest bound. A descheduled poll gives a
// wide interval, which constrains nothing, so OS jitter cannot pull the estimate off.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "core/cpu.h"

namespace hyperasio {

class PositionModel {
public:
    // `rate` sets how long the frequency is averaged: 50 ms worth of frames.
    void reset(double nominalTicksPerFrame, double rate, std::uint64_t tick, std::uint64_t frame) {
        nominal_ = nominalTicksPerFrame;
        setPeriod(nominal_);
        epoch_ = tick;
        anchorTick_ = 0.0;
        anchorFrame_ = frame;
        baseTick_ = 0.0;
        baseFrame_ = frame;
        window_ = std::max(256.0, 0.05 * rate);
        edges_ = 0;
    }

    // The cursor was seen to reach `frame` somewhere in (before, after].
    HYPER_INLINE void onEdge(std::uint64_t before, std::uint64_t after, std::uint64_t frame) {
        const double lo = rel(before);
        const double hi = rel(after);
        const double predicted = anchorTick_ + frames(frame) * period_;
        const bool first = edges_++ == 0;
        anchorTick_ = first ? hi : std::clamp(predicted, lo, hi);
        anchorFrame_ = frame;
        if (first) {
            baseTick_ = anchorTick_;
            baseFrame_ = frame;
        } else if (static_cast<double>(frame - baseFrame_) >= window_) [[unlikely]] {
            updatePeriod(hi - lo);
        }
    }

    // Tick at which the cursor reaches `frame + fraction`.
    HYPER_INLINE std::uint64_t tickOf(std::uint64_t frame, double fraction = 0.0) const {
        const double t = anchorTick_ + (frames(frame) + fraction) * period_;
        return epoch_ + static_cast<std::uint64_t>(static_cast<std::int64_t>(t));
    }

    // Fractional frames the cursor is past `frame` at `tick` (negative: still ahead of it).
    HYPER_INLINE double framesPast(std::uint64_t tick, std::uint64_t frame) const {
        return (rel(tick) - anchorTick_) * framesPerTick_ - frames(frame);
    }

    double ticksPerFrame() const { return period_; }
    std::uint32_t edges() const { return edges_; }

private:
    HYPER_INLINE double rel(std::uint64_t tick) const {
        return static_cast<double>(static_cast<std::int64_t>(tick - epoch_));
    }
    HYPER_INLINE double frames(std::uint64_t frame) const {
        return static_cast<double>(static_cast<std::int64_t>(frame - anchorFrame_));
    }

    void setPeriod(double p) {
        period_ = p;
        framesPerTick_ = 1.0 / p;
    }

    // Long-baseline frequency estimate. Wide brackets say nothing useful, so wait for a tight one.
    HYPER_NOINLINE void updatePeriod(double bracket) {
        if (bracket > period_) return;
        const double measured = (anchorTick_ - baseTick_) / static_cast<double>(anchorFrame_ - baseFrame_);
        // Crystals are within a few hundred ppm; anything else is a bad measurement.
        const double sane = std::clamp(measured, nominal_ * 0.998, nominal_ * 1.002);
        setPeriod(period_ + 0.5 * (sane - period_));
        baseTick_ = anchorTick_;
        baseFrame_ = anchorFrame_;
    }

    double nominal_ = 1.0;
    double period_ = 1.0;
    double framesPerTick_ = 1.0;
    double anchorTick_ = 0.0;  // relative to epoch_, keeps full precision for weeks
    std::uint64_t anchorFrame_ = 0;
    std::uint64_t epoch_ = 0;
    double baseTick_ = 0.0;
    std::uint64_t baseFrame_ = 0;
    double window_ = 256.0;
    std::uint32_t edges_ = 0;
};

}  // namespace hyperasio
