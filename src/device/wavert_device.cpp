// WaveRT hardware, driven directly from user mode.
//
// Opening a WaveRT pin through kernel streaming maps the audio controller's own cyclic DMA buffer,
// and usually its position register, into this process. After that the hardware is just memory: no
// system call, no mixer, no kernel transition between the host's callback and the converter.
// Not every device has such pins. Those that do not are reached through Windows instead.
#if defined(_WIN32)

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

#include "device/ks_transport.h"

namespace hyperasio {

using namespace ks;

namespace {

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

}  // namespace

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

    // Looks for streaming pins, i.e. those a client can connect to and send PCM through, that can map
    // their buffer. `log` learns about the others.
    void findPins(std::string& log) {
        pins.clear();
        ULONG count = 0;
        if (!pinValue(0, KSPROPERTY_PIN_CTYPES, count)) return void(log += " no pins");
        for (ULONG id = 0; id < std::min(count, 256ul); ++id) {
            KSPIN_COMMUNICATION comm{};
            KSPIN_DATAFLOW flow{};
            if (!pinValue(id, KSPROPERTY_PIN_COMMUNICATION, comm) || !pinValue(id, KSPROPERTY_PIN_DATAFLOW, flow)) continue;
            if (comm != KSPIN_COMMUNICATION_SINK && comm != KSPIN_COMMUNICATION_BOTH) continue;
            PinInfo p;
            p.id = id;
            p.render = flow == KSPIN_DATAFLOW_IN;
            log += " [" + std::to_string(id) + (p.render ? " out" : " in");
            GUID category{};
            if (pinValue(id, KSPROPERTY_PIN_CATEGORY, category) && (category == kAudioLoopback || category == kKeywordDetector)) {
                log += " special]";
                continue;
            }
            if (!canMap(id)) {
                log += " not real-time]";
                continue;
            }
            readRanges(p);
            log += p.ranges.empty() ? " no PCM]" : " " + std::to_string(p.maxChannels) + " ch" + (inUse(id) ? " in use]" : "]");
            if (!p.ranges.empty()) pins.push_back(std::move(p));
        }
    }

