// The real-time engine.
//
// A conventional driver swaps two buffers on an interrupt, so its latency is a multiple of the
// buffer size. This one never waits for an interrupt. It spins on a dedicated core, watches the
// hardware cursor move through the cyclic DMA buffer and works immediately in front of it:
//
//     capture ring   [....................|<- newest frame the converter delivered
//                                         read it the moment it lands
//     render ring    [.......^ cursor .X..]
//                               ^^^^^^^^ lead: how far ahead of the cursor the block is committed
//
// The ring can be any size, because latency is the *lead*, not the ring. The lead is a real number
// of samples. With a one-sample block and a lead of 0.1 the output is committed about 2 us (at
// 48 kHz) before the hardware fetches it.
//
// If the machine or the host's callback cannot sustain the lead, blocks arrive late. After repeated
// lateness (never for one isolated hiccup) the lead grows by just enough to stop it, so the stream
// settles at the lowest latency the system actually supports.
//
// Clock is a policy so tests can run the same code against a simulated time line.
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <numeric>

#include "core/cpu.h"
#include "core/device.h"
#include "core/frame_copy.h"
#include "core/position_model.h"

namespace hyperasio {

struct BlockTime {
    std::uint64_t samplePosition;  // of the first frame of the block
    std::uint64_t systemNs;        // host clock at which the block fired
};

struct HostPort {
    void* ctx = nullptr;
    void (*process)(void* ctx, unsigned half, const BlockTime& time) = nullptr;
    std::uint64_t (*systemNs)() = nullptr;  // host-visible clock
};

struct EngineConfig {
    std::uint32_t blockFrames = 1;
    double rate = 48000.0;
    double lead = 0.1;      // samples
    double maxLead = 64.0;  // samples, limit for adaptation
    bool adaptive = true;
    // Used only when the next deadline is milliseconds away. Null keeps the core spinning.
    void (*sleepNs)(std::uint64_t ns) = nullptr;
};

// Written by the real-time thread only; readable from anywhere.
struct EngineStats {
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> late{0};
    std::atomic<std::uint64_t> slips{0};
    std::atomic<std::uint64_t> resyncs{0};
    std::atomic<double> lead{0};
    std::atomic<double> outputDistance{0};  // samples from firing a block to its fetch
    std::atomic<double> meanTicks{0};       // firing -> committed
    std::atomic<std::uint64_t> maxTicks{0};
    std::atomic<double> ticksPerFrame{0};
    std::atomic<std::uint32_t> latencyEpoch{0};  // bumps when outputDistance changes audibly
    std::atomic<bool> deviceStalled{false};
};

// Unwraps one direction's position register and feeds the sub-sample model.
template <class Clock>
class Cursor {
public:
    void attach(const DmaStream& s, double ticksPerFrame, double rate) {
        src_ = s.position;
        frameBytes_ = s.frameBytes;
        ringFrames_ = s.ringFrames;
        ringBytes_ = std::uint64_t{s.ringFrames} * s.frameBytes;
        shift_ = std::has_single_bit(frameBytes_) ? std::countr_zero(frameBytes_) : -1;
        halfRingTicks_ = static_cast<std::uint64_t>(0.5 * ringFrames_ * ticksPerFrame);
        wrapMask_ = src_.reg && !(src_.reg64 && sizeof(void*) == 8) ? 0xffffffffull : ~0ull;
        freeRunning_ = false;
        granularity_ = std::max(1u, s.registerStep);
        std::fill(std::begin(steps_), std::end(steps_), StepBucket{});
        stepsSeen_ = 0;
        measuring_ = true;

        readTicks_ = ~0ull;
        std::uint64_t raw = 0;
        for (int i = 0; i < 8; ++i) {
            const std::uint64_t a = Clock::now();
            raw = src_.read();
            readTicks_ = std::min<std::uint64_t>(readTicks_, Clock::now() - a);
        }
        lastRaw_ = raw;
        bytes_ = raw % ringBytes_;
        pos_ = toFrames(bytes_);
        lastPoll_ = lastChange_ = Clock::now();
        model.reset(ticksPerFrame, rate, lastPoll_, pos_);
    }

