// A fake kernel-streaming layer: answers requests the way Microsoft documents them and moves samples
// with the simulated DMA controller. It checks every request the backend sends; what it cannot check
// is how a real audio driver behaves.
#pragma once

#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <thread>

#include "device/ks_transport.h"
#include "device/sim_dma.h"
#include "platform/realtime.h"

namespace hyperasio::test {

struct FakeFilter {
    std::wstring path, hardware;
    std::string name;
    bool input = false, output = false;
    bool looped = true;      // its pins can share their buffer
    bool interfaces = true;  // and it says whether they do
    bool realtime = true;
    bool denied = false;
};

struct FakeOptions {
    std::vector<FakeFilter> filters{
        {L"\\\\?\\hda#mic", L"HDAUDIO\\1", "Test Audio / Microphone", true, false},
        {.path = L"\\\\?\\usb#spk", .hardware = L"USB\\7", .name = "Other Device / Headset", .output = true, .denied = true},
        {L"\\\\?\\hda#spk", L"HDAUDIO\\1", "Test Audio / Speakers", false, true}};
    bool positionRegister = true;
    bool proposeFormat = true;
    bool busy = false;
    bool onlySixteenBit = false;
    bool stuckRegister = false, stuckPosition = false;
    double maxRate = 192000;
};

class FakeKernel final : public ks::Transport {
public:
    explicit FakeKernel(FakeOptions o) : opt(o) {}
    ~FakeKernel() override { halt(); }

    FakeOptions opt;
    std::map<HANDLE, int> open;
    int protocolErrors = 0;
    DWORD lastRate = 0;

    std::vector<ks::Filter> filters() override {
        std::vector<ks::Filter> list;
        for (const FakeFilter& f : opt.filters) list.push_back({f.path, f.hardware, f.name, f.realtime});
        return list;
    }

    HANDLE openFilter(const std::wstring& path, DWORD& error) override {
        for (std::size_t i = 0; i < opt.filters.size(); ++i) {
            if (opt.filters[i].path != path) continue;
            error = opt.filters[i].denied ? ERROR_ACCESS_DENIED : ERROR_SUCCESS;
            return error ? nullptr : track(static_cast<int>(i));
        }
        error = ERROR_FILE_NOT_FOUND;
        return nullptr;
    }

    DWORD createPin(HANDLE filter, KSPIN_CONNECT* c, HANDLE& pin) override {
        const auto* format = reinterpret_cast<const KSDATAFORMAT*>(c + 1);
        const auto* wave = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format + 1);
        expect(c->Interface.Set == GUID(KSINTERFACESETID_Standard) && c->Interface.Id == KSINTERFACE_STANDARD_LOOPED_STREAMING);
        expect(c->Medium.Set == GUID(KSMEDIUMSETID_Standard) && !c->PinToHandle);
        const int k = kind(filter);
        expect(k >= 0 && (c->PinId == kInputPin || c->PinId == kOutputPin));
        if (opt.busy) return ERROR_NO_SYSTEM_RESOURCES;
        if (!formatOk(*format, *wave)) return ERROR_NO_MATCH;
        const bool capture = c->PinId == kInputPin;
        expect(opt.filters[static_cast<std::size_t>(k)].looped);
        Stream& s = capture ? in : out;
        s = {};
        s.frameBytes = wave->Format.nBlockAlign;
        s.channels = wave->Format.nChannels;
        s.format = wave->Format.wBitsPerSample == 16 ? SampleFormat::Int16 : SampleFormat::Int32;
        lastRate = wave->Format.nSamplesPerSec;
        pin = track(capture ? kCapturePin : kRenderPin);
        return ERROR_SUCCESS;
    }

