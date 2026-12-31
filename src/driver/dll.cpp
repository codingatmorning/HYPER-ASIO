// COM server: class factory and (un)registration.
#include "driver/driver.h"

#include <new>

#ifndef SELFREG_E_CLASS  // olectl.h, missing from MinGW's lean headers
#  define SELFREG_E_CLASS MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0201)
#endif

namespace {

using namespace hyperasio;

HMODULE g_module = nullptr;
std::atomic<long> g_locks{0};

constexpr wchar_t kClassKey[] = L"Software\\Classes\\CLSID\\";
constexpr wchar_t kAsioKey[] = L"Software\\ASIO\\HYPER-ASIO";

class Factory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IClassFactory) {
            *out = static_cast<IClassFactory*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    // Lives as long as the module.
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        try {
            auto* driver = new Driver(loadSettings(), &createDevice, &loadSettings);
            const HRESULT hr = driver->QueryInterface(iid, out);
            driver->Release();
            return hr;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        g_locks += lock ? 1 : -1;
        return S_OK;
    }
};

Factory g_factory;

bool setString(const std::wstring& key, const wchar_t* name, const wchar_t* value) {
    return RegSetKeyValueW(HKEY_LOCAL_MACHINE, key.c_str(), name, REG_SZ, value,
                           static_cast<DWORD>((wcslen(value) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

std::wstring classId() {
    wchar_t text[40];
    StringFromGUID2(CLSID_HyperAsio, text, 40);
    return text;
}

}  // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return clsid == CLSID_HyperAsio ? g_factory.QueryInterface(iid, out) : CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow() { return Driver::liveObjects() == 0 && g_locks == 0 ? S_OK : S_FALSE; }

// Needs administrator rights: ASIO hosts look for drivers in HKEY_LOCAL_MACHINE only.
STDAPI DllRegisterServer() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(g_module, path, MAX_PATH);
    if (n == 0 || n == MAX_PATH) return SELFREG_E_CLASS;
    const std::wstring id = classId();
    const std::wstring key = kClassKey + id;
    const bool ok = setString(key, nullptr, L"HYPER-ASIO") &&  //
                    setString(key + L"\\InprocServer32", nullptr, path) &&
                    setString(key + L"\\InprocServer32", L"ThreadingModel", L"Apartment") &&
                    setString(kAsioKey, L"CLSID", id.c_str()) &&  //
                    setString(kAsioKey, L"Description", L"HYPER-ASIO");
    return ok ? S_OK : SELFREG_E_CLASS;
}

STDAPI DllUnregisterServer() {
    const auto gone = [](const std::wstring& key) {
        const LSTATUS s = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key.c_str());
        return s == ERROR_SUCCESS || s == ERROR_FILE_NOT_FOUND;
    };
    const bool a = gone(kAsioKey);
    const bool b = gone(kClassKey + classId());
    return a && b ? S_OK : SELFREG_E_CLASS;
}

}  // extern "C"