    // Reads the register. True when the cursor entered a new frame.
    HYPER_INLINE bool poll() {
        const std::uint64_t before = Clock::now();
        const std::uint64_t raw = src_.read();
        if (raw == lastRaw_) {
            lastPoll_ = before;
            return false;
        }
        return advance(raw, before, Clock::now());
    }

    // Ends the measurement of the register's step size. A coarse register shows its step on most
    // updates; a jump on a few of them is a glitch and must not cost latency for the whole session.
    void settle() {
        measuring_ = false;
        const std::uint32_t enough = std::max(3u, stepsSeen_ / 16);
        std::uint32_t seen = 0;
        for (int b = 31; b >= 0; --b) {
            seen += steps_[b].count;
            if (seen < enough) continue;
            granularity_ = std::max(granularity_, steps_[b].largest);
            return;
        }
    }

    std::uint64_t pos() const { return pos_; }
    std::uint32_t granularity() const { return granularity_; }
    std::uint64_t readTicks() const { return readTicks_; }
    std::uint64_t lastChange() const { return lastChange_; }
    std::uint32_t ringIndex(std::uint64_t frame) const { return static_cast<std::uint32_t>(frame % ringFrames_); }

    PositionModel model;

private:
    HYPER_INLINE std::uint64_t toFrames(std::uint64_t bytes) const {
        return shift_ >= 0 ? bytes >> shift_ : bytes / frameBytes_;
    }

    HYPER_INLINE bool advance(std::uint64_t raw, std::uint64_t before, std::uint64_t after) {
        // Most hardware reports an offset into the ring; some count bytes forever.
        if (raw >= ringBytes_) [[unlikely]] freeRunning_ = true;
        std::uint64_t delta;
        if (freeRunning_) [[unlikely]]
            delta = (raw - lastRaw_) & wrapMask_;
        else
            delta = raw > lastRaw_ ? raw - lastRaw_ : raw + ringBytes_ - lastRaw_;

        if (before - lastChange_ > halfRingTicks_) [[unlikely]] {
            // Not polled for so long that whole laps may have gone by. The model knows how many.
            const double expected = model.framesPast(before, pos_) - static_cast<double>(toFrames(delta));
            const double laps = std::floor(expected / ringFrames_ + 0.5);
            if (laps > 0) delta += static_cast<std::uint64_t>(laps) * ringBytes_;
        } else if (delta > ringBytes_ / 2) [[unlikely]] {
            // Some controllers let the reported position step back a little. It is not a lap.
            lastPoll_ = before;
            return false;
        }

        const std::uint64_t bracketStart = lastPoll_;
        lastRaw_ = raw;
        lastPoll_ = lastChange_ = before;
        bytes_ += delta;
        const std::uint64_t pos = toFrames(bytes_);
        const std::uint64_t step = pos - pos_;
        if (step == 0) return false;
        pos_ = pos;
        // Only a tight bracket tells a coarse register from a poll that came late.
        if (measuring_ && static_cast<double>(after - bracketStart) < 0.5 * model.ticksPerFrame()) [[unlikely]]
            noteStep(static_cast<std::uint32_t>(std::min<std::uint64_t>(step, ringFrames_ / 4)));
        model.onEdge(bracketStart, after, pos);
        return true;
    }

    HYPER_NOINLINE void noteStep(std::uint32_t step) {
        StepBucket& b = steps_[std::bit_width(step | 1u) - 1];
        ++b.count;
        b.largest = std::max(b.largest, step);
        ++stepsSeen_;
    }

