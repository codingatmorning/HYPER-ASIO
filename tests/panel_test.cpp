// Operates the control panel's real window the way a user would, with made-up devices and its own
// registry key.
//   panel_test show    only opens the window, for a look at it
#include <windows.h>

#include <cstring>
#include <functional>
#include <thread>

#include "check.h"
#include "panel/model.h"
#include "panel/panel.h"
#include "panel/resource.h"

using namespace hyperasio;

namespace {

constexpr char kTestKey[] = "Software\\HYPER-ASIO-Test";

std::vector<DeviceDescription> devices() {
    const auto device = [](const char* name, std::uint32_t in, std::uint32_t out, bool automatic = false) {
        DeviceDescription d;
        d.name = name;
        d.inputs = in;
        d.outputs = out;
        d.automaticInput = automatic && in;
        d.automaticOutput = automatic && out;
        return d;
    };
    return {device("Studio Interface / Line Out 1-8", 0, 8, true), device("Studio Interface / Line In 1-8", 8, 0),
            device("Broken Card", 0, 2), device("Realtek High Definition Audio / Speakers", 0, 2),
            device("Realtek High Definition Audio / Microphone", 2, 0, true),
            device("Headset (USB Audio) through Windows", 0, 2)};
}

// Any device but one works like the simulated one.
std::unique_ptr<Device> create(const Settings& s, std::string& error) {
    if (s.renderDevice != "Broken Card") return createSimDevice();
    error = "The device does not answer.";
    return nullptr;
}

std::string report() { return "first line\nsecond line\n"; }

constexpr panel::Hardware kHardware{&devices, &create, &report};

bool within(int ms, const std::function<bool()>& f) {
    for (; ms > 0 && !f(); ms -= 20) Sleep(20);
    return f();
}

// The window runs on a thread of its own, like the panel program.
class User {
public:
    User() {
        thread_ = std::thread([] { panel::run(GetModuleHandleW(nullptr), kHardware); });
        CHECK(within(10000, [&] { return (window_ = FindWindowW(panel::kWindowClass, nullptr)) && IsWindowVisible(window_); }));
    }
    ~User() { thread_.join(); }

    HWND item(int id) const { return GetDlgItem(window_, id); }
    std::string text(int id) const {
        char t[1024] = {};
        SendMessageA(item(id), WM_GETTEXT, sizeof t, reinterpret_cast<LPARAM>(t));
        return t;
    }
    bool enabled(int id) const { return IsWindowEnabled(item(id)); }

    void choose(int id, const char* entry) {
        const LRESULT i = SendMessageA(item(id), CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(entry));
        CHECK_MSG(i != CB_ERR, "%s", entry);
        SendMessageA(item(id), CB_SETCURSEL, static_cast<WPARAM>(i), 0);
        SendMessageA(window_, WM_COMMAND, MAKEWPARAM(id, CBN_SELCHANGE), reinterpret_cast<LPARAM>(item(id)));
    }
    void type(int id, const char* t) {
        HWND edit = item(id);
        COMBOBOXINFO info{};
        info.cbSize = sizeof info;
        if (id != IDC_MAX_MARGIN && SendMessageA(edit, CB_GETCOMBOBOXINFO, 0, reinterpret_cast<LPARAM>(&info))) edit = info.hwndItem;
        SendMessageA(edit, EM_SETSEL, 0, -1);
        SendMessageA(edit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(t));
    }
    void click(int id) { SendMessageA(item(id), BM_CLICK, 0, 0); }

