/// @file PtpSettings.cpp

#include "PtpSettings.h"
#include "../Json.h"
#include "../ReadFile.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>
#include <pwd.h>
#include <unistd.h>
#include <utility>
#include <variant>

namespace AES67 {
namespace Ptp {

namespace {

/// The text of the "servo" object, read on its own by readServo().
struct ObjectText {
    std::string text;
};

using Value = std::variant<std::string, long long, bool, ObjectText, std::vector<std::string>>;

/// A flat JSON object of strings, integers and booleans, the "servo" object
/// and the "expectedGrandmasters" array of strings: all ptp.json holds.
class FlatObjectParser {
public:
    explicit FlatObjectParser(const std::string& text) : text_(text) {}

    std::optional<std::map<std::string, Value>> parse(std::string& error) {
        std::map<std::string, Value> fields;
        skipSpace();
        if (!take('{')) return fail(error, "expected a JSON object");
        skipSpace();
        if (take('}')) return finish(fields, error);
        for (;;) {
            skipSpace();
            std::string key;
            if (!readString(key)) return fail(error, "expected a quoted key");
            skipSpace();
            if (!take(':')) return fail(error, "expected ':' after \"" + key + "\"");
            skipSpace();
            Value value;
            const bool isServo = key == "servo" && pos_ < text_.size() && text_[pos_] == '{';
            const bool isList = key == "expectedGrandmasters" && pos_ < text_.size() && text_[pos_] == '[';
            const bool read = isServo ? readObjectText(value) : isList ? readStrings(value) : readValue(value);
            if (!read) return fail(error, "unsupported value for \"" + key + "\"");
            fields[key] = value;
            skipSpace();
            if (take(',')) continue;
            if (take('}')) return finish(fields, error);
            return fail(error, "expected ',' or '}'");
        }
    }

private:
    std::optional<std::map<std::string, Value>> finish(std::map<std::string, Value>& fields, std::string& error) {
        skipSpace();
        if (pos_ != text_.size()) return fail(error, "text after the object");
        return fields;
    }

    static std::optional<std::map<std::string, Value>> fail(std::string& error, const std::string& reason) {
        error = reason;
        return std::nullopt;
    }

    void skipSpace() {
        while (pos_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[pos_]))) ++pos_;
    }

