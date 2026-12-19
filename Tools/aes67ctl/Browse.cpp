#include "Browse.h"

#include "../../NetworkEngine/LogText.h"
#include <cstdio>
#include <iostream>
#include <thread>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxNameLength = 128;
constexpr auto kPollInterval = std::chrono::milliseconds(200);

/// "48 kHz", "44.1 kHz"
std::string rateText(uint32_t sampleRate) {
    char text[32];
    std::snprintf(text, sizeof(text), "%g kHz", sampleRate / 1000.0);
    return text;
}

/// "1 ms", "0.125 ms"
std::string packetTimeText(double ptime) {
    char text[32];
    std::snprintf(text, sizeof(text), "%g ms", ptime);
    return text;
}

bool startListening(SAPListener& listener, std::string* error) {
    std::string reason;
    if (listener.start(&reason)) return true;
    if (error) *error = "can't listen for announcements: " + reason;
    return false;
}

}  // namespace

std::string sessionLine(const DiscoveredSession& session) {
    const SDPSession& sdp = session.sdp;
    return forLog(sdp.connectionAddress, kMaxNameLength) + ":" + std::to_string(sdp.port) + "  " +
           std::to_string(sdp.numChannels) + " ch  " + forLog(sdp.encoding, kMaxNameLength) + "  " +
           rateText(sdp.sampleRate) + "  " + packetTimeText(sdp.ptime) + "  " + session.sourceAddress + "  " +
           forLog(sdp.sessionName, kMaxNameLength);
}

std::vector<DiscoveredSession> sessionsNamed(const std::vector<DiscoveredSession>& sessions, const std::string& name,
                                             const std::string& group) {
    std::vector<DiscoveredSession> named;
    for (const auto& session : sessions) {
        if (session.sdp.sessionName == name && (group.empty() || session.sdp.connectionAddress == group)) {
            named.push_back(session);
        }
    }
    return named;
}

int browse(const std::string& interfaceAddress, std::chrono::seconds duration) {
    SAPListener::Config config;
    config.interfaceAddress = interfaceAddress;
    SAPListener listener(config);
    size_t printed = 0;
    // Called on the listener's one thread, so lines never interleave
    listener.registerSessionCallback([&printed](const DiscoveredSession& session) {
        std::cout << sessionLine(session) << std::endl;
        ++printed;
    });
    std::string error;
    if (!startListening(listener, &error)) {
        std::cerr << error << std::endl;
        return 1;
    }
    if (duration.count() == 0) {
        for (;;) std::this_thread::sleep_for(std::chrono::hours(1));  // until Ctrl-C
    }
    std::this_thread::sleep_for(duration);
    listener.stop();
    if (printed == 0) std::cout << "no streams announced in " << duration.count() << " s" << std::endl;
    return 0;
}

std::optional<DiscoveredSession> findSession(const std::string& name, const std::string& group,
                                             const std::string& interfaceAddress, std::chrono::seconds timeout,
                                             std::string* error) {
    SAPListener::Config config;
    config.interfaceAddress = interfaceAddress;
    SAPListener listener(config);
    if (!startListening(listener, error)) return std::nullopt;
    // Without a group, two devices may announce the same name tens of
    // seconds apart, so only the whole wait shows there is one
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::vector<DiscoveredSession> named;
    while ((named.empty() || group.empty()) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(kPollInterval);
        named = sessionsNamed(listener.discoveredSessions(), name, group);
    }
    listener.stop();
    if (named.empty()) {
        if (error) {
            *error = "no stream named \"" + forLog(name, kMaxNameLength) + "\"" + (group.empty() ? "" : " on " + group) +
                     " announced in " + std::to_string(timeout.count()) + " s";
        }
        return std::nullopt;
    }
    if (named.size() > 1) {
        std::string text = "more than one stream is named \"" + forLog(name, kMaxNameLength) +
                           "\"; give its group as well:";
        for (const auto& session : named) text += "\n  " + sessionLine(session);
        if (error) *error = text;
        return std::nullopt;
    }
    return named.front();
}

}  // namespace Ctl
}  // namespace AES67