    // Clicks something that is expected to complain, reads the complaint and closes it.
    std::string complaint(int id) {
        PostMessageA(item(id), BM_CLICK, 0, 0);
        HWND box = nullptr;
        if (!within(3000, [&] { return (box = FindWindowW(L"#32770", L"HYPER-ASIO")) != nullptr; })) return {};
        char t[512] = {};
        EnumChildWindows(box, [](HWND child, LPARAM out) -> BOOL {
            char type[32] = {}, words[512] = {};
            GetClassNameA(child, type, sizeof type);
            SendMessageA(child, WM_GETTEXT, sizeof words, reinterpret_cast<LPARAM>(words));
            if (!lstrcmpiA(type, "Static") && *words) lstrcpynA(reinterpret_cast<char*>(out), words, 512);
            return TRUE;
        }, reinterpret_cast<LPARAM>(t));
        PostMessageA(box, WM_COMMAND, IDOK, 0);
        CHECK(within(3000, [&] { return !IsWindow(box); }));
        return t;
    }
    bool gone() const { return within(3000, [&] { return !IsWindow(window_); }); }

private:
    HWND window_ = nullptr;
    std::thread thread_;
};

void changeEverything() {
    User u;
    CHECK(u.text(IDC_OUTPUT) == "Automatic - Studio Interface / Line Out 1-8");
    CHECK(u.text(IDC_INPUT) == "Automatic - Realtek High Definition Audio / Microphone");
    CHECK(u.text(IDC_BUFFER) == "1" && u.text(IDC_MARGIN) == "0.1" && u.text(IDC_RATE) == "48000 Hz");
    CHECK(!u.enabled(IDC_APPLY));

    Settings want;
    u.choose(IDC_OUTPUT, "Realtek High Definition Audio / Speakers (2 channels)");
    want.renderDevice = "Realtek High Definition Audio / Speakers";
    CHECK(u.enabled(IDC_APPLY));
    CHECK(loadSettings() == Settings{});  // not before Apply
    u.choose(IDC_INPUT, "Studio Interface / Line In 1-8 (8 channels)");
    want.captureDevice = "Studio Interface / Line In 1-8";
    u.choose(IDC_RATE, "96000 Hz");
    want.sampleRate = 96000;
    u.choose(IDC_BUFFER, "32");
    CHECK(u.text(IDC_BUFFER_HINT) == "samples, 0.33 ms");
    u.type(IDC_BUFFER, "48");
    CHECK(u.text(IDC_BUFFER_HINT) == "samples, 0.50 ms");
    want.preferredBuffer = 48;
    u.type(IDC_MARGIN, "0,25");
    CHECK(u.text(IDC_MARGIN_HINT) == "of a buffer, 12 samples, 0.12 ms");
    want.lead = 0.25;
    u.type(IDC_MAX_MARGIN, "100");
    want.maxLead = 100;
    u.choose(IDC_CORE, "CPU 1");
    want.core = 1;
    u.click(IDC_SLEEP);
    want.allowSleep = false;
    u.click(IDC_APPLY);
    CHECK(loadSettings() == want);
    CHECK(!u.enabled(IDC_APPLY));

    u.click(IDC_ADAPTIVE);
    want.adaptive = false;
    CHECK(!u.enabled(IDC_MAX_MARGIN));
    u.click(IDOK);
    CHECK(u.gone());
    CHECK(loadSettings() == want);
}

void shownAgain() {
    const Settings before = loadSettings();
    User u;
    CHECK(u.text(IDC_OUTPUT) == "Realtek High Definition Audio / Speakers (2 channels)");
    CHECK(u.text(IDC_INPUT) == "Studio Interface / Line In 1-8 (8 channels)");
    CHECK(u.text(IDC_BUFFER) == "48" && u.text(IDC_MARGIN) == "0.25" && u.text(IDC_MAX_MARGIN) == "100");
    CHECK(u.text(IDC_CORE) == "CPU 1" && !u.enabled(IDC_APPLY));

    // Nonsense is explained and not stored.
    u.type(IDC_BUFFER, "5000");
    CHECK(u.text(IDC_BUFFER_HINT) == "samples - enter 1 to 4096");
    CHECK(u.complaint(IDC_APPLY).find("1 to 4096") != std::string::npos);
    CHECK(u.complaint(IDOK).find("1 to 4096") != std::string::npos);
    u.type(IDC_BUFFER, "48");
    u.type(IDC_MARGIN, "9");
    CHECK(u.complaint(IDC_APPLY).find("0 to 4") != std::string::npos);
    u.type(IDC_MARGIN, "0.25");
    CHECK(!u.enabled(IDC_APPLY));
    u.choose(IDC_OUTPUT, "No output");
    u.choose(IDC_INPUT, "No input");
    CHECK(u.complaint(IDC_APPLY).find("Choose") != std::string::npos);
    CHECK(loadSettings() == before);

    u.choose(IDC_OUTPUT, "Simulated device (for testing, no sound)");
    CHECK(!u.enabled(IDC_INPUT));
    u.click(IDCANCEL);
    CHECK(u.gone());
    CHECK(loadSettings() == before);
}

std::wstring clipboard() {
    std::wstring text;
    if (!within(1000, [] { return OpenClipboard(nullptr) != FALSE; })) return text;
    if (const HANDLE memory = GetClipboardData(CF_UNICODETEXT)) {
        text = static_cast<const wchar_t*>(GlobalLock(memory));
        GlobalUnlock(memory);
    }
    CloseClipboard();
    return text;
}

void reportButton() {
    User u;
    CHECK(u.complaint(IDC_REPORT).find("clipboard") != std::string::npos);
    CHECK(clipboard() == L"first line\r\nsecond line\r\n");
    u.click(IDCANCEL);
    CHECK(u.gone());
}

void testButton() {
    User u;
    const auto status = [&](const char* part) { return [&u, part] { return u.text(IDC_STATUS).find(part) != std::string::npos; }; };
    CHECK(within(2000, status("No program is using the driver")));
    u.click(IDC_TEST);
    CHECK(within(3000, status("buffer 48")));
    CHECK(status("Testing Simulated loopback")() && u.text(IDC_TEST) == "Stop &test");
    std::printf("  %s\n", u.text(IDC_STATUS).c_str());
    // Changes show their effect while the test keeps running.
    u.type(IDC_BUFFER, "1");
    CHECK(within(4000, status("buffer 1,")));
    u.choose(IDC_OUTPUT, "Broken Card (2 channels)");
    CHECK(within(4000, status("The test could not start. The device does not answer.")));
    CHECK(u.text(IDC_TEST) == "&Test");
    u.choose(IDC_OUTPUT, "Automatic - Studio Interface / Line Out 1-8");
    u.click(IDC_TEST);
    CHECK(within(3000, status("Testing")));
    u.click(IDC_TEST);
    CHECK(within(2000, status("No program is using the driver")));

    // Defaults leave nothing behind in the registry.
    u.click(IDC_DEFAULTS);
    CHECK(u.text(IDC_BUFFER) == "1" && u.enabled(IDC_MAX_MARGIN));
    u.click(IDC_TEST);  // closing during a test
    u.click(IDOK);
    CHECK(u.gone());
    CHECK(loadSettings() == Settings{});
    for (const char* n : {"Backend", "RenderDevice", "CaptureDevice", "SampleRate", "PreferredBuffer", "Lead", "Adaptive", "MaxLead",
                          "Core", "AllowSleep"})
        CHECK_MSG(!readSetting(n), "%s", n);
    CHECK(within(1000, [] { return Driver::liveObjects() == 0; }));
}

}  // namespace

int main(int argc, char** argv) {
    settingsKey() = kTestKey;
    if (argc > 1 && !std::strcmp(argv[1], "show")) return panel::run(GetModuleHandleW(nullptr), kHardware);
    RegDeleteTreeA(HKEY_CURRENT_USER, kTestKey);
    changeEverything();
    shownAgain();
    reportButton();
    testButton();
    RegDeleteTreeA(HKEY_CURRENT_USER, kTestKey);
    return testResult("panel_test");
}
