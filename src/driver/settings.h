// User settings: HKEY_CURRENT_USER\Software\HYPER-ASIO, overridden by HYPERASIO_<NAME> environment
// variables. All values are strings.
#pragma once

#include <optional>
#include <string>

namespace hyperasio {

inline constexpr long kMaxBuffer = 4096;       // samples
inline constexpr double kMaxLeadBlocks = 4.0;  // blocks
inline constexpr double kMaxLeadLimit = 4096.0;  // samples

struct Settings {
    std::string backend = "wavert";  // "wavert" or "sim"
    std::string renderDevice;        // device name or part of it; empty: first one found; "none": off
    std::string captureDevice;       // same; empty: the one belonging to the render device
    double sampleRate = 48000.0;
    long preferredBuffer = 1;
    double lead = 0.1;     // how long before its fetch a block is committed, in blocks
    bool adaptive = true;  // let the lead grow if the system cannot sustain it
    double maxLead = 64.0; // where that growth stops, in samples on top of one block
    int core = -1;         // CPU for the audio thread, -1: choose
    bool allowSleep = true;  // sleep between blocks when they are milliseconds apart

    bool operator==(const Settings&) const = default;
};

Settings loadSettings();
// Stores what differs from the defaults and removes the rest.
bool saveSettings(const Settings& settings);

std::optional<std::string> readSetting(const char* name);
bool writeSetting(const char* name, const std::string& value);
// Registry path below HKEY_CURRENT_USER. Tests point it elsewhere.
std::string& settingsKey();

}  // namespace hyperasio
