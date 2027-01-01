// The list of devices from Windows' multimedia device API.
#if defined(_WIN32)

#include "device/windows_audio.h"

#include <devicetopology.h>
#include <propidl.h>

#include <algorithm>

namespace hyperasio {

namespace {

// From functiondiscoverykeys_devpkey.h and mmdeviceapi.h, which define them only in one file each.
constexpr PROPERTYKEY kFriendlyName{{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
constexpr PROPERTYKEY kDeviceFormat{{0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0};

// Windows 8 and later; missing from some import libraries.
template <class Fn>
Fn comFunction(const char* name) {
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ole32.dll"), name)));
}

struct TaskString {
    wchar_t* p = nullptr;
    ~TaskString() { CoTaskMemFree(p); }
};

struct PropertyValue {
    PROPVARIANT v;
    PropertyValue() { PropVariantInit(&v); }
    ~PropertyValue() { PropVariantClear(&v); }
};

ComPtr<IMMDeviceEnumerator> enumerator() {
    ComPtr<IMMDeviceEnumerator> e;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IMMDeviceEnumerator), e.out());
    return e;
}

void addFilter(std::vector<std::wstring>& filters, IConnector* connector) {
    TaskString id;
    if (FAILED(connector->GetDeviceIdConnectedTo(&id.p)) || !id.p) return;
    // "{2}.\\?\hdaudio#...": a path behind a prefix. Anything else is not a kernel-streaming filter.
    const std::wstring text = id.p;
    const std::size_t at = text.find(L"\\\\?\\");
    if (at == std::wstring::npos) return;
    if (std::find(filters.begin(), filters.end(), text.substr(at)) == filters.end()) filters.push_back(text.substr(at));
}

// An endpoint is wired to a topology filter (volume, jack), which is wired to the wave filter that
// has the DMA buffer.
std::vector<std::wstring> filtersBehind(IMMDeviceEnumerator* e, IMMDevice* device) {
    std::vector<std::wstring> filters;
    ComPtr<IDeviceTopology> topology;
    ComPtr<IConnector> first;
    if (FAILED(device->Activate(__uuidof(IDeviceTopology), CLSCTX_INPROC_SERVER, nullptr, topology.out())) ||
        FAILED(topology->GetConnector(0, first.outPtr())))
        return filters;
    addFilter(filters, first.get());
    TaskString id;
    ComPtr<IMMDevice> adapter;
    ComPtr<IDeviceTopology> inner;
    UINT count = 0;
    if (filters.empty() || FAILED(first->GetDeviceIdConnectedTo(&id.p)) || FAILED(e->GetDevice(id.p, adapter.outPtr())) ||
        FAILED(adapter->Activate(__uuidof(IDeviceTopology), CLSCTX_INPROC_SERVER, nullptr, inner.out())) ||
        FAILED(inner->GetConnectorCount(&count)))
        return filters;
    for (UINT i = 0; i < std::min(count, 64u); ++i) {
        ComPtr<IConnector> c;
        if (SUCCEEDED(inner->GetConnector(i, c.outPtr()))) addFilter(filters, c.get());
    }
    return filters;
}

class SystemAudio final : public AudioSystem {
public:
    std::vector<Endpoint> endpoints() override {
        const ComScope com;
        std::vector<Endpoint> found;
        const auto e = enumerator();
        if (!e) return found;
        for (const EDataFlow flow : {eRender, eCapture}) {
            std::wstring standard;
            {
                ComPtr<IMMDevice> d;
                TaskString id;
                if (SUCCEEDED(e->GetDefaultAudioEndpoint(flow, eConsole, d.outPtr())) && SUCCEEDED(d->GetId(&id.p))) standard = id.p;
            }
            ComPtr<IMMDeviceCollection> all;
            UINT count = 0;
            if (FAILED(e->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, all.outPtr())) || FAILED(all->GetCount(&count))) continue;
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> d;
                TaskString id;
                if (FAILED(all->Item(i, d.outPtr())) || FAILED(d->GetId(&id.p))) continue;
                Endpoint p;
                p.id = id.p;
                p.render = flow == eRender;
                p.isDefault = p.id == standard;
                describe(p, d.get());
                if (p.channels == 0) continue;
                p.filters = filtersBehind(e.get(), d.get());
                found.push_back(std::move(p));
            }
        }
        return found;
    }

    HRESULT activate(const std::wstring& id, REFIID iid, void** client) override {
        const auto e = enumerator();
        if (!e) return E_NOINTERFACE;
        ComPtr<IMMDevice> d;
        const HRESULT hr = e->GetDevice(id.c_str(), d.outPtr());
        return FAILED(hr) ? hr : d->Activate(iid, CLSCTX_INPROC_SERVER, nullptr, client);
    }

private:
    static void describe(Endpoint& p, IMMDevice* d) {
        ComPtr<IPropertyStore> store;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, store.outPtr()))) {
            PropertyValue name, format;
            if (SUCCEEDED(store->GetValue(kFriendlyName, &name.v)) && name.v.vt == VT_LPWSTR && name.v.pwszVal) p.name = narrow(name.v.pwszVal);
            if (SUCCEEDED(store->GetValue(kDeviceFormat, &format.v)) && format.v.vt == VT_BLOB &&
                format.v.blob.cbSize >= sizeof(PCMWAVEFORMAT)) {
                const auto* w = reinterpret_cast<const WAVEFORMATEX*>(format.v.blob.pBlobData);
                p.channels = w->nChannels;
                p.rate = w->nSamplesPerSec;
            }
        }
        if (p.name.empty()) p.name = p.render ? "Output" : "Input";
        if (p.channels) return;
        ComPtr<IAudioClient> client;
        WAVEFORMATEX* mix = nullptr;
        if (FAILED(d->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, client.out())) || FAILED(client->GetMixFormat(&mix)))
            return;
        p.channels = mix->nChannels;
        p.rate = mix->nSamplesPerSec;
        CoTaskMemFree(mix);
    }
};

}  // namespace

ComScope::ComScope() {
    if (const auto begin = comFunction<HRESULT(WINAPI*)(void**)>("CoIncrementMTAUsage")) begin(&cookie_);
}

ComScope::~ComScope() {
    const auto end = comFunction<HRESULT(WINAPI*)(void*)>("CoDecrementMTAUsage");
    if (cookie_ && end) end(cookie_);
}

AudioSystem& systemAudio() {
    static SystemAudio s;
    return s;
}

std::string narrow(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_ACP, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? static_cast<std::size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_ACP, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

}  // namespace hyperasio

#endif