    DWORD property(HANDLE h, const void* request, ULONG size, void* value, ULONG valueSize, ULONG* returned) override {
        KSPROPERTY p;
        std::memcpy(&p, request, sizeof p);
        if (returned) *returned = 0;
        const int k = kind(h);
        if (p.Set == GUID(KSPROPSETID_Pin)) {
            expect(size == sizeof(KSP_PIN) && k >= 0);
            return pinProperty(*static_cast<const KSP_PIN*>(request), opt.filters[static_cast<std::size_t>(k)], value, valueSize, returned);
        }
        expect(k == kCapturePin || k == kRenderPin);
        Stream& s = k == kCapturePin ? in : out;
        if (p.Set == GUID(KSPROPSETID_Connection)) {
            expect(p.Id == KSPROPERTY_CONNECTION_STATE && p.Flags == KSPROPERTY_TYPE_SET && valueSize == sizeof(KSSTATE));
            return setState(s, *static_cast<const KSSTATE*>(value));
        }
        if (p.Set == GUID(KSPROPSETID_Audio)) {
            expect(p.Id == KSPROPERTY_AUDIO_POSITION && p.Flags == KSPROPERTY_TYPE_GET && valueSize == sizeof(KSAUDIO_POSITION));
            static_cast<KSAUDIO_POSITION*>(value)->PlayOffset = opt.stuckPosition ? 0 : (k == kCapturePin ? dma.input() : dma.output()).position.read();
            ++positionPolls;
            return ERROR_SUCCESS;
        }
        expect(p.Set == GUID(KSPROPSETID_RtAudio) && p.Flags == KSPROPERTY_TYPE_GET);
        switch (p.Id) {
            case ks::kRtAudioBuffer: {
                expect(size == sizeof(ks::RtBufferRequest) && valueSize == sizeof(ks::RtBuffer));
                const auto* r = static_cast<const ks::RtBufferRequest*>(request);
                expect(!r->baseAddress && r->requestedSize > 0);
                // Like HD Audio: a multiple of 128 bytes, so usually not what was asked for.
                s.ringFrames = ((r->requestedSize + 127) / 128 * 128) / s.frameBytes;
                buildController(s);
                auto* b = static_cast<ks::RtBuffer*>(value);
                b->address = (&s == &in ? dma.input() : dma.output()).ring;
                b->actualSize = s.ringFrames * s.frameBytes;
                b->callMemoryBarrier = TRUE;
                s.hasBuffer = true;
                return ERROR_SUCCESS;
            }
            case ks::kRtAudioHwLatency: {
                expect(s.hasBuffer && size == sizeof(KSPROPERTY) && valueSize == sizeof(ks::RtHwLatency));
                *static_cast<ks::RtHwLatency*>(value) = {kFifo * s.frameBytes, 0, 2500};  // codec: 250 us
                return ERROR_SUCCESS;
            }
            case ks::kRtAudioPositionRegister: {
                expect(s.hasBuffer && !s.registerMapped && size == sizeof(ks::RtRegisterRequest) && valueSize == sizeof(ks::RtRegister));
                if (!opt.positionRegister) return ERROR_NOT_SUPPORTED;
                s.registerMapped = true;
                auto* r = static_cast<ks::RtRegister*>(value);
                *r = {};
                r->address = opt.stuckRegister || opt.stuckPosition ? &stuck_ : const_cast<void*>((&s == &in ? dma.input() : dma.output()).position.reg);
                r->width = 32;
                r->accuracy = s.frameBytes;
                return ERROR_SUCCESS;
            }
            default: expect(false); return ERROR_NOT_FOUND;
        }
    }

    void close(HANDLE h) override {
        const int k = kind(h);
        expect(open.erase(h) == 1);
        if (k == kCapturePin || k == kRenderPin) {
            halt();
            (k == kCapturePin ? in : out) = {};
            built_ = in.hasBuffer || out.hasBuffer;
        }
    }

    std::atomic<std::uint64_t> positionPolls{0};
    static constexpr std::uint32_t kFifo = 8;

private:
    enum { kCapturePin = -2, kRenderPin = -1 };  // what a handle stands for; otherwise a filter's index
    enum : ULONG { kBridgePin, kInputPin, kOutputPin, kPins };

