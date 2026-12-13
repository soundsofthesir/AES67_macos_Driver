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
    const Settings on = Settings::parse(R"({"enabled":true})");
    CHECK(on.enabled && on.networkInterface.empty() && on.domain == 0 && !on.unicastDelayRequests,
          "enabled alone: the primary interface, domain 0, multicast Delay_Req");
    const Settings off = Settings::parse(R"({"enabled": false, "interface": "en0"})");
    CHECK(!off.enabled, "enabled false is off");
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
    testLoadsFromTheOverridePath();
    testUnreadableFileIsReported();
    testEventPortOverride();

    std::cout << "\nPTP settings: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
