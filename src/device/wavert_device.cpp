// WaveRT hardware, driven directly from user mode.
//
// Opening a WaveRT pin through kernel streaming maps the audio controller's own cyclic DMA buffer,
// and usually its position register, into this process. After that the hardware is just memory: no
// system call, no mixer, no kernel transition between the host's callback and the converter.
#if defined(_WIN32)

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "device/factory.h"
#include "device/ks_transport.h"

namespace hyperasio {

namespace {

using namespace ks;

constexpr GUID kAudioLoopback{0x8f42c0b2, 0x91ce, 0x4bcf, {0x9c, 0xcd, 0x0e, 0x59, 0x90, 0x37, 0xab, 0x35}};
constexpr GUID kKeywordDetector{0x3817e0b8, 0xdf58, 0x4375, {0xb6, 0x69, 0xc4, 0x96, 0x34, 0x33, 0x1f, 0x9d}};

std::string describe(const char* what, DWORD error) {
    char text[160];
    std::snprintf(text, sizeof text, "%s (error %lu)", what, error);
    return text;
}

KSPROPERTY makeProperty(const GUID& set, ULONG id, ULONG flags) {
    KSPROPERTY p{};
    p.Set = set;
    p.Id = id;
    p.Flags = flags;
    return p;
}

struct FormatChoice {
    SampleFormat format;
    WORD container, valid;
    bool isFloat;
};

// Best first. ASIO's Int32LSB is left-justified exactly like 24-in-32 PCM, so both map to it.
constexpr FormatChoice kFormats[] = {
    {SampleFormat::Int32, 32, 32, false}, {SampleFormat::Int32, 32, 24, false}, {SampleFormat::Int24, 24, 24, false},
    {SampleFormat::Float32, 32, 32, true}, {SampleFormat::Int16, 16, 16, false},
};

struct PinFormat {
    FormatChoice choice{};
    std::uint32_t channels = 0;
};

// KSPIN_CONNECT is followed directly by the data format; KSP_PIN likewise when proposing one.
template <class Header>
struct WithFormat {
    Header header;
    KSDATAFORMAT format;
    WAVEFORMATEXTENSIBLE wave;
};

ULONG speakerMask(std::uint32_t channels) {
    switch (channels) {
        case 1: return KSAUDIO_SPEAKER_MONO;
        case 2: return KSAUDIO_SPEAKER_STEREO;
        case 4: return KSAUDIO_SPEAKER_QUAD;
        case 6: return KSAUDIO_SPEAKER_5POINT1;
        case 8: return KSAUDIO_SPEAKER_7POINT1;
        default: return 0;
    }
}

void fillFormat(KSDATAFORMAT& ks, WAVEFORMATEXTENSIBLE& w, const PinFormat& f, double rate) {
    std::memset(&ks, 0, sizeof ks);
    std::memset(&w, 0, sizeof w);
    w.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.Format.nChannels = static_cast<WORD>(f.channels);
    w.Format.nSamplesPerSec = static_cast<DWORD>(rate);
    w.Format.wBitsPerSample = f.choice.container;
    w.Format.nBlockAlign = static_cast<WORD>(f.channels * f.choice.container / 8);
    w.Format.nAvgBytesPerSec = w.Format.nSamplesPerSec * w.Format.nBlockAlign;
    w.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    w.Samples.wValidBitsPerSample = f.choice.valid;
    w.dwChannelMask = speakerMask(f.channels);
    w.SubFormat = f.choice.isFloat ? GUID(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) : GUID(KSDATAFORMAT_SUBTYPE_PCM);
    ks.FormatSize = sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE);
    ks.SampleSize = w.Format.nBlockAlign;
    ks.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    ks.SubFormat = w.SubFormat;
    ks.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
}

struct PinInfo {
    ULONG id = 0;
    bool render = false;
    std::uint32_t maxChannels = 0;
    std::vector<KSDATARANGE_AUDIO> ranges;
};

class FilterHandle {
public:
    FilterHandle(Transport& t, Filter f) : t_(&t), info(std::move(f)) {}
    ~FilterHandle() {
        if (h_) t_->close(h_);
    }
    FilterHandle(const FilterHandle&) = delete;
    FilterHandle& operator=(const FilterHandle&) = delete;

