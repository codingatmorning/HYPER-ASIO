// The real thing: SetupAPI enumeration and IOCTL_KS_PROPERTY.
#if defined(_WIN32)

#include "device/ks_transport.h"

// clang-format off
#include <setupapi.h>
#include <cfgmgr32.h>
// clang-format on

namespace hyperasio::ks {

namespace {

// KSCATEGORY_REALTIME, declared by MinGW but absent from its libraries.
constexpr GUID kRealtimeCategory{0xeb115ffc, 0x10c8, 0x4964, {0x83, 0x1d, 0x6d, 0xcb, 0x02, 0xe6, 0xf2, 0x3f}};

std::string narrow(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_ACP, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? static_cast<std::size_t>(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_ACP, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// Looked up by hand because MinGW declares it without its fourth parameter.
BOOL interfaceAlias(HDEVINFO set, SP_DEVICE_INTERFACE_DATA* itf, const GUID* category, SP_DEVICE_INTERFACE_DATA* alias) {
    using Fn = BOOL(WINAPI*)(HDEVINFO, SP_DEVICE_INTERFACE_DATA*, const GUID*, DWORD, SP_DEVICE_INTERFACE_DATA*);
    static const Fn fn = reinterpret_cast<Fn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"setupapi.dll"), "SetupDiGetDeviceInterfaceAlias")));
    return fn && fn(set, itf, category, 0, alias);
}

class SystemTransport final : public Transport {
public:
    std::vector<Filter> filters() override {
        std::vector<Filter> found;
        const GUID category = KSCATEGORY_AUDIO, realtime = kRealtimeCategory;
        HDEVINFO set = SetupDiGetClassDevsW(&category, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (set == INVALID_HANDLE_VALUE) return found;
        SP_DEVICE_INTERFACE_DATA itf{};
        itf.cbSize = sizeof itf;
        for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &category, i, &itf); ++i) {
            // WaveRT filters also register as KSCATEGORY_REALTIME.
            SP_DEVICE_INTERFACE_DATA alias{};
            alias.cbSize = sizeof alias;
            if (!interfaceAlias(set, &itf, &realtime, &alias) || (alias.Flags & SPINT_REMOVED)) continue;

            alignas(8) unsigned char buffer[sizeof(DWORD) + 2048 * sizeof(wchar_t)];
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer);
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            SP_DEVINFO_DATA dev{};
            dev.cbSize = sizeof dev;
            if (!SetupDiGetDeviceInterfaceDetailW(set, &itf, detail, sizeof buffer, nullptr, &dev)) continue;

            Filter f;
            f.path = detail->DevicePath;
            wchar_t text[512];
            if (SetupDiGetDeviceInstanceIdW(set, &dev, text, 512, nullptr)) f.deviceInstance = text;
            if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_FRIENDLYNAME, nullptr, reinterpret_cast<BYTE*>(text),
                                                  sizeof text, nullptr) ||
                SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_DEVICEDESC, nullptr, reinterpret_cast<BYTE*>(text),
                                                  sizeof text, nullptr))
                f.name = narrow(text);
            HKEY key = SetupDiOpenDeviceInterfaceRegKey(set, &itf, 0, KEY_READ);
            if (key != INVALID_HANDLE_VALUE) {
                DWORD size = sizeof text;
                if (RegGetValueW(key, nullptr, L"FriendlyName", RRF_RT_REG_SZ, nullptr, text, &size) == ERROR_SUCCESS)
                    f.name += (f.name.empty() ? "" : " / ") + narrow(text);
                RegCloseKey(key);
            }
            found.push_back(std::move(f));
        }
        SetupDiDestroyDeviceInfoList(set);
        return found;
    }

    HANDLE openFilter(const std::wstring& path, DWORD& error) override {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        error = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
        return h == INVALID_HANDLE_VALUE ? nullptr : h;
    }

    DWORD createPin(HANDLE filter, KSPIN_CONNECT* connect, HANDLE& pin) override {
        pin = nullptr;
        const DWORD error = KsCreatePin(filter, connect, GENERIC_READ | GENERIC_WRITE, &pin);
        if (error != ERROR_SUCCESS || pin == INVALID_HANDLE_VALUE) {
            pin = nullptr;
            return error != ERROR_SUCCESS ? error : ERROR_GEN_FAILURE;
        }
        return ERROR_SUCCESS;
    }

    DWORD property(HANDLE object, const void* request, ULONG requestSize, void* value, ULONG valueSize,
                   ULONG* returned) override {
        // Handles are overlapped, so each thread that asks needs an event of its own.
        struct Event {
            HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            ~Event() { CloseHandle(h); }
        };
        thread_local Event event;
        OVERLAPPED io{};
        io.hEvent = event.h;
        DWORD bytes = 0;
        DWORD error = ERROR_SUCCESS;
        if (!DeviceIoControl(object, IOCTL_KS_PROPERTY, const_cast<void*>(request), requestSize, value, valueSize, &bytes, &io)) {
            error = GetLastError();
            if (error == ERROR_IO_PENDING) error = GetOverlappedResult(object, &io, &bytes, TRUE) ? ERROR_SUCCESS : GetLastError();
        }
        if (returned) *returned = bytes;
        return error;
    }

    void close(HANDLE object) override { CloseHandle(object); }
};

}  // namespace

Transport& systemTransport() {
    static SystemTransport t;
    return t;
}

}  // namespace hyperasio::ks

#endif