    PositionSource src_;
    std::uint64_t lastRaw_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint64_t pos_ = 0;
    std::uint64_t lastPoll_ = 0;
    std::uint64_t lastChange_ = 0;
    std::uint64_t ringBytes_ = 0;
    std::uint64_t halfRingTicks_ = 0;
    std::uint64_t wrapMask_ = 0;
    std::uint64_t readTicks_ = 0;
    std::uint32_t frameBytes_ = 0;
    std::uint32_t ringFrames_ = 0;
    std::uint32_t granularity_ = 1;
    struct StepBucket {
        std::uint32_t count = 0;
        std::uint32_t largest = 1;
    };
    StepBucket steps_[32];  // by power of two
    std::uint32_t stepsSeen_ = 0;
    bool measuring_ = true;
    int shift_ = -1;
    bool freeRunning_ = false;
};

template <class Clock>
class BasicEngine {
public:
    // Slots must stay valid while the engine runs. An empty stream disables that direction.
    void configure(const EngineConfig& cfg, const HostPort& host, const DmaStream& in, const ChannelSlot* inSlots,
                   std::uint32_t inCount, const DmaStream& out, const ChannelSlot* outSlots, std::uint32_t outCount) {
        cfg_ = cfg;
        host_ = host;
        N_ = cfg.blockFrames;
        hasIn_ = static_cast<bool>(in);
        hasOut_ = static_cast<bool>(out);
        wander_ = (hasIn_ ? in.wanderFrames : 0.0) + (hasOut_ ? out.wanderFrames : 0.0);
        inStream_ = in;
        outStream_ = out;
        inPlan_ = {inSlots, inCount, in.ring, in.ringFrames, in.frameBytes, N_};
        outPlan_ = {outSlots, outCount, out.ring, out.ringFrames, out.frameBytes, N_};
        pull_ = selectPull(bytesPerSample(in.format), N_);
        push_ = selectPush(bytesPerSample(out.format), N_, out.frameBytes);
        lead_ = std::clamp(cfg.lead, 0.0, cfg.maxLead);
        stats.lead.store(lead_, std::memory_order_relaxed);
        stats.outputDistance.store(hasOut_ ? std::ceil(lead_ + out.fifoFrames) : 0.0, std::memory_order_relaxed);
    }

    // Prepares for a run; call on the real-time thread once the hardware is started.
    void begin() {
        nominalTpf_ = Clock::ticksPerSecond() / cfg_.rate;
        stats.blocks = 0;
        stats.late = 0;
        stats.slips = 0;
        stats.resyncs = 0;
        stats.meanTicks = 0;
        stats.maxTicks = 0;
        stats.deviceStalled = false;
        samplePos_ = 0;
        blocks_ = 0;
        meanTicks_ = 0;
        maxTicks_ = 0;
        half_ = 0;
        hostSignals_.store(false, std::memory_order_relaxed);
        overdue_ = false;
        lateRun_ = 0;
        episodes_ = 0;
        stallTicks_ = static_cast<std::uint64_t>(0.5 * Clock::ticksPerSecond());
        pauseTicks_ = static_cast<std::uint64_t>(200e-9 * Clock::ticksPerSecond());
        sleepTicks_ = static_cast<std::uint64_t>(1.5e-3 * Clock::ticksPerSecond());
        refreshWallClock();
        enterLock();
    }

    // Runs until `stop` becomes true.
    void run(const std::atomic<bool>& stop) {
        begin();
        while (!stop.load(std::memory_order_relaxed)) step();
    }

    // One pass of the spin loop. True when a block was processed.
    HYPER_INLINE bool step() {
        if (locking_) [[unlikely]] return lockStep();
        const std::uint64_t now = Clock::now();
        if (hasIn_) {
            if (available() < static_cast<std::int64_t>(N_)) {
                if (isBefore(now, windowTick_)) {
                    idle(now, windowTick_);
                    return false;
                }
                // The frame is due any moment: nothing but the register read stands in the way.
                in_.poll();
                if (available() < static_cast<std::int64_t>(N_)) {
                    // The render cursor may tick at the same instant, so give it an occasional look.
                    if (hasOut_ && (blocks_ & 7) == 0) out_.poll();
                    if (now - in_.lastChange() > stallTicks_ && isBefore(in_.lastChange(), now)) [[unlikely]] onStall();
                    return false;
                }
            }
        } else if (isBefore(now, fireTick_)) {
            idle(now, fireTick_);
            return false;
        }
        runBlock();
        return true;
    }

