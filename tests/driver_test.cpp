// Drives the complete driver through IASIO, in real time, with the simulated controller looping its
// output back to its input. Runs on Linux and, unchanged, on Windows.
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#include "check.h"
#include "driver/driver.h"
#include "host.h"

using namespace hyperasio;
using namespace hyperasio::asio;
using hyperasio::test::Host;

namespace {

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

IASIO* newDriver() {
    Settings s;
    s.backend = "sim";
    IASIO* d = new Driver(s, &createDevice);
    CHECK(d->init(nullptr) == True);
    return d;
}

void contract() {
    CHECK(Driver::liveObjects() == 0);
    Settings bad;
    bad.backend = "nonsense";
    IASIO* broken = new Driver(bad, &createDevice);
    CHECK(broken->init(nullptr) == False);
    char message[124] = {};
    broken->getErrorMessage(message);
    CHECK(std::strstr(message, "nonsense"));
    Long a, b, c, d4;
    CHECK(broken->getChannels(&a, &b) == ASE_NotPresent);
    CHECK(broken->start() == ASE_InvalidMode);
    broken->Release();

    IASIO* d = newDriver();
    void* p = nullptr;
    CHECK(d->QueryInterface(CLSID_HyperAsio, &p) == S_OK && p == d);
    CHECK(d->Release() == 1);
    CHECK(d->QueryInterface(GUID{1, 2, 3, {}}, &p) == E_NOINTERFACE && !p);

    char name[32];
    d->getDriverName(name);
    CHECK(!std::strcmp(name, "HYPER-ASIO"));
    CHECK(d->getChannels(&a, &b) == ASE_OK && a == 2 && b == 2);
    CHECK(d->getBufferSize(&a, &b, &c, &d4) == ASE_OK && a == 1 && c == 1 && d4 == 1);
    CHECK(d->canSampleRate(384000) == ASE_OK && d->canSampleRate(1e7) == ASE_NoClock);
    ClockSource clock[2];
    Long n = 2;
    CHECK(d->getClockSources(clock, &n) == ASE_OK && n == 1 && clock[0].isCurrentSource);
    ChannelInfo info{};
    info.channel = 2;
    CHECK(d->getChannelInfo(&info) == ASE_InvalidParameter);

    Host h;
    CHECK(!h.create(d, 0, {0}, {0}));
    CHECK(!h.create(d, 1, {0, 0}, {}));
    CHECK(!h.create(d, 1, {}, {7}));
    CHECK(d->start() == ASE_InvalidMode && d->disposeBuffers() == ASE_InvalidMode);
    CHECK(h.create(d, 1, {0}, {1}));
    Host second;
    CHECK(!second.create(d, 1, {0}, {1}));
    info.channel = 1;
    info.isInput = False;
    CHECK(d->getChannelInfo(&info) == ASE_OK && info.isActive && info.type == Int32LSB);
    info.channel = 0;
    CHECK(d->getChannelInfo(&info) == ASE_OK && !info.isActive);
    for (BufferInfo& i : h.infos)
        for (void* q : i.buffers) CHECK(q && reinterpret_cast<std::uintptr_t>(q) % 64 == 0);
    CHECK(d->disposeBuffers() == ASE_OK);
    d->Release();
    CHECK(Driver::liveObjects() == 0);
}

// Input to output through the whole driver. A shared machine preempts the simulated hardware now
// and then, so dropouts are bounded rather than forbidden; the virtual-time tests forbid them.
void loopback(Long block, double rate) {
    IASIO* d = newDriver();
    CHECK(d->setSampleRate(rate) == ASE_OK);
    Host h;
    CHECK(h.create(d, block, {0}, {0}));
    CHECK(d->start() == ASE_OK);
    sleepMs(700);
    Samples pos;
    TimeStamp ts;
    CHECK(d->getSamplePosition(&pos, &ts) == ASE_OK);
    const std::uint64_t p0 = join64(pos), t0 = join64(ts);
    sleepMs(300);
    CHECK(d->getSamplePosition(&pos, &ts) == ASE_OK);
    const double measured = static_cast<double>(join64(pos) - p0) * 1e9 / static_cast<double>(join64(ts) - t0);
    Long in, out;
    d->getLatencies(&in, &out);
    CHECK(d->stop() == ASE_OK);
    const HyperStats s = h.stats();
    const std::uint64_t matched = h.matched, lost = h.dropouts;
    std::printf("  %4d samples @ %6.0f Hz: round trip %lld (reported %d+%d), lead %.2f, %llu late of %llu, %llu/%llu samples lost, "
                "callback %.2f us mean\n",
                static_cast<int>(block), rate, static_cast<long long>(h.roundTrip.load()), static_cast<int>(in), static_cast<int>(out),
                s.leadSamples, static_cast<unsigned long long>(s.lateBlocks), static_cast<unsigned long long>(s.blocks),
                static_cast<unsigned long long>(lost), static_cast<unsigned long long>(matched + lost), s.meanProcessMicros);
    CHECK(static_cast<double>(s.blocks) * block > 0.8 * rate);
    CHECK_MSG(std::fabs(measured / rate - 1) < 2e-2, "sample clock %.0f", measured);
    CHECK(h.roundTrip >= block && h.roundTrip <= 2 * block + 70);
    CHECK(matched > 10 * lost);
    CHECK(d->disposeBuffers() == ASE_OK);
    d->Release();
}

// A host that renders on its own thread and reports through outputReady().
void outputReadyFromAnotherThread() {
    IASIO* d = newDriver();
    static std::atomic<Long> work{-1};
    static std::atomic<bool> quit{false};
    static Host h;
    std::thread worker([&] {
        rt::RealtimeScope scope({1, false});
        while (!quit) {
            const Long i = work.exchange(-1);
            if (i < 0) continue;
            for (Long k = 0; k < h.block; ++k) h.buffer(false, i)[k] = 777;
            d->outputReady();
        }
    });
    static std::atomic<std::uint64_t> right{0}, wrong{0};
    CHECK(h.create(d, 32, {0}, {0}));
    Host::active = &h;
    h.callbacks.bufferSwitchTimeInfo = nullptr;
    CHECK(d->disposeBuffers() == ASE_OK);
    h.callbacks.bufferSwitch = [](Long i, Bool) {
        const std::int32_t* in = h.buffer(true, i);
        for (Long k = 0; k < h.block; ++k) ++(in[k] == 777 ? right : wrong);
        std::memset(h.buffer(false, i), 0, static_cast<std::size_t>(h.block) * 4);
        work = i;
    };
    CHECK(d->createBuffers(h.infos.data(), 2, 32, &h.callbacks) == ASE_OK);
    double lead = 16;
    CHECK(d->future(kHyperSetLeadSamples, &lead) == ASE_SUCCESS);
    CHECK(d->start() == ASE_OK);
    sleepMs(500);
    CHECK(d->stop() == ASE_OK);
    quit = true;
    worker.join();
    std::printf("  outputReady from a worker: %llu samples right, %llu not\n", static_cast<unsigned long long>(right.load()),
                static_cast<unsigned long long>(wrong.load()));
    CHECK(right > 20 * wrong);
    d->Release();
}

// Settings as another process would change them.
std::mutex g_settingsMutex;
Settings g_settings;

Settings currentSettings() {
    std::lock_guard lock(g_settingsMutex);
    return g_settings;
}
template <class F>
void change(F f) {
    std::lock_guard lock(g_settingsMutex);
    f(g_settings);
}
std::unique_ptr<Device> deviceFor(const Settings& s, std::string& error) {
    if (s.renderDevice != "missing") return createDevice(s, error);
    error = "No such device";
    return nullptr;
}
IASIO* newLiveDriver() {
    change([](Settings& s) { s = {}, s.backend = "sim"; });
    IASIO* d = new Driver(currentSettings(), &deviceFor, &currentSettings);
    CHECK(d->init(nullptr) == True);
    return d;
}
template <class F>
bool within(int ms, F f) {
    for (; ms > 0 && !f(); ms -= 10) sleepMs(10);
    return f();
}

void settingsChange() {
    IASIO* d = newLiveDriver();
    Host h;
    h.onReset = [] {};
    CHECK(h.create(d, 1, {0}, {0}));
    CHECK(!readStatus());
    CHECK(d->start() == ASE_OK);
    CHECK(within(1000, [] { return readStatus().has_value(); }));
    if (const auto s = readStatus()) {
        CHECK(!std::strcmp(s->device, "Simulated loopback") && s->rate == 48000 && s->blockFrames == 1 && s->blocks > 0);
        CHECK(s->inputLatency >= 1 && s->outputLatency >= 1 && !s->settingsPending);
    }
    sleepMs(500);
    CHECK(h.resets == 0);
    change([](Settings& s) { s.preferredBuffer = 64, s.sampleRate = 96000; });
    CHECK(within(1500, [&] { return h.resets > 0; }));
    CHECK(within(1000, [] { const auto s = readStatus(); return s && s->settingsPending; }));
    sleepMs(500);
    CHECK(h.resets == 1);  // asked once, not nagged

    // The light kind of restart: same driver object, new buffers.
    Long a, b, preferred, c;
    double rate = 0;
    CHECK(d->stop() == ASE_OK);
    CHECK(!readStatus());
    CHECK(d->disposeBuffers() == ASE_OK);
    CHECK(d->getBufferSize(&a, &b, &preferred, &c) == ASE_OK && preferred == 64);
    CHECK(d->getSampleRate(&rate) == ASE_OK && rate == 96000);

    // A device that is gone is an error the host sees, never a silent switch to another one.
    change([](Settings& s) { s.renderDevice = "missing"; });
    char why[124] = {};
    CHECK(d->getChannels(&a, &b) == ASE_NotPresent);
    d->getErrorMessage(why);
    CHECK(!std::strcmp(why, "No such device"));
    CHECK(!h.create(d, 1, {0}, {0}));
    change([](Settings& s) { s.renderDevice.clear(); });
    CHECK(d->getChannels(&a, &b) == ASE_OK && a == 2 && b == 2);

    // What the host chose survives a change of something else.
    CHECK(d->setSampleRate(44100) == ASE_OK);
    change([](Settings& s) { s.lead = 0.5; });
    CHECK(d->getChannels(&a, &b) == ASE_OK);
    CHECK(d->getSampleRate(&rate) == ASE_OK && rate == 44100);
    d->Release();
    CHECK(Driver::liveObjects() == 0);
}

// ASIO asks hosts to leave the message before they restart the driver. Not all of them do.
void resetInsideMessage() {
    // On the thread that delivers the message.
    IASIO* d = newLiveDriver();
    Host h;
    std::atomic<bool> done{false};
    h.onReset = [&] {
        CHECK(d->stop() == ASE_OK);
        CHECK(d->disposeBuffers() == ASE_OK);
        CHECK(h.create(d, 32, {0}, {0}));
        CHECK(d->start() == ASE_OK);
        done = true;
    };
    CHECK(h.create(d, 1, {0}, {0}));
    CHECK(d->start() == ASE_OK);
    change([](Settings& s) { s.lead = 0.5; });
    CHECK(within(2000, [&] { return done.load(); }));
    CHECK(within(2000, [] { const auto s = readStatus(); return s && s->blockFrames == 32 && !s->settingsPending; }));

    // On another thread, while the message waits for it.
    done = false;
    std::atomic<bool> asked{false};
    h.onReset = [&] {
        asked = true;
        CHECK(within(2000, [&] { return done.load(); }));
    };
    CHECK(d->disposeBuffers() == ASE_OK);
    CHECK(h.create(d, 1, {0}, {0}));
    CHECK(d->start() == ASE_OK);
    change([](Settings& s) { s.lead = 0.75; });
    CHECK(within(2000, [&] { return asked.load(); }));
    CHECK(d->stop() == ASE_OK);
    done = true;
    CHECK(within(1000, [] { return Driver::liveObjects() == 1; }));

    // And releasing it for good.
    done = false;
    h.onReset = [&] {
        CHECK(d->Release() == 0);
        done = true;
    };
    CHECK(d->disposeBuffers() == ASE_OK);
    CHECK(h.create(d, 1, {0}, {0}));
    CHECK(d->start() == ASE_OK);
    change([](Settings& s) { s.lead = 1; });
    CHECK(within(2000, [&] { return done.load(); }));
    CHECK(within(1000, [] { return Driver::liveObjects() == 0; }));
}

void lifecycle() {
    IASIO* d = newDriver();
    Host h;
    CHECK(h.create(d, 1, {}, {0, 1}));
    for (int i = 0; i < 5; ++i) {
        CHECK(d->start() == ASE_OK);
        sleepMs(15);
        CHECK(d->stop() == ASE_OK);
        const std::uint64_t n = h.blocks;
        CHECK(n > 0);
        sleepMs(5);
        CHECK(h.blocks == n);  // no callback after stop() returned
    }
    // stop() from inside the callback, then restart from outside.
    h.extra = [](Host& self, Long) { self.driver->stop(); };
    CHECK(d->start() == ASE_OK);
    sleepMs(30);
    h.extra = nullptr;
    const std::uint64_t stopped = h.blocks;
    CHECK(d->start() == ASE_OK);
    sleepMs(30);
    CHECK(h.blocks > stopped + 100);
    // Rate change while running keeps the stream and the host's buffers.
    void* const buffer = h.infos[0].buffers[0];
    CHECK(d->setSampleRate(96000) == ASE_OK);
    const std::uint64_t before = h.blocks;
    sleepMs(100);
    CHECK(h.blocks > before + 5000);
    CHECK(h.infos[0].buffers[0] == buffer);
    d->Release();  // while running
    CHECK(Driver::liveObjects() == 0);
}

}  // namespace

int main(int argc, char** argv) {
    const struct {
        const char* name;
        void (*run)();
    } cases[] = {
        {"contract", contract},
        {"loopback", [] {
            loopback(1, 48000);
            loopback(1, 192000);
            loopback(7, 48000);
            loopback(64, 48000);
            loopback(512, 48000);
        }},
        {"output_ready", outputReadyFromAnotherThread},
        {"lifecycle", lifecycle},
        {"settings_change", settingsChange},
        {"reset_inside_message", resetInsideMessage},
    };
    int ran = 0;
    for (const auto& c : cases)
        if (argc < 2 || !std::strcmp(argv[1], c.name)) c.run(), ++ran;
    CHECK(ran > 0);
    return testResult("driver_test");
}
