//
// TestPtpSettings.cpp
// AES67 macOS Driver
// PTP settings (ptp.json): off unless a valid file turns PTP on.
//

#include "../NetworkEngine/PTP/PtpSettings.h"
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <unistd.h>

using namespace AES67::Ptp;

namespace {

int checksPassed = 0;
int checksFailed = 0;

#define CHECK(condition, message)                                              \
    do {                                                                       \
        if (condition) {                                                       \
            ++checksPassed;                                                    \
        } else {                                                               \
            ++checksFailed;                                                    \
            std::cerr << "  FAIL: " << message << " (" << __FILE__ << ":"      \
                      << __LINE__ << ")" << std::endl;                         \
        }                                                                      \
    } while (0)

void testParsesAllFields() {
    std::cout << "A full settings file" << std::endl;
    const Settings s =
        Settings::parse(R"({ "enabled": true, "interface": "en7", "domain": 5, "hybrid": true, "dscp": 10 })");
    CHECK(s.enabled && s.networkInterface == "en7" && s.domain == 5 && s.unicastDelayRequests && s.dscp == 10,
          "every field is read");
}

void testDefaults() {
    std::cout << "Missing fields take defaults; PTP stays off unless enabled" << std::endl;
    const Settings none = Settings::parse("{}");
    CHECK(!none.enabled && none.networkInterface.empty() && none.domain == 0 && !none.unicastDelayRequests,
          "an empty object is all defaults, PTP off");
    CHECK(none.dscp == 46, "PTP packets are marked EF (46) by default, got " << int(none.dscp));
    CHECK(!none.kernelSendTime, "t3 is the user-space time by default (#122)");
    CHECK(!none.peerDelay, "the delay is measured end to end by default (#349)");
    CHECK(!none.grandmaster, "the Mac is never the grandmaster unless asked (#380)");
    const Settings on = Settings::parse(R"({"enabled":true})");
    CHECK(!on.grandmaster, "nor when only PTP is on");
    CHECK(on.enabled && on.networkInterface.empty() && on.domain == 0 && !on.unicastDelayRequests,
          "enabled alone: the interface that routes the PTP group, domain 0, multicast Delay_Req");
    const Settings off = Settings::parse(R"({"enabled": false, "interface": "en0"})");
    CHECK(!off.enabled, "enabled false is off");
    std::string error;
    const Settings marked = Settings::parse("\xEF\xBB\xBF{\"enabled\": true, \"domain\": 3}", &error);
    CHECK(marked.enabled && marked.domain == 3 && error.empty(), "a byte order mark is skipped (#629): " << error);
}

void testRejectsBadFiles() {
    std::cout << "Anything malformed leaves PTP off, with a reason" << std::endl;
    const char* bad[] = {
        "",                                          // empty
        "not json",                                  // not an object
        R"({"enabled": true, "domain": 128})",       // domain out of range
        R"({"enabled": true, "domain": -1})",
        R"({"enabled": true, "domain": "zero"})",    // wrong type
        R"({"enabled": "yes"})",
        R"({"enabled": true, "interface": 7})",
        R"({"enabled": true, "hybrid": 1})",
        R"({"enabled": true, "dscp": 64})",          // DSCP is 6 bits
        R"({"enabled": true, "dscp": -1})",
        R"({"enabled": true, "dscp": "46"})",
        R"({"enabled": true, "kernelSendTime": 1})",
        R"({"enabled": true, "grandmaster": "yes"})",
        R"({"enabled": true, "peerDelay": 1})",
        R"({"enabled": true, "hybrid": true, "peerDelay": true})",  // Delay_Req to the master, and none at all
        R"({"enabled": true, "expectedGrandmasters": "00-1D-C1-FF-FE-12-34-56"})",  // not a list
        R"({"enabled": true, "expectedGrandmasters": []})",
        R"({"enabled": true, "expectedGrandmasters": [7]})",
        R"({"enabled": true, "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56",]})",
        R"({"enabled": true, "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56")",
        R"({"enabled": true, "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34"]})",
        R"({"enabled": true, "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-5G"]})",
        R"({"enabled": true, "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56", ""]})",
        R"({"enabled": true, "domain": 0)",          // unterminated
    };
    for (const char* json : bad) {
        std::string error;
        const Settings s = Settings::parse(json, &error);
        CHECK(!s.enabled && !error.empty(), "off for: " << json << " (error: '" << error << "')");
    }
    std::string error;
    Settings::parse(R"({"enabled": true, "domain": 127, "interface": "192.168.1.20"})", &error);
    CHECK(error.empty(), "domain 127 and an address are fine (" << error << ")");
    Settings::parse(R"({"enabled": true, "dscp": 64})", &error);
    CHECK(error == "\"dscp\" must be 0 to 63", "a DSCP over 63 says why (" << error << ")");
    const Settings edges = Settings::parse(R"({"enabled": true, "dscp": 63})", &error);
    CHECK(error.empty() && edges.dscp == 63, "DSCP 63 is fine (" << error << ")");
    CHECK(Settings::parse(R"({"enabled": true, "dscp": 0})").dscp == 0, "DSCP 0 is fine");
    CHECK(Settings::parse(R"({"enabled": true, "kernelSendTime": true})").kernelSendTime,
          "kernelSendTime true turns the kernel t3 on");
    CHECK(Settings::parse(R"({"enabled": true, "grandmaster": true})").grandmaster, "grandmaster true allows it");
    CHECK(Settings::parse(R"({"enabled": true, "hybrid": false, "peerDelay": true})").peerDelay,
          "peerDelay true turns peer-to-peer delay on (#349)");
    CHECK(Settings::parse(R"({"enabled": true, "hybrid": true, "peerDelay": false})").unicastDelayRequests,
          "and false leaves hybrid mode alone");
}

// #150: the only grandmasters to follow
void testExpectedGrandmasters() {
    std::cout << "expectedGrandmasters is a list of clock identities, empty by default" << std::endl;
    CHECK(Settings::parse(R"({"enabled": true})").expectedGrandmasters.empty(), "any grandmaster by default");
    std::string error;
    const Settings s = Settings::parse(
        R"({"enabled": true, "expectedGrandmasters": [ "00-1D-C1-FF-FE-12-34-56" , "aa:bb:cc:ff:fe:00:00:01"], "domain": 2})",
        &error);
    const std::vector<ClockIdentity> expected{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x12, 0x34, 0x56}},
                                              ClockIdentity{{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x00, 0x00, 0x01}}};
    CHECK(s.enabled && s.expectedGrandmasters == expected && s.domain == 2, "both are read (" << error << ")");
    Settings::parse(R"({"enabled": true, "expectedGrandmasters": ["here"]})", &error);
    CHECK(error.find("\"here\" is not a clock identity") != std::string::npos, "a bad one is named (" << error << ")");
}

