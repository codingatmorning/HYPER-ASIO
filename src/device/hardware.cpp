#if defined(_WIN32)

#include "device/hardware.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cwctype>
#include <map>

#include "platform/realtime.h"

namespace hyperasio {

namespace {

struct Hardware {
    ks::Transport* transport;
    AudioSystem* audio;
    std::vector<DirectDevice> direct;
    std::vector<Endpoint> endpoints;
};

constexpr char kThroughWindows[] = " through Windows";

Hardware look(ks::Transport* transport, AudioSystem* audio, std::string* log = nullptr) {
    Hardware h{transport, audio, {}, {}};
    if (transport) h.direct = directDevices(*transport, log);
    if (audio) h.endpoints = audio->endpoints();
    std::map<std::string, int> seen;
    for (Endpoint& e : h.endpoints) {
        if (const int n = ++seen[(e.render ? "out " : "in ") + e.name]; n > 1) e.name += " #" + std::to_string(n);
        e.name += kThroughWindows;
    }
    return h;
}

// "\\?\hdaudio#func_01&ven_10ec#4&1234#{6994ad04-...}\espeakerwave" names the hardware, the kind of
// interface and the filter. The kind differs between the places that paths come from.
struct FilterPath {
    std::wstring hardware, filter;

    explicit FilterPath(std::wstring path) {
        for (wchar_t& c : path) c = static_cast<wchar_t>(std::towlower(c));
        const std::size_t kind = path.rfind(L"#{");
        const std::size_t end = path.find(L'}', kind == std::wstring::npos ? 0 : kind);
        if (kind == std::wstring::npos || end == std::wstring::npos) {
            hardware = std::move(path);
            return;
        }
        hardware = path.substr(0, kind);
        if (end + 1 < path.size()) filter = path.substr(end + 1);
    }
    bool operator==(const FilterPath&) const = default;
};

// The direct way to what Windows calls `e`, if there is one beyond doubt. A wrong guess would play
// into a jack that nothing is plugged into.
const DirectDevice* directFor(const Hardware& h, const Endpoint& e) {
    std::vector<FilterPath> behind;
    for (const std::wstring& f : e.filters) behind.emplace_back(f);
    std::vector<const DirectDevice*> exact, related;
    for (const DirectDevice& d : h.direct) {
        if (!(e.render ? d.outputs : d.inputs)) continue;
        const FilterPath p(d.path);
        if (std::find(behind.begin(), behind.end(), p) != behind.end()) exact.push_back(&d);
        if (std::any_of(behind.begin(), behind.end(), [&](const FilterPath& b) { return b.hardware == p.hardware; })) related.push_back(&d);
    }
    if (exact.size() == 1) return exact[0];
    // Drivers name the filters of a jack alike: "espeakertopo" and "espeakerwave".
    const auto likeness = [&](const DirectDevice& d) {
        const std::wstring name = FilterPath(d.path).filter;
        std::ptrdiff_t length = 0;
        for (const FilterPath& b : behind)
            length = std::max(length, std::mismatch(name.begin(), name.end(), b.filter.begin(), b.filter.end()).first - name.begin());
        return length;
    };
    const DirectDevice* best = nullptr;
    std::ptrdiff_t most = 3;  // no more than that, separator included, says nothing
    for (const DirectDevice* d : exact.empty() ? related : exact) {
        const std::ptrdiff_t n = likeness(*d);
        if (n == most) best = nullptr;
        if (n <= most) continue;
        best = d;
        most = n;
    }
    return best;
}

const Endpoint* standard(const Hardware& h, bool render) {
    for (const Endpoint& e : h.endpoints)
        if (e.render == render && e.isDefault) return &e;
    for (const Endpoint& e : h.endpoints)
        if (e.render == render) return &e;
    return nullptr;
}

// The ways to reach one direction, best first. They look the same to the host.
struct Side {
    std::vector<std::unique_ptr<Line>> ways;
    std::size_t current = 0;

    // Some devices take exclusive mode and then never run, hence a second way without it.
    void throughWindows(AudioSystem& audio, const Endpoint& e, SampleFormat format, std::uint32_t channels) {
        for (const bool exclusive : {true, false}) ways.push_back(createWindowsLine(audio, e, format, channels, exclusive));
    }

    explicit operator bool() const { return !ways.empty(); }
    Line& line() const { return *ways[current]; }

