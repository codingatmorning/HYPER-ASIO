// The smoothing between Windows' periods and the engine, on a virtual clock, and sample conversion.
#include <cstring>
#include <limits>
#include <random>
#include <vector>

#include "check.h"
#include "device/convert.h"
#include "device/paced_ring.h"
#include "virtual_rig.h"

using namespace hyperasio;

namespace {

constexpr double kTicksPerSecond = 3e9;

// Reports come at a steady rate (off by `ppm`), but late by a random amount and now and then by a lot.
// The position has to move evenly and must never claim something that is not true yet.
void pacing(bool render, double rate, std::uint32_t period, double ppm) {
    PacedRing ring;
    const auto layout = PacedRing::layout(render, period, static_cast<std::uint32_t>(rate * 0.0003), static_cast<std::uint32_t>(rate * 0.001), 960);
    ring.reset(render, layout, rate, kTicksPerSecond);
    std::mt19937 random(7);
    std::exponential_distribution<double> late(1 / 40e-6);
    const double perFrame = kTicksPerSecond / (rate * (1 + ppm * 1e-6));
    const std::uint64_t start = 1'000'000'000;
    std::uint64_t copied = ring.position(start) + layout.behind, last = 0;
    double lo = 1e9, hi = -1e9;
    for (int k = 1; k < 4000; ++k) {
        const double due = static_cast<double>(start) + k * period * perFrame;
        const double delay = std::min(late(random), 300e-6) + (k % 500 == 499 ? 1.2e-3 : 0);
        const auto now = static_cast<std::uint64_t>(due + delay * kTicksPerSecond);
        // Just before the report.
        const std::uint64_t before = ring.position(now - 1);
        CHECK(before >= last);
        if (render)
            CHECK(before <= copied);  // the engine clears what is behind the position
        else
            CHECK(before <= copied + layout.fifoFrames);  // and reads what is a FIFO behind it
        copied += period;
        ring.advance(now, period);
        CHECK(ring.settled() == (k >= static_cast<int>(PacedRing::kSettled)));
        last = ring.position(now);
        CHECK(last >= before);
        if (k < 1000) continue;
        // Against where the clock really is.
        const double error = static_cast<double>(last) - (static_cast<double>(now - start) / perFrame + static_cast<double>(ring.ringFrames()) * 4 - layout.behind);
        lo = std::min(lo, error);
        hi = std::max(hi, error);
        if (render) {
            // Everything the engine believes to be still changeable is.
            CHECK(static_cast<double>(last + layout.fifoFrames) >= static_cast<double>(copied));
        }
    }
    std::printf("  %s %.0f Hz, period %u, %+.0f ppm: off by %.2f to %.2f samples\n", render ? "render " : "capture", rate, period, ppm, lo, hi);
    CHECK(hi - lo < 2.5 * rate / 48000);
}

void interruption() {
    PacedRing ring;
    const auto layout = PacedRing::layout(true, 144, 16, 48, 960);
    ring.reset(true, layout, 48000, kTicksPerSecond);
    std::uint64_t now = 5'000'000'000;
    const auto period = static_cast<std::uint64_t>(144 * kTicksPerSecond / 48000);
    for (int i = 0; i < 100; ++i) ring.advance(now += period, 144);
    const std::uint64_t at = ring.position(now);
    CHECK(ring.position(now + 20 * period) == at + 144 + 48);  // stops at what was copied
    now += 200 * period;
    ring.advance(now, 144);
    CHECK(!ring.settled() && ring.position(now) >= at + 144 + 48);
    for (int i = 0; i < 100; ++i) ring.advance(now += period, 144);
    CHECK(ring.settled());
    const std::uint64_t again = ring.position(now);
    CHECK(ring.position(now + period / 2) - again == 72);
}

// A late period or a lost one: the position is back in step soon, not after thousands of periods.
void lostPeriod() {
    PacedRing ring;
    const auto layout = PacedRing::layout(true, 144, 16, 48, 960);
    ring.reset(true, layout, 48000, kTicksPerSecond);
    std::uint64_t now = 5'000'000'000;
    const auto period = static_cast<std::uint64_t>(144 * kTicksPerSecond / 48000);
    for (int i = 0; i < 100; ++i) ring.advance(now += period, 144);
    const std::uint64_t before = ring.position(now);
    now += period;
    for (int i = 0; i < 30; ++i) ring.advance(now += period, 144);
    CHECK(ring.settled() && ring.position(now) == before + 30 * 144);
    CHECK(ring.position(now + period / 2) == before + 30 * 144 + 72);
}

// Two such rings with the engine between them, looped back: what a program hears through Windows.
void throughEngine(std::uint32_t block, std::uint32_t period, double jitterSeconds, double inputPpm) {
    using test::ManualClock;
    constexpr double kFrame = ManualClock::kTicksPerFrame;
    struct Side {
        PacedRing ring;
        PacedRing::Layout layout;
        std::vector<std::int32_t> memory;
        DmaStream stream;
        double period, due;
        double woken = 0;
        std::int32_t sample[2] = {};
        std::vector<std::int32_t> halves;
        ChannelSlot slot;
    };
    Side in, out;
    ManualClock::tick = 1'000'000'000;
    for (Side* s : {&in, &out}) {
        const bool render = s == &out;
        s->layout = PacedRing::layout(render, period, 15, render ? 48 : 24, 1000);
        s->ring.reset(render, s->layout, 48000, ManualClock::ticksPerSecond());
        s->memory.assign(s->layout.ringFrames, 0);
        s->period = period * kFrame * (render ? 1 : 1 + inputPpm * 1e-6);
        s->due = 1e9 + s->period * (render ? 1 : 1.37);
        s->stream.ring = reinterpret_cast<std::byte*>(s->memory.data());
        s->stream.ringFrames = s->layout.ringFrames;
        s->stream.channels = 1;
        s->stream.frameBytes = 4;
        s->stream.fifoFrames = s->layout.fifoFrames;
        s->stream.wanderFrames = 3;
        s->stream.position.ctx = s;
        s->stream.position.poll = [](void* p) {
            auto& side = *static_cast<Side*>(p);
            return side.ring.position(ManualClock::tick) % side.layout.ringFrames * 4;
        };
        s->halves.assign(2 * block, 0);
        for (int h = 0; h < 2; ++h) s->slot.half[h] = reinterpret_cast<std::byte*>(s->halves.data() + h * block);
    }
    std::mt19937 random(3);
    std::exponential_distribution<double> late(1 / jitterSeconds);
    const auto wake = [&](Side& s) { s.woken = s.due + std::min(late(random), 400e-6) * ManualClock::ticksPerSecond(); };
    wake(in);
    wake(out);
    std::vector<std::int32_t> wire(1 << 16, 0);
    std::uint64_t played = 4 * period, recorded = 0;
    const auto windows = [&] {
        const auto now = static_cast<double>(ManualClock::tick);
        if (now >= out.woken) {
            for (std::uint32_t i = 0; i < period; ++i) wire[played++ & 0xffff] = out.memory[(out.ring.index() + i) % out.layout.ringFrames];
            out.ring.advance(ManualClock::tick, period);
            out.due += out.period;
            wake(out);
        }
        if (now >= in.woken) {
            for (std::uint32_t i = 0; i < period; ++i) in.memory[(in.ring.index() + i) % in.layout.ringFrames] = wire[recorded++ & 0xffff];
            in.ring.advance(ManualClock::tick, period);
            in.due += in.period;
            wake(in);
        }
    };
    while (!in.ring.settled() || !out.ring.settled()) ManualClock::tick += 1000, windows();

    struct Program {
        Side *in, *out;
        std::uint32_t block;
        std::int32_t next = 1, last = 0;
        std::uint64_t samples = 0, jumps = 0;
    } program{&in, &out, block};
    HostPort port{&program, [](void* ctx, unsigned half, const BlockTime&) {
                      auto& p = *static_cast<Program*>(ctx);
                      for (std::uint32_t i = 0; i < p.block; ++i) {
                          const std::int32_t v = p.in->halves[half * p.block + i];
                          if (p.last && v != p.last + 1) ++p.jumps;
                          if (v) p.last = v, ++p.samples;
                          p.out->halves[half * p.block + i] = p.next++;
                      }
                  },
                  [] { return ManualClock::tick / 2400; }};
    BasicEngine<ManualClock> engine;
    EngineConfig config;
    config.blockFrames = block;
    engine.configure(config, port, in.stream, &in.slot, 1, out.stream, &out.slot, 1);
    engine.begin();
    const auto run = [&](double seconds) {
        for (const auto end = ManualClock::tick + static_cast<std::uint64_t>(seconds * ManualClock::ticksPerSecond()); ManualClock::tick < end;) {
            ManualClock::tick += static_cast<std::uint64_t>(kFrame / 25);
            windows();
            engine.step();
        }
    };
    run(1);
    const std::uint64_t jumps = program.jumps, samples = program.samples, lateBefore = engine.stats.late;
    run(6);
    std::printf("  block %u, period %u, wake-ups %.0f us late on average, input %+.0f ppm: %llu samples, %llu jumps (%llu in the first second), "
                "%llu late, lead %.1f\n", block, period, jitterSeconds * 1e6, inputPpm, static_cast<unsigned long long>(program.samples - samples),
                static_cast<unsigned long long>(program.jumps - jumps), static_cast<unsigned long long>(jumps),
                static_cast<unsigned long long>(engine.stats.late - lateBefore), engine.lead());
    CHECK(program.samples - samples > 280000);
    // Different clocks have to slip a sample now and then, in this case one every 1 / (ppm * rate) seconds.
    CHECK(static_cast<double>(program.jumps - jumps) <= 4 + 2 * std::abs(inputPpm) * 1e-6 * 48000 * 6);
    CHECK(engine.stats.resyncs == 0);
}

template <class T>
std::vector<std::byte> bytes(std::initializer_list<T> v) {
    std::vector<std::byte> b(v.size() * sizeof(T));
    std::memcpy(b.data(), std::data(v), b.size());
    return b;
}

void conversion() {
    const SampleFormat all[] = {SampleFormat::Int16, SampleFormat::Int24, SampleFormat::Int32, SampleFormat::Float32};
    const auto source = bytes<std::int16_t>({0, 1, -1, 32767, -32768, 12345});
    for (SampleFormat f : all) {  // there and back without loss
        std::vector<std::byte> there(6 * 4), back(source.size());
        convertFrames(there.data(), f, 2, source.data(), SampleFormat::Int16, 2, 3);
        convertFrames(back.data(), SampleFormat::Int16, 2, there.data(), f, 2, 3);
        CHECK(back == source);
    }
    std::int32_t out[6];
    const auto loud = bytes<float>({1.0f, -1.0f, 2.0f, -2.0f, std::numeric_limits<float>::quiet_NaN(), 0.5f});
    convertFrames(reinterpret_cast<std::byte*>(out), SampleFormat::Int32, 1, loud.data(), SampleFormat::Float32, 1, 6);
    CHECK(out[0] == 2147483647 && out[1] == -2147483647 - 1 && out[2] == 2147483647 && out[3] == out[1] && out[4] == 0 && out[5] == 1 << 30);
    std::int16_t wide[9];
    convertFrames(reinterpret_cast<std::byte*>(wide), SampleFormat::Int16, 3, source.data(), SampleFormat::Int16, 2, 3);
    CHECK(wide[0] == 0 && wide[1] == 1 && wide[2] == 0 && wide[3] == -1 && wide[6] == -32768 && wide[8] == 0);
    convertFrames(reinterpret_cast<std::byte*>(wide), SampleFormat::Int16, 1, source.data(), SampleFormat::Int16, 2, 3);
    CHECK(wide[0] == 0 && wide[1] == -1 && wide[2] == -32768);
}

}  // namespace

int main() {
    for (double ppm : {0.0, 300.0, -300.0})
        for (bool render : {true, false}) {
            pacing(render, 48000, 144, ppm);
            pacing(render, 48000, 480, ppm);
            pacing(render, 192000, 512, ppm);
        }
    interruption();
    lostPeriod();
    for (double jitter : {1e-6, 40e-6, 100e-6}) {
        throughEngine(1, 144, jitter, 0);
        throughEngine(1, 480, jitter, 0);
        throughEngine(64, 144, jitter, 0);
        throughEngine(1, 144, jitter, 100);
    }
    conversion();
    return testResult("paced_ring_test");
}
