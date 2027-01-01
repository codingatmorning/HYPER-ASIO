// Runs the direct path, and the whole driver on top of it, against a fake kernel-streaming layer.
#include <thread>

#include "check.h"
#include "device/hardware.h"
#include "driver/driver.h"
#include "fake_kernel.h"
#include "host.h"

using namespace hyperasio;
using namespace hyperasio::asio;
using hyperasio::test::FakeKernel;
using hyperasio::test::FakeOptions;
using hyperasio::test::Host;

namespace {

FakeKernel* g_kernel = nullptr;

std::unique_ptr<Device> fakeDevice(const Settings& s, std::string& error) { return createHardwareDevice(g_kernel, nullptr, s, error); }

std::string messageOf(IASIO* d) {
    char text[128] = {};
    d->getErrorMessage(text);
    return text;
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// The complete path: host, IASIO, engine, kernel streaming, DMA and back.
void loopback(const char* what, FakeOptions options, Long block) {
    FakeKernel kernel(options);
    g_kernel = &kernel;
    IASIO* d = new Driver(Settings{}, &fakeDevice);
    CHECK_MSG(d->init(nullptr) == True, "%s", messageOf(d).c_str());
    Long in = 0, out = 0;
    CHECK(d->getChannels(&in, &out) == ASE_OK && in == 2 && out == 2);
    CHECK(d->canSampleRate(96000) == ASE_OK && d->canSampleRate(384000) == ASE_NoClock);
    ChannelInfo info{};
    CHECK(d->getChannelInfo(&info) == ASE_OK && info.type == Int32LSB);
    Host h;
    CHECK(h.create(d, block, {0}, {0}));
    CHECK(kernel.lastRate == 48000);
    CHECK(d->start() == ASE_OK);
    sleepMs(600);
    d->getLatencies(&in, &out);
    CHECK(d->stop() == ASE_OK);
    const HyperStats s = h.stats();
    const std::uint64_t matched = h.matched, lost = h.dropouts;
    std::printf("  %s: %ld-sample block, round trip %lld, reported %ld+%ld incl. 24 for converters, %llu/%llu samples lost\n", what, block,
                static_cast<long long>(h.roundTrip.load()), in, out, static_cast<unsigned long long>(lost),
                static_cast<unsigned long long>(matched + lost));
    CHECK(matched > 10 * lost && matched > 20000);
    CHECK(h.roundTrip >= block + 2 * FakeKernel::kFifo && h.roundTrip <= 2 * block + 2 * FakeKernel::kFifo + 70);
    CHECK(in >= static_cast<Long>(block + FakeKernel::kFifo) + 12 && s.blocks > 0);
    CHECK((kernel.positionPolls > 0) == (!options.positionRegister || options.stuckRegister));

    CHECK(d->setSampleRate(96000) == ASE_OK && kernel.lastRate == 96000);
    CHECK(d->start() == ASE_OK);
    const std::uint64_t before = h.blocks;
    sleepMs(100);
    CHECK(h.blocks > before);
    d->Release();
    CHECK_MSG(kernel.protocolErrors == 0, "%d malformed requests", kernel.protocolErrors);
    CHECK_MSG(kernel.open.empty(), "%zu handles leaked", kernel.open.size());
}

void sixteenBit() {
    FakeOptions o;
    o.onlySixteenBit = true;
    FakeKernel kernel(o);
    g_kernel = &kernel;
    IASIO* d = new Driver(Settings{}, &fakeDevice);
    CHECK(d->init(nullptr) == True);
    ChannelInfo info{};
    CHECK(d->getChannelInfo(&info) == ASE_OK && info.type == Int16LSB);
    d->Release();
    CHECK(kernel.protocolErrors == 0 && kernel.open.empty());
}

void deviceInUse() {
    FakeOptions o;
    o.busy = true;
    FakeKernel kernel(o);
    g_kernel = &kernel;
    IASIO* d = new Driver(Settings{}, &fakeDevice);
    CHECK(d->init(nullptr) == True);
    Host h;
    CHECK(!h.create(d, 1, {}, {0, 1}));
    CHECK_MSG(messageOf(d).find("in use") != std::string::npos, "%s", messageOf(d).c_str());
    CHECK(messageOf(d).size() < 124);
    kernel.opt.busy = false;  // the other program went away
    CHECK(h.create(d, 1, {}, {0, 1}));
    d->Release();
    CHECK(kernel.open.empty());
}

void selection() {
    FakeKernel kernel({});
    g_kernel = &kernel;
    const auto attempt = [&](const char* render, const char* capture, Long wantIn, Long wantOut) {
        Settings s;
        s.renderDevice = render;
        s.captureDevice = capture;
        IASIO* d = new Driver(s, &fakeDevice);
        Long in = 0, out = 0;
        if (d->init(nullptr) == True) d->getChannels(&in, &out);
        CHECK_MSG(in == wantIn && out == wantOut, "\"%s\"/\"%s\" gave %ld in, %ld out", render, capture, in, out);
        const std::string message = messageOf(d);
        d->Release();
        return message;
    };
    attempt("", "", 2, 2);
    attempt("speakers", "none", 0, 2);
    attempt("none", "MICROPHONE", 2, 0);
    attempt("none", "", 2, 0);
    CHECK(attempt("Headset", "", 0, 0).find("Headset") != std::string::npos);
    CHECK(attempt("Speakers", "Nothing", 0, 0).find("Nothing") != std::string::npos);
    CHECK(!attempt("none", "none", 0, 0).empty());

    // What the control panel lists is what it gets, whatever the names look like.
    FakeOptions o;
    o.filters = {{L"\\\\?\\hda#spk2", L"HDAUDIO\\1", "Card / Speakers 2", false, true},
                 {L"\\\\?\\hda#spk", L"HDAUDIO\\1", "Card / Speakers", false, true},
                 {L"\\\\?\\hda#spk-b", L"HDAUDIO\\2", "Card / Speakers", false, true}};
    FakeKernel similar(o);
    const auto names = listHardware(&similar, nullptr);
    CHECK(names.size() == 3 && names[2].name == "Card / Speakers #2");
    for (const DeviceDescription& d : names) {
        Settings s;
        s.renderDevice = d.name;
        std::string error;
        const auto device = createHardwareDevice(&similar, nullptr, s, error);
        CHECK_MSG(device && device->caps().name == d.name, "%s", d.name.c_str());
    }

    const auto list = listHardware(&kernel, nullptr);
    CHECK(list.size() == 2 && list[0].inputs == 2 && list[0].outputs == 0 && list[1].outputs == 2);
    CHECK(kernel.open.empty() && kernel.protocolErrors == 0);
}

// What is offered does not depend on how careful a driver is with its paperwork.
void usability() {
    FakeOptions o;
    o.filters = {{L"a", L"A", "Combined", true, true},
                 {.path = L"b", .hardware = L"B", .name = "Not registered", .output = true, .realtime = false},
                 {.path = L"c", .hardware = L"C", .name = "No interfaces", .output = true, .interfaces = false},
                 {.path = L"d", .hardware = L"D", .name = "Neither", .output = true, .interfaces = false, .realtime = false},
                 {.path = L"e", .hardware = L"E", .name = "Packets only", .output = true, .looped = false},
                 {L"f", L"F", "No streams"}};
    FakeKernel kernel(o);
    const auto list = listHardware(&kernel, nullptr);
    CHECK(list.size() == 3 && list[0].name == "Combined" && list[1].name == "Not registered" && list[2].name == "No interfaces");
    CHECK(list[0].inputs == 2 && list[0].outputs == 2 && list[0].automaticInput && list[0].automaticOutput && !list[1].automaticOutput);
    const std::string report = describeHardware(&kernel, nullptr);
    CHECK(report.find("Packets only (real-time): [2 out not real-time]") != std::string::npos);
    CHECK(report.find("output Combined, input Combined") != std::string::npos);
    CHECK(kernel.open.empty() && kernel.protocolErrors == 0);
}

// A position that never moves would otherwise show only as silence.
void stuck() {
    FakeOptions o;
    o.stuckRegister = true;
    loopback("dead register", o, 1);
    o.stuckPosition = true;
    FakeKernel kernel(o);
    g_kernel = &kernel;
    IASIO* d = new Driver(Settings{}, &fakeDevice);
    CHECK(d->init(nullptr) == True);
    Host h;
    CHECK(!h.create(d, 1, {0}, {0}));
    CHECK_MSG(messageOf(d).find("through Windows") != std::string::npos, "%s", messageOf(d).c_str());
    d->Release();
    CHECK(kernel.open.empty() && kernel.protocolErrors == 0);
}

}  // namespace

int main() {
    loopback("mapped register", {}, 1);
    loopback("mapped register", {}, 64);
    FakeOptions polled;
    polled.positionRegister = false;
    loopback("polled position", polled, 1);
    FakeOptions old;
    old.proposeFormat = false;
    loopback("no format negotiation", old, 1);
    sixteenBit();
    deviceInUse();
    selection();
    usability();
    stuck();
    return testResult("wavert_test");
}