    // The host finished filling the current half (IASIO::outputReady). Any thread.
    void signalReady() {
        hostSignals_.store(true, std::memory_order_relaxed);
        ready_.fetch_add(1, std::memory_order_release);
    }

    // Position of the current block and the time it fired. Any thread, never blocks the engine.
    BlockTime position() const {
        for (;;) {
            // Seeing a value from a newer block implies seeing that block's odd sequence number too.
            const std::uint32_t a = posSeq_.load(std::memory_order_acquire);
            const BlockTime t{posSamples_.load(std::memory_order_acquire), posNs_.load(std::memory_order_acquire)};
            if (!(a & 1) && posSeq_.load(std::memory_order_relaxed) == a) return t;
            cpuRelax();
        }
    }

    double lead() const { return lead_; }
    std::uint64_t nextOutputFrame() const { return outNext_; }

    EngineStats stats;

private:
    // Captured frames that are certain to have reached memory and have not been read yet.
    HYPER_INLINE std::int64_t available() const {
        return static_cast<std::int64_t>(in_.pos() - inFifo_ - inNext_);
    }

    // Tick at which the next block can fire.
    HYPER_INLINE std::uint64_t inputDueTick() const { return in_.model.tickOf(inNext_ + inFifo_ + N_); }

    static HYPER_INLINE bool isBefore(std::uint64_t a, std::uint64_t b) { return static_cast<std::int64_t>(a - b) < 0; }

    // ---- acquiring the hardware ------------------------------------------------------------

    void enterLock() {
        locking_ = true;
        if (hasIn_) in_.attach(inStream_, nominalTpf_, cfg_.rate);
        if (hasOut_) out_.attach(outStream_, nominalTpf_, cfg_.rate);
        lockInFrom_ = in_.pos();
        lockOutFrom_ = out_.pos();
    }

    // Watches the cursors for 5 ms to learn their phase and step size before going live.
    HYPER_NOINLINE bool lockStep() {
        const std::uint64_t need =
            std::max<std::uint64_t>(64, static_cast<std::uint64_t>(cfg_.rate / 200)) + inStream_.fifoFrames;
        bool ready = true;
        const auto watch = [&](Cursor<Clock>& c, std::uint64_t from) {
            c.poll();
            if (c.pos() - from < need || c.model.edges() < 4) ready = false;
            const std::uint64_t now = Clock::now();
            if (isBefore(c.lastChange(), now) && now - c.lastChange() > stallTicks_) onStall();
        };
        if (hasIn_) watch(in_, lockInFrom_);
        if (hasOut_) watch(out_, lockOutFrom_);
        if (!ready) return false;

        locking_ = false;
        if (hasIn_) in_.settle();
        if (hasOut_) out_.settle();
        stats.deviceStalled.store(false, std::memory_order_relaxed);
        const auto guard = [&](const Cursor<Clock>& c) {
            const double g = std::max(0.1 * nominalTpf_, 3.0 * static_cast<double>(c.readTicks()));
            return static_cast<std::uint64_t>(std::min(g, 0.5 * nominalTpf_));
        };
        if (hasIn_) {
            inGuard_ = guard(in_);
            inFifo_ = inStream_.fifoFrames;
        }
        if (hasOut_) {
            outGuard_ = guard(out_);
            // A register that moves in steps of G can trail the hardware by G - 1 frames. Too small
            // a margin would lose samples without anything noticing, so assume the worst.
            safety_ = outStream_.fifoFrames + out_.granularity() - 1;
            scrubNext_ = out_.pos();
        }
        // Input becomes visible once per register step, so the unluckiest block waits this much longer.
        burst_ = hasIn_ ? in_.granularity() - std::gcd(N_, in_.granularity()) : 0;
        const std::uint32_t ring = std::min(hasIn_ ? inStream_.ringFrames : ~0u, hasOut_ ? outStream_.ringFrames : ~0u);
        catchUp_ = std::min<std::uint64_t>(ring / 2, std::max<std::uint64_t>(4ull * N_, static_cast<std::uint64_t>(cfg_.rate / 500)));
        graceUntil_ = blocks_ + static_cast<std::uint64_t>(cfg_.rate / 200) / N_ + 1;  // cold caches
        realign();
        return false;
    }