// #419: a misspelled setting must not go unnoticed, but a newer file still works
void testUnknownKeysAreReported() {
    std::cout << "#419: keys this version doesn't know are listed, and change nothing" << std::endl;
    std::string error;
    const Settings s = Settings::parse(
        R"({"enabled": true, "expectedGrandmaster": "00-1D-C1-FF-FE-12-34-56", "domain": 2,
            "servo": {"windowSecond": 40, "lockThresholdNs": 150000}})",
        &error);
    CHECK(s.enabled && error.empty() && s.domain == 2 && s.expectedGrandmasters.empty() &&
              s.servo.lockThresholdNs == 150000.0 && s.servo.windowSeconds == Servo::Config{}.windowSeconds,
          "PTP is on with the settings it knows (" << error << ")");
    CHECK(s.unknownKeys == (std::vector<std::string>{"expectedGrandmaster", "servo.windowSecond"}),
          "both misspelled ones are listed (" << s.unknownKeys.size() << ")");
    CHECK(Settings::parse(R"({"enabeld": true})").unknownKeys == std::vector<std::string>{"enabeld"},
          "also when PTP is off");
    const Settings known = Settings::parse(
        R"({"enabled": true, "interface": "en0", "domain": 0, "hybrid": false, "dscp": 46, "kernelSendTime": false,
            "grandmaster": false, "peerDelay": false, "expectedGrandmasters": ["00-1D-C1-FF-FE-12-34-56"],
            "servo": {"windowSeconds": 64, "lockThresholdNs": 100000, "holdoverLimitSeconds": 60, "maxRateErrorPpm": 500}})",
        &error);
    CHECK(known.enabled && known.unknownKeys.empty(), "none in a file with every setting (" << error << ")");
    // A list under any other name has always left PTP off
    CHECK(!Settings::parse(R"({"enabled": true, "expectedGrandmaster": ["00-1D-C1-FF-FE-12-34-56"]})", &error).enabled &&
              error.find("\"expectedGrandmaster\"") != std::string::npos,
          "a misspelled list leaves PTP off, and the reason names it (" << error << ")");
}

