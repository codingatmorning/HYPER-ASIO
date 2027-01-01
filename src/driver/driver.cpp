#include "driver/driver.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace hyperasio {

using namespace asio;

namespace {

template <std::size_t N>
void copyText(char (&dst)[N], const std::string& src) {
    std::snprintf(dst, N, "%s", src.c_str());
}

SampleType asioType(SampleFormat f) {
    switch (f) {
        case SampleFormat::Int16: return Int16LSB;
        case SampleFormat::Int24: return Int24LSB;
        case SampleFormat::Float32: return Float32LSB;
        case SampleFormat::Int32: break;
    }
    return Int32LSB;
}

}  // namespace

Driver::Driver(Settings settings, DeviceFactory factory, SettingsSource source)
    : settings_(std::move(settings)), factory_(factory), source_(source) {
    ++live_;
}

Driver::~Driver() {
    haltThreads();
    if (device_) {
        device_->stop();
        device_->close();
    }
    --live_;
}

// ---- COM ---------------------------------------------------------------------------------------

HRESULT Driver::QueryInterface(REFIID iid, void** out) {
    if (!out) return E_POINTER;
    if (iid == IID_IUnknown || iid == CLSID_HyperAsio) {
        *out = static_cast<IASIO*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

ULONG Driver::AddRef() { return ++refs_; }

ULONG Driver::Release() {
    const ULONG n = --refs_;
    if (n == 0) delete this;
    return n;
}

// ---- identification and capabilities --------------------------------------------------------------

Error Driver::fail(Error code, std::string message) {
    error_ = std::move(message);
    return code;
}

Bool Driver::init(void*) {
    if (state_ != State::Loaded) return True;
    if (rt::coreCount() < 2) {
        fail(ASE_HWMalfunction, "HYPER-ASIO dedicates a CPU core to audio and needs at least two.");
        return False;
    }
    TickClock::calibrate();
    (void)rt::systemNs();  // establishes the clock offset now rather than on the audio thread
    initialized_ = true;
    if (source_) settings_ = source_();
    rate_ = settings_.sampleRate;
    return connectDevice() ? True : False;
}

// Finds the device the settings ask for.
bool Driver::connectDevice() {
    device_.reset();  // first, in case the new one shares its hardware
    state_ = State::Loaded;
    std::string why;
    device_ = factory_(settings_, why);
    if (!device_) {
        fail(ASE_NotPresent, why);
        return false;
    }
    if (!device_->supportsRate(rate_)) {
        for (double r : {48000.0, 44100.0, 96000.0, 192000.0, 88200.0, 176400.0, 32000.0, 16000.0}) {
            if (device_->supportsRate(r)) {
                rate_ = r;
                break;
            }
        }
    }
    blockFrames_ = static_cast<Long>(settings_.preferredBuffer);
    state_ = State::Initialized;
    return true;
}

// Applies settings that were changed since. Hosts restart their audio in different ways: some load
// the driver anew, others only drop the buffers and ask again, which is when this gets called.
void Driver::refreshSettings() {
    if (!source_ || !initialized_ || state_ > State::Initialized) return;
    Settings now = source_();
    if (now == settings_) return;
    if (now.sampleRate != settings_.sampleRate) rate_ = now.sampleRate;
    settings_ = std::move(now);
    connectDevice();
}

void Driver::getDriverName(char* name) { std::snprintf(name, 32, "%s", kDriverName); }
Long Driver::getDriverVersion() { return kDriverVersion; }
void Driver::getErrorMessage(char* string) { std::snprintf(string, 124, "%s", error_.c_str()); }

Error Driver::getChannels(Long* numInputChannels, Long* numOutputChannels) {
    if (!numInputChannels || !numOutputChannels) return ASE_InvalidParameter;
    *numInputChannels = *numOutputChannels = 0;
    refreshSettings();
    if (!device_) return ASE_NotPresent;
    *numInputChannels = static_cast<Long>(device_->caps().inputs);
    *numOutputChannels = static_cast<Long>(device_->caps().outputs);
    return ASE_OK;
}

Error Driver::getBufferSize(Long* minSize, Long* maxSize, Long* preferredSize, Long* granularity) {
    if (!minSize || !maxSize || !preferredSize || !granularity) return ASE_InvalidParameter;
    refreshSettings();
    if (!device_) return ASE_NotPresent;
    *minSize = 1;
    *maxSize = kMaxBlock;
    *preferredSize = static_cast<Long>(settings_.preferredBuffer);
    *granularity = 1;
    return ASE_OK;
}

std::uint32_t Driver::inputLatency() const {
    std::uint32_t n = static_cast<std::uint32_t>(blockFrames_);
    if (state_ >= State::Prepared && !inSlots_.empty()) n += device_->input().fifoFrames + device_->input().converterFrames;
    return n;
}

std::uint32_t Driver::outputLatency() const {
    double distance = settings_.lead * blockFrames_;
    std::uint32_t fixed = 0;
    if (state_ >= State::Prepared && !outSlots_.empty()) {
        distance = engine_.stats.outputDistance.load(std::memory_order_relaxed);
        fixed = device_->output().converterFrames;
    }
    return static_cast<std::uint32_t>(std::max(1L, std::lround(distance))) + fixed;
}

Error Driver::getLatencies(Long* inputLat, Long* outputLat) {
    if (!inputLat || !outputLat) return ASE_InvalidParameter;
    if (!device_) return ASE_NotPresent;
    *inputLat = static_cast<Long>(inputLatency());
    *outputLat = static_cast<Long>(outputLatency());
    return ASE_OK;
}

Error Driver::getChannelInfo(ChannelInfo* info) {
    if (!info) return ASE_InvalidParameter;
    if (!device_) return ASE_NotPresent;
    const DeviceCaps& caps = device_->caps();
    const std::uint32_t count = info->isInput ? caps.inputs : caps.outputs;
    if (info->channel < 0 || static_cast<std::uint32_t>(info->channel) >= count) return ASE_InvalidParameter;
    const SampleFormat format = info->isInput ? caps.inputFormat : caps.outputFormat;
    const std::uint32_t offset = static_cast<std::uint32_t>(info->channel) * bytesPerSample(format);
    info->isActive = False;
    for (const ChannelSlot& s : info->isInput ? inSlots_ : outSlots_)
        if (s.byteOffset == offset) info->isActive = True;
    info->channelGroup = 0;
    info->type = asioType(format);
    std::snprintf(info->name, sizeof info->name, "%s %d", info->isInput ? "In" : "Out", static_cast<int>(info->channel) + 1);
    return ASE_OK;
}

// ---- clock ---------------------------------------------------------------------------------------

Error Driver::canSampleRate(SampleRate sampleRate) {
    if (!device_) return ASE_NotPresent;
    return device_->supportsRate(sampleRate) ? ASE_OK : ASE_NoClock;
}

Error Driver::getSampleRate(SampleRate* sampleRate) {
    if (!sampleRate) return ASE_InvalidParameter;
    if (!device_) return ASE_NotPresent;
    *sampleRate = rate_;
    return ASE_OK;
}

Error Driver::setSampleRate(SampleRate sampleRate) {
    if (!device_) return ASE_NotPresent;
    if (sampleRate == 0) return ASE_NoClock;  // external sync, which this device does not have
    if (!device_->supportsRate(sampleRate)) return ASE_NoClock;
    if (sampleRate == rate_) return ASE_OK;
    if (onAudioThread()) return ASE_InvalidMode;

    const State was = state_;
    if (was == State::Running) stop();
    const double old = rate_;
    rate_ = sampleRate;
    if (was >= State::Prepared) {
        // The host's buffers stay as they are; only the hardware side is reopened.
        if (!openDevice()) {
            rate_ = old;
            const std::string why = error_;
            if (!openDevice()) state_ = State::Initialized;
            else if (was == State::Running) start();
            return fail(ASE_NoClock, why);
        }
        if (callbacks_.sampleRateDidChange) callbacks_.sampleRateDidChange(rate_);
        if (was == State::Running) return start();
    }
    return ASE_OK;
}

Error Driver::getClockSources(ClockSource* clocks, Long* numSources) {
    if (!clocks || !numSources || *numSources < 1) return ASE_InvalidParameter;
    clocks[0] = {};
    clocks[0].associatedChannel = clocks[0].associatedGroup = -1;
    clocks[0].isCurrentSource = True;
    copyText(clocks[0].name, "Internal");
    *numSources = 1;
    return ASE_OK;
}

Error Driver::setClockSource(Long reference) { return reference == 0 ? ASE_OK : ASE_InvalidParameter; }

Error Driver::getSamplePosition(Samples* sPos, TimeStamp* tStamp) {
    if (!sPos || !tStamp) return ASE_InvalidParameter;
    if (state_ != State::Running) return ASE_SPNotAdvancing;
    const BlockTime t = engine_.position();
    *sPos = split64(t.samplePosition);
    *tStamp = split64(t.systemNs);
    return ASE_OK;
}

// ---- buffers -------------------------------------------------------------------------------------

bool Driver::openDevice() {
    // Large enough that a descheduled thread never loses track of the cursor. It costs no latency.
    const auto ring = std::max(static_cast<std::uint32_t>(rate_ / 50), static_cast<std::uint32_t>(blockFrames_) * 8);
    std::string why;
    if (!device_->open(rate_, !inSlots_.empty(), !outSlots_.empty(), ring, why)) {
        fail(ASE_HWMalfunction, why);
        return false;
    }
    const auto tooSmall = [&](const DmaStream& s) { return s && s.ringFrames < 4 * static_cast<std::uint32_t>(blockFrames_); };
    if (tooSmall(device_->input()) || tooSmall(device_->output())) {
        device_->close();
        fail(ASE_InvalidMode, "The device's buffer is too small for this block size.");
        return false;
    }

    EngineConfig cfg;
    cfg.blockFrames = static_cast<std::uint32_t>(blockFrames_);
    cfg.rate = rate_;
    cfg.lead = leadOverride_ >= 0 ? leadOverride_ : settings_.lead * blockFrames_;
    // Never below the lead asked for, and never so far that the block would lap the ring.
    cfg.maxLead = std::clamp(settings_.maxLead + blockFrames_ - 1, cfg.lead, std::max(cfg.lead, ring / 2.0));
    cfg.adaptive = settings_.adaptive;
    cfg.sleepNs = settings_.allowSleep ? &rt::sleepNs : nullptr;
    const HostPort host{this, useTimeInfo_ ? &Driver::processWithTime : &Driver::process, &rt::systemNs};
    engine_.configure(cfg, host, device_->input(), inSlots_.data(), static_cast<std::uint32_t>(inSlots_.size()),
                      device_->output(), outSlots_.data(), static_cast<std::uint32_t>(outSlots_.size()));
    return true;
}

Error Driver::createBuffers(BufferInfo* infos, Long numChannels, Long bufferSize, Callbacks* callbacks) {
    if (state_ == State::Loaded) return ASE_NotPresent;
    if (state_ != State::Initialized) return ASE_InvalidMode;
    if (!infos || !callbacks || !callbacks->bufferSwitch || numChannels <= 0) return ASE_InvalidParameter;
    if (bufferSize < 1 || bufferSize > kMaxBlock) return ASE_InvalidMode;

    const DeviceCaps& caps = device_->caps();
    std::vector<bool> usedIn(caps.inputs), usedOut(caps.outputs);
    for (Long i = 0; i < numChannels; ++i) {
        auto& used = infos[i].isInput ? usedIn : usedOut;
        const Long c = infos[i].channelNum;
        if (c < 0 || static_cast<std::size_t>(c) >= used.size() || used[static_cast<std::size_t>(c)])
            return fail(ASE_InvalidParameter, "Invalid channel selection.");
        used[static_cast<std::size_t>(c)] = true;
    }

    const auto halfBytes = [&](bool input) {
        const std::size_t n = std::size_t{static_cast<std::uint32_t>(bufferSize)} * bytesPerSample(input ? caps.inputFormat : caps.outputFormat);
        return (n + kCacheLine - 1) / kCacheLine * kCacheLine;
    };
    std::size_t total = 0;
    for (Long i = 0; i < numChannels; ++i) total += 2 * halfBytes(infos[i].isInput != 0);
    try {
        bufferMemory_ = rt::PinnedMemory(total);
    } catch (const std::bad_alloc&) {
        return fail(ASE_NoMemory, "Out of memory.");
    }

    std::byte* at = bufferMemory_.data();
    inSlots_.clear();
    outSlots_.clear();
    for (Long i = 0; i < numChannels; ++i) {
        const bool input = infos[i].isInput != 0;
        ChannelSlot s;
        s.byteOffset = static_cast<std::uint32_t>(infos[i].channelNum) * bytesPerSample(input ? caps.inputFormat : caps.outputFormat);
        for (int h = 0; h < 2; ++h, at += halfBytes(input)) s.half[h] = at;
        (input ? inSlots_ : outSlots_).push_back(s);
    }

    callbacks_ = *callbacks;
    const auto supports = [&](Long selector) { return hostMessage(kSelectorSupported, selector) == 1; };
    useTimeInfo_ = callbacks_.bufferSwitchTimeInfo && supports(kSupportsTimeInfo) && hostMessage(kSupportsTimeInfo) == 1;
    wantsLatencyChange_ = supports(kLatenciesChanged);
    wantsOverload_ = supports(kOverload);
    wantsReset_ = supports(kResetRequest);

    blockFrames_ = bufferSize;
    if (!openDevice()) {
        inSlots_.clear();
        outSlots_.clear();
        bufferMemory_ = {};
        blockFrames_ = static_cast<Long>(settings_.preferredBuffer);
        return ASE_HWMalfunction;
    }
    for (Long i = 0, in = 0, out = 0; i < numChannels; ++i) {
        const ChannelSlot& s = infos[i].isInput ? inSlots_[static_cast<std::size_t>(in++)] : outSlots_[static_cast<std::size_t>(out++)];
        infos[i].buffers[0] = s.half[0];
        infos[i].buffers[1] = s.half[1];
    }
    state_ = State::Prepared;
    return ASE_OK;
}

Error Driver::disposeBuffers() {
    if (onAudioThread()) return ASE_InvalidMode;
    if (state_ == State::Running) stop();
    if (state_ != State::Prepared) return ASE_InvalidMode;
    haltThreads();  // a host may have called stop() from inside its callback
    device_->stop();
    device_->close();
    inSlots_.clear();
    outSlots_.clear();
    bufferMemory_ = {};
    callbacks_ = {};
    state_ = State::Initialized;
    refreshSettings();
    return ASE_OK;
}

// ---- streaming -----------------------------------------------------------------------------------

Error Driver::start() {
    if (state_ == State::Running) return ASE_OK;
    if (state_ != State::Prepared) return ASE_InvalidMode;
    if (onAudioThread()) return ASE_InvalidMode;
    haltThreads();

    time_ = {};
    time_.timeInfo.speed = 1.0;
    time_.timeInfo.sampleRate = rate_;
    time_.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid | kSpeedValid;

    std::string why;
    // The device may have threads of its own, which would otherwise wait on the core being taken.
    rt::announceAudioCore(settings_.core);
    if (!device_->start(why)) return fail(ASE_HWMalfunction, why);
    stopAudio_ = false;
    notifier_ = std::make_shared<Notifier>();
    notifier_->message = callbacks_.asioMessage;
    notifier_->epoch = engine_.stats.latencyEpoch.load();
    notifier_->seen = settings_;
    state_ = State::Running;
    audio_ = std::thread([this] { audioThread(); });
    notifierThread_ = std::thread(&Driver::runNotifier, this, notifier_);
    return ASE_OK;
}

Error Driver::stop() {
    if (state_ != State::Running) return state_ == State::Prepared ? ASE_OK : ASE_InvalidMode;
    state_ = State::Prepared;
    if (onAudioThread()) {
        // Cannot wait for ourselves. The loop ends after this callback; the threads are collected
        // by whichever call comes next.
        stopAudio_ = true;
        return ASE_OK;
    }
    haltThreads();
    device_->stop();
    return ASE_OK;
}

void Driver::haltThreads() {
    stopAudio_ = true;
    if (audio_.joinable()) audio_.join();
    if (!notifier_) return;
    bool delivering;
    {
        std::lock_guard lock(notifier_->mutex);
        notifier_->stop = true;
        delivering = notifier_->delivering;
    }
    notifier_->wake.notify_all();
    if (delivering)
        notifierThread_.detach();
    else
        notifierThread_.join();
    notifier_.reset();
    withdrawStatus();
}

void Driver::audioThread() {
    audioId_ = std::this_thread::get_id();
    {
        const bool longBlocks = blockFrames_ / rate_ > 2.5e-3;
        rt::RealtimeScope scope({settings_.core, settings_.allowSleep && longBlocks});
        engine_.run(stopAudio_);
    }
    audioId_ = std::thread::id{};
}

// Hosts may do anything in response to a message, including things that take milliseconds, so
// messages never come from the audio thread.
void Driver::runNotifier(Driver* driver, std::shared_ptr<Notifier> n) {
    ++live_;  // keeps the DLL loaded while this code runs
    for (;;) {
        {
            std::unique_lock lock(n->mutex);
            if (n->wake.wait_for(lock, std::chrono::milliseconds(50), [&] { return n->stop; })) break;
        }
        if (!driver->notify(*n)) break;
    }
    --live_;
}

// False if the host stopped the driver meanwhile. The Driver may then no longer exist.
bool Driver::deliver(Notifier& n, Long selector) {
    {
        std::lock_guard lock(n.mutex);
        if (n.stop) return false;
        n.delivering = true;
    }
    n.message(selector, 0, nullptr, nullptr);
    std::lock_guard lock(n.mutex);
    n.delivering = false;
    return !n.stop;
}

bool Driver::notify(Notifier& n) {
    const std::uint32_t epoch = engine_.stats.latencyEpoch.load(std::memory_order_relaxed);
    if (std::exchange(n.epoch, epoch) != epoch && wantsLatencyChange_ && !deliver(n, kLatenciesChanged)) return false;

    const std::uint64_t late = engine_.stats.late.load(std::memory_order_relaxed);
    if (std::exchange(n.late, late) < late && wantsOverload_ && !deliver(n, kOverload)) return false;

    const bool stalled = engine_.stats.deviceStalled.load(std::memory_order_relaxed);
    if (!std::exchange(n.stalled, stalled) && stalled && wantsReset_ && !deliver(n, kResetRequest)) return false;

    if (++n.tick % 4 != 0) return true;
    if (source_) {
        // The same twice in a row, so as not to act on settings that are still being written.
        Settings now = source_();
        const bool settled = now == n.seen;
        n.seen = std::move(now);
        const bool pending = settled ? n.seen != settings_ : n.settingsPending;
        if (!std::exchange(n.settingsPending, pending) && pending && wantsReset_ && !deliver(n, kResetRequest)) return false;
    }

    LiveStatus live{};
    copyText(live.device, device_->caps().name);
    live.rate = rate_;
    live.lead = engine_.stats.lead.load(std::memory_order_relaxed);
    live.blocks = engine_.stats.blocks.load(std::memory_order_relaxed);
    live.late = late;
    live.blockFrames = static_cast<std::uint32_t>(blockFrames_);
    live.inputLatency = inSlots_.empty() ? 0 : inputLatency();
    live.outputLatency = outSlots_.empty() ? 0 : outputLatency();
    live.settingsPending = n.settingsPending;
    publishStatus(live);
    return true;
}

Long Driver::hostMessage(Long selector, Long value) {
    return callbacks_.asioMessage ? callbacks_.asioMessage(selector, value, nullptr, nullptr) : 0;
}

// directProcess is always true: the output is taken the moment the callback returns, which is what
// makes the driver a block faster than one that waits for the next buffer switch.
void Driver::process(void* ctx, unsigned half, const BlockTime&) {
    static_cast<Driver*>(ctx)->callbacks_.bufferSwitch(static_cast<Long>(half), True);
}

void Driver::processWithTime(void* ctx, unsigned half, const BlockTime& t) {
    auto& d = *static_cast<Driver*>(ctx);
    d.time_.timeInfo.samplePosition = split64(t.samplePosition);
    d.time_.timeInfo.systemTime = split64(t.systemNs);
    d.callbacks_.bufferSwitchTimeInfo(&d.time_, static_cast<Long>(half), True);
}

Error Driver::outputReady() {
    if (state_ == State::Running) engine_.signalReady();
    return ASE_OK;
}

// ---- extensions ----------------------------------------------------------------------------------

void Driver::fillStats(HyperStats& s) const {
    const EngineStats& e = engine_.stats;
    const double us = 1e6 / TickClock::ticksPerSecond();
    const double tpf = e.ticksPerFrame.load();
    s.structSize = sizeof s;
    s.running = state_ == State::Running;
    s.blocks = e.blocks.load();
    s.lateBlocks = e.late.load();
    s.slips = e.slips.load();
    s.resyncs = e.resyncs.load();
    s.leadSamples = e.lead.load();
    s.outputDistanceSamples = e.outputDistance.load();
    s.meanProcessMicros = e.meanTicks.load() * us;
    s.maxProcessMicros = static_cast<double>(e.maxTicks.load()) * us;
    s.sampleRate = tpf > 0 ? TickClock::ticksPerSecond() / tpf : rate_;
}

Error Driver::future(Long selector, void* opt) {
    switch (selector) {
        case kCanTimeInfo:
        case kCanReportOverload: return ASE_SUCCESS;
        case kGetInternalBufferSamples: {
            if (!opt) return ASE_InvalidParameter;
            // What the driver itself buffers besides the host's block.
            auto& info = *static_cast<InternalBufferInfo*>(opt);
            info.inputSamples = static_cast<Long>(inputLatency()) - blockFrames_;
            info.outputSamples = static_cast<Long>(outputLatency());
            return ASE_SUCCESS;
        }
        case kHyperSetLeadSamples: {
            if (!opt) return ASE_InvalidParameter;
            const double lead = *static_cast<const double*>(opt);
            if (!(lead >= 0 && lead <= 4096)) return ASE_InvalidParameter;
            if (state_ == State::Running) return ASE_InvalidMode;
            leadOverride_ = lead;
            if (state_ == State::Prepared && !openDevice()) return ASE_HWMalfunction;
            return ASE_SUCCESS;
        }
        case kHyperGetLeadSamples:
            if (!opt) return ASE_InvalidParameter;
            *static_cast<double*>(opt) = state_ >= State::Prepared ? engine_.stats.lead.load()
                                         : leadOverride_ >= 0      ? leadOverride_
                                                                   : settings_.lead * blockFrames_;
            return ASE_SUCCESS;
        case kHyperGetStats: {
            auto* s = static_cast<HyperStats*>(opt);
            if (!s || s->structSize != sizeof *s) return ASE_InvalidParameter;
            fillStats(*s);
            return ASE_SUCCESS;
        }
        default: return ASE_InvalidParameter;
    }
}

Error Driver::controlPanel() {
#if defined(_WIN32)
    // The panel is a program of its own, so it works the same without a host. It is installed next
    // to the DLL this code is in.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<const wchar_t*>(&Driver::processWithTime), &self);
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const std::wstring folder(path, std::wstring(path).find_last_of(L'\\') + 1);
        const std::wstring panel = folder + kPanelProgram;
        STARTUPINFOW startup{};
        startup.cb = sizeof startup;
        PROCESS_INFORMATION process{};
        if (CreateProcessW(panel.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(), &startup, &process)) {
            AllowSetForegroundWindow(process.dwProcessId);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            return ASE_OK;
        }
    }
    MessageBoxW(GetActiveWindow(), L"hyperasio-panel.exe was not found. It has to be in the same folder as hyperasio.dll.",
                L"HYPER-ASIO", MB_OK | MB_ICONWARNING);
#endif
    return ASE_NotPresent;
}

}  // namespace hyperasio
