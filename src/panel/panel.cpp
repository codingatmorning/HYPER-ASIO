#if defined(_WIN32)

#include "panel/panel.h"

// clang-format off
#include <windowsx.h>
#include <commctrl.h>
#include <dbt.h>
// clang-format on

#include <algorithm>
#include <cstring>

#include "panel/install.h"
#include "panel/model.h"
#include "panel/resource.h"
#include "platform/realtime.h"

namespace hyperasio::panel {

namespace {

using namespace asio;

// Plays silence through a driver object of its own, so settings can be judged before they are
// applied, without a host and even without installing the driver.
class Tester {
public:
    ~Tester() { stop(); }

    bool start(const Settings& s, Driver::DeviceFactory create, std::string& error) {
        stop();
        driver_ = new Driver(s, create);
        if (open(static_cast<Long>(s.preferredBuffer))) return true;
        char why[124] = {};
        driver_->getErrorMessage(why);
        error = why;
        stop();
        return false;
    }

    void stop() {
        if (driver_) driver_->Release();
        driver_ = nullptr;
    }

    bool running() const { return driver_ != nullptr; }

private:
    bool open(Long block) {
        Long ins = 0, outs = 0;
        if (!driver_->init(nullptr) || driver_->getChannels(&ins, &outs) != ASE_OK) return false;
        buffers_.clear();
        for (Long i = 0; i < ins; ++i) buffers_.push_back({True, i, {}});
        for (Long i = 0; i < outs; ++i) buffers_.push_back({False, i, {}});
        ChannelInfo info{};
        bytes_ = outs && driver_->getChannelInfo(&info) == ASE_OK
                     ? static_cast<std::size_t>(block) * (info.type == Int16LSB ? 2 : info.type == Int24LSB ? 3 : 4)
                     : 0;
        Callbacks callbacks{&silence, [](SampleRate) {}, [](Long, Long, void*, double*) -> Long { return 0; }, nullptr};
        return driver_->createBuffers(buffers_.data(), static_cast<Long>(buffers_.size()), block, &callbacks) == ASE_OK &&
               driver_->start() == ASE_OK;
    }

    static void HYPER_ASIO_CALLBACK silence(Long half, Bool) {
        for (const BufferInfo& b : buffers_)
            if (!b.isInput) std::memset(b.buffers[half], 0, bytes_);
    }

    Driver* driver_ = nullptr;
    // ASIO callbacks carry no context.
    inline static std::vector<BufferInfo> buffers_;
    inline static std::size_t bytes_ = 0;
};

class Panel {
public:
    explicit Panel(const Hardware& hardware) : hardware_(hardware) {}

    static INT_PTR CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_INITDIALOG) {
            SetWindowLongPtrW(window, DWLP_USER, l);
            reinterpret_cast<Panel*>(l)->window_ = window;
        }
        auto* self = reinterpret_cast<Panel*>(GetWindowLongPtrW(window, DWLP_USER));
        return self ? self->handle(message, w, l) : FALSE;
    }

private:
    enum : UINT_PTR { kStatusTimer = 1, kRestartTimer, kDevicesTimer };