// The four settings ptp.json can change, in the order it lists them
struct Tuning {
    double window, lock, holdover, rate;
    bool operator==(const Tuning& o) const {
        return window == o.window && lock == o.lock && holdover == o.holdover && rate == o.rate;
    }
};

Tuning tuningOf(const Servo::Config& c) {
    return {c.windowSeconds, c.lockThresholdNs, c.holdoverLimitSeconds, c.maxRateErrorPpm};
}

std::string withServo(const std::string& servo) { return R"({"enabled": true, "servo": )" + servo + "}"; }

void testServoSettingsAreRead() {
    std::cout << "\"servo\": each setting present is used, each one absent keeps its default" << std::endl;
    const Tuning defaults = tuningOf(Servo::Config{});
    CHECK((defaults == Tuning{64.0, 100000.0, 60.0, 500.0}), "the defaults are the ones in Docs/StreamConfig.md");
    const struct {
        const char* name;
        std::string json;
        Tuning expected;
    } cases[] = {
        {"absent", R"({"enabled": true})", defaults},
        {"empty", withServo("{}"), defaults},
        {"empty, spaced", withServo("{ \n }"), defaults},
        {"full", withServo(R"({"windowSeconds": 96.5, "lockThresholdNs": 1.5e5, "holdoverLimitSeconds": 30,
                               "maxRateErrorPpm": 250.0})"),
         {96.5, 150000.0, 30.0, 250.0}},
        {"window only", withServo(R"({"windowSeconds": 80})"), {80.0, defaults.lock, defaults.holdover, defaults.rate}},
        {"lock only", withServo(R"({"lockThresholdNs": 50000})"),
         {defaults.window, 50000.0, defaults.holdover, defaults.rate}},
        {"holdover only", withServo(R"({"holdoverLimitSeconds": 20})"),
         {defaults.window, defaults.lock, 20.0, defaults.rate}},
        {"rate only", withServo(R"({"maxRateErrorPpm": 800})"),
         {defaults.window, defaults.lock, defaults.holdover, 800.0}},
        {"unknown settings ignored, whatever they hold",
         withServo(R"({"later": {"a": ["}", "\""], "b": null}, "windowSeconds": 80})"),
         {80.0, defaults.lock, defaults.holdover, defaults.rate}},
        {"the last of a repeated setting", withServo(R"({"windowSeconds": 5, "windowSeconds": 80})"),
         {80.0, defaults.lock, defaults.holdover, defaults.rate}},
    };
    for (const auto& c : cases) {
        std::string error;
        const Settings s = Settings::parse(c.json, &error);
        CHECK(s.enabled && error.empty() && tuningOf(s.servo) == c.expected, c.name << " (" << error << ")");
    }
    std::string error;
    const Settings after = Settings::parse(
        R"({"enabled": true, "servo": {"windowSeconds": 40}, "domain": 3, "interface": "en7"})", &error);
    CHECK(after.enabled && after.domain == 3 && after.networkInterface == "en7" && after.servo.windowSeconds == 40.0,
          "the fields after \"servo\" are read (" << error << ")");
}

