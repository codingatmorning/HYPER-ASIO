// Runs the driver on a fake Windows audio service, and checks which devices it offers and chooses
// when there is direct access as well.
#include <cstdio>
#include <cstring>
#include <thread>

#include "check.h"
#include "device/hardware.h"
#include "driver/driver.h"
#include "fake_audio.h"
#include "fake_kernel.h"
#include "host.h"

using namespace hyperasio;
using namespace hyperasio::asio;
using namespace hyperasio::test;

namespace {

FakeKernel* g_kernel = nullptr;
FakeAudio* g_audio = nullptr;

std::unique_ptr<Device> create(const Settings& s, std::string& error) { return createHardwareDevice(g_kernel, g_audio, s, error); }

std::string messageOf(IASIO* d) {
    char text[128] = {};
    d->getErrorMessage(text);
    return text;
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

void clean(FakeAudio& audio) {
    CHECK_MSG(audio.protocolErrors == 0, "%d rules broken", audio.protocolErrors.load());
    CHECK_MSG(audio.objects == 0, "%d objects leaked", audio.objects.load());
}

// Host, IASIO, engine, ring, copying threads, Windows, and back.
void loopback(const char* what, AudioOptions options, Long block, double rate, const char* mode, Long most) {
    FakeAudio audio(options);
    g_audio = &audio;
    g_kernel = nullptr;
    Settings s;
    s.sampleRate = rate;
    IASIO* d = new Driver(s, &create);
    CHECK_MSG(d->init(nullptr) == True, "%s", messageOf(d).c_str());
    Long in = 0, out = 0;
    CHECK(d->getChannels(&in, &out) == ASE_OK && in == 2 && out == 2);
    Host h;
    CHECK_MSG(h.create(d, block, {0}, {0}), "%s: %s", what, messageOf(d).c_str());
    CHECK(d->start() == ASE_OK);
    sleepMs(900);
    d->getLatencies(&in, &out);
    CHECK(d->stop() == ASE_OK);
    const std::uint64_t matched = h.matched, lost = h.dropouts;
    const HyperStats stats = h.stats();
    std::printf("  %s: %ld-sample block at %.0f Hz, round trip %lld, reported %ld+%ld, %llu/%llu samples lost, %llu late, %llu slips, %llu resyncs, lead %.1f, %d glitches\n", what, block, rate,
                static_cast<long long>(h.roundTrip.load()), in, out, static_cast<unsigned long long>(lost),
                static_cast<unsigned long long>(matched + lost), static_cast<unsigned long long>(stats.lateBlocks), static_cast<unsigned long long>(stats.slips),
                static_cast<unsigned long long>(stats.resyncs), stats.leadSamples, audio.glitches.load());
    CHECK(matched > 20 * lost && static_cast<double>(matched) > 0.5 * rate);
    CHECK(h.roundTrip > 0 && h.roundTrip <= most);
    // Honest, apart from what the real mixer and converters add.
    CHECK(std::abs(static_cast<double>(in + out - h.roundTrip)) < 0.4 * static_cast<double>(h.roundTrip));
    CHECK(stats.blocks > 0);
    CHECK((std::strcmp(mode, "exclusive") == 0 ? audio.sharedStreams : audio.exclusiveStreams) == 0);

    // Again, as when a host stops and starts.
    const std::uint64_t before = h.blocks;
    CHECK(d->start() == ASE_OK);
    sleepMs(60);
    CHECK(h.blocks > before);
    d->Release();
    clean(audio);
}

std::string openError(AudioOptions o, const Settings& s = {}) {
    FakeAudio audio(std::move(o));
    g_audio = &audio;
    g_kernel = nullptr;
    IASIO* d = new Driver(s, &create);
    CHECK(d->init(nullptr) == True);
    Host h;
    const bool ok = h.create(d, 1, s.captureDevice == "none" ? std::vector<Long>{} : std::vector<Long>{0}, {0});
    const std::string e = ok ? "" : messageOf(d);
    CHECK(e.size() < 124);
    d->Release();
    clean(audio);
    return e;
}

void errors() {
    AudioOptions busy, blocked, dead;
    busy.inUse = true;
    blocked.microphone = false;
    dead.dead = true;
    CHECK(openError(busy).find("in use") != std::string::npos);
    CHECK(openError(blocked).find("microphone") != std::string::npos);
    CHECK(openError(dead).find("does not run") != std::string::npos);
    AudioOptions half;
    half.exclusiveDead = true;
    CHECK(openError(half).empty());
    Settings outputOnly;
    outputOnly.captureDevice = "none";
    CHECK(openError(blocked, outputOnly).empty());
}

// ---- choosing --------------------------------------------------------------------------------------

constexpr wchar_t kHda[] = L"\\\\?\\hdaudio#func_01&ven_10ec#4&1&0&0001";
constexpr wchar_t kDsp[] = L"\\\\?\\intelaudio#ctlr#5&2&0";
constexpr wchar_t kUsb[] = L"\\\\?\\usb#vid_1234&pid_5678&mi_00#SERIAL77&0";

// The same filter as the kernel side and the topology name it.
std::wstring wave(const wchar_t* hardware, const wchar_t* filter) { return std::wstring(hardware) + L"#{6994ad04-93ef-11d0-a3cc-00a0c9223196}\\" + filter; }
std::wstring topo(const wchar_t* hardware, const wchar_t* filter) { return std::wstring(hardware) + L"#{dda54a40-1e4c-11d1-a050-405705c10000}\\" + filter; }

FakeOptions computer() {
    FakeOptions o;
    o.filters = {
        // HDMI first, and a headset that only Windows can reach: what the first version got wrong.
        {wave(L"\\\\?\\hdaudio#func_01&ven_8086#4&9", L"ehdmiouttopo"), L"HDAUDIO\\HDMI", "Monitor / HDMI", false, true},
        {wave(kHda, L"emicinwave"), L"HDAUDIO\\REALTEK", "Realtek / Microphone", true, false},
        {wave(kHda, L"espeakerwave"), L"HDAUDIO\\REALTEK", "Realtek / Speakers", false, true},
        {wave(kHda, L"eheadphonewave"), L"HDAUDIO\\REALTEK", "Realtek / Headphones", false, true},
        {.path = wave(kUsb, L"global"), .hardware = L"USB\\HEADSET", .name = "USB Headset", .input = true, .output = true, .looped = false, .realtime = false},
    };
    return o;
}

Endpoint endpoint(const char* name, bool render, std::vector<std::wstring> filters, bool isDefault = false) {
    Endpoint e;
    e.name = name;
    e.id.assign(e.name.begin(), e.name.end());
    e.render = render;
    e.isDefault = isDefault;
    e.channels = render ? 2 : 1;
    e.rate = 48000;
    e.filters = std::move(filters);
    return e;
}

AudioOptions sounds(const char* output, const char* input) {
    AudioOptions o;
    o.endpoints = {
        endpoint("Monitor (HDMI)", true, {}),
        // Capital letters and another interface class, as they come from the topology.
        endpoint("Speakers (Realtek)", true, {topo(L"\\\\?\\HDAUDIO#FUNC_01&VEN_10EC#4&1&0&0001", L"espeakertopo"), wave(kHda, L"eSpeakerWave")}),
        endpoint("Headphones (Realtek)", true, {topo(kHda, L"eheadphonetopo")}),
        endpoint("Headset (USB)", true, {topo(kUsb, L"global")}),
        endpoint("Line (Realtek)", true, {topo(kHda, L"elineouttopo")}),
        endpoint("Microphone (Realtek)", false, {topo(kHda, L"emicintopo")}),
        endpoint("Headset (USB)", false, {topo(kUsb, L"global")}),
    };
    for (Endpoint& e : o.endpoints) e.isDefault = e.name == (e.render ? output : input);
    return o;
}

struct Choice {
    std::string out, in;
};
// What the list marks as the automatic choice has to be what the driver then takes.
Choice chosen(const FakeOptions& k, const AudioOptions& a) {
    FakeKernel kernel(k);
    FakeAudio audio(a);
    Choice c;
    for (const DeviceDescription& d : listHardware(&kernel, &audio)) {
        if (d.automaticOutput) c.out += d.name;
        if (d.automaticInput) c.in += d.name;
    }
    std::string error;
    const auto device = createHardwareDevice(&kernel, &audio, {}, error);
    const std::string both = c.in.empty() || c.in == c.out ? c.out : c.out + " and " + c.in;
    CHECK_MSG(device && device->caps().name == both, "%s / %s: %s", device ? device->caps().name.c_str() : "nothing", both.c_str(), error.c_str());
    return c;
}

void choosing() {
    Choice c = chosen(computer(), sounds("Speakers (Realtek)", "Microphone (Realtek)"));
    CHECK_MSG(c.out == "Realtek / Speakers" && c.in == "Realtek / Microphone", "%s, %s", c.out.c_str(), c.in.c_str());
    c = chosen(computer(), sounds("Headphones (Realtek)", "Headset (USB)"));
    CHECK_MSG(c.out == "Realtek / Headphones" && c.in == "Headset (USB) through Windows", "%s, %s", c.out.c_str(), c.in.c_str());
    c = chosen(computer(), sounds("Headset (USB)", "Headset (USB)"));
    CHECK_MSG(c.out == "Headset (USB) through Windows", "%s", c.out.c_str());
    // Nothing tells which filter this is, so it is not guessed.
    c = chosen(computer(), sounds("Line (Realtek)", "Microphone (Realtek)"));
    CHECK_MSG(c.out == "Line (Realtek) through Windows", "%s", c.out.c_str());
    c = chosen(computer(), sounds("Monitor (HDMI)", "Microphone (Realtek)"));
    CHECK_MSG(c.out == "Monitor (HDMI) through Windows", "%s", c.out.c_str());
    // Something is playing through Windows: join it instead of failing.
    {
        FakeOptions busy = computer();
        busy.busy = true;
        FakeKernel kernel(busy);
        FakeAudio audio(sounds("Speakers (Realtek)", "Microphone (Realtek)"));
        std::string error;
        const auto device = createHardwareDevice(&kernel, &audio, {}, error);
        CHECK(device && device->caps().name == "Speakers (Realtek) through Windows and Microphone (Realtek) through Windows");
        CHECK(listHardware(&kernel, &audio)[2].automaticOutput);
    }
    // Only a headset without real-time streaming, which the first version could not see at all.
    FakeOptions usb = computer();
    usb.filters.erase(usb.filters.begin(), usb.filters.end() - 1);
    AudioOptions headset = sounds("Headset (USB)", "Headset (USB)");
    std::erase_if(headset.endpoints, [](const Endpoint& e) { return e.name != "Headset (USB)"; });
    c = chosen(usb, headset);
    CHECK_MSG(c.out == "Headset (USB) through Windows" && c.in == "Headset (USB) through Windows", "%s, %s", c.out.c_str(), c.in.c_str());
    // Windows knows nothing: the first output, and the input next to it.
    AudioOptions silent;
    silent.endpoints.clear();
    c = chosen(computer(), silent);
    CHECK_MSG(c.out == "Monitor / HDMI" && c.in.empty(), "%s, %s", c.out.c_str(), c.in.c_str());
}

void listed() {
    FakeKernel kernel(computer());
    FakeAudio audio(sounds("Speakers (Realtek)", "Microphone (Realtek)"));
    const auto list = listHardware(&kernel, &audio);
    CHECK(list.size() == 4 + 7);
    for (const DeviceDescription& d : list) {
        for (const bool render : {true, false}) {
            if (!(render ? d.outputs : d.inputs)) continue;
            Settings s;
            (render ? s.renderDevice : s.captureDevice) = d.name;
            (render ? s.captureDevice : s.renderDevice) = "none";
            std::string error;
            const auto device = createHardwareDevice(&kernel, &audio, s, error);
            CHECK_MSG(device && device->caps().name == d.name, "%s: %s", d.name.c_str(), error.c_str());
        }
    }
    // A part of a name prefers direct access, and one kind of access can be ruled out.
    Settings s;
    s.renderDevice = "realtek";
    s.captureDevice = "none";
    std::string error;
    CHECK(createHardwareDevice(&kernel, &audio, s, error)->caps().name == "Realtek / Speakers");
    CHECK(createHardwareDevice(nullptr, &audio, s, error)->caps().name == "Speakers (Realtek) through Windows");
    CHECK(!createHardwareDevice(&kernel, nullptr, [] { Settings t; t.renderDevice = "headset"; return t; }(), error));
    CHECK(error == "No output device matching \"headset\" was found.");

    const std::string report = describeHardware(&kernel, &audio);
    std::printf("%s", report.c_str());
    CHECK(report.find("* out Speakers (Realtek), 2 ch, 48000 Hz, direct: Realtek / Speakers") != std::string::npos);
    CHECK(report.find("usb#vid_1234&pid_5678") != std::string::npos);
    CHECK(report.find("erial77") == std::string::npos && report.find("ERIAL77") == std::string::npos);
    CHECK(kernel.open.empty() && kernel.protocolErrors == 0);
    clean(audio);
}

// A direct device that turns out not to work is replaced while opening, without the host noticing.
void replaced() {
    FakeOptions k = computer();
    k.stuckPosition = true;
    FakeKernel kernel(k);
    FakeAudio audio(sounds("Speakers (Realtek)", "Microphone (Realtek)"));
    g_kernel = &kernel;
    g_audio = &audio;
    Settings s;
    s.captureDevice = "none";
    IASIO* d = new Driver(s, &create);
    CHECK(d->init(nullptr) == True);
    ChannelInfo before{}, after{};
    d->getChannelInfo(&before);
    Host h;
    CHECK_MSG(h.create(d, 1, {}, {0, 1}), "%s", messageOf(d).c_str());
    d->getChannelInfo(&after);
    CHECK(before.type == after.type);
    CHECK(d->start() == ASE_OK);
    sleepMs(100);
    CHECK(h.blocks > 1000 && audio.exclusiveStreams == 1);
    d->Release();
    CHECK(kernel.open.empty() && kernel.protocolErrors == 0);
    clean(audio);
}

}  // namespace

int main(int argc, char** argv) {
    const auto wanted = [&](const char* part) { return argc < 2 || !std::strcmp(argv[1], part); };
    if (wanted("choice")) {
        choosing();
        listed();
        errors();
        replaced();
    }
    if (wanted("stream")) {
        AudioOptions o;
        loopback("exclusive", o, 1, 48000, "exclusive", 640);
        loopback("exclusive", o, 64, 48000, "exclusive", 740);
        loopback("exclusive", o, 1, 96000, "exclusive", 1280);
        o.exclusive = false;
        loopback("short periods", o, 1, 48000, "shared", 900);
        loopback("converted", o, 1, 44100, "shared", 2700);
        o.lowLatency = false;
        loopback("mixer", o, 1, 48000, "shared", 2700);
        o.irregular = true;
        loopback("irregular", o, 1, 48000, "shared", 4500);
    }
    return testResult("hardware_test");
}
