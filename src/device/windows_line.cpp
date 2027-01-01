// One direction of a stream through Windows' audio service.
//
// Exclusive mode comes first: Windows then hands the device's own buffers to this process, in the
// smallest period the device allows, usually about 3 ms. If that is not possible, the stream goes
// through the Windows mixer, in its low-latency mode where the device has one.
#if defined(_WIN32)

#include "device/windows_audio.h"

// clang-format off
#include <avrt.h>
#include <ks.h>
#include <ksmedia.h>
// clang-format on

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

#include "core/cpu.h"
#include "device/convert.h"
#include "device/paced_ring.h"
#include "platform/realtime.h"

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#  define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#  define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

namespace hyperasio {

namespace {

std::string explain(HRESULT hr, bool render) {
    switch (hr) {
        case E_ACCESSDENIED:
            if (render) break;
            return "Windows blocks microphone access. Allow it in the privacy settings or choose \"No input\".";
        case AUDCLNT_E_DEVICE_IN_USE: return "The audio device is in use by another program.";
        case AUDCLNT_E_DEVICE_INVALIDATED: return "The audio device was disconnected.";
        case AUDCLNT_E_SERVICE_NOT_RUNNING: return "The Windows audio service is not running.";
    }
    char text[96];
    std::snprintf(text, sizeof text, "Windows could not open the audio device (error 0x%08lx).", static_cast<unsigned long>(hr));
    return text;
}

struct WaveFormat {
    SampleFormat format;
    WORD container, valid;
};
constexpr WaveFormat kWaveFormats[] = {
    {SampleFormat::Int32, 32, 32},   {SampleFormat::Int32, 32, 24}, {SampleFormat::Int24, 24, 24},
    {SampleFormat::Float32, 32, 32}, {SampleFormat::Int16, 16, 16},
};

WAVEFORMATEXTENSIBLE waveFormat(const WaveFormat& f, WORD channels, DWORD mask, double rate) {
    WAVEFORMATEXTENSIBLE w{};
    w.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.Format.nChannels = channels;
    w.Format.nSamplesPerSec = static_cast<DWORD>(rate);
    w.Format.wBitsPerSample = f.container;
    w.Format.nBlockAlign = static_cast<WORD>(channels * f.container / 8);
    w.Format.nAvgBytesPerSec = w.Format.nSamplesPerSec * w.Format.nBlockAlign;
    w.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    w.Samples.wValidBitsPerSample = f.valid;
    w.dwChannelMask = mask;
    w.SubFormat = f.format == SampleFormat::Float32 ? GUID(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) : GUID(KSDATAFORMAT_SUBTYPE_PCM);
    return w;
}

std::optional<SampleFormat> sampleFormat(const WAVEFORMATEX& w) {
    bool isFloat = w.wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (w.wFormatTag == WAVE_FORMAT_EXTENSIBLE)
        isFloat = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(w).SubFormat == GUID(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    if (isFloat) return w.wBitsPerSample == 32 ? std::optional(SampleFormat::Float32) : std::nullopt;
    switch (w.wBitsPerSample) {
        case 16: return SampleFormat::Int16;
        case 24: return SampleFormat::Int24;
        case 32: return SampleFormat::Int32;
    }
    return std::nullopt;
}

class WindowsLine final : public Line {
public:
    WindowsLine(AudioSystem& system, const Endpoint& e, SampleFormat format, std::uint32_t channels, bool exclusive)
        : system_(system), endpoint_(e), name_(e.name), format_(format), channels_(channels), tryExclusive_(exclusive) {}
    ~WindowsLine() override { close(); }

    const std::string& name() const override { return name_; }
    std::uint32_t channels() const override { return channels_; }
    SampleFormat format() const override { return format_; }

    bool accepts(double rate) override {
        // Windows converts to the usual rates. Beyond them it is up to the device.
        if (rate >= 8000 && rate <= 192000) return true;
        ComPtr<IAudioClient> client;
        if (FAILED(system_.activate(endpoint_.id, __uuidof(IAudioClient), client.out())) || !readMix(client.get())) return false;
        return std::any_of(std::begin(kWaveFormats), std::end(kWaveFormats), [&](const WaveFormat& f) {
            const auto w = waveFormat(f, mixChannels_, mixMask_, rate);
            return client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.Format, nullptr) == S_OK;
        });
    }

    bool open(double rate, std::uint32_t minRingFrames, std::string& error) override {
        close();
        HRESULT hr = tryExclusive_ ? openExclusive(rate) : AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (FAILED(hr) && hr != E_ACCESSDENIED && hr != AUDCLNT_E_DEVICE_INVALIDATED) {
            const HRESULT shared = openShared(rate);
            // If another program has the device to itself, that is the reason worth telling.
            if (hr != AUDCLNT_E_DEVICE_IN_USE || SUCCEEDED(shared)) hr = shared;
        }
        if (SUCCEEDED(hr)) hr = client_->GetBufferSize(&bufferFrames_);
        if (SUCCEEDED(hr)) hr = client_->SetEventHandle(event_);
        if (SUCCEEDED(hr))
            hr = endpoint_.render ? client_->GetService(__uuidof(IAudioRenderClient), render_.out())
                                  : client_->GetService(__uuidof(IAudioCaptureClient), capture_.out());
        if (SUCCEEDED(hr) && (bufferFrames_ == 0 || period_ == 0)) hr = E_UNEXPECTED;
        if (FAILED(hr)) {
            error = explain(hr, endpoint_.render);
            close();
            return false;
        }
        rate_ = rate;
        const double periodSeconds = period_ / rate;
        // Windows wants the next period only when the current one ends. Waiting until shortly before
        // that saves most of a period. The mixer's timing is not that regular.
        holdNs_ = endpoint_.render && exclusive_ ? std::max(0.0, (periodSeconds - kSpare) * 1e9) : 0.0;
        nearMisses_ = 0;
        // Room for the largest allowances that arrange() may ask for.
        const std::uint32_t ringFrames = PacedRing::layout(endpoint_.render, period_, 2 * period_, 2 * period_, minRingFrames).ringFrames;
        const std::uint32_t frameBytes = channels_ * bytesPerSample(format_);
        memory_ = rt::PinnedMemory(std::size_t{ringFrames} * frameBytes);

        stream_ = {};
        stream_.ring = memory_.data();
        stream_.ringFrames = ringFrames;
        stream_.channels = channels_;
        stream_.frameBytes = frameBytes;
        stream_.format = format_;
        stream_.position.poll = [](void* self) {
            auto& line = *static_cast<WindowsLine*>(self);
            return line.pacing_.position(TickClock::now()) % line.layout_.ringFrames * line.stream_.frameBytes;
        };
        stream_.position.ctx = this;
        arrange(0, 0);
        trial_ = true;
        name_ = endpoint_.name + (exclusive_ ? " (exclusive)" : " (shared)");
        return true;
    }

    void close() override {
        stop();
        render_.reset();
        capture_.reset();
        client_.reset();
        stream_ = {};
        memory_ = {};
        period_ = 0;
        name_ = endpoint_.name;
    }

    bool prepare(std::string& error) override {
        stop();
        HRESULT hr = client_->Reset();
        std::memset(memory_.data(), 0, memory_.size());
        pacing_.reset(endpoint_.render, layout_, rate_, TickClock::ticksPerSecond(), jitter_);
        ResetEvent(event_);
        periodStart_ = 0;
        unheld_ = kUnheld;
        if (SUCCEEDED(hr) && endpoint_.render) {
            const std::uint32_t n = exclusive_ ? bufferFrames_ : level_;
            BYTE* data = nullptr;
            hr = render_->GetBuffer(n, &data);
            if (SUCCEEDED(hr)) hr = render_->ReleaseBuffer(n, AUDCLNT_BUFFERFLAGS_SILENT);
        }
        if (FAILED(hr)) error = explain(hr, endpoint_.render);
        return SUCCEEDED(hr);
    }

    bool run(std::string& error) override {
        running_ = true;
        pump_ = std::thread([this] { pump(); });
        const HRESULT hr = client_->Start();
        if (SUCCEEDED(hr)) return true;
        error = explain(hr, endpoint_.render);
        stop();
        return false;
    }

    bool settle(std::string& error) override {
        for (int ms = 0; ms < 1000; ms += 2) {
            if (pacing_.settled()) {
                // What the trial run showed holds for the real one.
                if (std::exchange(trial_, false)) arrange(pacing_.earliest() / TickClock::ticksPerSecond(), pacing_.latest() / TickClock::ticksPerSecond());
                return true;
            }
            if (!running_) break;
            Sleep(2);
        }
        error = "Windows opened the audio device, but it does not run.";
        return false;
    }

    void stop() override {
        if (!pump_.joinable()) return;
        client_->Stop();  // first, or the device would run dry for a moment
        running_ = false;
        SetEvent(event_);
        pump_.join();
    }

    const DmaStream& stream() const override { return stream_; }

private:
    static constexpr double kSpare = 1e-3;  // seconds between copying a period and it being played

    static constexpr int kUnheld = 6;  // periods copied at once after the start
    static constexpr double kWander = 60e-6;  // what is left of the jitter of the wake-ups

    // Sets the allowances, given by how many seconds periods have come too early and too late.
    void arrange(double earliest, double latest) {
        const double period = period_ / rate_;
        const double usual = !endpoint_.render ? 0.5e-3 : exclusive_ ? kSpare : 3e-3;
        const double late = std::clamp(1.3 * latest, std::min(usual, period), 2 * period);
        const double early = std::clamp(1.3 * earliest, std::min(0.3e-3, period), 2 * period);
        jitter_ = std::max(0.25e-3, 1.5 * std::max(earliest, latest));
        // In shared mode this much is kept queued, so that a late wake-up is not heard.
        level_ = std::min(bufferFrames_, (latest > period / 4 ? 3 : 2) * period_);
        layout_ = PacedRing::layout(endpoint_.render, period_, frames(early), frames(late), 0);
        layout_.ringFrames = stream_.ringFrames;
        stream_.fifoFrames = layout_.fifoFrames;
        stream_.wanderFrames = frames(std::max(kWander, 0.1 * std::max(earliest, latest)));
        if (!endpoint_.render)
            stream_.converterFrames = exclusive_ ? 0 : period_;
        else if (exclusive_)  // plays as soon as the time to spare is over
            stream_.converterFrames = frames(std::max(0.0, period - kSpare - holdNs_ * 1e-9));
        else  // the rest of the queue comes before it, and the mixer works about one period ahead
            stream_.converterFrames = level_ - std::min(level_, frames(late));
    }

    std::uint32_t frames(double seconds) const { return static_cast<std::uint32_t>(std::ceil(seconds * rate_)); }

    bool readMix(IAudioClient* client) {
        WAVEFORMATEX* w = nullptr;
        if (FAILED(client->GetMixFormat(&w)) || !w) return false;
        mixChannels_ = w->nChannels;
        mixRate_ = w->nSamplesPerSec;
        mixMask_ = w->wFormatTag == WAVE_FORMAT_EXTENSIBLE ? reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(w)->dwChannelMask : 0;
        mixFormat_ = sampleFormat(*w);
        mix_.assign(reinterpret_cast<const std::byte*>(w), reinterpret_cast<const std::byte*>(w) + sizeof *w + w->cbSize);
        CoTaskMemFree(w);
        return mixChannels_ > 0 && mixRate_ > 0;
    }

    // A client can be initialized only once, so every attempt takes a new one.
    HRESULT renew() {
        const HRESULT hr = system_.activate(endpoint_.id, __uuidof(IAudioClient), client_.out());
        if (FAILED(hr)) return hr;
        return readMix(client_.get()) ? S_OK : E_UNEXPECTED;
    }

    void use(SampleFormat format, std::uint32_t channels, bool exclusive, std::uint32_t period) {
        deviceFormat_ = format;
        deviceChannels_ = channels;
        exclusive_ = exclusive;
        period_ = period;
    }

    HRESULT openExclusive(double rate) {
        HRESULT hr = renew();
        if (FAILED(hr)) return hr;
        HRESULT last = AUDCLNT_E_UNSUPPORTED_FORMAT;
        for (const WaveFormat& f : kWaveFormats) {
            const auto w = waveFormat(f, mixChannels_, mixMask_, rate);
            if (client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &w.Format, nullptr) != S_OK) continue;
            REFERENCE_TIME usual = 0, least = 0;
            if (FAILED(hr = client_->GetDevicePeriod(&usual, &least))) return hr;
            hr = client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, least, least, &w.Format, nullptr);
            UINT32 frames = 0;
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED && SUCCEEDED(client_->GetBufferSize(&frames)) && frames > 0) {
                // The device wants a whole number of its own blocks and has said how many frames that is.
                const auto aligned = static_cast<REFERENCE_TIME>(std::ceil(1e7 * frames / rate));
                if (FAILED(hr = renew())) return hr;
                hr = client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, aligned, aligned, &w.Format, nullptr);
            }
            if (SUCCEEDED(hr) && SUCCEEDED(hr = client_->GetBufferSize(&frames))) {
                use(f.format, mixChannels_, true, frames);
                return S_OK;
            }
            last = hr;
            if (hr == AUDCLNT_E_DEVICE_IN_USE || hr == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED || hr == E_ACCESSDENIED) return hr;
            if (FAILED(hr = renew())) return hr;
        }
        return last;
    }

    HRESULT openShared(double rate) {
        HRESULT hr = renew();
        if (FAILED(hr)) return hr;
        const auto* mix = reinterpret_cast<const WAVEFORMATEX*>(mix_.data());
        if (rate == mixRate_ && mixFormat_) {
            ComPtr<IAudioClient3> fast;
            UINT32 usual = 0, unit = 0, least = 0, most = 0;
            if (SUCCEEDED(client_->QueryInterface(__uuidof(IAudioClient3), fast.out())) &&
                SUCCEEDED(fast->GetSharedModeEnginePeriod(mix, &usual, &unit, &least, &most)) && least > 0 && least < usual) {
                if (SUCCEEDED(fast->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, least, mix, nullptr))) {
                    use(*mixFormat_, mixChannels_, false, least);
                    return S_OK;
                }
                fast.reset();
                if (FAILED(hr = renew())) return hr;
            }
        }
        const auto period = [&] {
            REFERENCE_TIME usual = 0, least = 0;
            client_->GetDevicePeriod(&usual, &least);
            return static_cast<std::uint32_t>(std::lround(static_cast<double>(usual) * 1e-7 * rate));
        };
        const auto w = waveFormat({SampleFormat::Float32, 32, 32}, mixChannels_, mixMask_, rate);
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 0, 0, &w.Format, nullptr);
        if (SUCCEEDED(hr)) {
            use(SampleFormat::Float32, mixChannels_, false, period());
            return S_OK;
        }
        if (rate != mixRate_ || !mixFormat_) return hr;
        if (FAILED(hr = renew())) return hr;
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0,
                                 reinterpret_cast<const WAVEFORMATEX*>(mix_.data()), nullptr);
        if (SUCCEEDED(hr)) use(*mixFormat_, mixChannels_, false, period());
        return hr;
    }

    // ---- the copying thread -----------------------------------------------------------------------

    void pump() {
        const FlushDenormals ftz;
        DWORD task = 0;
        const HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (mmcss) AvSetMmThreadPriority(mmcss, AVRT_PRIORITY_CRITICAL);
        else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        while (running_) {
            rt::avoidAudioCores();
            if (WaitForSingleObject(event_, 500) != WAIT_OBJECT_0 || !running_) continue;
            std::uint64_t now = TickClock::now();
            if (holdNs_ > 0) now = hold(now);
            const HRESULT hr = endpoint_.render ? feed(now) : fetch(now);
            // The engine notices that the position stands still and the host is told to start over.
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) break;
        }
        running_ = false;
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    }

    // Waits until shortly before the current period ends. Returns the time at which that should have
    // been: it is as regular as the device, whereas threads wake up late by varying amounts.
    std::uint64_t hold(std::uint64_t woken) {
        const double period = period_ / rate_ * TickClock::ticksPerSecond();
        const double since = static_cast<double>(static_cast<std::int64_t>(woken - periodStart_));
        const double late = since - std::floor(since / period + 0.5) * period;
        if (!periodStart_ || late < 0) {  // nothing wakes up early, so the last estimate was late
            periodStart_ = woken;
            leastLate_ = period;
            wakeUps_ = 0;
        } else {
            periodStart_ = woken - static_cast<std::uint64_t>(late);
            leastLate_ = std::min(leastLate_, late);
            if (++wakeUps_ == 32) {  // if it is early, every wake-up looks late
                periodStart_ += static_cast<std::uint64_t>(leastLate_);
                leastLate_ = period;
                wakeUps_ = 0;
            }
        }
        const auto sincePeriodStart = [&](std::uint64_t t) { return static_cast<double>(t - periodStart_) * TickClock::nsPerTick(); };
        const double wait = holdNs_, waited = sincePeriodStart(woken);
        const std::uint64_t planned = periodStart_ + static_cast<std::uint64_t>(wait / TickClock::nsPerTick());
        // Right after the start, one late wake-up is all there is to go by. The engine does not play
        // yet, so nothing is lost by copying too early.
        if (unheld_ > 0) {
            --unheld_;
            return planned;
        }
        if (waited < wait) rt::sleepNs(static_cast<std::uint64_t>(wait - waited));

        // Almost too late three times within a few seconds, or once in the trial run: this computer
        // wakes threads up less precisely and needs more time to spare.
        const double left = period * TickClock::nsPerTick() - sincePeriodStart(TickClock::now());
        nearMisses_ *= 0.999;
        if (left < 0.4 * kSpare * 1e9 && (nearMisses_ += pacing_.settled() ? 1 : 3) > 2.5) {
            nearMisses_ = 0;
            holdNs_ = std::max(0.0, wait - 0.5 * kSpare * 1e9);
        }
        return planned;
    }

    // Copies between the ring and a buffer of Windows, which may be on both sides of the ring's end.
    void transfer(BYTE* data, std::uint32_t frames, std::uint32_t offset = 0) {
        auto* device = reinterpret_cast<std::byte*>(data);
        const std::uint32_t deviceBytes = deviceChannels_ * bytesPerSample(deviceFormat_);
        std::uint32_t at = (pacing_.index() + offset) % layout_.ringFrames;
        while (frames > 0) {
            const std::uint32_t n = std::min(frames, layout_.ringFrames - at);
            std::byte* ring = stream_.ring + std::size_t{at} * stream_.frameBytes;
            if (endpoint_.render)
                convertFrames(device, deviceFormat_, deviceChannels_, ring, format_, channels_, n);
            else
                convertFrames(ring, format_, channels_, device, deviceFormat_, deviceChannels_, n);
            device += std::size_t{n} * deviceBytes;
            frames -= n;
            at = 0;
        }
    }

    HRESULT feed(std::uint64_t now) {
        std::uint32_t due = bufferFrames_;
        if (!exclusive_) {
            UINT32 queued = 0;
            const HRESULT hr = client_->GetCurrentPadding(&queued);
            if (FAILED(hr)) return hr;
            due = level_ - std::min(level_, queued);
            if (due == 0) return S_OK;
        }
        BYTE* data = nullptr;
        HRESULT hr = render_->GetBuffer(due, &data);
        if (FAILED(hr)) return hr;
        transfer(data, due);
        hr = render_->ReleaseBuffer(due, 0);
        pacing_.advance(now, due);
        return hr;
    }

    HRESULT fetch(std::uint64_t now) {
        std::uint32_t total = 0;
        HRESULT hr;
        for (;;) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (hr != S_OK) break;  // also AUDCLNT_S_BUFFER_EMPTY
            const std::uint32_t n = std::min(frames, layout_.ringFrames / 2);  // never seen; the ring holds many periods
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                silence_.assign(std::size_t{n} * deviceChannels_ * bytesPerSample(deviceFormat_), 0);
                data = silence_.data();
            }
            transfer(data, n, total);
            hr = capture_->ReleaseBuffer(frames);
            total += n;
            // In exclusive mode there is one buffer per event; asking again would return it twice.
            if (FAILED(hr) || exclusive_ || total > layout_.ringFrames / 2) break;
        }
        if (total > 0) pacing_.advance(now, total);
        return hr;
    }

    const ComScope com_;  // first, so that it outlives every interface
    AudioSystem& system_;
    const Endpoint endpoint_;
    std::string name_;
    const SampleFormat format_;
    const std::uint32_t channels_;
    const bool tryExclusive_;

    ComPtr<IAudioClient> client_;
    ComPtr<IAudioRenderClient> render_;
    ComPtr<IAudioCaptureClient> capture_;
    struct Event {
        HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~Event() { CloseHandle(h); }
        operator HANDLE() const { return h; }
    } event_;

    WORD mixChannels_ = 0;
    DWORD mixRate_ = 0, mixMask_ = 0;
    std::optional<SampleFormat> mixFormat_;
    std::vector<std::byte> mix_;

    SampleFormat deviceFormat_ = SampleFormat::Float32;
    std::uint32_t deviceChannels_ = 0;
    bool exclusive_ = false;
    std::uint32_t period_ = 0;
    UINT32 bufferFrames_ = 0;
    std::uint32_t level_ = 0;
    double rate_ = 48000;
    std::atomic<double> holdNs_{0};
    double nearMisses_ = 0;
    std::uint64_t periodStart_ = 0;  // ticks, like the next one
    double leastLate_ = 0;
    int wakeUps_ = 0;
    int unheld_ = 0;

    double jitter_ = 0;  // seconds
    bool trial_ = false;
    PacedRing::Layout layout_{};
    PacedRing pacing_;
    rt::PinnedMemory memory_;
    std::vector<BYTE> silence_;
    DmaStream stream_;
    std::atomic<bool> running_{false};
    std::thread pump_;
};

}  // namespace

std::unique_ptr<Line> createWindowsLine(AudioSystem& system, const Endpoint& endpoint, SampleFormat format, std::uint32_t channels,
                                        bool exclusive) {
    return std::make_unique<WindowsLine>(system, endpoint, format, channels, exclusive);
}

}  // namespace hyperasio

#endif
