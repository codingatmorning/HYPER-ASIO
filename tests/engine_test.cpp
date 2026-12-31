#include <algorithm>
#include <cmath>
#include <map>

#include "check.h"
#include "virtual_rig.h"

using namespace hyperasio;
using namespace hyperasio::test;

namespace {

SimConfig sim(std::uint32_t in, std::uint32_t out) {
    SimConfig s;
    s.inputs = in;
    s.outputs = out;
    return s;
}

EngineConfig block(std::uint32_t n, double lead = 0.1) {
    EngineConfig c;
    c.blockFrames = n;
    c.lead = lead;
    return c;
}

// The headline number: a one-sample block committed a tenth of a sample before its fetch.
void subSampleLead() {
    Rig r(sim(0, 2), block(1, 0.1));
    std::map<std::int32_t, double> written;
    r.host = [&](double at, std::uint64_t pos, const std::int32_t*, std::int32_t* out) {
        out[0] = static_cast<std::int32_t>(pos + 1);
        written[out[0]] = at;
    };
    r.run(4000);
    double lo = 1e9, hi = 0;
    std::int32_t expect = 1;
    for (const Fetch& f : r.fetches) {
        if (!f.value) continue;
        CHECK_MSG(f.value == expect, "fetched %d, expected %d", f.value, expect);
        expect = f.value + 1;
        const double margin = f.time - written[f.value];
        lo = std::min(lo, margin), hi = std::max(hi, margin);
    }
    std::printf("  output-only, 1-sample block: committed %.3f..%.3f samples before the fetch\n", lo, hi);
    CHECK(expect > 3000);
    CHECK(lo > 0.05 && hi < 0.15);
    CHECK(r.engine.stats.late == 0);
}

struct Loop {
    std::int64_t roundTrip = -1;  // samples, constant over the run or -1
    std::uint64_t late = 0;
    std::uint64_t compared = 0;
};

Loop measureLoop(const SimConfig& s, const EngineConfig& c, double cost = 0, double frames = 4000) {
    Rig r(s, c);
    r.callbackCost = cost;
    Loop res;
    std::int64_t trip = -1;
    bool constant = true;
    r.host = [&](double, std::uint64_t pos, const std::int32_t* in, std::int32_t* out) {
        for (std::uint32_t i = 0; i < c.blockFrames; ++i) {
            const auto p = static_cast<std::int64_t>(pos + i);
            if (in[i]) {
                const std::int64_t t = p + 1 - in[i];
                if (trip < 0) trip = t;
                if (t != trip) constant = false;
                ++res.compared;
            } else if (trip >= 0) {
                constant = false;  // a dropout
            }
            out[i] = static_cast<std::int32_t>(p + 1);
        }
    };
    r.run(frames);
    res.roundTrip = constant ? trip : -1;
    res.late = r.engine.stats.late;
    return res;
}

void minimalRoundTrip() {
    for (double phase : {0.0, 0.25, 0.5, 0.85}) {
        SimConfig s = sim(2, 2);
        s.capturePhase = phase;
        const Loop l = measureLoop(s, block(1));
        std::printf("  duplex, 1-sample block, capture phase %.2f: round trip %lld samples\n", phase,
                    static_cast<long long>(l.roundTrip));
        CHECK_MSG(l.roundTrip == (phase > 0.9 ? 3 : 2), "phase %.2f", phase);
        CHECK(l.late == 0);
        CHECK(l.compared > 3000);
    }
}

// FIFOs, coarse registers, odd block sizes, wrap-around: never a wrong, lost or repeated sample.
void hardwareSweep() {
    int runs = 0;
    for (std::uint32_t n : {1u, 2u, 3u, 16u, 64u, 100u})
        for (std::uint32_t step : {1u, 2u, 4u, 32u})
            for (std::uint32_t fifo : {0u, 8u, 32u})
                for (bool freeRunning : {false, true}) {
                    SimConfig s = sim(2, 2);
                    s.ringFrames = 960;
                    s.outStep = s.inStep = step;
                    s.outFifo = s.inFifo = fifo;
                    s.freeRunningRegister = freeRunning;
                    s.capturePhase = 0.3;
                    const Loop l = measureLoop(s, block(n), 0, 2500);
                    CHECK_MSG(l.roundTrip > 0 && l.late == 0 && l.compared > 1000,
                              "n=%u step=%u fifo=%u free=%d: trip=%lld late=%llu compared=%llu", n, step, fifo, freeRunning,
                              static_cast<long long>(l.roundTrip), static_cast<unsigned long long>(l.late),
                              static_cast<unsigned long long>(l.compared));
                    // One block, both FIFOs, the remainder of both register steps, one frame of phase each way.
                    const std::int64_t bound = n + 2 * fifo + 2 * (step - 1) + 2;
                    CHECK_MSG(l.roundTrip <= bound, "n=%u step=%u fifo=%u: %lld > %lld", n, step, fifo,
                              static_cast<long long>(l.roundTrip), static_cast<long long>(bound));
                    ++runs;
                }
    if (!g_failures) std::printf("  %d hardware configurations looped back without a lost or repeated sample\n", runs);
}

// Jumps of the position register while the engine is still measuring must not cost latency.
void registerGlitchIsForgotten() {
    Rig r(sim(2, 2), block(1, 0.1));
    std::int64_t trip = 0;
    r.host = [&](double, std::uint64_t pos, const std::int32_t* in, std::int32_t* out) {
        if (in[0]) trip = static_cast<std::int64_t>(pos) + 1 - in[0];
        out[0] = static_cast<std::int32_t>(pos + 1);
    };
    for (int glitch = 0; glitch < 5; ++glitch) {
        r.run(20);
        for (int i = 0; i < 2800; ++i) {  // registers stand still for 28 samples while being polled
            ManualClock::tick += static_cast<std::uint64_t>(Rig::kFrame / 100);
            r.engine.step();
        }
    }
    r.run(3000);
    CHECK_MSG(trip == 2, "round trip %lld", static_cast<long long>(trip));
}

// A callback slower than the lead must end up with a lead it can meet, and no bigger.
void adaptsToSlowCallback() {
    Rig r(sim(0, 2), block(1, 0.1));
    r.callbackCost = 0.4;
    r.run(10000);
    const std::uint64_t early = r.engine.stats.late;
    r.run(20000);
    std::printf("  callback needs 0.40 samples: lead settled at %.2f after %llu late blocks\n", r.engine.lead(),
                static_cast<unsigned long long>(early));
    CHECK(early > 0);
    CHECK(r.engine.stats.late == early);
    CHECK(r.engine.lead() > 0.40 && r.engine.lead() < 0.60);

    EngineConfig fixed = block(1, 0.1);
    fixed.adaptive = false;
    Rig f(sim(0, 2), fixed);
    f.callbackCost = 0.4;
    f.run(5000);
    CHECK(f.engine.lead() == 0.1);
}

void isolatedStallKeepsLatency() {
    Rig r(sim(2, 2), block(1, 0.1));
    std::int64_t trip = 0;
    r.host = [&](double, std::uint64_t pos, const std::int32_t* in, std::int32_t* out) {
        if (in[0]) trip = static_cast<std::int64_t>(pos) + 1 - in[0];
        out[0] = static_cast<std::int32_t>(pos + 1);
    };
    r.run(5000);
    CHECK(trip == 2);
    r.pass(20.3);  // descheduled for 20 samples
    r.run(5000);
    CHECK(r.engine.stats.late >= 18 && r.engine.stats.late <= 22);
    CHECK(r.engine.stats.resyncs == 0);
    CHECK(r.engine.lead() == 0.1);
    CHECK(trip == 2);
}

void survivesLongStall() {
    for (bool duplex : {false, true}) {
        Rig r(sim(duplex ? 2 : 0, 2), block(1, 0.1));
        std::uint64_t last = 0;
        double lastAt = 0;
        r.host = [&](double at, std::uint64_t pos, const std::int32_t*, std::int32_t* out) {
            last = pos, lastAt = at;
            out[0] = static_cast<std::int32_t>(pos + 1);
        };
        r.run(2000);
        const std::uint64_t before = last;
        const double beforeAt = lastAt;
        r.pass(3.3 * 1024 + 0.4);  // more than three laps of the ring
        r.fetches.clear();
        r.run(2000);
        CHECK(r.engine.stats.resyncs == 1);
        // The sample position keeps counting real time across the gap.
        const double error = static_cast<double>(last - before) - (lastAt - beforeAt);
        CHECK_MSG(std::fabs(error) <= 1.5, "position off by %.2f", error);
        std::uint64_t good = 0;
        for (std::size_t i = 1; i < r.fetches.size(); ++i) good += r.fetches[i].value == r.fetches[i - 1].value + 1;
        CHECK_MSG(good > 1950, "%llu", static_cast<unsigned long long>(good));
    }
}

// A missed deadline must play silence, not audio from one lap ago.
void stallPlaysSilence() {
    Rig r(sim(0, 2), block(1, 0.1));
    r.host = [&](double, std::uint64_t, const std::int32_t*, std::int32_t* out) { out[0] = 12345; };
    r.run(5000);
    r.fetches.clear();
    r.pass(200);
    std::uint64_t stale = 0;
    for (const Fetch& f : r.fetches) stale += f.value != 0;
    CHECK_MSG(stale <= 2, "%llu stale frames", static_cast<unsigned long long>(stale));
    r.run(3000);
    r.fetches.clear();
    r.run(1000);
    for (const Fetch& f : r.fetches) CHECK(f.value == 12345);
}

void separateCrystals() {
    for (double ppm : {-500.0, 500.0}) {
        SimConfig s = sim(2, 2);
        s.captureDriftPpm = ppm;
        Rig r(s, block(1, 0.1));
        r.run(100000, 50);  // 50 samples of drift
        const auto slips = static_cast<double>(r.engine.stats.slips.load());
        std::printf("  %+.0f ppm between converters: %.0f slips, %llu late, lead %.2f\n", ppm, slips,
                    static_cast<unsigned long long>(r.engine.stats.late.load()), r.engine.lead());
        CHECK(std::fabs(slips - 50) <= 2);
        CHECK(r.engine.stats.late < 200);
        CHECK(r.engine.lead() < 0.3);
        CHECK(r.engine.stats.resyncs == 0);
    }
}

void modelIgnoresLatePolls() {
    PositionModel m;
    constexpr double tpf = 58333.0 * 1.0001;  // the crystal is 100 ppm off nominal
    m.reset(58333.0, 48000, 0, 0);
    std::uint64_t t = 0, last = 0;
    std::uint32_t rng = 1;
    double worst = 0;
    for (int i = 0; i < 8000000; ++i) {  // about a second of audio
        const std::uint64_t before = t;
        rng = rng * 1664525u + 1013904223u;
        t += 300 + (rng >> 24);
        if ((rng & 0xffff) == 7) t += 2'000'000;  // the thread loses the CPU for ~0.7 ms
        const auto pos = static_cast<std::uint64_t>(static_cast<double>(t) / tpf);
        if (pos != last) {
            m.onEdge(before, t, pos);
            last = pos;
            if (i > 100000) worst = std::max(worst, std::fabs(m.framesPast(t, pos) - (static_cast<double>(t) / tpf - static_cast<double>(pos))));
        }
    }
    std::printf("  cursor estimate: worst error %.4f samples with 0.7 ms scheduling gaps\n", worst);
    CHECK(worst < 0.03);
    CHECK_MSG(std::fabs(m.ticksPerFrame() / tpf - 1) < 2e-5, "%.2g", m.ticksPerFrame() / tpf - 1);
}

// A host that renders on its own thread misses one deadline. Its late report must not be taken for
// the next block, which would then go out half finished although it is on time.
void lateReportIsNotTheNextBlocks() {
    static Rig* rig;
    struct Job {
        std::int32_t id;
        std::int32_t* out;
        double cost;
    };
    static std::vector<Job> jobs;
    static double busyUntil;
    static std::size_t next;
    constexpr std::int32_t kSlow = 20;

    Rig r(sim(0, 1), block(32, 16));
    rig = &r;
    jobs.clear();
    next = 0;
    r.run(400);
    r.host = [&](double at, std::uint64_t, const std::int32_t*, std::int32_t* out) {
        const auto id = static_cast<std::int32_t>(jobs.size()) + 1;
        jobs.push_back({id, out, id == kSlow ? 40.0 : 5.0});
        if (next + 1 == jobs.size()) busyUntil = at + jobs.back().cost;
    };
    ManualClock::onRead = [] {
        rig->pass(0.002);
        if (next >= jobs.size() || rig->now() < busyUntil) return;
        std::fill_n(jobs[next].out, 32, jobs[next].id);
        rig->engine.signalReady();
        if (++next < jobs.size()) busyUntil += jobs[next].cost;
    };
    r.run(32 * 60);
    ManualClock::onRead = nullptr;

    std::map<std::int32_t, int> played;
    for (const Fetch& f : r.fetches) ++played[f.value];
    // The first block goes out before the engine can know that this host reports at all. In place
    // of the slow one the same half plays again.
    for (std::int32_t id = 2; id < 50; ++id)
        if (id != kSlow && id != kSlow - 2) CHECK_MSG(played[id] == 32, "block %d: %d of 32 samples played", id, played[id]);
    CHECK(played[kSlow] == 0 && played[kSlow - 2] > 32);
}

}  // namespace

// With an argument, runs that case only, so ctest can run them side by side.
int main(int argc, char** argv) {
    const struct {
        const char* name;
        void (*run)();
    } cases[] = {
        {"sub_sample_lead", subSampleLead},     {"round_trip", minimalRoundTrip},
        {"hardware_sweep", hardwareSweep},      {"slow_callback", adaptsToSlowCallback},
        {"stall", isolatedStallKeepsLatency},   {"long_stall", survivesLongStall},
        {"stall_silence", stallPlaysSilence},   {"drift", separateCrystals},
        {"position_model", modelIgnoresLatePolls}, {"register_glitch", registerGlitchIsForgotten},
        {"late_report", lateReportIsNotTheNextBlocks},
    };
    int ran = 0;
    for (const auto& c : cases)
        if (argc < 2 || !std::strcmp(argv[1], c.name)) c.run(), ++ran;
    CHECK(ran > 0);
    return testResult(argc < 2 ? "engine_test" : argv[1]);
}
