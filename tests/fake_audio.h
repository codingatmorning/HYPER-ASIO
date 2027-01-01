// A fake Windows audio service. Its clients enforce the documented rules of event-driven streams and
// play through a wire that leads back to the recording side, so round trips can be measured to the
// sample. Breaking a rule counts as a protocol error, being late as a glitch.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "core/cpu.h"
#include "device/windows_audio.h"
#include "platform/realtime.h"

namespace hyperasio::test {

struct AudioOptions {
    std::vector<Endpoint> endpoints{
        {L"out", "Speakers (Test)", true, true, 2, 48000, {}},
        {L"in", "Microphone (Test)", false, true, 2, 48000, {}},
    };
    bool exclusive = true;     // allowed by the user
    bool lowLatency = true;    // the mixer can run in short periods
    bool inUse = false;        // another program has the devices to itself
    bool microphone = true;    // programs may use it
    bool dead = false;         // opens, but never runs
    bool exclusiveDead = false;  // the same, but only in exclusive mode
    std::uint32_t exclusivePeriod = 150;  // does not fit `alignment`, as on HD Audio
    std::uint32_t alignment = 32;
    std::uint32_t mixPeriod = 480, lowPeriod = 128;
    WORD bits = 32;
    bool mixInt16 = false;
    bool irregular = false;  // leaves out every third wake-up, as virtual devices may
};

class FakeAudio final : public AudioSystem {
public:
    explicit FakeAudio(AudioOptions o) : opt(std::move(o)), wire_(kWire * 2) {}
    ~FakeAudio() override { halt(); }

    AudioOptions opt;
    std::atomic<int> protocolErrors{0}, glitches{0}, objects{0}, exclusiveStreams{0}, sharedStreams{0};

    std::vector<Endpoint> endpoints() override { return opt.endpoints; }
    HRESULT activate(const std::wstring& id, REFIID iid, void** out) override {
        for (const Endpoint& e : opt.endpoints)
            if (e.id == id) {
                expect(iid == __uuidof(IAudioClient));
                *out = static_cast<IAudioClient*>(new Client(*this, e.render));
                return S_OK;
            }
        return E_NOTFOUND;
    }

private:
    static constexpr std::size_t kWire = 1 << 16;  // frames

    void expect(bool ok, int line = __builtin_LINE()) {
        if (!ok && ++protocolErrors) std::printf("rule broken: fake_audio.h:%d\n", line);
    }

    template <class Interface>
    class Counted : public Interface {
    public:
        explicit Counted(FakeAudio& a) : audio_(a) { ++a.objects; }
        virtual ~Counted() { --audio_.objects; }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG n = --refs_;
            if (n == 0) delete this;
            return n;
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }

    protected:
        FakeAudio& audio_;

    private:
        std::atomic<ULONG> refs_{1};
    };