    struct Stream {
        std::uint32_t frameBytes = 0, channels = 0, ringFrames = 0;
        SampleFormat format = SampleFormat::Int32;
        bool hasBuffer = false, registerMapped = false;
        KSSTATE state = KSSTATE_STOP;
    };

    void expect(bool ok) {
        if (!ok) ++protocolErrors;
    }

    HANDLE track(int kind) {
        HANDLE h = reinterpret_cast<HANDLE>(++serial_ << 4);
        open[h] = kind;
        return h;
    }
    int kind(HANDLE h) {
        const auto i = open.find(h);
        expect(i != open.end());
        return i != open.end() ? i->second : -3;
    }

    bool formatOk(const KSDATAFORMAT& f, const WAVEFORMATEXTENSIBLE& w) {
        expect(f.FormatSize == sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE) && f.MajorFormat == GUID(KSDATAFORMAT_TYPE_AUDIO) &&
               f.Specifier == GUID(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX) && f.SubFormat == w.SubFormat);
        expect(w.Format.wFormatTag == WAVE_FORMAT_EXTENSIBLE && w.Format.cbSize == 22 && w.Format.nChannels > 0 &&
               w.Format.nBlockAlign == w.Format.nChannels * w.Format.wBitsPerSample / 8 &&
               w.Format.nAvgBytesPerSec == w.Format.nBlockAlign * w.Format.nSamplesPerSec);
        const int valid = opt.onlySixteenBit ? 16 : 24;
        const int container = opt.onlySixteenBit ? 16 : 32;
        return w.SubFormat == GUID(KSDATAFORMAT_SUBTYPE_PCM) && w.Format.nChannels == 2 && w.Format.wBitsPerSample == container &&
               w.Samples.wValidBitsPerSample == valid && w.Format.nSamplesPerSec >= 44100 && w.Format.nSamplesPerSec <= opt.maxRate;
    }

    DWORD pinProperty(const KSP_PIN& p, const FakeFilter& f, void* value, ULONG valueSize, ULONG* returned) {
        const auto give = [&](const auto& v) -> DWORD {
            if (valueSize != sizeof v) return ERROR_INVALID_USER_BUFFER;
            std::memcpy(value, &v, sizeof v);
            return ERROR_SUCCESS;
        };
        const bool capture = p.PinId == kInputPin, stream = capture ? f.input : p.PinId == kOutputPin && f.output;
        switch (p.Property.Id) {
            case KSPROPERTY_PIN_CTYPES: return give(ULONG{kPins});
            case KSPROPERTY_PIN_COMMUNICATION: return give(stream ? KSPIN_COMMUNICATION_SINK : KSPIN_COMMUNICATION_BRIDGE);
            case KSPROPERTY_PIN_DATAFLOW: return give(capture ? KSPIN_DATAFLOW_OUT : KSPIN_DATAFLOW_IN);
            case KSPROPERTY_PIN_CATEGORY: return give(GUID(KSCATEGORY_AUDIO));
            case KSPROPERTY_PIN_CINSTANCES: return give(KSPIN_CINSTANCES{1, opt.busy ? 1u : 0u});
            case KSPROPERTY_PIN_INTERFACES: {
                if (!f.interfaces) return ERROR_NOT_FOUND;
                struct {
                    KSMULTIPLE_ITEM head;
                    KSIDENTIFIER entries[2];
                } list{};
                list.head = {sizeof list, f.looped ? 2u : 1u};
                for (ULONG i = 0; i < 2; ++i) {
                    list.entries[i].Set = KSINTERFACESETID_Standard;
                    list.entries[i].Id = i ? KSINTERFACE_STANDARD_LOOPED_STREAMING : KSINTERFACE_STANDARD_STREAMING;
                }
                *returned = sizeof list;
                if (valueSize < sizeof list) return ERROR_MORE_DATA;
                std::memcpy(value, &list, sizeof list);
                return ERROR_SUCCESS;
            }
            case KSPROPERTY_PIN_DATARANGES: {
                // An unusable range with an attribute list behind it, then the real one.
                struct {
                    KSMULTIPLE_ITEM head;
                    KSDATARANGE_AUDIO other;
                    KSMULTIPLE_ITEM attributes;
                    KSDATARANGE_AUDIO pcm;
                } list{};
                static_assert(sizeof(KSDATARANGE_AUDIO) % 8 == 0);
                list.head = {sizeof list, 3};
                list.other.DataRange.FormatSize = sizeof(KSDATARANGE_AUDIO);
                list.other.DataRange.Flags = KSDATARANGE_ATTRIBUTES;
                list.other.DataRange.MajorFormat = KSDATAFORMAT_TYPE_VIDEO;
                list.attributes = {sizeof(KSMULTIPLE_ITEM), 0};
                list.pcm.DataRange.FormatSize = sizeof(KSDATARANGE_AUDIO);
                list.pcm.DataRange.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
                list.pcm.DataRange.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
                list.pcm.DataRange.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
                list.pcm.MaximumChannels = 2;
                list.pcm.MinimumBitsPerSample = 16;
                list.pcm.MaximumBitsPerSample = opt.onlySixteenBit ? 16 : 24;
                list.pcm.MinimumSampleFrequency = 44100;
                list.pcm.MaximumSampleFrequency = static_cast<ULONG>(opt.maxRate);
                *returned = sizeof list;
                if (valueSize < sizeof list) return ERROR_MORE_DATA;
                std::memcpy(value, &list, sizeof list);
                return ERROR_SUCCESS;
            }
            case KSPROPERTY_PIN_PROPOSEDATAFORMAT: {
                expect(p.Property.Flags == KSPROPERTY_TYPE_SET && valueSize == sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE));
                if (!opt.proposeFormat) return ERROR_NOT_FOUND;
                const auto* format = static_cast<const KSDATAFORMAT*>(value);
                return formatOk(*format, *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format + 1)) ? ERROR_SUCCESS : ERROR_NO_MATCH;
            }
            default: return ERROR_NOT_FOUND;
        }
    }

    // One controller serves both pins, which always run at the same rate, format and ring size.
    void buildController(const Stream& s) {
        if (built_) {
            expect(dma.config().ringFrames == s.ringFrames && dma.config().format == s.format);
            return;
        }
        SimConfig c;
        c.format = s.format;
        c.ringFrames = s.ringFrames;
        c.outFifo = c.inFifo = kFifo;
        dma.configure(c);
        built_ = true;
    }

    DWORD setState(Stream& s, KSSTATE to) {
        const int step = static_cast<int>(to) - static_cast<int>(s.state);
        expect(step >= -3 && step <= 1);  // upwards one state at a time
        expect(to == KSSTATE_STOP || s.hasBuffer);
        s.state = to;
        const bool allRun = (!in.hasBuffer || in.state == KSSTATE_RUN) && (!out.hasBuffer || out.state == KSSTATE_RUN);
        if (allRun && to == KSSTATE_RUN)
            go();
        else if (to != KSSTATE_RUN)
            halt();
        return ERROR_SUCCESS;
    }

    void go() {
        halt();
        run_ = true;
        dma.start(TickClock::now(), TickClock::ticksPerSecond() / lastRate);
        thread_ = std::thread([this] {
            rt::RealtimeScope scope({static_cast<int>(rt::coreCount()) - 2, false});
            while (run_.load(std::memory_order_relaxed)) dma.advanceTo(TickClock::now());
        });
    }
    void halt() {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }

    SimDma dma;
    Stream in, out;
    bool built_ = false;
    std::uintptr_t serial_ = 0;
    std::uint64_t stuck_ = 0;
    std::atomic<bool> run_{false};
    std::thread thread_;
};

}  // namespace hyperasio::test
