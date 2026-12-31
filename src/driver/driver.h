// The ASIO driver object: translates between the host's IASIO calls and the engine.
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/engine.h"
#include "device/factory.h"
#include "driver/settings.h"
#include "driver/status.h"
#include "hyperasio/asio_abi.h"
#include "hyperasio/hyper_ext.h"
#include "platform/realtime.h"

namespace hyperasio {

// {E1C1D5DB-6BF9-4054-8F83-ED1CA4B43CE0}. ASIO hosts use the class id as the interface id too.
inline constexpr GUID CLSID_HyperAsio{0xe1c1d5db, 0x6bf9, 0x4054, {0x8f, 0x83, 0xed, 0x1c, 0xa4, 0xb4, 0x3c, 0xe0}};
inline constexpr char kDriverName[] = "HYPER-ASIO";
inline constexpr asio::Long kDriverVersion = 1;
inline constexpr asio::Long kMaxBlock = kMaxBuffer;
inline constexpr wchar_t kPanelProgram[] = L"hyperasio-panel.exe";

class Driver final : public asio::IASIO {
public:
    using DeviceFactory = std::unique_ptr<Device> (*)(const Settings&, std::string&);
    using SettingsSource = Settings (*)();

    // With a source, the driver notices changed settings and asks the host to start over.
    Driver(Settings settings, DeviceFactory factory, SettingsSource source = nullptr);

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    asio::Bool init(void* sysHandle) override;
    void getDriverName(char* name) override;
    asio::Long getDriverVersion() override;
    void getErrorMessage(char* string) override;
    asio::Error start() override;
    asio::Error stop() override;
    asio::Error getChannels(asio::Long* numInputChannels, asio::Long* numOutputChannels) override;
    asio::Error getLatencies(asio::Long* inputLatency, asio::Long* outputLatency) override;
    asio::Error getBufferSize(asio::Long* minSize, asio::Long* maxSize, asio::Long* preferredSize,
                              asio::Long* granularity) override;
    asio::Error canSampleRate(asio::SampleRate sampleRate) override;
    asio::Error getSampleRate(asio::SampleRate* sampleRate) override;
    asio::Error setSampleRate(asio::SampleRate sampleRate) override;
    asio::Error getClockSources(asio::ClockSource* clocks, asio::Long* numSources) override;
    asio::Error setClockSource(asio::Long reference) override;
    asio::Error getSamplePosition(asio::Samples* sPos, asio::TimeStamp* tStamp) override;
    asio::Error getChannelInfo(asio::ChannelInfo* info) override;
    asio::Error createBuffers(asio::BufferInfo* bufferInfos, asio::Long numChannels, asio::Long bufferSize,
                              asio::Callbacks* callbacks) override;
    asio::Error disposeBuffers() override;
    asio::Error controlPanel() override;
    asio::Error future(asio::Long selector, void* opt) override;
    asio::Error outputReady() override;

    static long liveObjects() { return live_.load(); }

private:
    enum class State { Loaded, Initialized, Prepared, Running };
    struct Notifier;

    ~Driver();

    asio::Error fail(asio::Error code, std::string message);
    bool connectDevice();
    void refreshSettings();
    bool openDevice();
    void audioThread();
    void haltThreads();
    bool onAudioThread() const { return std::this_thread::get_id() == audioId_.load(); }
    asio::Long hostMessage(asio::Long selector, asio::Long value = 0);
    void fillStats(asio::HyperStats& s) const;
    std::uint32_t outputLatency() const;
    std::uint32_t inputLatency() const;

    static void runNotifier(Driver* driver, std::shared_ptr<Notifier> n);
    static bool deliver(Notifier& n, asio::Long selector);
    bool notify(Notifier& n);

    static void process(void* ctx, unsigned half, const BlockTime& time);
    static void processWithTime(void* ctx, unsigned half, const BlockTime& time);

    Settings settings_;
    DeviceFactory factory_;
    SettingsSource source_;
    std::unique_ptr<Device> device_;
    std::string error_;
    bool initialized_ = false;  // the host called init()
    std::atomic<State> state_{State::Loaded};
    double rate_ = 48000.0;
    asio::Long blockFrames_ = 1;
    double leadOverride_ = -1.0;  // samples, set through future()

    asio::Callbacks callbacks_{};
    bool useTimeInfo_ = false;
    bool wantsLatencyChange_ = false, wantsOverload_ = false, wantsReset_ = false;
    asio::Time time_{};

    rt::PinnedMemory bufferMemory_;
    std::vector<ChannelSlot> inSlots_, outSlots_;

    Engine engine_;
    std::thread audio_;
    std::atomic<std::thread::id> audioId_{};
    std::atomic<bool> stopAudio_{false};

    // The notifier may be waiting inside the host for the very thread that stops or releases the
    // driver. It is then left to finish alone, so all it needs afterwards is in here.
    struct Notifier {
        std::mutex mutex;
        std::condition_variable wake;
        bool stop = false;
        bool delivering = false;
        decltype(asio::Callbacks::asioMessage) message = nullptr;

        // Used by the notifier thread only.
        std::uint32_t epoch = 0;
        std::uint64_t late = 0;
        bool stalled = false;
        unsigned tick = 0;
        Settings seen;
        bool settingsPending = false;
    };
    std::shared_ptr<Notifier> notifier_;
    std::thread notifierThread_;

    std::atomic<ULONG> refs_{1};
    inline static std::atomic<long> live_{0};
};

}  // namespace hyperasio
