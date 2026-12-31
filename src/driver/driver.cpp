#include "driver/driver.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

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

Driver::Driver(Settings settings, DeviceFactory factory) : settings_(std::move(settings)), factory_(factory) { ++live_; }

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
    std::string why;
    device_ = factory_(settings_, why);
    if (!device_) {
        fail(ASE_NotPresent, why);
        return False;
    }
    rate_ = settings_.sampleRate;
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
    return True;
}

void Driver::getDriverName(char* name) { std::snprintf(name, 32, "%s", kDriverName); }
Long Driver::getDriverVersion() { return kDriverVersion; }
void Driver::getErrorMessage(char* string) { std::snprintf(string, 124, "%s", error_.c_str()); }

Error Driver::getChannels(Long* numInputChannels, Long* numOutputChannels) {
    if (!numInputChannels || !numOutputChannels) return ASE_InvalidParameter;
    *numInputChannels = *numOutputChannels = 0;
    if (!device_) return ASE_NotPresent;
    *numInputChannels = static_cast<Long>(device_->caps().inputs);
    *numOutputChannels = static_cast<Long>(device_->caps().outputs);
    return ASE_OK;
}

Error Driver::getBufferSize(Long* minSize, Long* maxSize, Long* preferredSize, Long* granularity) {
    if (!minSize || !maxSize || !preferredSize || !granularity) return ASE_InvalidParameter;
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
    if (!device_->start(why)) return fail(ASE_HWMalfunction, why);
    stopAudio_ = false;
    stopNotifier_ = false;
    state_ = State::Running;
    audio_ = std::thread([this] { audioThread(); });
    notifier_ = std::thread([this] { notifierThread(); });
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
    {
        std::lock_guard lock(notifierMutex_);
        stopNotifier_ = true;
    }
    notifierWake_.notify_all();
    if (notifier_.joinable()) notifier_.join();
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
void Driver::notifierThread() {
    std::uint32_t epoch = engine_.stats.latencyEpoch.load();
    std::uint64_t late = 0;
    bool stalled = false;
    std::unique_lock lock(notifierMutex_);
    while (!notifierWake_.wait_for(lock, std::chrono::milliseconds(50), [this] { return stopNotifier_; })) {
        lock.unlock();
        const std::uint32_t e = engine_.stats.latencyEpoch.load(std::memory_order_relaxed);
        if (e != epoch) {
            epoch = e;
            if (wantsLatencyChange_) hostMessage(kLatenciesChanged);
        }
        const std::uint64_t l = engine_.stats.late.load(std::memory_order_relaxed);
        if (l > late && wantsOverload_) hostMessage(kOverload);
        late = l;
        const bool s = engine_.stats.deviceStalled.load(std::memory_order_relaxed);
        if (s && !stalled && wantsReset_) hostMessage(kResetRequest);
        stalled = s;
        lock.lock();
    }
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
    HyperStats s{};
    fillStats(s);
    char text[1024];
    std::snprintf(text, sizeof text,
                  "Device:\t%s\nSample rate:\t%.0f Hz\nBlock:\t%ld samples\nLead:\t%.2f samples\n"
                  "Input / output latency:\t%u / %u samples\nLate blocks:\t%llu of %llu\n\n"
                  "Settings are string values in HKEY_CURRENT_USER\\Software\\HYPER-ASIO and can be changed with "
                  "\"hyperasioctl set <name> <value>\".",
                  device_ ? device_->caps().name.c_str() : "none", rate_, static_cast<long>(blockFrames_), s.leadSamples,
                  inputLatency(), outputLatency(), static_cast<unsigned long long>(s.lateBlocks),
                  static_cast<unsigned long long>(s.blocks));
    MessageBoxA(GetActiveWindow(), text, kDriverName, MB_OK | MB_ICONINFORMATION);
    return ASE_OK;
#else
    return ASE_NotPresent;
#endif
}

}  // namespace hyperasio
