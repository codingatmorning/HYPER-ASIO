// Loads the built DLL the way COM does and runs the simulated device through the raw vtable.
//   dll_test <path to hyperasio.dll> [register]
// With "register" (needs administrator rights) it also installs and removes the driver.
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "check.h"
#include "driver/driver.h"
#include "host.h"

using namespace hyperasio;
using namespace hyperasio::asio;
using hyperasio::test::Host;

namespace {

void stream(IASIO* d) {
    char name[32] = {};
    CHECK(d->init(nullptr) == True);
    d->getDriverName(name);
    CHECK(!std::strcmp(name, "HYPER-ASIO"));
    Host h;
    CHECK(h.create(d, 1, {0, 1}, {0, 1}));
    CHECK(d->start() == ASE_OK);
    Sleep(400);
    CHECK(d->stop() == ASE_OK);
    const HyperStats s = h.stats();
    std::printf("  1-sample stream through the DLL: round trip %lld, %llu late of %llu blocks\n",
                static_cast<long long>(h.roundTrip.load()), static_cast<unsigned long long>(s.lateBlocks),
                static_cast<unsigned long long>(s.blocks));
    CHECK(s.blocks > 10000 && h.matched > 10 * h.dropouts);
    CHECK(d->disposeBuffers() == ASE_OK);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    SetEnvironmentVariableA("HYPERASIO_BACKEND", "sim");
    _putenv("HYPERASIO_BACKEND=sim");

    HMODULE dll = LoadLibraryA(argv[1]);
    CHECK(dll);
    if (!dll) return testResult("dll_test");
    const auto entry = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(dll, n)); };
    const auto getClass = reinterpret_cast<HRESULT(WINAPI*)(REFCLSID, REFIID, void**)>(entry("DllGetClassObject"));
    const auto canUnload = reinterpret_cast<HRESULT(WINAPI*)()>(entry("DllCanUnloadNow"));
    const auto install = reinterpret_cast<HRESULT(WINAPI*)()>(entry("DllRegisterServer"));
    const auto remove = reinterpret_cast<HRESULT(WINAPI*)()>(entry("DllUnregisterServer"));
    CHECK(getClass && canUnload && install && remove);

    IClassFactory* factory = nullptr;
    CHECK(getClass(IID_IUnknown, IID_IClassFactory, reinterpret_cast<void**>(&factory)) == CLASS_E_CLASSNOTAVAILABLE);
    CHECK(getClass(CLSID_HyperAsio, IID_IClassFactory, reinterpret_cast<void**>(&factory)) == S_OK);
    CHECK(canUnload() == S_OK);
    IASIO* d = nullptr;
    CHECK(factory->CreateInstance(nullptr, CLSID_HyperAsio, reinterpret_cast<void**>(&d)) == S_OK);
    CHECK(canUnload() == S_FALSE);
    if (d) {
        stream(d);
        CHECK(d->Release() == 0);
    }
    CHECK(canUnload() == S_OK);

    if (argc > 2 && !std::strcmp(argv[2], "register")) {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        CHECK(install() == S_OK);
        d = nullptr;
        CHECK(CoCreateInstance(CLSID_HyperAsio, nullptr, CLSCTX_INPROC_SERVER, CLSID_HyperAsio, reinterpret_cast<void**>(&d)) == S_OK);
        if (d) {
            stream(d);
            d->Release();
        }
        char id[64] = {};
        DWORD size = sizeof id;
        CHECK(RegGetValueA(HKEY_LOCAL_MACHINE, "Software\\ASIO\\HYPER-ASIO", "CLSID", RRF_RT_REG_SZ, nullptr, id, &size) == ERROR_SUCCESS);
        CHECK(std::strlen(id) == 38);
        CHECK(remove() == S_OK);
        CHECK(RegGetValueA(HKEY_LOCAL_MACHINE, "Software\\ASIO\\HYPER-ASIO", "CLSID", RRF_RT_REG_SZ, nullptr, id, &size) != ERROR_SUCCESS);
        std::puts("  registered, created through COM, unregistered");
    }
    return testResult("dll_test");
}
