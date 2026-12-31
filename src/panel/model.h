// What the control panel shows and how that maps to the settings. No window code in here.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/device.h"
#include "driver/driver.h"
#include "driver/settings.h"
#include "driver/status.h"

namespace hyperasio::panel {

struct Choice {
    std::string label;
    std::string value;
};
struct Choices {
    std::vector<Choice> items;
    std::size_t selected = 0;
};

// Values of a Choice besides device names and the empty string, which leaves it to the driver.
inline constexpr char kNone[] = "none";
inline constexpr char kSimulated[] = "\x01simulated";

Choices outputChoices(const std::vector<DeviceDescription>& devices, const Settings& s);
Choices inputChoices(const std::vector<DeviceDescription>& devices, const Settings& s);
void chooseOutput(Settings& s, const std::string& value);
void chooseInput(Settings& s, const std::string& value);
inline bool isSimulated(const Settings& s) { return s.backend == "sim"; }

// The usual rates the chosen devices can run at; all of them if the devices are not there to ask.
std::vector<double> sampleRates(const Settings& s, Driver::DeviceFactory factory);

inline constexpr long kBufferSizes[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096};
inline constexpr double kMargins[] = {0.05, 0.1, 0.25, 0.5, 1, 2};

// Accepts a decimal point or comma. Empty if the text is not a number in the range.
std::optional<double> parseNumber(std::string_view text, double lo, double hi);
std::optional<long> parseWhole(std::string_view text, long lo, long hi);
std::string formatNumber(double v);

std::string milliseconds(double samples, double rate);
std::string bufferHint(std::optional<long> block, double rate);
std::string marginHint(std::optional<double> lead, std::optional<long> block, double rate);

// `own`: the panel's test is what is playing.
std::string statusText(const std::optional<LiveStatus>& status, bool own);

}  // namespace hyperasio::panel
