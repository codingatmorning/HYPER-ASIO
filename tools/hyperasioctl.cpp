// Command-line companion: pick the device, change settings, and measure what the installed driver
// achieves on this machine.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "device/factory.h"
#include "driver/driver.h"

using namespace hyperasio;
using namespace hyperasio::asio;

namespace {

int usage() {
    std::puts(
        "hyperasioctl list                       show the devices that can be used\n"
        "hyperasioctl report                     describe all audio devices, to find out why one is missing\n"
        "hyperasioctl show                       show the current settings\n"
        "hyperasioctl set <name> <value>         change one (Backend, RenderDevice, CaptureDevice, SampleRate,\n"
        "                                        PreferredBuffer, Lead, Adaptive, MaxLead, Core, AllowSleep)\n"
        "hyperasioctl test [block] [rate] [sec]  run the installed driver with silence and report its timing");
    return 2;
}

int list() {
    const auto devices = listDevices();
    for (const DeviceDescription& d : devices) {
        if (d.outputs) std::printf("%s output  %2u channels  %s\n", d.automaticOutput ? "*" : " ", d.outputs, d.name.c_str());
        if (d.inputs) std::printf("%s input   %2u channels  %s\n", d.automaticInput ? "*" : " ", d.inputs, d.name.c_str());
    }
    std::puts(devices.empty() ? "No audio device found. \"hyperasioctl report\" tells more." : "* used unless you choose another one");
    return devices.empty() ? 1 : 0;
}

constexpr const char* kNames[] = {"Backend", "RenderDevice", "CaptureDevice", "SampleRate", "PreferredBuffer",
                                  "Lead",    "Adaptive",     "MaxLead",       "Core",       "AllowSleep"};

int show() {
    for (const char* n : kNames) {
        const auto v = readSetting(n);
        std::printf("%-16s %s\n", n, v ? v->c_str() : "(default)");
    }
    return 0;
}

int set(const char* name, const char* value) {
    for (const char* n : kNames)
        if (!_stricmp(n, name)) {
            if (writeSetting(n, value)) return 0;
            std::puts("The setting could not be saved.");
            return 1;
        }
    std::printf("Unknown setting \"%s\".\n", name);
    return usage();
}

Long g_block = 1;
std::vector<BufferInfo> g_buffers;
std::size_t g_bytes = 4;

void __cdecl bufferSwitch(Long index, Bool) {
    for (const BufferInfo& b : g_buffers)
        if (!b.isInput) std::memset(b.buffers[index], 0, static_cast<std::size_t>(g_block) * g_bytes);
}
void __cdecl rateChanged(SampleRate) {}
Long __cdecl message(Long, Long, void*, double*) { return 0; }

int test(Long block, double rate, int seconds) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IASIO* driver = nullptr;
    const HRESULT hr =
        CoCreateInstance(CLSID_HyperAsio, nullptr, CLSCTX_INPROC_SERVER, CLSID_HyperAsio, reinterpret_cast<void**>(&driver));
    if (FAILED(hr)) {
        std::printf("The driver is not installed (0x%08lx). Run \"regsvr32 hyperasio.dll\" as administrator.\n",
                    static_cast<unsigned long>(hr));
        return 1;
    }
    const auto explain = [&](const char* what) {
        char text[128] = {};
        driver->getErrorMessage(text);
        std::printf("%s: %s\n", what, text);
        driver->Release();
        return 1;
    };
    if (!driver->init(nullptr)) return explain("Initialization failed");
    if (rate > 0 && driver->setSampleRate(rate) != ASE_OK) return explain("Sample rate not supported");
    driver->getSampleRate(&rate);

    Long ins = 0, outs = 0;
    driver->getChannels(&ins, &outs);
    for (Long i = 0; i < ins; ++i) g_buffers.push_back({True, i, {}});
    for (Long i = 0; i < outs; ++i) g_buffers.push_back({False, i, {}});
    ChannelInfo info{};
    if (outs && driver->getChannelInfo(&info) == ASE_OK) g_bytes = info.type == Int16LSB ? 2 : info.type == Int24LSB ? 3 : 4;
    g_block = block;
    Callbacks callbacks{&bufferSwitch, &rateChanged, &message, nullptr};
    if (driver->createBuffers(g_buffers.data(), static_cast<Long>(g_buffers.size()), block, &callbacks) != ASE_OK)
        return explain("The device could not be opened");
    if (driver->start() != ASE_OK) return explain("The device did not start");
    Sleep(static_cast<DWORD>(seconds) * 1000);
    HyperStats s{};
    s.structSize = sizeof s;
    driver->future(kHyperGetStats, &s);
    Long in = 0, out = 0;
    driver->getLatencies(&in, &out);
    driver->stop();
    driver->disposeBuffers();
    driver->Release();

    std::printf("%ld in, %ld out, %.0f Hz (measured %.2f), %ld-sample blocks, %d s\n", ins, outs, rate, s.sampleRate, block, seconds);
    std::printf("  latency incl. converters:  %ld + %ld samples (%.3f ms)\n", in, out, (in + out) * 1000.0 / rate);
    std::printf("  output committed:          %.2f samples (%.1f us) before it is fetched\n", s.leadSamples, s.leadSamples * 1e6 / rate);
    std::printf("  input to output committed: %.2f us mean, %.2f us worst\n", s.meanProcessMicros, s.maxProcessMicros);
    std::printf("  late blocks:               %llu of %llu, %llu slips, %llu resyncs\n", static_cast<unsigned long long>(s.lateBlocks),
                static_cast<unsigned long long>(s.blocks), static_cast<unsigned long long>(s.slips),
                static_cast<unsigned long long>(s.resyncs));
    return s.blocks ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "list") return list();
    if (cmd == "report") {
        std::printf("%s", deviceReport().c_str());
        return 0;
    }
    if (cmd == "show") return show();
    if (cmd == "set" && argc == 4) return set(argv[2], argv[3]);
    if (cmd == "test") {
        const long block = argc > 2 ? std::atol(argv[2]) : 1;
        const double rate = argc > 3 ? std::atof(argv[3]) : 0;
        const int seconds = argc > 4 ? std::atoi(argv[4]) : 5;
        if (block > 0 && seconds > 0) return test(block, rate, seconds);
    }
    return usage();
}