    class Client final : public Counted<IAudioClient3> {
    public:
        Client(FakeAudio& a, bool render) : Counted(a), render_(render) {}
        ~Client() override { Stop(); }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
            if (iid != __uuidof(IAudioClient3) || !audio_.opt.lowLatency) return E_NOINTERFACE;
            AddRef();
            *out = static_cast<IAudioClient3*>(this);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE IsFormatSupported(AUDCLNT_SHAREMODE mode, const WAVEFORMATEX* w, WAVEFORMATEX** closest) override {
            audio_.expect(mode == AUDCLNT_SHAREMODE_EXCLUSIVE && !closest);
            return hardwareFormat(*w) ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        HRESULT STDMETHODCALLTYPE GetMixFormat(WAVEFORMATEX** out) override {
            auto* w = static_cast<WAVEFORMATEXTENSIBLE*>(CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
            *w = mixFormat();
            *out = &w->Format;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetDevicePeriod(REFERENCE_TIME* usual, REFERENCE_TIME* least) override {
            *usual = time(audio_.opt.mixPeriod, 48000);
            *least = time(audio_.opt.exclusivePeriod, 48000);
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE Initialize(AUDCLNT_SHAREMODE mode, DWORD flags, REFERENCE_TIME duration, REFERENCE_TIME period,
                                             const WAVEFORMATEX* w, LPCGUID) override {
            if (!begin(flags)) return AUDCLNT_E_ALREADY_INITIALIZED;
            const AudioOptions& o = audio_.opt;
            if (o.inUse) return AUDCLNT_E_DEVICE_IN_USE;
            if (!o.microphone && !render_) return E_ACCESSDENIED;
            exclusive_ = mode == AUDCLNT_SHAREMODE_EXCLUSIVE;
            if (exclusive_) {
                if (!o.exclusive) return AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
                if (!hardwareFormat(*w)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
                if (duration != period) return AUDCLNT_E_BUFDURATION_PERIOD_NOT_EQUAL;
                if (period < time(o.exclusivePeriod, 48000)) return AUDCLNT_E_INVALID_DEVICE_PERIOD;
                const auto n = static_cast<std::uint32_t>(static_cast<double>(period) * 1e-7 * w->nSamplesPerSec + 1e-3);
                period_ = buffer_ = (n + o.alignment - 1) / o.alignment * o.alignment;
                if (n % o.alignment) return AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED;
            } else {
                const bool converts = flags & AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
                audio_.expect(duration == 0 && period == 0);
                if (!converts && std::memcmp(w, &mixFormat(), sizeof(WAVEFORMATEX))) return AUDCLNT_E_UNSUPPORTED_FORMAT;
                period_ = o.mixPeriod * w->nSamplesPerSec / 48000;
                buffer_ = (o.irregular ? 3 : 2) * period_ + 96;
            }
            return finish(*w);
        }

        HRESULT STDMETHODCALLTYPE GetSharedModeEnginePeriod(const WAVEFORMATEX* w, UINT32* usual, UINT32* unit, UINT32* least, UINT32* most) override {
            if (std::memcmp(w, &mixFormat(), sizeof(WAVEFORMATEX))) return AUDCLNT_E_UNSUPPORTED_FORMAT;
            *usual = *most = audio_.opt.mixPeriod;
            *unit = *least = audio_.opt.lowPeriod;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE InitializeSharedAudioStream(DWORD flags, UINT32 period, const WAVEFORMATEX* w, LPCGUID) override {
            if (!begin(flags)) return AUDCLNT_E_ALREADY_INITIALIZED;
            if (audio_.opt.inUse) return AUDCLNT_E_DEVICE_IN_USE;
            if (!audio_.opt.microphone && !render_) return E_ACCESSDENIED;
            audio_.expect(period == audio_.opt.lowPeriod);
            period_ = period;
            buffer_ = (audio_.opt.irregular ? 3 : 2) * period_ + 96;
            return finish(*w);
        }

        HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32* n) override {
            if (!buffer_) return AUDCLNT_E_NOT_INITIALIZED;
            *n = buffer_;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE h) override {
            audio_.expect(ready_ && !running_);
            event_ = h;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32* n) override {
            audio_.expect(!exclusive_);
            const std::lock_guard lock(audio_.lock_);
            *n = static_cast<UINT32>(queue_.size() / frameBytes_);
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetService(REFIID iid, void** out) override {
            if (!ready_) return AUDCLNT_E_NOT_INITIALIZED;
            if (render_ && iid == __uuidof(IAudioRenderClient)) *out = new Render(*this);
            else if (!render_ && iid == __uuidof(IAudioCaptureClient)) *out = new Capture(*this);
            else return AUDCLNT_E_WRONG_ENDPOINT_TYPE;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Start() override {
            audio_.expect(ready_ && !running_ && event_ && (!render_ || !queue_.empty()));
            running_ = true;
            if (!(exclusive_ && audio_.opt.exclusiveDead)) audio_.add(this);
            else dead_ = true;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Stop() override {
            if (running_ && !dead_) audio_.remove(this);
            running_ = false;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE Reset() override {
            audio_.expect(!running_);
            queue_.clear();
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetStreamLatency(REFERENCE_TIME*) override { return unexpected(); }
        HRESULT STDMETHODCALLTYPE IsOffloadCapable(AUDIO_STREAM_CATEGORY, BOOL*) override { return unexpected(); }
        HRESULT STDMETHODCALLTYPE SetClientProperties(const AudioClientProperties*) override { return unexpected(); }
        HRESULT STDMETHODCALLTYPE GetBufferSizeLimits(const WAVEFORMATEX*, BOOL, REFERENCE_TIME*, REFERENCE_TIME*) override { return unexpected(); }
        HRESULT STDMETHODCALLTYPE GetCurrentSharedModeEnginePeriod(WAVEFORMATEX**, UINT32*) override { return unexpected(); }

        // The device's side, with the lock held: everything that happens at the end of one period.
        void tick() {
            const std::size_t bytes = std::size_t{period_} * frameBytes_;
            const std::uint64_t at = offset_ + std::uint64_t{done_++} * period_;
            if (render_) {
                if (queue_.size() < bytes) {
                    ++audio_.glitches;
                    queue_.resize(bytes);
                }
                for (std::uint32_t i = 0; i < period_; ++i) audio_.put(at + i, sample(queue_.data() + std::size_t{i} * frameBytes_));
                queue_.erase(queue_.begin(), queue_.begin() + static_cast<std::ptrdiff_t>(bytes));
            } else if (done_ > 1) {
                if (queue_.size() + bytes > std::size_t{buffer_} * frameBytes_) {
                    ++audio_.glitches;
                    queue_.clear();
                }
                const std::size_t from = queue_.size();
                queue_.resize(from + bytes);
                for (std::uint32_t i = 0; i < period_; ++i) store(queue_.data() + from + std::size_t{i} * frameBytes_, audio_.get(at - period_ + i));
            }
            next_ = start_ + static_cast<std::uint64_t>(std::llround(done_ * period_ * ticksPerFrame_));
            if (!audio_.opt.irregular || done_ % 3 != 0) SetEvent(event_);
        }

        std::uint64_t start_ = 0, next_ = 0, offset_ = 0;
        std::uint32_t done_ = 0;
        double ticksPerFrame_ = 1;
        bool needsStart_ = true;
        const bool render_;

    private:
        class Render final : public Counted<IAudioRenderClient> {
        public:
            explicit Render(Client& c) : Counted(c.audio_), c_(c) { c.AddRef(); }
            ~Render() override { c_.Release(); }
            HRESULT STDMETHODCALLTYPE GetBuffer(UINT32 n, BYTE** data) override {
                const std::lock_guard lock(audio_.lock_);
                const std::size_t queued = c_.queue_.size() / c_.frameBytes_;
                audio_.expect(taken_ == 0 && n > 0);
                if (c_.exclusive_) {
                    audio_.expect(n == c_.buffer_);
                    if (queued) return AUDCLNT_E_BUFFER_TOO_LARGE;  // woken up twice after being late
                } else {
                    audio_.expect(n + queued <= c_.buffer_);
                }
                taken_ = n;
                scratch_.assign(std::size_t{n} * c_.frameBytes_, 0xee);
                *data = scratch_.data();
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 n, DWORD flags) override {
                audio_.expect(n == taken_);
                taken_ = 0;
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) std::fill(scratch_.begin(), scratch_.end(), BYTE{0});
                const std::lock_guard lock(audio_.lock_);
                c_.queue_.insert(c_.queue_.end(), scratch_.begin(), scratch_.end());
                return S_OK;
            }

        private:
            Client& c_;
            UINT32 taken_ = 0;
            std::vector<BYTE> scratch_;
        };

        class Capture final : public Counted<IAudioCaptureClient> {
        public:
            explicit Capture(Client& c) : Counted(c.audio_), c_(c) { c.AddRef(); }
            ~Capture() override { c_.Release(); }
            HRESULT STDMETHODCALLTYPE GetBuffer(BYTE** data, UINT32* n, DWORD* flags, UINT64*, UINT64*) override {
                const std::lock_guard lock(audio_.lock_);
                audio_.expect(taken_ == 0);
                *flags = 0;
                *n = 0;
                if (c_.queue_.empty()) return AUDCLNT_S_BUFFER_EMPTY;
                taken_ = *n = c_.period_;
                const std::size_t bytes = std::size_t{taken_} * c_.frameBytes_;
                scratch_.assign(c_.queue_.begin(), c_.queue_.begin() + static_cast<std::ptrdiff_t>(bytes));
                c_.queue_.erase(c_.queue_.begin(), c_.queue_.begin() + static_cast<std::ptrdiff_t>(bytes));
                if (std::all_of(scratch_.begin(), scratch_.end(), [](BYTE b) { return b == 0; })) {
                    *flags = AUDCLNT_BUFFERFLAGS_SILENT;  // and then the data means nothing
                    std::fill(scratch_.begin(), scratch_.end(), BYTE{0xee});
                }
                *data = scratch_.data();
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 n) override {
                audio_.expect(n == taken_);
                taken_ = 0;
                return S_OK;
            }
            HRESULT STDMETHODCALLTYPE GetNextPacketSize(UINT32*) override { return E_NOTIMPL; }

        private:
            Client& c_;
            UINT32 taken_ = 0;
            std::vector<BYTE> scratch_;
        };

        static REFERENCE_TIME time(std::uint32_t frames, double rate) { return static_cast<REFERENCE_TIME>(std::ceil(1e7 * frames / rate)); }
        HRESULT unexpected() {
            audio_.expect(false);
            return E_NOTIMPL;
        }

        const WAVEFORMATEXTENSIBLE& mixFormat() {
            mix_ = {};
            const WORD bits = audio_.opt.mixInt16 ? 16 : 32;
            mix_.Format = {WAVE_FORMAT_EXTENSIBLE, 2, 48000, DWORD{48000} * 2 * bits / 8, static_cast<WORD>(2 * bits / 8), bits, 22};
            mix_.Samples.wValidBitsPerSample = bits;
            mix_.dwChannelMask = 3;
            // KSDATAFORMAT_SUBTYPE_PCM and _IEEE_FLOAT
            mix_.SubFormat = {audio_.opt.mixInt16 ? 1ul : 3ul, 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
            return mix_;
        }

        bool hardwareFormat(const WAVEFORMATEX& w) {
            const auto& x = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(w);
            audio_.expect(w.wFormatTag == WAVE_FORMAT_EXTENSIBLE && w.cbSize == 22 && w.nBlockAlign == w.nChannels * w.wBitsPerSample / 8 &&
                          w.nAvgBytesPerSec == w.nBlockAlign * w.nSamplesPerSec && x.dwChannelMask == 3);
            return w.nChannels == 2 && w.wBitsPerSample == audio_.opt.bits && x.Samples.wValidBitsPerSample == w.wBitsPerSample &&
                   x.SubFormat.Data1 == 1 && (w.nSamplesPerSec == 48000 || w.nSamplesPerSec == 96000);
        }

        bool begin(DWORD flags) {
            audio_.expect(!used_ && (flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK));
            return !std::exchange(used_, true);
        }
        HRESULT finish(const WAVEFORMATEX& w) {
            bits_ = w.wBitsPerSample;
            float_ = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(w).SubFormat.Data1 == 3;
            frameBytes_ = w.nBlockAlign;
            ticksPerFrame_ = TickClock::ticksPerSecond() / w.nSamplesPerSec;
            ready_ = true;
            ++(exclusive_ ? audio_.exclusiveStreams : audio_.sharedStreams);
            return S_OK;
        }

        std::int32_t sample(const BYTE* p) const {
            if (float_) {
                float f;
                std::memcpy(&f, p, 4);
                return static_cast<std::int32_t>(std::lrint(f * 2147483648.0));
            }
            std::uint32_t v = 0;
            std::memcpy(reinterpret_cast<BYTE*>(&v) + 4 - bits_ / 8, p, bits_ / 8);
            return static_cast<std::int32_t>(v);
        }
        void store(BYTE* p, std::int32_t v) const {
            const float f = static_cast<float>(v / 2147483648.0);
            for (std::uint32_t c = 0; c < 2; ++c, p += bits_ / 8) {
                if (float_) std::memcpy(p, &f, 4);
                else std::memcpy(p, reinterpret_cast<const BYTE*>(&v) + 4 - bits_ / 8, bits_ / 8);
            }
        }

        bool used_ = false, ready_ = false, exclusive_ = false, float_ = false, running_ = false, dead_ = false;
        std::uint32_t period_ = 0, buffer_ = 0, frameBytes_ = 1, bits_ = 32;
        HANDLE event_ = nullptr;
        std::vector<BYTE> queue_;  // render: to be played, capture: to be read
        WAVEFORMATEXTENSIBLE mix_{};
    };

    void put(std::uint64_t frame, std::int32_t v) { wire_[frame % kWire] = v; }
    std::int32_t get(std::uint64_t frame) const { return wire_[frame % kWire]; }

    void add(Client* c) {
        {
            const std::lock_guard lock(lock_);
            const std::uint64_t now = TickClock::now();
            if (running_.empty()) {
                origin_ = now;
                std::fill(wire_.begin(), wire_.end(), 0);
            }
            // Started at different moments, but on the same sample clock.
            c->offset_ = static_cast<std::uint64_t>(std::ceil(static_cast<double>(now - origin_) / c->ticksPerFrame_));
            c->start_ = c->next_ = origin_ + static_cast<std::uint64_t>(static_cast<double>(c->offset_) * c->ticksPerFrame_);
            c->done_ = 0;
            running_.push_back(c);
            due_.store(now, std::memory_order_release);
        }
        if (thread_.joinable() || opt.dead) return;
        run_ = true;
        thread_ = std::thread([this] {
            const rt::RealtimeScope scope({static_cast<int>(rt::coreCount()) - 2, false});
            while (run_.load(std::memory_order_relaxed)) {
                const std::uint64_t now = TickClock::now();
                // Takes the lock only when something happens, or the clients would hardly ever get it.
                if (static_cast<std::int64_t>(now - due_.load(std::memory_order_acquire)) < 0) {
                    cpuRelax();
                    continue;
                }
                const std::lock_guard lock(lock_);
                std::uint64_t next = now + static_cast<std::uint64_t>(TickClock::ticksPerSecond() / 100);
                for (Client* r : running_) {
                    while (static_cast<std::int64_t>(now - r->next_) >= 0) r->tick();
                    next = std::min(next, r->next_);
                }
                due_.store(next, std::memory_order_release);
            }
        });
    }
    void remove(Client* c) {
        bool last;
        {
            const std::lock_guard lock(lock_);
            running_.erase(std::find(running_.begin(), running_.end(), c));
            last = running_.empty();
        }
        if (last) halt();
    }
    void halt() {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }

    std::mutex lock_;
    std::vector<Client*> running_;
    std::uint64_t origin_ = 0;
    std::vector<std::int32_t> wire_;
    std::atomic<std::uint64_t> due_{0};
    std::atomic<bool> run_{false};
    std::thread thread_;
};

}  // namespace hyperasio::test