    INT_PTR handle(UINT message, WPARAM w, LPARAM l) {
        switch (message) {
            case WM_INITDIALOG:
                saved_ = shown_ = loadSettings();
                SendMessageW(item(IDC_STATUS), EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
                devices_ = hardware_.list();
                fill();
                showInstallation();
                showStatus();
                SetTimer(window_, kStatusTimer, 250, nullptr);
                return TRUE;
            case WM_COMMAND: command(LOWORD(w), HIWORD(w)); return TRUE;
            case WM_TIMER: timer(w); return TRUE;
            case WM_DEVICECHANGE:
                // Windows sends several of these while a device settles.
                if (w == DBT_DEVNODES_CHANGED) SetTimer(window_, kDevicesTimer, 700, nullptr);
                return TRUE;
            case WM_ACTIVATE:
                // The default devices may have been changed in the meantime.
                if (LOWORD(w) != WA_INACTIVE) SetTimer(window_, kDevicesTimer, 200, nullptr);
                return FALSE;
            case WM_DESTROY: tester_.stop(); return FALSE;
            default: (void)l; return FALSE;
        }
    }

    void command(int id, int event) {
        if (filling_) return;
        const bool selected = event == CBN_SELCHANGE, typed = event == CBN_EDITCHANGE;
        switch (id) {
            case IDC_OUTPUT:
                if (!selected) return;
                chooseOutput(shown_, outputs_.items[selection(id)].value);
                fillInputs();
                fillRates();
                return changed();
            case IDC_INPUT:
                if (!selected) return;
                chooseInput(shown_, inputs_.items[selection(id)].value);
                fillRates();
                return changed();
            case IDC_RATE:
                if (!selected) return;
                shown_.sampleRate = rates_[selection(id)];
                return changed();
            case IDC_BUFFER:
            case IDC_MARGIN:
                if (!selected && !typed) return;
                (id == IDC_BUFFER ? buffer_ : margin_) = selected ? itemText(id, selection(id)) : textOf(id);
                return changed();
            case IDC_MAX_MARGIN:
                if (event == EN_CHANGE) changed();
                return;
            case IDC_ADAPTIVE:
                shown_.adaptive = Button_GetCheck(item(id)) == BST_CHECKED;
                return changed();
            case IDC_SLEEP:
                shown_.allowSleep = Button_GetCheck(item(id)) == BST_CHECKED;
                return changed();
            case IDC_CORE:
                if (!selected) return;
                shown_.core = static_cast<int>(selection(id)) - 1;
                return changed();
            case IDC_TEST: return tester_.running() ? stopTest() : startTest();
            case IDC_INSTALL: return install();
            case IDC_REPORT: return copyReport();
            case IDC_DEFAULTS:
                shown_ = {};
                fill();
                return changed();
            case IDC_APPLY: apply(); return;
            case IDOK:
                if (apply()) EndDialog(window_, IDOK);
                return;
            case IDCANCEL: EndDialog(window_, IDCANCEL); return;
        }
    }

    void timer(UINT_PTR id) {
        if (id == kStatusTimer) return showStatus();
        KillTimer(window_, id);
        if (id == kDevicesTimer) {
            auto now = hardware_.list();
            if (now == devices_) return;  // leaves an open list alone
            devices_ = std::move(now);
            fillOutputs();
            fillInputs();
            fillRates();
            showHints();
        } else if (id == kRestartTimer && tester_.running()) {
            // A number that is half typed keeps the test as it is.
            if (const auto s = settings(false)) runTest(*s);
        }
    }

    // ---- showing settings -----------------------------------------------------------------------

    void fill() {
        fillOutputs();
        fillInputs();
        fillRates();
        filling_ = true;
        fillEditable(IDC_BUFFER, kBufferSizes, buffer_ = std::to_string(shown_.preferredBuffer));
        fillEditable(IDC_MARGIN, kMargins, margin_ = formatNumber(shown_.lead));
        Edit_LimitText(item(IDC_MAX_MARGIN), 8);
        SetWindowTextA(item(IDC_MAX_MARGIN), formatNumber(shown_.maxLead).c_str());
        Button_SetCheck(item(IDC_ADAPTIVE), shown_.adaptive ? BST_CHECKED : BST_UNCHECKED);
        Button_SetCheck(item(IDC_SLEEP), shown_.allowSleep ? BST_CHECKED : BST_UNCHECKED);
        std::vector<std::string> cores{"Automatic"};
        const int count = std::max(static_cast<int>(rt::coreCount()), shown_.core + 1);
        for (int i = 0; i < count; ++i) cores.push_back("CPU " + std::to_string(i));
        fillList(IDC_CORE, cores, static_cast<std::size_t>(shown_.core + 1));
        filling_ = false;
        showHints();
    }

    void fillOutputs() {
        outputs_ = outputChoices(devices_, shown_);
        fillList(IDC_OUTPUT, labels(outputs_), outputs_.selected);
    }

    void fillInputs() {
        inputs_ = inputChoices(devices_, shown_);
        fillList(IDC_INPUT, labels(inputs_), inputs_.selected);
        EnableWindow(item(IDC_INPUT), !isSimulated(shown_));
    }

    void fillRates() {
        rates_ = sampleRates(shown_, hardware_.create);
        if (std::find(rates_.begin(), rates_.end(), shown_.sampleRate) == rates_.end()) {
            // Not one of the usual ones, or more than this device can do. The driver falls back by itself.
            rates_.push_back(shown_.sampleRate);
            std::sort(rates_.begin(), rates_.end());
        }
        std::vector<std::string> texts;
        for (double r : rates_) texts.push_back(formatNumber(r) + " Hz");
        const auto at = std::find(rates_.begin(), rates_.end(), shown_.sampleRate);
        fillList(IDC_RATE, texts, static_cast<std::size_t>(at - rates_.begin()));
    }

    void showHints() {
        const auto block = parseWhole(buffer_, 1, kMaxBuffer);
        SetWindowTextA(item(IDC_BUFFER_HINT), bufferHint(block, shown_.sampleRate).c_str());
        SetWindowTextA(item(IDC_MARGIN_HINT), marginHint(parseNumber(margin_, 0, kMaxLeadBlocks), block, shown_.sampleRate).c_str());
        EnableWindow(item(IDC_MAX_MARGIN), shown_.adaptive);
        EnableWindow(item(IDC_MAX_MARGIN_UNIT), shown_.adaptive);
        const auto now = settings(false);
        enable(IDC_APPLY, !now || *now != saved_);
    }

    void changed() {
        testError_.clear();
        showHints();
        if (tester_.running()) SetTimer(window_, kRestartTimer, 500, nullptr);
    }

    // ---- reading them back ----------------------------------------------------------------------

    // The settings as shown. With `explain`, tells the user about the first one that is not valid.
    std::optional<Settings> settings(bool explain) {
        Settings s = shown_;
        const auto invalid = [&](int id, const wchar_t* text) {
            if (explain) {
                SetFocus(item(id));
                MessageBoxW(window_, text, L"HYPER-ASIO", MB_OK | MB_ICONWARNING);
            }
            return std::nullopt;
        };
        if (!isSimulated(s) && s.renderDevice == kNone && s.captureDevice == kNone)
            return invalid(IDC_OUTPUT, L"Choose an output or an input device.");
        const auto block = parseWhole(buffer_, 1, kMaxBuffer);
        if (!block) return invalid(IDC_BUFFER, L"The buffer size has to be a whole number from 1 to 4096.");
        s.preferredBuffer = *block;
        // Shown rounded, so only what was edited is read back.
        if (margin_ != formatNumber(s.lead)) {
            const auto lead = parseNumber(margin_, 0, kMaxLeadBlocks);
            if (!lead) return invalid(IDC_MARGIN, L"The safety margin has to be a number from 0 to 4.");
            s.lead = *lead;
        }
        const std::string limit = textOf(IDC_MAX_MARGIN);
        if (s.adaptive && limit != formatNumber(s.maxLead)) {
            const auto max = parseNumber(limit, 0, kMaxLeadLimit);
            if (!max) return invalid(IDC_MAX_MARGIN, L"The limit for the margin has to be a number from 0 to 4096.");
            s.maxLead = *max;
        }
        return s;
    }

    bool apply() {
        const auto s = settings(true);
        if (!s) return false;
        if (*s == saved_) return true;
        if (!saveSettings(*s)) {
            MessageBoxW(window_, L"The settings could not be saved.", L"HYPER-ASIO", MB_OK | MB_ICONERROR);
            return false;
        }
        saved_ = shown_ = *s;
        showHints();
        return true;
    }

    // ---- test and status ------------------------------------------------------------------------

    void startTest() {
        if (const auto s = settings(true)) runTest(*s);
    }

    void runTest(const Settings& s) {
        testError_.clear();
        const HCURSOR old = SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32514 /* IDC_WAIT */)));
        if (!tester_.start(s, hardware_.create, testError_)) testError_ = "The test could not start. " + testError_;
        SetCursor(old);
        showTest();
    }

    void stopTest() {
        tester_.stop();
        showTest();
    }

    void showTest() {
        SetWindowTextW(item(IDC_TEST), tester_.running() ? L"Stop &test" : L"&Test");
        showStatus();
    }

    void showStatus() {
        auto status = readStatus();
        const bool own = tester_.running();
        if (status && (status->process == GetCurrentProcessId()) != own) status.reset();
        const std::string text = !status && !own && !testError_.empty() ? testError_ : statusText(status, own);
        if (text != textOf(IDC_STATUS)) SetWindowTextA(item(IDC_STATUS), text.c_str());
    }

    // ---- installation ---------------------------------------------------------------------------

    void showInstallation() {
        const Installation i = installation();
        const bool other = !i.registered.empty() && !i.current();
        const std::wstring text = i.current()         ? L"The driver is installed."
                                  : other             ? L"Installed: " + i.registered
                                  : i.ours.empty()    ? L"hyperasio.dll is missing. Keep it next to this program."
                                                      : L"Not installed yet. Programs cannot see the driver.";
        SetWindowTextW(item(IDC_DRIVER), text.c_str());
        SetWindowTextW(item(IDC_INSTALL), i.current() ? L"U&ninstall" : other ? L"Use this o&ne" : L"I&nstall");
        SendMessageW(item(IDC_INSTALL), BCM_SETSHIELD, 0, TRUE);
        enable(IDC_INSTALL, !i.ours.empty());
    }

    void install() {
        const Installation before = installation();
        const bool add = !before.current();
        if (!registerDriver(window_, before.ours, add) && GetLastError() != ERROR_CANCELLED)
            MessageBoxW(window_, add ? L"The driver could not be installed." : L"The driver could not be removed.", L"HYPER-ASIO",
                        MB_OK | MB_ICONERROR);
        showInstallation();
    }

    // ---- report ---------------------------------------------------------------------------------

    void copyReport() {
        const HCURSOR old = SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32514 /* IDC_WAIT */)));
        std::string text;
        for (const char c : hardware_.report()) text += c == '\n' ? std::string("\r\n") : std::string(1, c);
        SetCursor(old);
        const bool ok = toClipboard(text);
        MessageBoxW(window_,
                    ok ? L"A list of this computer's audio devices is now in the clipboard. Paste it where you ask for help.\n\n"
                         L"It holds the names and types of these devices, the Windows version and the settings."
                       : L"The clipboard is in use by another program. Try again.",
                    L"HYPER-ASIO", MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
    }

    bool toClipboard(const std::string& text) const {
        const int n = MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, nullptr, 0);
        const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(n) * sizeof(wchar_t));
        if (!memory) return false;
        MultiByteToWideChar(CP_ACP, 0, text.c_str(), -1, static_cast<wchar_t*>(GlobalLock(memory)), n);
        GlobalUnlock(memory);
        if (OpenClipboard(window_)) {
            EmptyClipboard();
            const bool taken = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
            CloseClipboard();
            if (taken) return true;  // the memory is Windows' now
        }
        GlobalFree(memory);
        return false;
    }

    // ---- controls -------------------------------------------------------------------------------

    HWND item(int id) const { return GetDlgItem(window_, id); }

    // A disabled control must not keep the keyboard focus.
    void enable(int id, bool on) {
        if (!on && GetFocus() == item(id)) SendMessageW(window_, WM_NEXTDLGCTL, 0, FALSE);
        EnableWindow(item(id), on);
    }

    std::string textOf(int id) const {
        char text[1024] = {};
        GetWindowTextA(item(id), text, sizeof text);
        return text;
    }

    std::string itemText(int id, std::size_t index) const {
        std::string text(static_cast<std::size_t>(std::max<LRESULT>(0, SendMessageA(item(id), CB_GETLBTEXTLEN, index, 0))) + 1, '\0');
        SendMessageA(item(id), CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(text.data()));
        return text.c_str();
    }

    std::size_t selection(int id) const { return static_cast<std::size_t>(std::max(0, ComboBox_GetCurSel(item(id)))); }

    static std::vector<std::string> labels(const Choices& c) {
        std::vector<std::string> v;
        for (const Choice& i : c.items) v.push_back(i.label);
        return v;
    }

    void fillList(int id, const std::vector<std::string>& texts, std::size_t selected) {
        const HWND box = item(id);
        SetWindowRedraw(box, FALSE);
        ComboBox_ResetContent(box);
        for (const std::string& t : texts) SendMessageA(box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t.c_str()));
        ComboBox_SetCurSel(box, static_cast<int>(selected));
        SetWindowRedraw(box, TRUE);
        InvalidateRect(box, nullptr, TRUE);
    }

    template <class T, std::size_t N>
    void fillEditable(int id, const T (&values)[N], const std::string& text) {
        const HWND box = item(id);
        ComboBox_ResetContent(box);
        ComboBox_LimitText(box, 8);
        for (T v : values) SendMessageA(box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(formatNumber(static_cast<double>(v)).c_str()));
        SetWindowTextA(box, text.c_str());
    }

    const Hardware& hardware_;
    HWND window_ = nullptr;
    Settings saved_, shown_;  // shown_ lags behind the text fields, which settings() reads
    std::vector<DeviceDescription> devices_;
    Choices outputs_, inputs_;
    std::vector<double> rates_;
    std::string buffer_, margin_;
    bool filling_ = false;
    Tester tester_;
    std::string testError_;
};

}  // namespace

int run(HINSTANCE instance, const Hardware& hardware) {
    INITCOMMONCONTROLSEX controls{sizeof controls, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSEXW c{};
    c.cbSize = sizeof c;
    GetClassInfoExW(nullptr, L"#32770", &c);
    c.style &= ~static_cast<UINT>(CS_GLOBALCLASS);
    c.lpszClassName = kWindowClass;
    c.hInstance = instance;
    c.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_PANEL));
    c.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_PANEL), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                              GetSystemMetrics(SM_CYSMICON), 0));
    RegisterClassExW(&c);
    Panel panel(hardware);
    return DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_PANEL), nullptr, &Panel::procedure, reinterpret_cast<LPARAM>(&panel)) < 0 ? 1 : 0;
}

}  // namespace hyperasio::panel

#endif
