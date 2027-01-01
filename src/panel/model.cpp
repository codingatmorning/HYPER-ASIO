#include "panel/model.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>

namespace hyperasio::panel {

namespace {

bool contains(const std::string& text, const std::string& part) {
    const auto same = [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    };
    return std::search(text.begin(), text.end(), part.begin(), part.end(), same) != text.end();
}

std::string withChannels(const std::string& name, std::uint32_t channels) {
    return name + " (" + std::to_string(channels) + (channels == 1 ? " channel)" : " channels)");
}

// Selects `wanted`. A part of a name, as the command line allows, selects the device it leads to. A
// device that is not connected stays in the list, so that opening the panel never changes the choice.
void select(Choices& c, std::size_t firstDevice, std::size_t endDevice, const std::string& wanted) {
    for (std::size_t i = 0; i < c.items.size(); ++i)
        if (c.items[i].value == wanted) return void(c.selected = i);
    for (std::size_t i = firstDevice; i < endDevice; ++i)
        if (contains(c.items[i].value, wanted)) return void(c.selected = i);
    c.items.insert(c.items.begin() + static_cast<std::ptrdiff_t>(endDevice), {wanted + " (not connected)", wanted});
    c.selected = endDevice;
}

// What the driver would take by itself.
std::string automatic(const std::vector<DeviceDescription>& devices, bool DeviceDescription::*chosen) {
    for (const DeviceDescription& d : devices)
        if (d.*chosen) return "Automatic - " + d.name;
    return "Automatic - no device found";
}

std::string thousands(std::uint64_t n) {
    std::string s = std::to_string(n);
    for (std::size_t i = s.size(); i > 3; i -= 3) s.insert(i - 3, ",");
    return s;
}

std::string samples(double n) { return formatNumber(n) + (n == 1 ? " sample" : " samples"); }

}  // namespace

Choices outputChoices(const std::vector<DeviceDescription>& devices, const Settings& s) {
    Choices c;
    c.items.push_back({automatic(devices, &DeviceDescription::automaticOutput), ""});
    const std::size_t first = c.items.size();
    for (const DeviceDescription& d : devices)
        if (d.outputs) c.items.push_back({withChannels(d.name, d.outputs), d.name});
    const std::size_t end = c.items.size();
    c.items.push_back({"No output", kNone});
    c.items.push_back({"Simulated device (for testing, no sound)", kSimulated});
    select(c, first, end, isSimulated(s) ? kSimulated : s.renderDevice);
    return c;
}

Choices inputChoices(const std::vector<DeviceDescription>& devices, const Settings& s) {
    Choices c;
    if (isSimulated(s)) {
        c.items.push_back({"The simulated output, looped back", s.captureDevice});
        return c;
    }
    c.items.push_back({automatic(devices, &DeviceDescription::automaticInput), ""});
    const std::size_t first = c.items.size();
    for (const DeviceDescription& d : devices)
        if (d.inputs) c.items.push_back({withChannels(d.name, d.inputs), d.name});
    const std::size_t end = c.items.size();
    c.items.push_back({"No input", kNone});
    select(c, first, end, s.captureDevice);
    return c;
}

void chooseOutput(Settings& s, const std::string& value) {
    if (value == kSimulated) {
        s.backend = "sim";  // the real choice is kept for later
        return;
    }
    s.backend = Settings{}.backend;
    s.renderDevice = value;
}

void chooseInput(Settings& s, const std::string& value) {
    if (!isSimulated(s)) s.captureDevice = value;
}

std::vector<double> sampleRates(const Settings& s, Driver::DeviceFactory factory) {
    std::vector<double> all{44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000};
    std::string error;
    const auto device = factory(s, error);
    if (!device) return all;
    std::vector<double> ok;
    for (double r : all)
        if (device->supportsRate(r)) ok.push_back(r);
    return ok.empty() ? all : ok;
}

std::optional<double> parseNumber(std::string_view text, double lo, double hi) {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    std::string t(text);
    std::replace(t.begin(), t.end(), ',', '.');
    double v = 0;
    const auto r = std::from_chars(t.data(), t.data() + t.size(), v);
    if (t.empty() || r.ec != std::errc() || r.ptr != t.data() + t.size() || !(v >= lo && v <= hi)) return std::nullopt;
    return v;
}

std::optional<long> parseWhole(std::string_view text, long lo, long hi) {
    const auto v = parseNumber(text, static_cast<double>(lo), static_cast<double>(hi));
    return v && *v == std::floor(*v) ? std::optional<long>(static_cast<long>(*v)) : std::nullopt;
}

std::string formatNumber(double v) {
    char buf[32];
    return {buf, std::to_chars(buf, buf + sizeof buf, std::round(v * 1000) / 1000).ptr};
}

std::string milliseconds(double n, double rate) {
    const double ms = n * 1000 / rate;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.*f ms", ms < 0.1 ? 3 : ms < 10 ? 2 : 1, ms);
    std::replace(buf, buf + sizeof buf, ',', '.');  // whatever the C locale is
    return buf;
}

std::string bufferHint(std::optional<long> block, double rate) {
    if (!block) return "samples - enter 1 to " + std::to_string(kMaxBuffer);
    return (*block == 1 ? "sample, " : "samples, ") + milliseconds(static_cast<double>(*block), rate);
}

std::string marginHint(std::optional<double> lead, std::optional<long> block, double rate) {
    if (!lead) return "of a buffer - enter 0 to " + formatNumber(kMaxLeadBlocks);
    if (!block) return "of a buffer";
    const double n = *lead * static_cast<double>(*block);
    return "of a buffer, " + samples(n) + ", " + milliseconds(n, rate);
}

std::string statusText(const std::optional<LiveStatus>& status, bool own) {
    if (!status) return own ? "Starting the test..." : "No program is using the driver right now.";
    const LiveStatus& s = *status;
    const std::string program = s.program;
    std::string t = own ? "Testing " + std::string(s.device) + " with silence." : program + " is using " + s.device + ".";
    t += "\r\n";
    const double total = s.inputLatency + s.outputLatency;
    t += "Delay " + milliseconds(total, s.rate) + ": " + std::to_string(s.inputLatency) + " + " + samples(s.outputLatency) +
         " in and out, buffer " + std::to_string(s.blockFrames) + ", " + formatNumber(s.rate / 1000) + " kHz.\r\n";
    t += "Dropouts " + thousands(s.late) + " in " + thousands(s.blocks) + " buffers, margin now " + samples(std::round(s.lead * 100) / 100) + ".";
    if (s.settingsPending && !own) t += "\r\nRestart the audio in " + program + " to use the new settings.";
    return t;
}

}  // namespace hyperasio::panel