// The longer a gap, the fewer Syncs from before it the servo can still use
// (#342), so the holdover limit must be below the window
void testHoldoverLimitStaysBelowTheWindow() {
    std::cout << "\"servo\": the holdover limit stays below the window" << std::endl;
    const struct {
        const char* servo;
        double window, holdover;
    } used[] = {
        // Left out: the default where it fits, or 4 s below the window
        {R"({})", 64.0, 60.0},
        {R"({"windowSeconds": 60.5})", 60.5, 60.0},
        {R"({"windowSeconds": 60})", 60.0, 56.0},
        {R"({"windowSeconds": 32})", 32.0, 28.0},
        {R"({"windowSeconds": 40, "lockThresholdNs": 150000})", 40.0, 36.0},
        // Set: as it is, up to just below the window
        {R"({"holdoverLimitSeconds": 63.9})", 64.0, 63.9},
        {R"({"windowSeconds": 32, "holdoverLimitSeconds": 31.9})", 32.0, 31.9},
        {R"({"holdoverLimitSeconds": 60, "windowSeconds": 60.5})", 60.5, 60.0},
    };
    for (const auto& c : used) {
        std::string error;
        const Settings s = Settings::parse(withServo(c.servo), &error);
        CHECK(s.enabled && error.empty() && s.servo.windowSeconds == c.window &&
                  s.servo.holdoverLimitSeconds == c.holdover,
              c.servo << ": window " << s.servo.windowSeconds << " s, holdover limit "
                      << s.servo.holdoverLimitSeconds << " s (" << error << ")");
    }
    for (const char* servo : {R"({"holdoverLimitSeconds": 64})", R"({"holdoverLimitSeconds": 120})",
                              R"({"windowSeconds": 60, "holdoverLimitSeconds": 60})",
                              R"({"holdoverLimitSeconds": 33, "windowSeconds": 32})"}) {
        std::string error;
        const Settings s = Settings::parse(withServo(servo), &error);
        CHECK(!s.enabled && error.find("\"holdoverLimitSeconds\"") != std::string::npos &&
                  error.find("must be below \"windowSeconds\"") != std::string::npos,
              "off for: " << servo << " (error: '" << error << "')");
    }
}

void testBadServoSettingsLeavePtpOff() {
    std::cout << "\"servo\": a bad setting leaves PTP off, with a reason, as for the other fields" << std::endl;
    const auto refused = [](const std::string& json, const std::string& reason) {
        std::string error;
        const Settings s = Settings::parse(json, &error);
        CHECK(!s.enabled && error.find(reason) != std::string::npos && tuningOf(s.servo) == tuningOf(Servo::Config{}),
              "off and all defaults for: " << json << " (error: '" << error << "')");
    };
    for (const char* servo : {"5", "true", "\"fast\""}) refused(withServo(servo), "\"servo\" must be an object");
    for (const char* servo : {"null", "[]", "[{}]", "{\"a\": \"}", "{\"a\\"}) {
        refused(withServo(servo), "unsupported value for \"servo\"");
    }
    refused(withServo("{"), "expected ',' or '}'");  // its '}' closes "servo", and the file has none
    for (const char* servo : {"{windowSeconds: 64}", "{\"windowSeconds\" 64}", "{\"windowSeconds\": 64,}"}) {
        refused(withServo(servo), "\"servo\" is not valid JSON");
    }
    const struct {
        const char* key;
        const char* range;
        const char* below;
        const char* above;
        const char* lowest;
        const char* highest;
    } settings[] = {
        {"windowSeconds", "32 to 128", "31.999", "128.001", "32", "128"},
        {"lockThresholdNs", "50000 to 250000", "49999", "250001", "50000", "250000"},
        {"holdoverLimitSeconds", "10 to 120", "9.99", "120.01", "10", "120"},
        {"maxRateErrorPpm", "200 to 800", "199.9", "800.1", "200", "800"},
    };
    for (const auto& s : settings) {
        const auto json = [&s](const std::string& value) {
            return withServo("{\"" + std::string(s.key) + "\": " + value + "}");
        };
        const std::string name = "\"servo\": \"" + std::string(s.key) + "\"";
        for (const char* value : {"\"64\"", "true", "null", "[64]", "{}"}) {
            refused(json(value), name + " must be a number");
        }
        for (const char* value : {"-1", "-0.0", "0", "1e999", "-1e999", "1e-999", "1e300", s.below, s.above}) {
            refused(json(value), name + " must be " + s.range);
        }
        // Not JSON numbers
        for (const char* value : {"NaN", "nan", "Infinity", "-Infinity", "inf", "+64", "064", "0x40", "64.", ""}) {
            refused(json(value), "\"servo\" is not valid JSON");
        }
        for (const char* value : {s.lowest, s.highest}) {
            std::string error;
            // With the longest window, so the highest holdover limit fits below it
            const std::string allowed = std::string(s.key) == "holdoverLimitSeconds"
                ? withServo("{\"windowSeconds\": 128, \"holdoverLimitSeconds\": " + std::string(value) + "}")
                : json(value);
            CHECK(Settings::parse(allowed, &error).enabled && error.empty(),
                  s.key << " " << value << " is allowed (" << error << ")");
        }
    }
}