    bool accepts(double rate) const {
        return std::any_of(ways.begin(), ways.end(), [&](const auto& w) { return w->accepts(rate); });
    }
    void close() {
        for (const auto& w : ways) w->close();
    }
    bool openFrom(std::size_t first, double rate, std::uint32_t ring, std::string& error) {
        for (current = first; current < ways.size(); ++current)
            if (line().accepts(rate) && line().open(rate, ring, error)) return true;
        current = ways.size() - 1;
        if (error.empty()) error = "The device does not support this sample rate.";
        return false;
    }
};

Side automatic(const Hardware& h, bool render, double rate, const std::wstring& preferred, bool onlyIfFree = true) {
    Side s;
    const Endpoint* e = standard(h, render);
    if (e) {
        if (const DirectDevice* d = directFor(h, *e))
            if (auto line = createDirectLine(*h.transport, *d, render, rate, onlyIfFree)) s.ways.push_back(std::move(line));
    } else {
        // Windows does not know better, or was not asked: the input belonging to the output, because
        // they share a clock, or else the first one there is.
        for (const DirectDevice& d : h.direct) {
            if (!preferred.empty() && d.hardware != preferred) continue;
            if (auto line = createDirectLine(*h.transport, d, render, rate, false)) {
                s.ways.push_back(std::move(line));
                break;
            }
        }
    }
    if (e) {
        const bool first = s.ways.empty();
        s.throughWindows(*h.audio, *e, first ? SampleFormat::Int32 : s.line().format(), first ? e->channels : s.line().channels());
    }
    return s;
}

bool contains(const std::string& text, const std::string& part) {
    const auto same = [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    };
    return std::search(text.begin(), text.end(), part.begin(), part.end(), same) != text.end();
}

// A full name means that very device, even if another one's name contains it. A part of a name means
// the first device it fits, directly if possible.
Side named(const Hardware& h, bool render, const std::string& name, double rate) {
    Side s;
    for (const bool full : {true, false}) {
        const auto fits = [&](const std::string& n) { return full ? n == name : contains(n, name); };
        for (const DirectDevice& d : h.direct) {
            if (!fits(d.name)) continue;
            if (auto line = createDirectLine(*h.transport, d, render, rate, false)) {
                s.ways.push_back(std::move(line));
                return s;
            }
        }
        for (const Endpoint& e : h.endpoints) {
            if (e.render != render || !fits(e.name)) continue;
            s.throughWindows(*h.audio, e, SampleFormat::Int32, e.channels);
            return s;
        }
    }
    return s;
}

class PairDevice final : public Device {
public:
    PairDevice(Side in, Side out) : in_(std::move(in)), out_(std::move(out)) {
        if (in_) caps_.inputs = in_.line().channels(), caps_.inputFormat = in_.line().format();
        if (out_) caps_.outputs = out_.line().channels(), caps_.outputFormat = out_.line().format();
        showName(static_cast<bool>(in_), static_cast<bool>(out_));
    }
    ~PairDevice() override { close(); }

    const DeviceCaps& caps() const override { return caps_; }

    bool supportsRate(double rate) override {
        if (!(rate >= 8000 && rate <= 768000) || rate != std::floor(rate)) return false;
        return (!in_ || in_.accepts(rate)) && (!out_ || out_.accepts(rate));
    }

    bool open(double rate, bool useInput, bool useOutput, std::uint32_t minRingFrames, std::string& error) override {
        close();
        used_.clear();
        if (useOutput) used_.push_back(&out_);
        if (useInput) used_.push_back(&in_);
        bool ok = true;
        for (Side* s : used_) ok = ok && s->openFrom(0, rate, minRingFrames, error);
        // A short run without the engine. If a line fails it, the next way to that device is tried.
        while (ok) {
            Side* bad = nullptr;
            if (begin(bad, error)) break;
            bad->line().close();
            ok = bad->current + 1 < bad->ways.size() && bad->openFrom(bad->current + 1, rate, minRingFrames, error);
        }
        if (!ok) {
            close();
            return false;
        }
        stop();
        showName(useInput, useOutput);
        return true;
    }

    void close() override {
        in_.close();
        out_.close();
        used_.clear();
    }

    bool start(std::string& error) override {
        Side* bad = nullptr;
        return begin(bad, error);
    }

    void stop() override {
        for (Side* s : used_) s->line().stop();
    }

    const DmaStream& input() const override { return uses(in_) ? in_.line().stream() : none_; }
    const DmaStream& output() const override { return uses(out_) ? out_.line().stream() : none_; }

private:
    bool uses(const Side& s) const { return std::find(used_.begin(), used_.end(), &s) != used_.end(); }

    bool begin(Side*& bad, std::string& error) {
        const auto all = [&](bool (Line::*step)(std::string&)) {
            for (Side* s : used_)
                if (!(s->line().*step)(error)) {
                    bad = s;
                    return false;
                }
            return true;
        };
        if (all(&Line::prepare) && all(&Line::run) && all(&Line::settle)) return true;
        stop();
        return false;
    }

    void showName(bool in, bool out) {
        const std::string a = out ? out_.line().name() : "", b = in ? in_.line().name() : "";
        caps_.name = a.empty() || a == b ? b : b.empty() ? a : a + " and " + b;
    }