    HYPER_NOINLINE void onStall() {
        stats.deviceStalled.store(true, std::memory_order_relaxed);
        if (cfg_.sleepNs) cfg_.sleepNs(1'000'000);
        enterLock();
    }

    // ---- placing blocks in the render ring ---------------------------------------------------

    // Frames between the moment the next block can fire and the hardware fetching outNext_,
    // minus what the FIFO and capture bursts take away: the time actually available.
    double duplexSlack() const {
        const std::uint64_t fire = inputDueTick();
        const double cursor = out_.model.framesPast(fire, out_.pos());
        return static_cast<double>(static_cast<std::int64_t>(outNext_ - out_.pos())) - cursor - safety_ - burst_;
    }

    // Drops any backlog and starts over right at the cursors.
    HYPER_NOINLINE void realign() {
        const std::uint64_t oldIn = inNext_, oldOut = outNext_;
        if (hasIn_) {
            in_.poll();
            inNext_ = in_.pos() - inFifo_;
        }
        if (hasOut_) {
            out_.poll();
            outNext_ = out_.pos();
            if (hasIn_) {
                outNext_ += static_cast<std::uint64_t>(std::max(0.0, std::ceil(lead_ + wander_ / 2 - duplexSlack())));
            } else {
                const double past = out_.model.framesPast(Clock::now(), out_.pos());
                outNext_ += static_cast<std::uint64_t>(std::ceil(std::max(0.0, past) + safety_ + lead_));
            }
        }
        if (blocks_ > 0) samplePos_ += hasIn_ ? inNext_ - oldIn : outNext_ - oldOut;
        reindex();
        publishDistance();
        schedule();
    }

    // Moves the render position by whole frames while the stream keeps running.
    HYPER_NOINLINE void slip(std::int64_t frames) {
        if (frames > 0) {
            // Hold the last frame over the gap; a repeated sample is far less audible than a zero.
            const std::size_t fb = outStream_.frameBytes;
            const std::byte* last = outStream_.ring + std::size_t{out_.ringIndex(outNext_ + outStream_.ringFrames - 1)} * fb;
            for (std::int64_t i = 0; i < frames; ++i)
                copyFrame(outStream_.ring + std::size_t{out_.ringIndex(outNext_ + static_cast<std::uint64_t>(i))} * fb, last, fb);
            flushDmaWrites();
        }
        outNext_ += static_cast<std::uint64_t>(frames);
        bump(stats.slips, static_cast<std::uint64_t>(frames < 0 ? -frames : frames));
        reindex();
        publishDistance();
    }

    static void copyFrame(std::byte* dst, const std::byte* src, std::size_t n) { std::memcpy(dst, src, n); }
    static void clearFrames(std::byte* dst, std::size_t n) { std::memset(dst, 0, n); }

    // Capture and render on separate crystals drift apart by a sample every few seconds. Slack
    // normally lies in [lead, lead + 1); correct by one frame when it leaves that range. Positions
    // that are estimates move a little against each other without drifting, which needs more room.
    HYPER_NOINLINE void correctDrift() {
        const double slack = duplexSlack();
        if (slack < 0.5 * lead_)
            slip(static_cast<std::int64_t>(std::ceil(lead_ - slack)));
        else if (slack > lead_ + wander_ + 1.1)
            slip(-static_cast<std::int64_t>(std::floor(slack - lead_ - wander_)));
    }

