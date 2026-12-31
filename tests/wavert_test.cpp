// Runs the WaveRT backend, and the whole driver on top of it, against a fake kernel filter that
// answers kernel-streaming requests the way Microsoft documents them and moves samples with the
// simulated DMA controller. It checks every request the backend sends; what it cannot check is how
// a real audio driver behaves.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <set>
#include <thread>

#include "check.h"
#include "device/ks_transport.h"
#include "device/sim_dma.h"
#include "driver/driver.h"
#include "host.h"

using namespace hyperasio;
using namespace hyperasio::asio;
using hyperasio::test::Host;

namespace {

struct FakeOptions {
    bool similarNames = false;
    bool positionRegister = true;
    bool proposeFormat = true;
    bool busy = false;
    bool onlySixteenBit = false;
    double maxRate = 192000;
};

class FakeKernel final : public ks::Transport {
public:
    explicit FakeKernel(FakeOptions o) : opt(o) {}
    ~FakeKernel() override { halt(); }

    FakeOptions opt;
    std::set<HANDLE> open;
    int protocolErrors = 0;
    DWORD lastRate = 0;

    std::vector<ks::Filter> filters() override {
        if (opt.similarNames)
            return {{L"\\\\?\\hda#spk2", L"HDAUDIO\\1", "Card / Speakers 2"},
                    {L"\\\\?\\hda#spk", L"HDAUDIO\\1", "Card / Speakers"},
                    {L"\\\\?\\hda#spk-b", L"HDAUDIO\\2", "Card / Speakers"}};
        return {{L"\\\\?\\hda#mic", L"HDAUDIO\\1", "Test Audio / Microphone"},
                {L"\\\\?\\usb#spk", L"USB\\7", "Other Device / Headset"},
                {L"\\\\?\\hda#spk", L"HDAUDIO\\1", "Test Audio / Speakers"}};
    }

    HANDLE openFilter(const std::wstring& path, DWORD& error) override {
        error = ERROR_SUCCESS;
        if (path.find(L"usb") != std::wstring::npos) {
            error = ERROR_ACCESS_DENIED;
            return nullptr;
        }
        return track(path.find(L"mic") != std::wstring::npos ? kMicFilter : kSpeakerFilter);
    }

    DWORD createPin(HANDLE filter, KSPIN_CONNECT* c, HANDLE& pin) override {
        const auto* format = reinterpret_cast<const KSDATAFORMAT*>(c + 1);
        const auto* wave = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format + 1);
        expect(c->Interface.Set == GUID(KSINTERFACESETID_Standard) && c->Interface.Id == KSINTERFACE_STANDARD_LOOPED_STREAMING);
        expect(c->Medium.Set == GUID(KSMEDIUMSETID_Standard) && c->PinId == kStreamPin && !c->PinToHandle);
        if (opt.busy) return ERROR_NO_SYSTEM_RESOURCES;
        if (!formatOk(*format, *wave)) return ERROR_NO_MATCH;
        const bool capture = kind(filter) == kMicFilter;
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
            expect(size == sizeof(KSP_PIN) && (k == kMicFilter || k == kSpeakerFilter));
            return pinProperty(*static_cast<const KSP_PIN*>(request), k == kMicFilter, value, valueSize, returned);
        }
        expect(k == kCapturePin || k == kRenderPin);
        Stream& s = k == kCapturePin ? in : out;
        if (p.Set == GUID(KSPROPSETID_Connection)) {
            expect(p.Id == KSPROPERTY_CONNECTION_STATE && p.Flags == KSPROPERTY_TYPE_SET && valueSize == sizeof(KSSTATE));
            return setState(s, *static_cast<const KSSTATE*>(value));
        }
        if (p.Set == GUID(KSPROPSETID_Audio)) {
            expect(p.Id == KSPROPERTY_AUDIO_POSITION && p.Flags == KSPROPERTY_TYPE_GET && valueSize == sizeof(KSAUDIO_POSITION));
            static_cast<KSAUDIO_POSITION*>(value)->PlayOffset = (k == kCapturePin ? dma.input() : dma.output()).position.read();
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
                r->address = const_cast<void*>((&s == &in ? dma.input() : dma.output()).position.reg);
                r->width = 32;
                r->accuracy = s.frameBytes;
                return ERROR_SUCCESS;
            }
            default: expect(false); return ERROR_NOT_FOUND;
        }
    }

    void close(HANDLE h) override {
        expect(open.erase(h) == 1);
        if (kind(h) == kCapturePin || kind(h) == kRenderPin) {
            halt();
            (kind(h) == kCapturePin ? in : out) = {};
            built_ = in.hasBuffer || out.hasBuffer;
        }
    }

    std::atomic<std::uint64_t> positionPolls{0};
    static constexpr std::uint32_t kFifo = 8;

private:
    enum { kMicFilter = 1, kSpeakerFilter, kCapturePin, kRenderPin };
    static constexpr ULONG kStreamPin = 1;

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
        HANDLE h = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>((++serial_ << 4) | kind));
        open.insert(h);
        return h;
    }
    int kind(HANDLE h) {
        return static_cast<int>(reinterpret_cast<std::uintptr_t>(h) & 15);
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

    DWORD pinProperty(const KSP_PIN& p, bool capture, void* value, ULONG valueSize, ULONG* returned) {
        const auto give = [&](const auto& v) -> DWORD {
            if (valueSize != sizeof v) return ERROR_INVALID_USER_BUFFER;
            std::memcpy(value, &v, sizeof v);
            return ERROR_SUCCESS;
        };
        const bool stream = p.PinId == kStreamPin;
        switch (p.Property.Id) {
            case KSPROPERTY_PIN_CTYPES: return give(ULONG{2});
            case KSPROPERTY_PIN_COMMUNICATION: return give(stream ? KSPIN_COMMUNICATION_SINK : KSPIN_COMMUNICATION_BRIDGE);
            case KSPROPERTY_PIN_DATAFLOW: return give(capture ? KSPIN_DATAFLOW_OUT : KSPIN_DATAFLOW_IN);
            case KSPROPERTY_PIN_CATEGORY: return give(GUID(KSCATEGORY_AUDIO));
            case KSPROPERTY_PIN_CINSTANCES: return give(KSPIN_CINSTANCES{1, opt.busy ? 1u : 0u});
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
                const auto* f = static_cast<const KSDATAFORMAT*>(value);
                return formatOk(*f, *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f + 1)) ? ERROR_SUCCESS : ERROR_NO_MATCH;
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
    std::atomic<bool> run_{false};
    std::thread thread_;
};

FakeKernel* g_kernel = nullptr;

std::unique_ptr<Device> fakeDevice(const Settings& s, std::string& error) { return createWaveRtDevice(*g_kernel, s, error); }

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
    CHECK((kernel.positionPolls > 0) == !options.positionRegister);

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
    o.similarNames = true;
    FakeKernel similar(o);
    const auto names = listWaveRtDevices(similar);
    CHECK(names.size() == 3 && names[2].name == "Card / Speakers #2");
    for (const DeviceDescription& d : names) {
        Settings s;
        s.renderDevice = d.name;
        std::string error;
        const auto device = createWaveRtDevice(similar, s, error);
        CHECK_MSG(device && device->caps().name == d.name, "%s", d.name.c_str());
    }

    const auto list = listWaveRtDevices(kernel);
    CHECK(list.size() == 2 && list[0].inputs == 2 && list[0].outputs == 0 && list[1].outputs == 2);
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
    return testResult("wavert_test");
}
