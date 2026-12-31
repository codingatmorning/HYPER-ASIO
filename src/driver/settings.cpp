#include "driver/settings.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace hyperasio {

namespace {

constexpr char kKey[] = "Software\\HYPER-ASIO";

// from_chars, because strtod follows the locale of whatever host loaded the driver.
template <class T>
void parse(const char* name, T& value, T lo, T hi) {
    const auto text = readSetting(name);
    if (!text) return;
    T v{};
    const auto r = std::from_chars(text->data(), text->data() + text->size(), v);
    if (r.ec == std::errc() && r.ptr == text->data() + text->size() && v >= lo && v <= hi) value = v;
}

void parse(const char* name, bool& value) {
    if (const auto text = readSetting(name)) value = *text == "1" || *text == "true" || *text == "yes";
}

void parse(const char* name, std::string& value) {
    if (auto text = readSetting(name)) value = std::move(*text);
}

}  // namespace

std::optional<std::string> readSetting(const char* name) {
    std::string env = "HYPERASIO_";
    for (const char* p = name; *p; ++p) env += static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
    if (const char* v = std::getenv(env.c_str())) return std::string(v);
#if defined(_WIN32)
    char buf[512];
    DWORD size = sizeof buf;
    if (RegGetValueA(HKEY_CURRENT_USER, kKey, name, RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS)
        return std::string(buf);
#endif
    return std::nullopt;
}

bool writeSetting([[maybe_unused]] const char* name, [[maybe_unused]] const std::string& value) {
#if defined(_WIN32)
    return RegSetKeyValueA(HKEY_CURRENT_USER, kKey, name, REG_SZ, value.c_str(), static_cast<DWORD>(value.size() + 1)) ==
           ERROR_SUCCESS;
#else
    return false;
#endif
}

Settings loadSettings() {
    Settings s;
    parse("Backend", s.backend);
    parse("RenderDevice", s.renderDevice);
    parse("CaptureDevice", s.captureDevice);
    parse("SampleRate", s.sampleRate, 8000.0, 768000.0);
    parse("PreferredBuffer", s.preferredBuffer, 1L, 4096L);
    parse("Lead", s.lead, 0.0, 4.0);
    parse("Adaptive", s.adaptive);
    parse("MaxLead", s.maxLead, 0.0, 4096.0);
    parse("Core", s.core, -1, 1023);
    parse("AllowSleep", s.allowSleep);
    return s;
}

}  // namespace hyperasio