    void reindex() {
        if (hasIn_) inIdx_ = in_.ringIndex(inNext_);
        if (hasOut_) outIdx_ = out_.ringIndex(outNext_);
    }

    void publishDistance() {
        stats.lead.store(lead_, std::memory_order_relaxed);
        if (!hasOut_) return;
        const double d = hasIn_ ? duplexSlack() + safety_ + burst_ : safety_ + lead_;
        const double old = stats.outputDistance.load(std::memory_order_relaxed);
        stats.outputDistance.store(d, std::memory_order_relaxed);
        if (std::lround(d) != std::lround(old)) stats.latencyEpoch.fetch_add(1, std::memory_order_relaxed);
    }

    HYPER_INLINE void schedule() {
        if (hasIn_) windowTick_ = inputDueTick() - inGuard_;
        if (hasOut_) {
            outWatch_ = out_.model.tickOf(out_.pos() + out_.granularity()) - outGuard_;
            if (!hasIn_) fireTick_ = out_.model.tickOf(outNext_, -(safety_ + lead_));
        }
    }

    // ---- the block ---------------------------------------------------------------------------

    HYPER_INLINE void runBlock() {
        const std::uint64_t fired = Clock::now();
        const unsigned half = half_;
        if (hasIn_) pull_(inPlan_, inIdx_, half);

        const BlockTime time{samplePos_, toSystemNs(fired)};
        posSeq_.store(posSeq_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        posSamples_.store(time.samplePosition, std::memory_order_release);
        posNs_.store(time.systemNs, std::memory_order_release);
        posSeq_.store(posSeq_.load(std::memory_order_relaxed) + 1, std::memory_order_release);

        const std::uint32_t reported = ready_.load(std::memory_order_relaxed);
        host_.process(host_.ctx, half, time);

        std::int64_t overshoot = -1;
        std::uint64_t done;
        if (hasOut_) {
            const std::uint64_t deadline = out_.model.tickOf(outNext_, -static_cast<double>(safety_));
            // A host that renders on another thread reports completion through outputReady().
            if (hostSignals_.load(std::memory_order_relaxed)) awaitHost(reported, deadline);
            push_(outPlan_, outIdx_, half);
            flushDmaWrites();
            done = Clock::now();
            overshoot = static_cast<std::int64_t>(done - deadline);
        } else {
            done = Clock::now();
        }

        half_ ^= 1;
        ++blocks_;
        samplePos_ += N_;
        if (hasIn_) {
            inNext_ += N_;
            if ((inIdx_ += N_) >= inPlan_.ringFrames) inIdx_ -= inPlan_.ringFrames;
        }
        if (hasOut_) {
            outNext_ += N_;
            if ((outIdx_ += N_) >= outPlan_.ringFrames) outIdx_ -= outPlan_.ringFrames;
        }
        account(done - fired);

        if (overshoot > 0) [[unlikely]]
            onLate(overshoot, fired);
        else
            lateRun_ = 0;
        if (hasIn_) {
            if (available() > static_cast<std::int64_t>(catchUp_)) [[unlikely]] resync();
            if (hasOut_ && (blocks_ & 63) == 0) correctDrift();
        }
        schedule();
    }

    // Waits for the report of the current block, but never past its deadline.
    HYPER_INLINE void awaitHost(std::uint32_t before, std::uint64_t deadline) {
        // A block that missed its deadline is still reported, just late. That report must not pass
        // for this block's. If it never comes the host has skipped one, and the count starts afresh.
        const std::uint32_t overdue = overdue_ && before == overdueSince_ ? 1 : 0;
        std::uint32_t reports;
        while ((reports = ready_.load(std::memory_order_acquire) - before) <= overdue && isBefore(Clock::now(), deadline))
            cpuRelax();
        overdue_ = reports == 0;
        overdueSince_ = before;
    }

    HYPER_INLINE void account(std::uint64_t ticks) {
        stats.blocks.store(blocks_, std::memory_order_relaxed);
        meanTicks_ += (static_cast<double>(ticks) - meanTicks_) * (1.0 / 1024);
        if (ticks > maxTicks_) {
            maxTicks_ = ticks;
            stats.maxTicks.store(ticks, std::memory_order_relaxed);
        }
        if ((blocks_ & 255) == 0) {
            stats.meanTicks.store(meanTicks_, std::memory_order_relaxed);
            stats.ticksPerFrame.store((hasOut_ ? out_ : in_).model.ticksPerFrame(), std::memory_order_relaxed);
        }
    }

    // ---- when things go wrong ----------------------------------------------------------------

    static void bump(std::atomic<std::uint64_t>& a, std::uint64_t by = 1) {
        a.store(a.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
    }

    HYPER_NOINLINE void resync() {
        bump(stats.resyncs);
        realign();
    }

    HYPER_NOINLINE void onLate(std::int64_t overshoot, std::uint64_t fired) {
        bump(stats.late);
        // Written behind the cursor: clear it again or it would sound one ring lap later.
        const std::uint64_t written = outNext_ - N_;
        if (static_cast<std::int64_t>(scrubNext_ - written) > 0) scrubNext_ = written;

        if (static_cast<double>(overshoot) > static_cast<double>(catchUp_) * out_.model.ticksPerFrame()) {
            resync();
            return;
        }
        // One stall delays a whole run of blocks and is a single event. A run that does not end is
        // a callback that is too slow for the lead, which has to count again and again.
        if (lateRun_++ % std::max(1u, 32 / N_) != 0 || !cfg_.adaptive || blocks_ < graceUntil_) return;
        episode_[episodes_ % 3] = {fired, overshoot};
        if (++episodes_ < 3) return;
        const auto& oldest = episode_[episodes_ % 3];
        if (static_cast<double>(fired - oldest.tick) > Clock::ticksPerSecond()) return;

        // Three in a second: grow by what the mildest one needed. Outliers do not count.
        const std::int64_t least = std::min({episode_[0].overshoot, episode_[1].overshoot, episode_[2].overshoot});
        episodes_ = 0;
        const double grown = lead_ + 1.25 * static_cast<double>(least) / out_.model.ticksPerFrame() + 0.02;
        lead_ = std::min(grown, cfg_.maxLead);
        if (hasIn_) {
            const double missing = lead_ - duplexSlack();
            if (missing > 0) slip(static_cast<std::int64_t>(std::ceil(missing)));
        }
        publishDistance();
    }

    // ---- idle time ---------------------------------------------------------------------------

    // Everything that is not a block happens here, and only while it cannot delay one.
    HYPER_INLINE void idle(std::uint64_t now, std::uint64_t until) {
        const std::uint64_t left = until - now;
        if (hasOut_) {
            if (!isBefore(now, outWatch_) && left > out_.readTicks()) {
                if (out_.poll())
                    schedule();
                else if (now - out_.lastChange() > stallTicks_ && isBefore(out_.lastChange(), now)) [[unlikely]]
                    onStall();
                return;
            }
            if (scrub()) return;
        }
        if (now - wallTick_ > wallRefresh_) [[unlikely]] {
            refreshWallClock();
            return;
        }
        if (cfg_.sleepNs && left > sleepTicks_) [[unlikely]] {
            cfg_.sleepNs(static_cast<std::uint64_t>(static_cast<double>(left - sleepTicks_ / 2) * nsPerTick_));
            return;
        }
        if (left > pauseTicks_) cpuRelax();
    }

    // Clears frames the hardware has finished with, so a missed deadline plays silence rather than
    // whatever was in the ring one lap ago.
    HYPER_INLINE bool scrub() {
        const std::int64_t done = static_cast<std::int64_t>(out_.pos() - scrubNext_) - out_.granularity();
        if (done <= 0) return false;
        if (done > static_cast<std::int64_t>(outStream_.ringFrames) / 2) [[unlikely]]
            scrubNext_ = out_.pos() - outStream_.ringFrames / 2;
        const std::uint32_t idx = out_.ringIndex(scrubNext_);
        const std::uint32_t n = std::min({static_cast<std::uint32_t>(std::min<std::int64_t>(done, 8)), outStream_.ringFrames - idx});
        clearFrames(outStream_.ring + std::size_t{idx} * outStream_.frameBytes, std::size_t{n} * outStream_.frameBytes);
        scrubNext_ += n;
        return true;
    }

    void refreshWallClock() {
        nsPerTick_ = 1e9 / Clock::ticksPerSecond();
        wallRefresh_ = static_cast<std::uint64_t>(10e-3 * Clock::ticksPerSecond());
        wallTick_ = Clock::now();
        wallNs_ = host_.systemNs ? host_.systemNs() : 0;
    }

    HYPER_INLINE std::uint64_t toSystemNs(std::uint64_t tick) const {
        return wallNs_ + static_cast<std::uint64_t>(static_cast<std::int64_t>(
                             static_cast<double>(static_cast<std::int64_t>(tick - wallTick_)) * nsPerTick_));
    }

    struct Episode {
        std::uint64_t tick = 0;
        std::int64_t overshoot = 0;
    };

    // Hot, private to the real-time thread.
    alignas(kCacheLine) Cursor<Clock> in_;
    alignas(kCacheLine) Cursor<Clock> out_;
    alignas(kCacheLine) std::uint64_t windowTick_ = 0;
    std::uint64_t fireTick_ = 0;
    std::uint64_t outWatch_ = 0;
    std::uint64_t inNext_ = 0;
    std::uint64_t outNext_ = 0;
    std::uint64_t scrubNext_ = 0;
    std::uint64_t blocks_ = 0;
    std::uint64_t samplePos_ = 0;
    std::uint32_t N_ = 1;
    std::uint32_t inIdx_ = 0;
    std::uint32_t outIdx_ = 0;
    std::uint32_t safety_ = 0;
    std::uint32_t burst_ = 0;
    std::uint32_t inFifo_ = 0;
    unsigned half_ = 0;
    bool hasIn_ = false;
    bool hasOut_ = false;
    bool locking_ = true;
    CopyFn pull_ = nullptr;
    CopyFn push_ = nullptr;
    CopyPlan inPlan_;
    CopyPlan outPlan_;
    HostPort host_;
    double wander_ = 0;  // samples by which the two positions may move against each other
    double lead_ = 0.1;
    double meanTicks_ = 0;
    std::uint64_t maxTicks_ = 0;
    std::uint64_t inGuard_ = 0;
    std::uint64_t outGuard_ = 0;
    std::uint64_t pauseTicks_ = 0;
    std::uint64_t sleepTicks_ = 0;
    std::uint64_t stallTicks_ = 0;
    std::uint64_t wallTick_ = 0;
    std::uint64_t wallNs_ = 0;
    std::uint64_t wallRefresh_ = 0;
    double nsPerTick_ = 1.0;

    // Rarely touched.
    EngineConfig cfg_;
    DmaStream inStream_;
    DmaStream outStream_;
    double nominalTpf_ = 1.0;
    std::uint64_t catchUp_ = 0;
    std::uint64_t graceUntil_ = 0;
    std::uint64_t lockInFrom_ = 0;
    std::uint64_t lockOutFrom_ = 0;
    std::uint32_t overdueSince_ = 0;  // report count when a block went out unreported
    bool overdue_ = false;
    std::uint32_t lateRun_ = 0;
    std::uint32_t episodes_ = 0;
    Episode episode_[3];

    // Shared with host threads, away from the hot lines.
    alignas(kCacheLine) std::atomic<std::uint32_t> ready_{0};
    std::atomic<bool> hostSignals_{false};
    alignas(kCacheLine) std::atomic<std::uint32_t> posSeq_{0};
    std::atomic<std::uint64_t> posSamples_{0};
    std::atomic<std::uint64_t> posNs_{0};
};

using Engine = BasicEngine<TickClock>;

}  // namespace hyperasio