// The ranges were chosen against limits the servo keeps fixed. If one of
// those changes, the range it bounds has to be looked at again
void testServoRangesFitTheFixedLimits() {
    std::cout << "\"servo\": the ranges fit the servo's fixed limits" << std::endl;
    const Servo::Config low = Settings::parse(withServo(
        R"({"windowSeconds": 32, "lockThresholdNs": 50000, "holdoverLimitSeconds": 10, "maxRateErrorPpm": 200})")).servo;
    const Servo::Config high = Settings::parse(withServo(
        R"({"windowSeconds": 128, "lockThresholdNs": 250000, "holdoverLimitSeconds": 120, "maxRateErrorPpm": 800})")).servo;
    CHECK(low.windowSeconds / 2.0 >= 2.0 * static_cast<double>(low.minSamples) &&
              low.windowSeconds >= 2.0 * low.minSpanSeconds,
          "the shortest window holds twice the Syncs a lock needs, at one every 2 s");
    CHECK(low.lockThresholdNs >= low.lockAgreementNs && low.lockThresholdNs >= low.delayLonePullNs,
          "the lowest lock threshold is no tighter than the agreement or a lone exchange's pull");
    CHECK(2.0 * low.lockThresholdNs >= low.hullMinLiftNs && high.lockThresholdNs >= high.hullMinLiftNs,
          "a new Sync lifts the line no further than a held lock still takes as good");
    const double held = 2.0 * high.lockThresholdNs;
    CHECK(held <= high.spikeThresholdNs && held <= high.positiveStepThresholdNs && held <= high.downStepThresholdNs,
          "at the highest lock threshold, a Sync good enough to hold lock is no spike or step");
    CHECK(low.holdoverLimitSeconds > low.minSyncReceiptTimeoutSeconds, "the shortest holdover outlasts the Sync timeout");
    CHECK(high.holdoverLimitSeconds < high.windowSeconds, "the longest holdover fits in the longest window");
    CHECK(high.maxRateErrorPpm * 1e-6 * 1e9 < high.stepAgreementNs,
          "Syncs 1 s apart at the highest rate error still agree on a step");
}