    bool open(DWORD& error) {
        if (!h_) h_ = t_->openFilter(info.path, error);
        return h_ != nullptr;
    }

    HANDLE get() const { return h_; }

    // The streaming pins of this filter, i.e. those a client can connect to and send PCM through.
    std::vector<PinInfo> pins() const {
        std::vector<PinInfo> found;
        ULONG count = 0;
        if (!pinValue(0, KSPROPERTY_PIN_CTYPES, count)) return found;
        for (ULONG id = 0; id < std::min(count, 256ul); ++id) {
            KSPIN_COMMUNICATION comm{};
            KSPIN_DATAFLOW flow{};
            if (!pinValue(id, KSPROPERTY_PIN_COMMUNICATION, comm) || !pinValue(id, KSPROPERTY_PIN_DATAFLOW, flow)) continue;
            if (comm != KSPIN_COMMUNICATION_SINK && comm != KSPIN_COMMUNICATION_BOTH) continue;
            GUID category{};
            if (pinValue(id, KSPROPERTY_PIN_CATEGORY, category) && (category == kAudioLoopback || category == kKeywordDetector))
                continue;
            PinInfo p;
            p.id = id;
            p.render = flow == KSPIN_DATAFLOW_IN;
            readRanges(p);
            if (!p.ranges.empty()) found.push_back(std::move(p));
        }
        return found;
    }

    bool inUse(ULONG id) const {
        KSPIN_CINSTANCES n{};
        return pinValue(id, KSPROPERTY_PIN_CINSTANCES, n) && n.PossibleCount != static_cast<ULONG>(KSINSTANCE_INDETERMINATE) &&
               n.CurrentCount >= n.PossibleCount;
    }

