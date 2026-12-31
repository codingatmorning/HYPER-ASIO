// Whether ASIO hosts can find the driver, and changing that.
#pragma once

#if defined(_WIN32)

#include <windows.h>

#include <string>

namespace hyperasio::panel {

struct Installation {
    std::wstring registered;  // DLL that hosts load; empty: none
    std::wstring ours;        // DLL next to this program; empty: none
    bool current() const { return !registered.empty() && lstrcmpiW(registered.c_str(), ours.c_str()) == 0; }
};

Installation installation();

// Runs regsvr32 with administrator rights and waits for it. Windows asks the user first.
bool registerDriver(HWND owner, const std::wstring& dll, bool install);

}  // namespace hyperasio::panel

#endif
