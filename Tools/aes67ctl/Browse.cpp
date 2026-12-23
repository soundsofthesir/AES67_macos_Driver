#include "Browse.h"

#include "../../NetworkEngine/LogText.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxNameLength = 128;
constexpr auto kPollInterval = std::chrono::milliseconds(200);
/// Streams remembered as listed, so a flood can't grow memory
constexpr size_t kMaxListed = 1024;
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

/// What a description that can't be read still says about its stream. Each is
/// empty if the line for it is missing.
struct Outline {
    std::string name;
    std::string group;
    std::string port;
};

Outline outlineOf(const std::string& sdp) {
    Outline outline;
    bool seenAudio = false;
    bool otherMedia = false;
    std::istringstream lines(sdp);
    for (std::string line; std::getline(lines, line);) {
        if (line.size() < 2 || line[1] != '=') continue;
        const std::string value = line.substr(2);
        std::istringstream fields(value);
        if (line[0] == 's') {
            const size_t start = value.find_first_not_of(" \t\r");
            if (start != std::string::npos) {
                outline.name = value.substr(start, value.find_last_not_of(" \t\r") + 1 - start);
            }
        } else if (line[0] == 'm') {
            if (seenAudio) break;  // as SDPParser, which reads the first one
            std::string media;
            std::string port;
            fields >> media >> port;
            seenAudio = media == "audio";
            otherMedia = !seenAudio;
            if (seenAudio) outline.port = port.substr(0, port.find('/'));
        } else if (line[0] == 'c' && !otherMedia) {
            std::string network;
            std::string type;
            std::string address;
            fields >> network >> type >> address;
            outline.group = address.substr(0, address.find('/'));
        }
    }
    return outline;
}

bool startListening(SAPListener& listener, std::string* error) {
    std::string reason;
    if (listener.start(&reason)) return true;
    if (error) *error = "can't listen for announcements: " + reason;
    return false;
}

/// Sessions to list and not yet printed. The listener's thread adds them and
/// must not wait for the checks, or it would miss announcements.
class Waiting {
public:
    void add(const DiscoveredSession& session, ListedStreams::Over over) {
        std::lock_guard<std::mutex> lock(mutex_);
        // As many as the listener keeps, so a flood can't grow memory
        if (sessions_.size() < SAPSessionTable::kMaxSessions && listed_.isNews(session, over)) {
            sessions_.push_back(session);
        }
    }

    void addUnreadable(const UnreadableStream& stream, ListedStreams::Over over) {
        std::lock_guard<std::mutex> lock(mutex_);
        unreadableText_ += unreadable_.add(stream, over, ListedUnreadable::Clock::now());
    }

    std::string takeUnreadable() {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(unreadableText_, {});
    }

