/// @file RestartSettings.h
/// @brief The settings that the driver reads only when it loads (#27).

#pragma once

#include "../NetworkEngine/Json.h"
#include "../NetworkEngine/PTP/PtpSettings.h"
#include "../NetworkEngine/ReadFile.h"
#include "../NetworkEngine/StreamConfig.h"
#include <string>
#include <utility>
#include <vector>

namespace AES67 {

/// These settings as they are written in streams.json and ptp.json, to tell
/// which of them changed since the load. So one that is now written out with
/// its default value counts as changed too.
class RestartSettings {
public:
    static RestartSettings read() {
        RestartSettings settings;
        const JsonValue file =
            JsonValue::object(StreamConfigManager::fileSettings(StreamConfigManager().readText().value_or("")));
        for (const char* name : {"latencyMs", "rtcp", "clockSource", "deviceName"}) {
            const JsonValue* const value = file.find(name);
            settings.values_.emplace_back(name, value ? value->sorted().dump(0) : "");
        }
        settings.values_.emplace_back("ptp.json", ptpText());
        return settings;
    }

    /// The names of those that `now` has another value for.
    std::vector<std::string> changedIn(const RestartSettings& now) const {
        std::vector<std::string> changed;
        for (size_t i = 0; i < values_.size() && i < now.values_.size(); ++i) {
            if (values_[i].second != now.values_[i].second) changed.push_back(values_[i].first);
        }
        return changed;
    }

private:
    /// The first ptp.json there is, as Ptp::Settings::load() takes it, with its members by key and
    /// without spaces and line breaks: setup can write the same settings in another order.
    static std::string ptpText() {
        for (const auto& path : Ptp::Settings::searchPaths()) {
            std::string text;
            const int error = readFileUpTo(path, Ptp::Settings::kMaxFileBytes, text);
            if (error == ENOENT || error == ENOTDIR) continue;
            const auto json = JsonValue::parse(withoutByteOrderMark(text));
            return json ? json->sorted().dump(0) : text;
        }
        return "";
    }

    std::vector<std::pair<std::string, std::string>> values_;
};

} // namespace AES67