    // Asks the driver whether the pin would take a format; falls back to the advertised ranges for
    // drivers that do not implement the question.
    bool accepts(const PinInfo& pin, const PinFormat& f, double rate) const {
        const bool inRange = std::any_of(pin.ranges.begin(), pin.ranges.end(), [&](const KSDATARANGE_AUDIO& r) {
            return f.channels <= r.MaximumChannels && f.choice.valid >= r.MinimumBitsPerSample &&
                   f.choice.valid <= r.MaximumBitsPerSample && rate >= r.MinimumSampleFrequency && rate <= r.MaximumSampleFrequency &&
                   (!f.choice.isFloat || r.DataRange.SubFormat == GUID(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
        });
        if (!inRange) return false;
        KSP_PIN request{};
        request.Property = makeProperty(KSPROPSETID_Pin, KSPROPERTY_PIN_PROPOSEDATAFORMAT, KSPROPERTY_TYPE_SET);
        request.PinId = pin.id;
        struct {
            KSDATAFORMAT format;
            WAVEFORMATEXTENSIBLE wave;
        } value;
        fillFormat(value.format, value.wave, f, rate);
        const DWORD e = t_->property(h_, &request, sizeof request, &value, value.format.FormatSize, nullptr);
        return e == ERROR_SUCCESS || e == ERROR_NOT_FOUND || e == ERROR_SET_NOT_FOUND || e == ERROR_NOT_SUPPORTED ||
               e == ERROR_INVALID_FUNCTION;
    }

private:
    template <class T>
    bool pinValue(ULONG id, ULONG property, T& value) const {
        KSP_PIN request{};
        request.Property = makeProperty(KSPROPSETID_Pin, property, KSPROPERTY_TYPE_GET);
        request.PinId = id;
        return t_->property(h_, &request, sizeof request, &value, sizeof value, nullptr) == ERROR_SUCCESS;
    }

    void readRanges(PinInfo& pin) const {
        KSP_PIN request{};
        request.Property = makeProperty(KSPROPSETID_Pin, KSPROPERTY_PIN_DATARANGES, KSPROPERTY_TYPE_GET);
        request.PinId = pin.id;
        ULONG size = 0;
        t_->property(h_, &request, sizeof request, nullptr, 0, &size);  // fails with ERROR_MORE_DATA
        if (size < sizeof(KSMULTIPLE_ITEM) || size > (1u << 20)) return;
        std::vector<ULONGLONG> storage((size + 7) / 8);
        auto* bytes = reinterpret_cast<const unsigned char*>(storage.data());
        if (t_->property(h_, &request, sizeof request, storage.data(), size, &size) != ERROR_SUCCESS) return;

        const auto* list = reinterpret_cast<const KSMULTIPLE_ITEM*>(bytes);
        std::size_t at = sizeof(KSMULTIPLE_ITEM);
        for (ULONG i = 0; i < list->Count && at + sizeof(KSDATARANGE) <= size; ++i) {
            const auto* range = reinterpret_cast<const KSDATARANGE*>(bytes + at);
            const std::size_t length = range->FormatSize;
            if (length < sizeof(KSDATARANGE) || at + length > size) break;
            if (range->MajorFormat == GUID(KSDATAFORMAT_TYPE_AUDIO) && length >= sizeof(KSDATARANGE_AUDIO) &&
                (range->SubFormat == GUID(KSDATAFORMAT_SUBTYPE_PCM) || range->SubFormat == GUID(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) ||
                 range->SubFormat == GUID(KSDATAFORMAT_SUBTYPE_WILDCARD))) {
                KSDATARANGE_AUDIO r;
                std::memcpy(&r, range, sizeof r);
                pin.ranges.push_back(r);
                pin.maxChannels = std::max(pin.maxChannels, std::min<std::uint32_t>(r.MaximumChannels, 32));
            }
            at += (length + 7) & ~std::size_t{7};
            if (range->Flags & KSDATARANGE_ATTRIBUTES) {  // an attribute list follows as an item of its own
                if (at + sizeof(KSMULTIPLE_ITEM) > size) break;
                at += (reinterpret_cast<const KSMULTIPLE_ITEM*>(bytes + at)->Size + 7) & ~7ul;
                ++i;
            }
        }
    }

    Transport* t_;
    HANDLE h_ = nullptr;

public:
    Filter info;
};

// One direction of the device.
class Pin {
public:
    Pin(Transport& t, std::shared_ptr<FilterHandle> filter, PinInfo info, PinFormat format)
        : t_(&t), filter_(std::move(filter)), info_(std::move(info)), format_(format) {}
    ~Pin() { close(); }
    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;

    const PinFormat& format() const { return format_; }
    const DmaStream& stream() const { return stream_; }
    bool accepts(double rate) const { return filter_->accepts(info_, format_, rate); }

    bool open(double rate, std::uint32_t ringFrames, std::string& error) {
        close();
        if (!connect(rate, error)) return false;

        const std::uint32_t frameBytes = format_.channels * format_.choice.container / 8;
        RtBufferRequest ask{};
        ask.property = makeProperty(KSPROPSETID_RtAudio, kRtAudioBuffer, KSPROPERTY_TYPE_GET);
        ask.requestedSize = ringFrames * frameBytes;
        RtBuffer buffer{};
        DWORD e = t_->property(pin_, &ask, sizeof ask, &buffer, sizeof buffer, nullptr);
        if (e != ERROR_SUCCESS || !buffer.address || buffer.actualSize < 64 * frameBytes) {
            error = describe("The audio driver did not provide a DMA buffer", e);
            close();
            return false;
        }
        if (buffer.actualSize % frameBytes) {
            error = "The DMA buffer does not hold a whole number of samples";
            close();
            return false;
        }

        stream_ = {};
        stream_.ring = static_cast<std::byte*>(buffer.address);
        stream_.ringFrames = buffer.actualSize / frameBytes;
        stream_.channels = format_.channels;
        stream_.frameBytes = frameBytes;
        stream_.format = format_.choice.format;

        // Valid only once the buffer exists.
        const KSPROPERTY latency = makeProperty(KSPROPSETID_RtAudio, kRtAudioHwLatency, KSPROPERTY_TYPE_GET);
        RtHwLatency hw{};
        if (t_->property(pin_, &latency, sizeof latency, &hw, sizeof hw, nullptr) == ERROR_SUCCESS) {
            stream_.fifoFrames =
                std::min<std::uint32_t>((hw.fifoSize + frameBytes - 1) / frameBytes, stream_.ringFrames / 4);
            stream_.converterFrames = static_cast<std::uint32_t>(
                std::lround((static_cast<double>(hw.chipsetDelay) + hw.codecDelay) * 1e-7 * rate));
        }

        // Mappable once per pin. Drivers without a register are polled through the kernel instead.
        RtRegisterRequest where{};
        where.property = makeProperty(KSPROPSETID_RtAudio, kRtAudioPositionRegister, KSPROPERTY_TYPE_GET);
        RtRegister reg{};
        if (t_->property(pin_, &where, sizeof where, &reg, sizeof reg, nullptr) == ERROR_SUCCESS && reg.address &&
            (reg.width == 32 || reg.width == 64)) {
            stream_.position.reg = reg.address;
            stream_.position.reg64 = reg.width == 64;
            stream_.registerStep = std::clamp<std::uint32_t>(reg.accuracy / frameBytes, 1, stream_.ringFrames / 8);
        } else {
            stream_.position.poll = &Pin::pollPosition;
            stream_.position.ctx = this;
        }
        return true;
    }

    void close() {
        if (!pin_) return;
        setState(KSSTATE_STOP);
        t_->close(pin_);  // unmaps buffer and register
        pin_ = nullptr;
        stream_ = {};
    }

    // Everything slow happens here, so that run() starts both directions almost together.
    bool prepare(std::string& error) {
        if (info_.render) std::memset(stream_.ring, 0, std::size_t{stream_.ringFrames} * stream_.frameBytes);
        flushDmaWrites();
        DWORD e = setState(KSSTATE_ACQUIRE);
        if (e == ERROR_SUCCESS) e = setState(KSSTATE_PAUSE);
        if (e != ERROR_SUCCESS) error = describe("The audio device could not be prepared", e);
        return e == ERROR_SUCCESS;
    }

    bool run(std::string& error) {
        const DWORD e = setState(KSSTATE_RUN);
        if (e != ERROR_SUCCESS) error = describe("The audio device did not start", e);
        return e == ERROR_SUCCESS;
    }

    void stop() {
        if (!pin_) return;
        setState(KSSTATE_PAUSE);
        setState(KSSTATE_ACQUIRE);
        setState(KSSTATE_STOP);
    }

private:
    bool connect(double rate, std::string& error) {
        WithFormat<KSPIN_CONNECT> c;
        std::memset(&c, 0, sizeof c);
        static_assert(offsetof(WithFormat<KSPIN_CONNECT>, format) == sizeof(KSPIN_CONNECT));
        c.header.Interface.Set = KSINTERFACESETID_Standard;
        c.header.Interface.Id = KSINTERFACE_STANDARD_LOOPED_STREAMING;
        c.header.Medium.Set = KSMEDIUMSETID_Standard;
        c.header.Medium.Id = KSMEDIUM_TYPE_ANYINSTANCE;
        c.header.PinId = info_.id;
        c.header.Priority.PriorityClass = KSPRIORITY_NORMAL;
        c.header.Priority.PrioritySubClass = 1;
        fillFormat(c.format, c.wave, format_, rate);
        DWORD e = t_->createPin(filter_->get(), &c.header, pin_);
        if (e == ERROR_SUCCESS) return true;
        if (filter_->inUse(info_.id))
            error = "The audio device is in use by Windows or another program. Close it or pick another device for Windows sounds.";
        else
            error = describe("The audio device could not be opened", e);
        return false;
    }

    DWORD setState(KSSTATE state) {
        const KSPROPERTY p = makeProperty(KSPROPSETID_Connection, KSPROPERTY_CONNECTION_STATE, KSPROPERTY_TYPE_SET);
        return t_->property(pin_, &p, sizeof p, &state, sizeof state, nullptr);
    }

    static std::uint64_t pollPosition(void* ctx) {
        auto& self = *static_cast<Pin*>(ctx);
        const KSPROPERTY p = makeProperty(KSPROPSETID_Audio, KSPROPERTY_AUDIO_POSITION, KSPROPERTY_TYPE_GET);
        KSAUDIO_POSITION pos{};
        // PlayOffset is the last byte played or captured, relative to the cyclic buffer.
        if (self.t_->property(self.pin_, &p, sizeof p, &pos, sizeof pos, nullptr) == ERROR_SUCCESS) self.lastOffset_ = pos.PlayOffset;
        return self.lastOffset_;
    }

    Transport* t_;
    std::shared_ptr<FilterHandle> filter_;
    PinInfo info_;
    PinFormat format_;
    HANDLE pin_ = nullptr;
    DmaStream stream_;
    std::uint64_t lastOffset_ = 0;
};

bool contains(const std::string& text, const std::string& part) {
    const auto same = [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    };
    return std::search(text.begin(), text.end(), part.begin(), part.end(), same) != text.end();
}

// Two identical devices would share a name, so later ones get a number.
std::vector<Filter> namedFilters(Transport& t) {
    std::vector<Filter> filters = t.filters();
    std::map<std::string, int> seen;
    for (Filter& f : filters)
        if (const int n = ++seen[f.name]; n > 1) f.name += " #" + std::to_string(n);
    return filters;
}

struct Match {
    std::shared_ptr<FilterHandle> filter;
    PinInfo pin;
    PinFormat format;
};

// The first pin in the wanted direction, on a filter whose name and hardware match, that takes a
// format the driver can use.
bool findPin(Transport& t, bool render, const std::string& name, const std::wstring& instance, double rate, Match& match,
             std::string& error) {
    DWORD lastError = ERROR_SUCCESS;
    std::vector<Filter> filters = namedFilters(t);
    // A full name means that very device, even if another one's name contains it.
    const bool exact = std::any_of(filters.begin(), filters.end(), [&](const Filter& f) { return f.name == name; });
    for (Filter& f : filters) {
        if (!name.empty() && (exact ? f.name != name : !contains(f.name, name))) continue;
        if (!instance.empty() && f.deviceInstance != instance) continue;
        auto filter = std::make_shared<FilterHandle>(t, std::move(f));
        if (!filter->open(lastError)) continue;
        const std::vector<PinInfo> pins = filter->pins();
        // A capture pin next to render pins is a loopback of the output, not an input.
        const bool renders = std::any_of(pins.begin(), pins.end(), [](const PinInfo& p) { return p.render; });
        if (!render && renders) continue;
        for (const PinInfo& pin : pins) {
            if (pin.render != render) continue;
            for (double r : {rate, 48000.0, 44100.0})
                for (std::uint32_t channels : {pin.maxChannels, 2u, 1u})
                    for (const FormatChoice& choice : kFormats) {
                        const PinFormat format{choice, channels};
                        if (channels == 0 || channels > pin.maxChannels || !filter->accepts(pin, format, r)) continue;
                        match = {filter, pin, format};
                        return true;
                    }
        }
    }
    error = std::string("No WaveRT ") + (render ? "output" : "input") + " device" + (name.empty() ? "" : " matching \"" + name + "\"") +
            " was found";
    if (lastError != ERROR_SUCCESS) error = describe(error.c_str(), lastError);
    return false;
}

class WaveRtDevice final : public Device {
public:
    WaveRtDevice(std::unique_ptr<Pin> in, std::unique_ptr<Pin> out, std::string name) : in_(std::move(in)), out_(std::move(out)) {
        caps_.name = std::move(name);
        if (in_) caps_.inputs = in_->format().channels, caps_.inputFormat = in_->format().choice.format;
        if (out_) caps_.outputs = out_->format().channels, caps_.outputFormat = out_->format().choice.format;
    }

    const DeviceCaps& caps() const override { return caps_; }

    bool supportsRate(double rate) override {
        if (rate < 8000 || rate > 768000 || rate != std::floor(rate)) return false;
        return (!in_ || in_->accepts(rate)) && (!out_ || out_->accepts(rate));
    }

    bool open(double rate, bool useInput, bool useOutput, std::uint32_t minRingFrames, std::string& error) override {
        close();
        if (useOutput && !out_->open(rate, minRingFrames, error)) return false;
        if (useInput && !in_->open(rate, minRingFrames, error)) {
            close();
            return false;
        }
        useIn_ = useInput;
        useOut_ = useOutput;
        return true;
    }

    void close() override {
        if (in_) in_->close();
        if (out_) out_->close();
        useIn_ = useOut_ = false;
    }

    bool start(std::string& error) override {
        const bool ok = (!useOut_ || out_->prepare(error)) && (!useIn_ || in_->prepare(error)) &&  //
                        (!useIn_ || in_->run(error)) && (!useOut_ || out_->run(error));
        if (!ok) stop();
        return ok;
    }

    void stop() override {
        if (useOut_) out_->stop();
        if (useIn_) in_->stop();
    }

    const DmaStream& input() const override { return in_ && useIn_ ? in_->stream() : none_; }
    const DmaStream& output() const override { return out_ && useOut_ ? out_->stream() : none_; }

private:
    DeviceCaps caps_;
    std::unique_ptr<Pin> in_, out_;
    DmaStream none_;
    bool useIn_ = false, useOut_ = false;
};

}  // namespace

std::unique_ptr<Device> createWaveRtDevice(Transport& t, const Settings& s, std::string& error) {
    Match out, in;
    std::unique_ptr<Pin> outPin, inPin;
    const bool wantOut = s.renderDevice != "none";
    if (wantOut) {
        if (!findPin(t, true, s.renderDevice, L"", s.sampleRate, out, error)) return nullptr;
        outPin = std::make_unique<Pin>(t, out.filter, out.pin, out.format);
    }
    if (s.captureDevice != "none") {
        // By default the input on the same hardware, because it shares the output's clock.
        const bool byName = !s.captureDevice.empty();
        const std::wstring instance = byName || !wantOut ? std::wstring() : out.filter->info.deviceInstance;
        if (findPin(t, false, s.captureDevice, instance, s.sampleRate, in, error))
            inPin = std::make_unique<Pin>(t, in.filter, in.pin, in.format);
        else if (byName || !wantOut)
            return nullptr;
    }
    if (!inPin && !outPin) {
        error = "Both the output and the input device are switched off in the settings";
        return nullptr;
    }
    std::string name = outPin ? out.filter->info.name : in.filter->info.name;
    return std::make_unique<WaveRtDevice>(std::move(inPin), std::move(outPin), std::move(name));
}

std::vector<DeviceDescription> listWaveRtDevices(Transport& t) {
    std::vector<DeviceDescription> list;
    for (Filter& f : namedFilters(t)) {
        DeviceDescription d;
        d.name = f.name;
        FilterHandle filter(t, std::move(f));
        DWORD error = 0;
        if (filter.open(error))
            for (const PinInfo& p : filter.pins()) {
                auto& n = p.render ? d.outputs : d.inputs;
                n = std::max(n, p.maxChannels);
            }
        if (d.outputs) d.inputs = 0;
        if (d.inputs || d.outputs) list.push_back(std::move(d));
    }
    return list;
}

std::unique_ptr<Device> createWaveRtDevice(const Settings& s, std::string& error) {
    return createWaveRtDevice(systemTransport(), s, error);
}
std::vector<DeviceDescription> listWaveRtDevices() { return listWaveRtDevices(systemTransport()); }

}  // namespace hyperasio

#endif
