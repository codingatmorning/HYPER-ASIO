#if defined(_WIN32)

#include "panel/install.h"

#include <shellapi.h>

#include "driver/driver.h"

namespace hyperasio::panel {

namespace {

bool exists(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring machineString(const std::wstring& key) {
    wchar_t text[MAX_PATH] = {};
    DWORD size = sizeof text;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, text, &size) != ERROR_SUCCESS) return {};
    return text;
}

}  // namespace

Installation installation() {
    Installation i;
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        const std::wstring self = path;
        i.ours = self.substr(0, self.find_last_of(L'\\') + 1) + L"hyperasio.dll";
        if (!exists(i.ours)) i.ours.clear();
    }
    wchar_t id[40];
    StringFromGUID2(CLSID_HyperAsio, id, 40);
    HKEY entry;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\ASIO\\HYPER-ASIO", 0, KEY_READ, &entry) == ERROR_SUCCESS) {
        RegCloseKey(entry);
        i.registered = machineString(std::wstring(L"Software\\Classes\\CLSID\\") + id + L"\\InprocServer32");
        if (!exists(i.registered)) i.registered.clear();
    }
    return i;
}

bool registerDriver(HWND owner, const std::wstring& dll, bool install) {
    // By full path, so that nothing planted in the current folder gets administrator rights.
    wchar_t system[MAX_PATH] = {};
    UINT n = 0;
#if !defined(_WIN64)
    n = GetSystemWow64DirectoryW(system, MAX_PATH);  // the 32-bit one, if Windows is 64-bit
#endif
    if (n == 0) n = GetSystemDirectoryW(system, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    const std::wstring program = std::wstring(system) + L"\\regsvr32.exe";
    const std::wstring arguments = std::wstring(install ? L"/s \"" : L"/s /u \"") + dll + L"\"";
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.hwnd = owner;
    info.lpVerb = L"runas";
    info.lpFile = program.c_str();
    info.lpParameters = arguments.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess) return false;
    WaitForSingleObject(info.hProcess, 30000);
    DWORD code = 1;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    return code == 0;
}

}  // namespace hyperasio::panel

#endif
