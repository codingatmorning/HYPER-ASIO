// The control panel's logic, without its window.
#include <cstring>

#include "check.h"
#include "panel/model.h"

using namespace hyperasio;
using namespace hyperasio::panel;

namespace {

DeviceDescription device(const char* name, std::uint32_t in, std::uint32_t out, bool automatic = false) {
    DeviceDescription d;
    d.name = name;
    d.inputs = in;
    d.outputs = out;
    d.automaticInput = automatic && in;
    d.automaticOutput = automatic && out;
    return d;
}
const std::vector<DeviceDescription> kDevices{device("Mic", 1, 0), device("Speakers 2", 0, 8), device("Speakers", 0, 2, true),
                                              device("Line In", 4, 0, true)};

const Choice& selected(const Choices& c) { return c.items.at(c.selected); }

void devices() {
    Settings s;
    CHECK(selected(outputChoices(kDevices, s)).label == "Automatic - Speakers");
    CHECK(outputChoices(kDevices, s).items.size() == 5 && inputChoices(kDevices, s).items.size() == 4);
    CHECK(selected(inputChoices(kDevices, s)).label == "Automatic - Line In");
    CHECK(outputChoices({}, s).items[0].label == "Automatic - no device found");
    CHECK(inputChoices({}, s).items[0].label == "Automatic - no device found");

    // Every choice survives being stored and shown again.
    for (const Choice& o : outputChoices(kDevices, s).items) {
        Settings t;
        chooseOutput(t, o.value);
        CHECK(selected(outputChoices(kDevices, t)).value == o.value);
        for (const Choice& i : inputChoices(kDevices, t).items) {
            chooseInput(t, i.value);
            CHECK(selected(inputChoices(kDevices, t)).value == i.value);
        }
    }

    // A name that is part of another one selects exactly that device; a fragment, the first match.
    s.renderDevice = "Speakers";
    CHECK(selected(outputChoices(kDevices, s)).label == "Speakers (2 channels)");
    s.renderDevice = "speak";
    CHECK(selected(outputChoices(kDevices, s)).value == "Speakers 2");
    s.captureDevice = "mic";
    CHECK(selected(inputChoices(kDevices, s)).label == "Mic (1 channel)");

    // An unplugged device is not forgotten, and neither is the real one while simulating.
    s.renderDevice = "USB Interface";
    CHECK(selected(outputChoices(kDevices, s)).label == "USB Interface (not connected)");
    CHECK(selected(outputChoices(kDevices, s)).value == "USB Interface");
    chooseOutput(s, kSimulated);
    CHECK(s.backend == "sim" && s.renderDevice == "USB Interface");
    CHECK(inputChoices(kDevices, s).items.size() == 1);
    chooseInput(s, "");
    CHECK(s.captureDevice == "mic");
    chooseOutput(s, kNone);
    CHECK(s.backend == "auto" && s.renderDevice == "none");
    CHECK(inputChoices(kDevices, s).items[0].label == "Automatic - Line In");
}

struct FixedRates final : Device {
    DeviceCaps c;
    DmaStream none;
    const DeviceCaps& caps() const override { return c; }
    bool supportsRate(double r) override { return r == 48000 || r == 96000; }
    bool open(double, bool, bool, std::uint32_t, std::string&) override { return false; }
    void close() override {}
    bool start(std::string&) override { return false; }
    void stop() override {}
    const DmaStream& input() const override { return none; }
    const DmaStream& output() const override { return none; }
};

void numbers() {
    CHECK((sampleRates({}, [](const Settings&, std::string&) -> std::unique_ptr<Device> { return std::make_unique<FixedRates>(); }) ==
           std::vector<double>{48000, 96000}));
    CHECK(sampleRates({}, [](const Settings&, std::string&) -> std::unique_ptr<Device> { return nullptr; }).size() == 8);

    CHECK(parseWhole("1", 1, 4096) == 1 && parseWhole(" 64 ", 1, 4096) == 64 && parseWhole("4096", 1, 4096) == 4096);
    for (const char* bad : {"", " ", "0", "4097", "-1", "1.5", "12x", "x", "1 2", "nan", "inf"})
        CHECK_MSG(!parseWhole(bad, 1, 4096), "\"%s\"", bad);
    CHECK(parseNumber("0.1", 0, 4) == 0.1 && parseNumber("0,1", 0, 4) == 0.1 && parseNumber("0", 0, 4) == 0.0);
    for (const char* bad : {"", "4.1", "-0.1", "0.1.2", "1,000,0"}) CHECK_MSG(!parseNumber(bad, 0, 4), "\"%s\"", bad);

    CHECK(formatNumber(0.1) == "0.1" && formatNumber(1) == "1" && formatNumber(44.1) == "44.1" && formatNumber(0.1 * 3) == "0.3");
    CHECK(bufferHint(1, 48000) == "sample, 0.021 ms" && bufferHint(256, 48000) == "samples, 5.33 ms");
    CHECK(bufferHint(4096, 44100) == "samples, 92.9 ms" && bufferHint({}, 48000) == "samples - enter 1 to 4096");
    CHECK(marginHint(0.1, 1, 48000) == "of a buffer, 0.1 samples, 0.002 ms");
    CHECK(marginHint(0.25, 4, 48000) == "of a buffer, 1 sample, 0.021 ms");
    CHECK(marginHint({}, 1, 48000) == "of a buffer - enter 0 to 4" && marginHint(0.1, {}, 48000) == "of a buffer");
}

void status() {
    CHECK(statusText({}, false) == "No program is using the driver right now.");
    LiveStatus s{};
    std::strcpy(s.program, "daw.exe");
    std::strcpy(s.device, "Speakers");
    s.rate = 44100;
    s.lead = 0.1;
    s.blocks = 1234567;
    s.late = 3;
    s.blockFrames = 1;
    s.inputLatency = 20;
    s.outputLatency = 24;
    CHECK(statusText(s, false) ==
          "daw.exe is using Speakers.\r\nDelay 1.00 ms: 20 + 24 samples in and out, buffer 1, 44.1 kHz.\r\n"
          "Dropouts 3 in 1,234,567 buffers, margin now 0.1 samples.");
    s.settingsPending = 1;
    CHECK(statusText(s, false).ends_with("Restart the audio in daw.exe to use the new settings."));
    CHECK(statusText(s, true).starts_with("Testing Speakers with silence."));
}

}  // namespace

int main() {
    devices();
    numbers();
    status();
    return testResult("panel_model_test");
}