void testLoadsFromTheOverridePath() {
    std::cout << "Loading: the AES67_PTP_CONFIG_PATH file first; none found means off" << std::endl;
    char path[] = "/tmp/aes67-ptp-settings-XXXXXX";
    const int fd = mkstemp(path);
    close(fd);
    {
        std::ofstream file(path);
        file << R"({"enabled": true, "interface": "lo0", "domain": 3})";
    }
    setenv("AES67_PTP_CONFIG_PATH", path, 1);
    std::string foundAt;
    const Settings s = Settings::load(&foundAt);
    CHECK(s.enabled && s.networkInterface == "lo0" && s.domain == 3 && foundAt == path, "read from " << foundAt);
    CHECK(!Settings::searchPaths().empty() && Settings::searchPaths().front() == path, "searched first");
    unlink(path);
    // Set, the override is the only file read, so a real ptp.json never leaks into tests
    setenv("AES67_PTP_CONFIG_PATH", "/nonexistent/ptp.json", 1);
    const Settings missing = Settings::load(&foundAt);
    CHECK(!missing.enabled && foundAt.empty() && Settings::searchPaths().size() == 1,
          "a missing override file means off, and nothing else is searched");
    unsetenv("AES67_PTP_CONFIG_PATH");
    CHECK(Settings::searchPaths().back() == "/Library/Application Support/AES67Driver/ptp.json",
          "otherwise the system file is searched last");
}

} // namespace

void testUnreadableFileIsReported() {
    std::cout << "An unreadable ptp.json is reported as unreadable, not as missing" << std::endl;
    // A file name over NAME_MAX makes open() fail with ENAMETOOLONG for every user, root
    // included (chmod 0 does not stop root), so the file never has to exist
    const std::string path = "/tmp/" + std::string(300, 'x') + "/ptp.json";
    setenv("AES67_PTP_CONFIG_PATH", path.c_str(), 1);
    std::string foundAt;
    std::string error;
    const Settings s = Settings::load(&foundAt, &error);
    CHECK(!s.enabled && foundAt == path && error.find("cannot read") != std::string::npos,
          "error: '" << error << "' at '" << foundAt << "'");
    unsetenv("AES67_PTP_CONFIG_PATH");
}

void testOversizedFileIsRefused() {
    std::cout << "#160: a ptp.json over the size limit leaves PTP off, with a reason" << std::endl;
    const std::string path = "/tmp/aes67_ptp_settings_size_" + std::to_string(getpid()) + ".json";
    std::string text = R"({"enabled": true})";
    text.append(Settings::kMaxFileBytes - text.size(), ' ');
    setenv("AES67_PTP_CONFIG_PATH", path.c_str(), 1);
    std::string foundAt;
    std::string error;
    std::ofstream(path) << text;
    CHECK(Settings::load(&foundAt, &error).enabled && error.empty(), "exactly the limit is read: " << error);
    std::ofstream(path) << text << ' ';
    CHECK(!Settings::load(&foundAt, &error).enabled && foundAt == path && error.find("larger than") != std::string::npos,
          "error: '" << error << "' at '" << foundAt << "'");
    unsetenv("AES67_PTP_CONFIG_PATH");
    unlink(path.c_str());
}

void testEventPortOverride() {
    std::cout << "AES67_PTP_EVENT_PORT moves the PTP ports for tests" << std::endl;
    unsetenv("AES67_PTP_EVENT_PORT");
    CHECK(!Settings::eventPortOverride(), "unset: the real ports");
    setenv("AES67_PTP_EVENT_PORT", "31339", 1);
    CHECK(Settings::eventPortOverride() == std::optional<uint16_t>(31339), "a port is taken");
    for (const char* bad : {"", "319", "1023", "65535", "70000", "-5", "31339x", "abc", " 31339"}) {
        setenv("AES67_PTP_EVENT_PORT", bad, 1);
        CHECK(!Settings::eventPortOverride(), "'" << bad << "' is not taken");
    }
    unsetenv("AES67_PTP_EVENT_PORT");
}

int main() {
    testParsesAllFields();
    testDefaults();
    testRejectsBadFiles();
    testExpectedGrandmasters();
    testUnknownKeysAreReported();
    testServoSettingsAreRead();
    testHoldoverLimitStaysBelowTheWindow();
    testBadServoSettingsLeavePtpOff();
    testServoRangesFitTheFixedLimits();
    testLoadsFromTheOverridePath();
    testUnreadableFileIsReported();
    testOversizedFileIsRefused();
    testEventPortOverride();

    std::cout << "\nPTP settings: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
