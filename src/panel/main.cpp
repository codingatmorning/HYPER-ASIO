#include "device/factory.h"
#include "panel/panel.h"

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    using namespace hyperasio;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // One panel at a time: a second start brings the first to the front.
    const HANDLE one = CreateMutexW(nullptr, FALSE, L"Local\\HYPER-ASIO-Panel");
    if (one && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND window = FindWindowW(panel::kWindowClass, nullptr)) {
            if (IsIconic(window)) ShowWindow(window, SW_RESTORE);
            SetForegroundWindow(window);
            return 0;
        }
    }
    return panel::run(instance, {&listDevices, &createDevice, &deviceReport});
}