    /// `sessions` and those announced that can't be read, of which only the
    /// sender is set: a device that sends one does announce streams
    std::vector<DiscoveredSession> withUnreadable(std::vector<DiscoveredSession> sessions) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto senders = unreadable_.senders(ListedUnreadable::Clock::now());
        sessions.insert(sessions.end(), senders.begin(), senders.end());
        return sessions;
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
    ListedStreams listed_;
    std::vector<DiscoveredSession> sessions_;
    ListedUnreadable unreadable_;
    std::string unreadableText_;  ///< not printed yet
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

bool ListedStreams::isNews(const DiscoveredSession& session, Over over) {
    const SDPSession& sdp = session.sdp;
    const std::string identity = sapSessionIdentity(session.sdpText);
    const auto known = std::find_if(streams_.begin(), streams_.end(), [&](const Stream& stream) {
        return stream.group == sdp.connectionAddress && stream.port == sdp.port &&
               (stream.sender == session.sourceAddress || (!identity.empty() && stream.identity == identity));
    });
    const auto way = static_cast<size_t>(over);
    const size_t sdpHash = std::hash<std::string>{}(session.sdpText);
    if (known != streams_.end()) {
        // Versions of different o= lines can't be compared
        const bool newer = known->identity == identity && sdp.sessionVersion > known->version;
        const bool changed = known->sdps[way] && (over == Over::Sap || known->sdps[way] != sdpHash);
        if (!newer && !changed) {
            known->sdps[way] = sdpHash;
            return false;
        }
        streams_.erase(known);
    } else if (streams_.size() >= kMaxListed) {
        streams_.erase(streams_.begin());
    }
    streams_.push_back({identity, session.sourceAddress, sdp.connectionAddress, sdp.port, sdp.sessionVersion, {}});
    streams_.back().sdps[way] = sdpHash;
    return true;
}

std::string ListedUnreadable::add(const UnreadableStream& stream, ListedStreams::Over over, Clock::time_point now) {
    if (over == ListedStreams::Over::Sap) {
        if (senders_.size() >= kMax && senders_.count(stream.sourceAddress) == 0) {
            senders_.erase(std::min_element(senders_.begin(), senders_.end(),
                                            [](const auto& a, const auto& b) { return a.second < b.second; }));
        }
        senders_[stream.sourceAddress] = now;
    }
    const std::hash<std::string> hash{};
    const Outline said = outlineOf(stream.sdpText);
    const size_t outline = hash(said.name + "\n" + said.group + "\n" + said.port);
    const std::string identityText = sapSessionIdentity(stream.sdpText);
    const auto identity = identityText.empty() ? std::nullopt : std::optional<size_t>(hash(identityText));
    const size_t problem = hash(stream.problem);
    const auto way = static_cast<size_t>(over);
    const auto known = std::find_if(streams_.begin(), streams_.end(), [&](const Stream& s) {
        return s.outline == outline && (s.sender == stream.sourceAddress || (identity && s.identity == identity));
    });
    if (known != streams_.end()) {
        if (known->problems.count(problem) != 0 || !known->ways[way]) {
            known->ways[way] = true;
            known->problems.insert(problem);
            return "";
        }
    }
    if (printed_ >= kMax) {
        if (full_) return "";
        full_ = true;
        return "streams\n    more than " + std::to_string(kMax) + " can't be read: the others are not listed\n";
    }
    ++printed_;
    Stream& listed = known != streams_.end() ? *known : streams_.emplace_back();
    listed.outline = outline;
    listed.sender = stream.sourceAddress;
    listed.identity = identity;
    listed.problems.insert(problem);
    listed.ways[way] = true;
    return stream.text;
}

std::vector<DiscoveredSession> ListedUnreadable::senders(Clock::time_point now) {
    std::vector<DiscoveredSession> sessions;
    for (auto it = senders_.begin(); it != senders_.end();) {
        if (now - it->second >= SAPSessionTable::kDefaultTimeout) {
            it = senders_.erase(it);
            continue;
        }
        sessions.emplace_back();
        sessions.back().sourceAddress = it->first;
        ++it;
    }
    return sessions;
}

std::string playText(const std::vector<std::string>& problems) {
    if (problems.empty()) return "    will play here\n";
    std::string text;
    for (const auto& problem : problems) text += "    " + problem + "\n";
    return text;
}

std::string unreadableStream(const SAPAnnouncement& packet, const std::string& problem) {
    return "SAP stream  " + packet.sourceAddress + "  " +
           forLog(outlineOf(packet.sessionDescription).name, kMaxNameLength) + "\n    " + unreadableText(problem) +
           "\n";
}

std::string sessionLine(const DiscoveredSession& session) {
    const SDPSession& sdp = session.sdp;
    return forLog(sdp.connectionAddress, kMaxNameLength) + ":" + std::to_string(sdp.port) + "  " +
           std::to_string(sdp.numChannels) + " ch  " + forLog(sdp.encoding, kMaxNameLength) + "  " +
           Setup::rateText(sdp.sampleRate) + "  " + packetTimeText(sdp.ptime) + "  " + session.sourceAddress + "  " +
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
           const MdnsFinder& dante, const MdnsFinder& ravenna, const NmosFinders& nmos) {
    using Clock = std::chrono::steady_clock;
    Waiting waiting;  // outlives the listener, whose thread adds to it
    SAPListener::Config config;
    config.interfaceAddress = interfaceAddress;
    SAPListener listener(config);
    listener.registerSessionCallback([&waiting](const DiscoveredSession& session) {
        waiting.add(session, ListedStreams::Over::Sap);
    });
    listener.registerUnreadableCallback([&waiting](const SAPAnnouncement& packet, const std::string& problem) {
        waiting.addUnreadable(
            {packet.sessionDescription, packet.sourceAddress, problem, unreadableStream(packet, problem)},
            ListedStreams::Over::Sap);
    });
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
    bool anyUnreadable = false;
    RavennaStreams ravennaStreams(ravenna);
    NmosStreams nmosStreams(nmos, interfaceAddress);
    SilentDante silentDante;
    std::string lastDante;
    const auto addRead = [&waiting](const RavennaStreams::Found& found, ListedStreams::Over over) {
        for (const auto& session : found.sessions) waiting.add(session, over);
        for (const auto& stream : found.unreadable) waiting.addUnreadable(stream, over);
        std::cout << found.failures << std::flush;
    };
    for (bool listening = true;;) {
        if (listening && duration.count() > 0 && Clock::now() >= deadline) {
            listener.stop();  // what was heard by now is still checked and printed
            listening = false;
            lastDante =
                silentDante.report(dante(), waiting.withUnreadable(listener.discoveredSessions()), Clock::now(), true);
            // Side by side, so the two together take no longer than one
            auto nmosRest = std::async(std::launch::async, [&nmosStreams] { return nmosStreams.finish(); });
            addRead(ravennaStreams.finish(), ListedStreams::Over::Rtsp);
            addRead(nmosRest.get(), ListedStreams::Over::Nmos);
        }
        if (listening) {
            std::cout << silentDante.report(dante(), waiting.withUnreadable(listener.discoveredSessions()), Clock::now())
                      << std::flush;
            addRead(ravennaStreams.take(Clock::now()), ListedStreams::Over::Rtsp);
            addRead(nmosStreams.take(Clock::now()), ListedStreams::Over::Nmos);
        }
        const std::string unreadable = waiting.takeUnreadable();
        anyUnreadable = anyUnreadable || !unreadable.empty();
        std::cout << unreadable << std::flush;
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
    if (printed == 0 && !anyUnreadable) {
        std::cout << "no streams announced in " << duration.count() << " s" << std::endl;
    }
    std::cout << lastDante << std::flush;
    return 0;
}

std::optional<DiscoveredSession> findSession(const std::string& name, const std::string& group,
                                             const std::string& interfaceAddress, std::chrono::seconds timeout,
                                             std::string* error) {
    // Written on the listener's thread, and read once that has ended
    std::string unreadable;
    SAPListener::Config config;
    config.interfaceAddress = interfaceAddress;
    SAPListener listener(config);
    listener.registerUnreadableCallback([&](const SAPAnnouncement& packet, const std::string& problem) {
        const Outline said = outlineOf(packet.sessionDescription);
        // Without a group in it, it may still be the one asked for
        if (said.name != name || (!group.empty() && !said.group.empty() && said.group != group)) return;
        unreadable = "can't add \"" + forLog(name, kMaxNameLength) + "\" from " + packet.sourceAddress + ": " +
                     unreadableText(problem);
    });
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
        if (error && !unreadable.empty()) {
            *error = unreadable;
        } else if (error) {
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