    bool take(char c) {
        if (pos_ < text_.size() && text_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool readString(std::string& out) {
        if (!take('"')) return false;
        while (pos_ < text_.size()) {
            const char c = text_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= text_.size()) return false;
                const char escaped = text_[pos_++];
                if (escaped != '"' && escaped != '\\' && escaped != '/') return false;  // no others needed
                out.push_back(escaped);
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    /// The text from '{' to the '}' that closes it. Only finds the end:
    /// whether what is between is valid JSON is for whoever reads it.
    bool readObjectText(Value& out) {
        const size_t start = pos_;
        size_t depth = 0;
        bool inString = false;
        for (; pos_ < text_.size(); ++pos_) {
            const char c = text_[pos_];
            if (inString) {
                if (c == '\\') ++pos_;
                else if (c == '"') inString = false;
            } else if (c == '"') {
                inString = true;
            } else if (c == '{') {
                ++depth;
            } else if (c == '}' && --depth == 0) {
                ++pos_;
                out = ObjectText{text_.substr(start, pos_ - start)};
                return true;
            }
        }
        return false;
    }

    /// An array of strings, from its '['
    bool readStrings(Value& out) {
        std::vector<std::string> strings;
        ++pos_;
        skipSpace();
        if (!take(']')) {
            do {
                skipSpace();
                strings.emplace_back();
                if (!readString(strings.back())) return false;
                skipSpace();
            } while (take(','));
            if (!take(']')) return false;
        }
        out = std::move(strings);
        return true;
    }

    bool readValue(Value& out) {
        if (pos_ >= text_.size()) return false;
        if (text_[pos_] == '"') {
            std::string s;
            if (!readString(s)) return false;
            out = s;
            return true;
        }
        if (text_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = true;
            return true;
        }
        if (text_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = false;
            return true;
        }
        const size_t start = pos_;
        if (text_[pos_] == '-') ++pos_;
        while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) ++pos_;
        if (pos_ == start || (pos_ == start + 1 && text_[start] == '-') || pos_ - start > 12) return false;
        out = std::strtoll(text_.substr(start, pos_ - start).c_str(), nullptr, 10);
        return true;
    }

    const std::string& text_;
    size_t pos_{0};
};

struct ServoSetting {
    const char* key;
    double Servo::Config::* value;
    double lowest;
    double highest;
};

// The servo's other limits are fixed, so each range stays where they still
// hold. TestPtpSettings checks the ranges against them.
constexpr ServoSetting kServoSettings[] = {
    // Lowest: at 1 Sync per second with one in five unqueued, 32 s holds
    // about the 6 Syncs on the line that hullLineSyncs asks for, and at the
    // slowest usual rate (one every 2 s) twice minSamples, so a lost Sync
    // doesn't cost the lock. Highest: the servo keeps every Sync in the window
    // and goes through all of them for each new one, so memory and work grow
    // with it. 128 s is twice what the default takes
    {"windowSeconds", &Servo::Config::windowSeconds, 32.0, 128.0},
    // Lowest: lockAgreementNs and delayLonePullNs, both 50 us. Under that, the
    // estimates may differ by more than the threshold while acquiring lock,
    // and one forged Delay_Resp could move the path delay by more than it.
    // Highest: a held lock takes Syncs within twice this as good. Over 250 us
    // that would pass the 0.5 ms at which a Sync counts as a spike or a step
    // (spikeThresholdNs, positiveStepThresholdNs, downStepThresholdNs)
    {"lockThresholdNs", &Servo::Config::lockThresholdNs, 50000.0, 250000.0},
    // Lowest: time to check another sender of the same grandmaster, which
    // takes 4 Delay_Req exchanges at about one a second, or for a link to
    // come back. Holdover itself starts after the Sync timeout, so this
    // doesn't shorten that. Highest: just under the longest window, as it
    // must be below the window in use (readServo). PtpClockSource also waits this long after a lost lock before it lets go
    // of the clock
    {"holdoverLimitSeconds", &Servo::Config::holdoverLimitSeconds, 10.0, 120.0},
    // Lowest: two clocks each 100 ppm off, in opposite directions. Highest:
    // the Syncs that confirm a step must agree within stepAgreementNs (1 ms,
    // plus the queueing seen on the path). The rate counts against that: at 1
    // Sync per second, 800 ppm takes 0.8 ms of it
    {"maxRateErrorPpm", &Servo::Config::maxRateErrorPpm, 200.0, 800.0},
};

// How far below the window the holdover limit goes when the file sets a
// window too short for the default limit and no limit: as far as the default
// limit (60 s) is below the default window (64 s)
constexpr double kHoldoverBelowWindowSeconds = 4.0;

/// Reads the "servo" object into `servo`. The longer a gap, the fewer Syncs
/// from before it the servo can still use, and the more easily it is Locked on
/// a poor line afterwards (#342). So the holdover limit must be below the
/// window: one the file sets is refused otherwise, and the default is lowered
/// to fit. Adds the keys it doesn't know to `unknownKeys`.
/// @return why it can't be used, or "".
std::string readServo(const std::string& text, Servo::Config& servo, std::vector<std::string>& unknownKeys) {
    std::string reason;
    const auto object = JsonValue::parse(text, &reason);
    if (!object) return "\"servo\" is not valid JSON " + reason;
    for (const auto& member : *object->asObject()) {
        const bool known = std::any_of(std::begin(kServoSettings), std::end(kServoSettings),
                                       [&](const ServoSetting& setting) { return member.key == setting.key; });
        if (!known) unknownKeys.push_back("servo." + member.key);
    }
    for (const ServoSetting& setting : kServoSettings) {
        const JsonValue* const value = object->find(setting.key);
        if (!value) continue;
        const std::string name = std::string("\"servo\": \"") + setting.key + "\"";
        if (value->type() != JsonValue::Type::Number) return name + " must be a number";
        // Empty for a number too large for a double
        const auto number = value->asDouble();
        if (!number || !(*number >= setting.lowest && *number <= setting.highest)) {
            char range[64];
            std::snprintf(range, sizeof(range), " must be %.0f to %.0f", setting.lowest, setting.highest);
            return name + range;
        }
        servo.*setting.value = *number;
    }
    if (servo.holdoverLimitSeconds >= servo.windowSeconds) {
        if (object->find("holdoverLimitSeconds")) {
            char why[128];
            std::snprintf(why, sizeof(why),
                          "\"servo\": \"holdoverLimitSeconds\" (%g) must be below \"windowSeconds\" (%g)",
                          servo.holdoverLimitSeconds, servo.windowSeconds);
            return why;
        }
        servo.holdoverLimitSeconds = servo.windowSeconds - kHoldoverBelowWindowSeconds;
    }
    return "";
}

/// A clock identity as the log writes it, "00-1D-C1-FF-FE-12-34-56". Colons
/// and lower case will do too.
std::optional<ClockIdentity> readIdentity(const std::string& text) {
    ClockIdentity identity;
    constexpr size_t kCharsPerByte = 3;  // two digits and a separator
    if (text.size() != identity.bytes.size() * kCharsPerByte - 1) return std::nullopt;
    for (size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        const bool separator = i % kCharsPerByte == kCharsPerByte - 1;
        if (separator ? (c != '-' && c != ':') : !std::isxdigit(c)) return std::nullopt;
    }
    for (size_t i = 0; i < identity.bytes.size(); ++i) {
        identity.bytes[i] =
            static_cast<uint8_t>(std::strtoul(text.substr(i * kCharsPerByte, 2).c_str(), nullptr, 16));
    }
    return identity;
}

std::string homeDirectory() {
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') return home;
    if (const passwd* pw = getpwuid(getuid())) return pw->pw_dir;
    return "";
}

} // namespace

Settings Settings::parse(const std::string& json, std::string* error) {
    std::string reason;
    auto fail = [&](const std::string& why) {
        if (error) *error = why;
        return Settings{};
    };
    const std::string text(withoutByteOrderMark(json));  // the parser keeps a reference to it
    const auto fields = FlatObjectParser(text).parse(reason);
    if (!fields) return fail(reason);

    Settings s;
    for (const auto& [key, value] : *fields) {
        if (key == "enabled") {
            if (!std::holds_alternative<bool>(value)) return fail("\"enabled\" must be true or false");
            s.enabled = std::get<bool>(value);
        } else if (key == "interface") {
            if (!std::holds_alternative<std::string>(value)) return fail("\"interface\" must be a string");
            s.networkInterface = std::get<std::string>(value);
        } else if (key == "domain") {
            if (!std::holds_alternative<long long>(value)) return fail("\"domain\" must be a number");
            const long long domain = std::get<long long>(value);
            if (domain < 0 || domain > 127) return fail("\"domain\" must be 0 to 127");
            s.domain = static_cast<uint8_t>(domain);
        } else if (key == "hybrid") {
            if (!std::holds_alternative<bool>(value)) return fail("\"hybrid\" must be true or false");
            s.unicastDelayRequests = std::get<bool>(value);
        } else if (key == "dscp") {
            if (!std::holds_alternative<long long>(value)) return fail("\"dscp\" must be a number");
            const long long dscp = std::get<long long>(value);
            if (dscp < 0 || dscp > 63) return fail("\"dscp\" must be 0 to 63");
            s.dscp = static_cast<uint8_t>(dscp);
        } else if (key == "kernelSendTime") {
            if (!std::holds_alternative<bool>(value)) return fail("\"kernelSendTime\" must be true or false");
            s.kernelSendTime = std::get<bool>(value);
        } else if (key == "grandmaster") {
            if (!std::holds_alternative<bool>(value)) return fail("\"grandmaster\" must be true or false");
            s.grandmaster = std::get<bool>(value);
        } else if (key == "peerDelay") {
            if (!std::holds_alternative<bool>(value)) return fail("\"peerDelay\" must be true or false");
            s.peerDelay = std::get<bool>(value);
        } else if (key == "expectedGrandmasters") {
            const auto* const names = std::get_if<std::vector<std::string>>(&value);
            // An empty list could mean any or none
            if (!names || names->empty()) return fail("\"expectedGrandmasters\" must be a list of one or more strings");
            for (const std::string& name : *names) {
                const auto identity = readIdentity(name);
                if (!identity) {
                    return fail("\"expectedGrandmasters\": \"" + name +
                                "\" is not a clock identity like \"00-1D-C1-FF-FE-12-34-56\"");
                }
                s.expectedGrandmasters.push_back(*identity);
            }
        } else if (key == "servo") {
            if (!std::holds_alternative<ObjectText>(value)) return fail("\"servo\" must be an object");
            const std::string why = readServo(std::get<ObjectText>(value).text, s.servo, s.unknownKeys);
            if (!why.empty()) return fail(why);
        } else {
            s.unknownKeys.push_back(key);  // no error, so a newer file still works here
        }
    }
    // Hybrid mode is about where Delay_Req goes, and with peerDelay there are none
    if (s.peerDelay && s.unicastDelayRequests) return fail("\"peerDelay\" and \"hybrid\" can't both be true");
    if (error) error->clear();
    return s;
}

std::optional<uint16_t> Settings::eventPortOverride() {
    const char* text = std::getenv("AES67_PTP_EVENT_PORT");
    if (!text || !std::isdigit(static_cast<unsigned char>(text[0]))) return std::nullopt;
    char* end = nullptr;
    const long port = std::strtol(text, &end, 10);
    if (*end != '\0' || port < 1024 || port > 65534) return std::nullopt;
    return static_cast<uint16_t>(port);
}

std::vector<std::string> Settings::searchPaths() {
    std::vector<std::string> paths;
    if (const char* override = std::getenv("AES67_PTP_CONFIG_PATH"); override && override[0] != '\0') {
        return {override};  // only this file: tests must never pick up a real one
    }
    const std::string home = homeDirectory();
    if (!home.empty()) {
        paths.push_back(home + "/Library/Application Support/AES67Driver/ptp.json");
    }
    paths.push_back("/Library/Application Support/AES67Driver/ptp.json");
    return paths;
}

Settings Settings::load(std::string* foundAt, std::string* error) {
    if (foundAt) foundAt->clear();
    if (error) error->clear();
    // A file that exists but cannot be opened is reported, not logged as missing. The
    // search still moves on, so a fallback file keeps working; the unreadable one is
    // reported only when no other file is found.
    std::string unreadablePath;
    std::string unreadableError;
    for (const auto& path : searchPaths()) {
        std::string contents;
        const int readError = readFileUpTo(path, kMaxFileBytes, contents);
        if (readError == EFBIG) {  // found but no use, like a malformed one
            if (foundAt) *foundAt = path;
            if (error) *error = "cannot read: " + readErrorText(readError, kMaxFileBytes);
            return Settings{};
        }
        if (readError != 0) {
            if (readError == ENOENT || readError == ENOTDIR) continue;
            if (unreadablePath.empty()) {
                unreadablePath = path;
                unreadableError = "cannot read: " + readErrorText(readError, kMaxFileBytes);
            }
            continue;
        }
        if (foundAt) *foundAt = path;
        return parse(contents, error);
    }
    if (!unreadablePath.empty()) {
        if (foundAt) *foundAt = unreadablePath;
        if (error) *error = unreadableError;
    }
    return Settings{};
}

} // namespace Ptp
} // namespace AES67