    std::uint32_t channels(bool render) const {
        std::uint32_t n = 0;
        for (const PinInfo& p : pins)
            if (p.render == render) n = std::max(n, p.maxChannels);
        return n;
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

    // A KSMULTIPLE_ITEM and what follows it; empty if the driver does not answer.
    std::vector<ULONGLONG> pinList(ULONG id, ULONG property, ULONG& size) const {
        KSP_PIN request{};
        request.Property = makeProperty(KSPROPSETID_Pin, property, KSPROPERTY_TYPE_GET);
        request.PinId = id;
        size = 0;
        t_->property(h_, &request, sizeof request, nullptr, 0, &size);  // fails with ERROR_MORE_DATA
        if (size < sizeof(KSMULTIPLE_ITEM) || size > (1u << 20)) return {};
        std::vector<ULONGLONG> storage((size + 7) / 8);
        if (t_->property(h_, &request, sizeof request, storage.data(), size, &size) != ERROR_SUCCESS) return {};
        return storage;
    }

    // Looped streaming is the interface of pins that share their buffer. If the driver does not list
    // its interfaces, how it is registered has to do.
    bool canMap(ULONG id) const {
        ULONG size = 0;
        const std::vector<ULONGLONG> storage = pinList(id, KSPROPERTY_PIN_INTERFACES, size);
        if (storage.empty()) return info.realtime;
        const auto* list = reinterpret_cast<const KSMULTIPLE_ITEM*>(storage.data());
        const auto* item = reinterpret_cast<const KSIDENTIFIER*>(list + 1);
        const std::size_t count = std::min<std::size_t>(list->Count, (size - sizeof *list) / sizeof *item);
        return std::any_of(item, item + count, [](const KSIDENTIFIER& i) {
            return i.Set == GUID(KSINTERFACESETID_Standard) && i.Id == KSINTERFACE_STANDARD_LOOPED_STREAMING;
        });
    }

    void readRanges(PinInfo& pin) const {
        ULONG size = 0;
        const std::vector<ULONGLONG> storage = pinList(pin.id, KSPROPERTY_PIN_DATARANGES, size);
        if (storage.empty()) return;
        const auto* bytes = reinterpret_cast<const unsigned char*>(storage.data());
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
    std::vector<PinInfo> pins;
};

namespace {

class Pin final : public Line {
public:
    Pin(Transport& t, std::string name, std::shared_ptr<FilterHandle> filter, PinInfo info, PinFormat format)
        : t_(&t), name_(std::move(name)), filter_(std::move(filter)), info_(std::move(info)), format_(format) {}
    ~Pin() override { close(); }
    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;

    const std::string& name() const override { return name_; }
    std::uint32_t channels() const override { return format_.channels; }
    SampleFormat format() const override { return format_.choice.format; }
    const DmaStream& stream() const override { return stream_; }
    bool accepts(double rate) override {
        return rate >= 8000 && rate <= 768000 && rate == std::floor(rate) && filter_->accepts(info_, format_, rate);
    }

    bool open(double rate, std::uint32_t ringFrames, std::string& error) override {
        close();
        if (!connect(rate, error)) return false;
        rate_ = rate;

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
            pollInstead();
        }
        return true;
    }

    void close() override {
        proven_ = false;
        if (!pin_) return;
        setState(KSSTATE_STOP);
        t_->close(pin_);  // unmaps buffer and register
        pin_ = nullptr;
        stream_ = {};
    }

    // Everything slow happens here, so that run() starts both directions almost together.
    bool prepare(std::string& error) override {
        if (info_.render) std::memset(stream_.ring, 0, std::size_t{stream_.ringFrames} * stream_.frameBytes);
        flushDmaWrites();
        DWORD e = setState(KSSTATE_ACQUIRE);
        if (e == ERROR_SUCCESS) e = setState(KSSTATE_PAUSE);
        if (e != ERROR_SUCCESS) error = describe("The audio device could not be prepared", e);
        return e == ERROR_SUCCESS;
    }

    bool run(std::string& error) override {
        const DWORD e = setState(KSSTATE_RUN);
        if (e != ERROR_SUCCESS) error = describe("The audio device did not start", e);
        return e == ERROR_SUCCESS;
    }

    // The first time, makes sure that the position moves at the right speed. Everything else depends
    // on it, and a driver that gets it wrong would otherwise just stay silent.
    bool settle(std::string& error) override {
        if (proven_) return true;
        proven_ = advances();
        if (!proven_ && stream_.position.reg) {
            pollInstead();
            proven_ = advances();
        }
        if (!proven_) error = "The device opened, but does not report its position. Choose its \"through Windows\" entry instead.";
        return proven_;
    }

    void stop() override {
        if (!pin_) return;
        setState(KSSTATE_PAUSE);
        setState(KSSTATE_ACQUIRE);
        setState(KSSTATE_STOP);
    }

private:
    void pollInstead() {
        stream_.position = {};
        stream_.position.poll = &Pin::pollPosition;
        stream_.position.ctx = this;
        stream_.registerStep = 1;
    }

    bool advances() {
        const std::uint64_t ring = std::uint64_t{stream_.ringFrames} * stream_.frameBytes;
        const double second = TickClock::ticksPerSecond();
        std::uint64_t raw = stream_.position.read(), moved = 0;
        const std::uint64_t begin = TickClock::now();
        std::uint64_t first = 0, last = 0;
        for (;;) {
            const std::uint64_t now = TickClock::now(), next = stream_.position.read();
            if (!first && static_cast<double>(now - begin) > 0.5 * second) return false;  // time for a codec to power up
            if (first && static_cast<double>(now - first) > 0.03 * second) break;
            const std::uint64_t step = next >= raw ? next - raw : next + ring - raw % ring;
            if (step == 0 || (next < raw && step > ring / 2)) {  // or a small step back
                cpuRelax();
                continue;
            }
            raw = next;
            last = now;
            if (first)
                moved += step;
            else
                first = now;
        }
        const double speed = static_cast<double>(moved) / stream_.frameBytes * second / std::max(1.0, static_cast<double>(last - first));
        return speed > 0.7 * rate_ && speed < 1.3 * rate_;
    }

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
            error = "The device is in use by another program. Close that, or choose the device's \"through Windows\" entry.";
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
    const std::string name_;
    std::shared_ptr<FilterHandle> filter_;
    PinInfo info_;
    PinFormat format_;
    double rate_ = 0;
    HANDLE pin_ = nullptr;
    DmaStream stream_;
    std::uint64_t lastOffset_ = 0;
    bool proven_ = false;
};

}  // namespace

std::vector<DirectDevice> directDevices(Transport& t, std::string* log) {
    std::vector<DirectDevice> found;
    std::map<std::string, int> seen;
    for (Filter& f : t.filters()) {
        const std::string name = f.name;
        std::string notes;
        DirectDevice d;
        d.path = f.path;
        d.hardware = f.deviceInstance;
        d.filter = std::make_shared<FilterHandle>(t, std::move(f));
        DWORD error = ERROR_SUCCESS;
        if (d.filter->open(error))
            d.filter->findPins(notes);
        else
            notes = describe(" cannot be opened", error);
        if (log) *log += "  " + name + (d.filter->info.realtime ? " (real-time):" : ":") + notes + "\n";
        d.inputs = d.filter->channels(false);
        d.outputs = d.filter->channels(true);
        if (!d.inputs && !d.outputs) continue;
        // Two identical devices would share a name, so later ones get a number.
        const int n = ++seen[name];
        d.name = n > 1 ? name + " #" + std::to_string(n) : name;
        found.push_back(std::move(d));
    }
    return found;
}

std::unique_ptr<Line> createDirectLine(Transport& t, const DirectDevice& d, bool render, double rate, bool onlyIfFree) {
    for (const PinInfo& pin : d.filter->pins) {
        if (pin.render != render || (onlyIfFree && d.filter->inUse(pin.id))) continue;
        for (double r : {rate, 48000.0, 44100.0})
            for (std::uint32_t channels : {pin.maxChannels, 2u, 1u})
                for (const FormatChoice& choice : kFormats) {
                    const PinFormat format{choice, channels};
                    if (channels == 0 || channels > pin.maxChannels || !d.filter->accepts(pin, format, r)) continue;
                    return std::make_unique<Pin>(t, d.name, d.filter, pin, format);
                }
    }
    return nullptr;
}

}  // namespace hyperasio

#endif
