#include "Browse.h"

#include "../../NetworkEngine/LogText.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <thread>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxNameLength = 128;
constexpr auto kPollInterval = std::chrono::milliseconds(200);
/// Streams joined at once to count packets, so a long list doesn't fill the link
constexpr size_t kCheckedAtOnce = 8;
/// Reading the driver's log takes seconds, so not for every stream
constexpr auto kLookAgainAfter = std::chrono::seconds(60);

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

/// Sessions heard and not yet printed. The listener's thread adds them and
/// must not wait for the checks, or it would miss announcements.
class Waiting {
public:
    void add(const DiscoveredSession& session) {
        std::lock_guard<std::mutex> lock(mutex_);
        // As many as the listener keeps, so a flood can't grow memory
        if (sessions_.size() < SAPSessionTable::kMaxSessions) sessions_.push_back(session);
    }

    std::vector<DiscoveredSession> take(size_t most) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto end = sessions_.begin() + static_cast<std::ptrdiff_t>(std::min(most, sessions_.size()));
        std::vector<DiscoveredSession> taken(sessions_.begin(), end);
        sessions_.erase(sessions_.begin(), end);
        return taken;
    }

private:
    std::mutex mutex_;
    std::vector<DiscoveredSession> sessions_;
};

/// Check `sessions` side by side and print them in order.
void checkAndPrint(const std::vector<DiscoveredSession>& sessions, const ThisMac& mac, const PacketCounter& count) {
    std::vector<std::vector<std::string>> problems(sessions.size());
    std::vector<std::thread> checks;
    for (size_t i = 0; i < sessions.size(); ++i) {
        checks.emplace_back([&, i] { problems[i] = playProblems(sessions[i].sdp, mac, count); });
    }
    for (auto& check : checks) check.join();
    for (size_t i = 0; i < sessions.size(); ++i) {
        std::cout << sessionLine(sessions[i]) << "\n" << playText(problems[i]) << std::flush;
    }
}

}  // namespace

std::string playText(const std::vector<std::string>& problems) {
    if (problems.empty()) return "    will play here\n";
    std::string text;
    for (const auto& problem : problems) text += "    " + problem + "\n";
    return text;
}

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

int browse(const std::string& interfaceAddress, std::chrono::seconds duration, const std::function<ThisMac()>& look,
           const DanteFinder& dante) {
    using Clock = std::chrono::steady_clock;
    Waiting waiting;  // outlives the listener, whose thread adds to it
    SAPListener::Config config;
    config.interfaceAddress = interfaceAddress;
    SAPListener listener(config);
    listener.registerSessionCallback([&waiting](const DiscoveredSession& session) { waiting.add(session); });
    std::string error;
    if (!startListening(listener, &error)) {
        std::cerr << error << std::endl;
        return 1;
    }
    const PacketCounter count = countOn(interfaceAddress);
    const auto deadline = Clock::now() + duration;
    std::optional<ThisMac> mac;
    Clock::time_point looked;
    size_t printed = 0;
    SilentDante silentDante;
    std::string lastDante;
    for (bool listening = true;;) {
        if (listening && duration.count() > 0 && Clock::now() >= deadline) {
            listener.stop();  // what was heard by now is still checked and printed
            listening = false;
            lastDante = silentDante.report(dante(), listener.discoveredSessions(), Clock::now(), true);
        }
        if (listening) {
            std::cout << silentDante.report(dante(), listener.discoveredSessions(), Clock::now()) << std::flush;
        }
        const auto sessions = waiting.take(kCheckedAtOnce);
        if (sessions.empty()) {
            if (!listening) break;
            std::this_thread::sleep_for(kPollInterval);
            continue;
        }
        if (!mac || Clock::now() - looked >= kLookAgainAfter) {
            mac = look();
            looked = Clock::now();
        }
        checkAndPrint(sessions, *mac, count);
        printed += sessions.size();
    }
    if (printed == 0) std::cout << "no streams announced in " << duration.count() << " s" << std::endl;
    std::cout << lastDante << std::flush;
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