    Side in_, out_;
    std::vector<Side*> used_;
    DeviceCaps caps_;
    DmaStream none_;
};

std::string notFound(bool render, const std::string& name) {
    return std::string("No ") + (render ? "output" : "input") + " device" + (name.empty() ? "" : " matching \"" + name + "\"") + " was found.";
}

struct Choice {
    Side in, out;
};

bool choose(const Hardware& h, const Settings& s, Choice& c, std::string& error) {
    const bool wantOut = s.renderDevice != "none", wantIn = s.captureDevice != "none";
    if (!wantOut && !wantIn) {
        error = "Both the output and the input device are switched off in the settings.";
        return false;
    }
    std::wstring hardware;
    if (wantOut) {
        c.out = s.renderDevice.empty() ? automatic(h, true, s.sampleRate, L"") : named(h, true, s.renderDevice, s.sampleRate);
        if (!c.out) {
            error = notFound(true, s.renderDevice);
            return false;
        }
        for (const DirectDevice& d : h.direct)
            if (d.name == c.out.line().name()) hardware = d.hardware;
    }
    if (wantIn) {
        c.in = s.captureDevice.empty() ? automatic(h, false, s.sampleRate, hardware) : named(h, false, s.captureDevice, s.sampleRate);
        if (!c.in && (!s.captureDevice.empty() || !wantOut)) {
            error = notFound(false, s.captureDevice);
            return false;
        }
    }
    return true;
}

// What a path says about the hardware, without the serial number some devices have in it.
std::string shortPath(const std::wstring& path) {
    const FilterPath p(path);
    const std::size_t serial = p.hardware.rfind(L'#');
    return narrow((p.hardware.substr(0, serial) + p.filter).c_str());
}

}  // namespace

std::unique_ptr<Device> createHardwareDevice(ks::Transport* direct, AudioSystem* windows, const Settings& s, std::string& error) {
    const Hardware h = look(direct, windows);
    Choice c;
    if (!choose(h, s, c, error)) return nullptr;
    return std::make_unique<PairDevice>(std::move(c.in), std::move(c.out));
}

std::vector<DeviceDescription> listHardware(ks::Transport* direct, AudioSystem* windows) {
    const Hardware h = look(direct, windows);
    // Whether something is playing right now should not change what the list says.
    const Side out = automatic(h, true, Settings{}.sampleRate, L"", false);
    std::wstring hardware;
    for (const DirectDevice& d : h.direct)
        if (out && d.name == out.line().name()) hardware = d.hardware;
    const Side in = automatic(h, false, Settings{}.sampleRate, hardware, false);
    std::vector<DeviceDescription> list;
    const auto add = [&](const std::string& name, std::uint32_t inputs, std::uint32_t outputs) {
        DeviceDescription d;
        d.name = name;
        d.inputs = inputs;
        d.outputs = outputs;
        d.automaticOutput = outputs && out && out.line().name() == name;
        d.automaticInput = inputs && in && in.line().name() == name;
        list.push_back(std::move(d));
    };
    for (const DirectDevice& d : h.direct) add(d.name, d.inputs, d.outputs);
    for (const Endpoint& e : h.endpoints) add(e.name, e.render ? 0 : e.channels, e.render ? e.channels : 0);
    return list;
}

std::string describeHardware(ks::Transport* direct, AudioSystem* windows) {
    std::string filters;
    const Hardware h = look(direct, windows, &filters);
    std::string t = "HYPER-ASIO " HYPERASIO_VERSION " device report\n";
    struct Version {  // OSVERSIONINFOW
        ULONG size = sizeof(Version), major = 0, minor = 0, build = 0, platform = 0;
        wchar_t text[128] = {};
    } v;
    using Fn = LONG(WINAPI*)(Version*);
    if (const auto get = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))) get(&v);
    t += "Windows " + std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.build) + ", " +
         std::to_string(8 * sizeof(void*)) + "-bit program, " + std::to_string(rt::coreCount()) + " processors\n";

    const Settings s = loadSettings();
    t += "Settings: access " + s.backend + ", output \"" + s.renderDevice + "\", input \"" + s.captureDevice + "\", " +
         std::to_string(static_cast<long>(s.sampleRate)) + " Hz, buffer " + std::to_string(s.preferredBuffer) + "\n";
    Choice c;
    std::string error;
    if (!choose(h, s, c, error))
        t += "Result: " + error + "\n";
    else
        t += "Result: output " + (c.out ? c.out.line().name() : "none") + ", input " + (c.in ? c.in.line().name() : "none") + "\n";

    t += "\nDevices in Windows (* default):\n";
    for (const Endpoint& e : h.endpoints) {
        const DirectDevice* d = directFor(h, e);
        t += std::string(e.isDefault ? "* " : "  ") + (e.render ? "out " : "in  ") + e.name.substr(0, e.name.size() - sizeof kThroughWindows + 1) +
             ", " + std::to_string(e.channels) + " ch, " + std::to_string(static_cast<long>(e.rate)) + " Hz, direct: " + (d ? d->name : "no") + "\n";
        for (const std::wstring& f : e.filters) t += "        " + shortPath(f) + "\n";
    }
    if (h.endpoints.empty()) t += "  none\n";
    t += "\nAudio filters:\n" + (filters.empty() ? "  none\n" : filters);
    return t;
}

}  // namespace hyperasio

#endif
