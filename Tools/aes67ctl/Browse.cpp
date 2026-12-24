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
/// Devices that didn't answer, kept to print at the end of findSession()
constexpr size_t kMaxNotReadBytes = 64u << 10;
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
    explicit Waiting(bool asJson) : asJson_(asJson) {}

    void add(const DiscoveredSession& session, ListedStreams::Over over) {
        std::lock_guard<std::mutex> lock(mutex_);
        // As many as the listener keeps, so a flood can't grow memory
        if (sessions_.size() < SAPSessionTable::kMaxSessions && listed_.isNews(session, over)) {
            sessions_.push_back(session);
        }
    }

    void addUnreadable(const UnreadableStream& stream, ListedStreams::Over over) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string text = unreadable_.add(stream, over, ListedUnreadable::Clock::now());
        // It can also be the line that says there are too many
        const bool isStream = text == stream.text;
        if (!asJson_) unreadableText_ += text;
        if (asJson_ && isStream && !text.empty()) {
            unreadableText_ += unreadableLine(outlineOf(stream.sdpText).name, stream);
        }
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
    const bool asJson_;
    std::mutex mutex_;
    ListedStreams listed_;
    std::vector<DiscoveredSession> sessions_;
    ListedUnreadable unreadable_;
    std::string unreadableText_;  ///< not printed yet
};

/// Whether both describe one stream: the same address and port, and the same
/// o= line or the same sender, as for ListedStreams
bool isSameStream(const DiscoveredSession& a, const DiscoveredSession& b) {
    if (a.sdp.connectionAddress != b.sdp.connectionAddress || a.sdp.port != b.sdp.port) return false;
    const std::string identity = sapSessionIdentity(a.sdpText);
    return a.sourceAddress == b.sourceAddress || (!identity.empty() && identity == sapSessionIdentity(b.sdpText));
}

/// Whether `a` is a later version of the description `b`, from the same
/// sender: any host can copy an o= line and raise its version. Versions of
/// different o= lines can't be compared.
bool isNewerVersion(const DiscoveredSession& a, const DiscoveredSession& b) {
    if (!isNewerSessionVersion(sessionVersionDigits(a.sdp), sessionVersionDigits(b.sdp)) || !isSameStream(a, b)) {
        return false;
    }
    if (a.sourceAddress != b.sourceAddress || onlySender(a.sdp) != onlySender(b.sdp)) return false;
    const std::string identity = sapSessionIdentity(a.sdpText);
    return !identity.empty() && identity == sapSessionIdentity(b.sdpText);
}

/// The error when a limit was passed, so the real description may be missing
std::string tooMany(const std::string& what) {
    return "more than " + std::to_string(SAPSessionTable::kMaxSessions) + " " + what +
           ", too many to be sure of the right one; add it by its group, with its port and format, and remove it first "
           "if it is already set up";
}

/// What the driver would do differently for the two descriptions, or empty
std::string playDifference(const SDPSession& a, const SDPSession& b) {
    if (a.payloadType != b.payloadType) return "payload type";
    if (a.encoding != b.encoding || a.sampleRate != b.sampleRate || a.numChannels != b.numChannels) return "format";
    if (packetFrameRange(a) != packetFrameRange(b) || namedPacketFrames(a) != namedPacketFrames(b)) {
        return "packet time";
    }
    if (onlySender(a) != onlySender(b)) return "source address";
    if (a.ptpMasterMAC != b.ptpMasterMAC || a.ptpDomain != b.ptpDomain || a.otherRefClocks != b.otherRefClocks ||
        a.mediaClockType != b.mediaClockType) {
        return "clock";
    }
    return "";
}

/// Check `sessions` side by side and print them in order. A stream that this
/// Mac sends isn't checked: it is for other devices to play.
void checkAndPrint(const std::vector<DiscoveredSession>& sessions, const ThisMac& mac, const PacketCounter& count) {
    std::vector<std::vector<std::string>> problems(sessions.size());
    std::vector<std::thread> checks;
    for (size_t i = 0; i < sessions.size(); ++i) {
        if (isSentHere(sessions[i].sdp, sessions[i].sourceAddress, mac)) {
            problems[i] = {"sent by this Mac"};
            continue;
        }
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
    const std::string version = sessionVersionDigits(sdp);
    const auto known = std::find_if(streams_.begin(), streams_.end(), [&](const Stream& stream) {
        return stream.group == sdp.connectionAddress && stream.port == sdp.port &&
               (stream.sender == session.sourceAddress || (!identity.empty() && stream.identity == identity));
    });
    const auto way = static_cast<size_t>(over);
    const size_t sdpHash = std::hash<std::string>{}(session.sdpText);
    if (known != streams_.end()) {
        // Versions of different o= lines can't be compared
        const bool newer = known->identity == identity && isNewerSessionVersion(version, known->version);
        const bool changed = known->sdps[way] && (over == Over::Sap || known->sdps[way] != sdpHash);
        if (!newer && !changed) {
            known->sdps[way] = sdpHash;
            return false;
        }
        streams_.erase(known);
    } else if (streams_.size() >= kMaxListed) {
        streams_.erase(streams_.begin());
    }
    streams_.push_back({identity, session.sourceAddress, sdp.connectionAddress, sdp.port, version, {}});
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
           const MdnsFinder& dante, const MdnsFinder& ravenna, const NmosFinders& nmos,
           const std::optional<JsonOutput>& json) {
    using Clock = std::chrono::steady_clock;
    Waiting waiting(json.has_value());  // outlives the listener, whose thread adds to it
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
    RavennaStreams ravennaStreams(ravenna, interfaceAddress);
    NmosStreams nmosStreams(nmos, interfaceAddress);
    SilentDante silentDante;
    std::string lastDante;
    const auto addRead = [&waiting, &json](const RavennaStreams::Found& found, ListedStreams::Over over) {
        for (const auto& session : found.sessions) waiting.add(session, over);
        for (const auto& stream : found.unreadable) waiting.addUnreadable(stream, over);
        if (!json) std::cout << found.failures << std::flush;
    };
    const auto printSilent = [&] {
        const auto sessions = waiting.withUnreadable(listener.discoveredSessions());
        if (json) {
            for (const auto& device : silentDante.take(dante(), sessions, Clock::now())) std::cout << silentLine(device);
        } else {
            std::cout << silentDante.report(dante(), sessions, Clock::now());
        }
        std::cout << std::flush;
    };
    for (bool listening = true;;) {
        if (listening && duration.count() > 0 && Clock::now() >= deadline) {
            listener.stop();  // what was heard by now is still checked and printed
            listening = false;
            if (json) {
                printSilent();
            } else {
                lastDante = silentDante.report(dante(), waiting.withUnreadable(listener.discoveredSessions()),
                                               Clock::now(), true);
            }
            // Side by side, so the two together take no longer than one
            auto nmosRest = std::async(std::launch::async, [&nmosStreams] { return nmosStreams.finish(); });
            addRead(ravennaStreams.finish(), ListedStreams::Over::Rtsp);
            addRead(nmosRest.get(), ListedStreams::Over::Nmos);
        }
        if (listening) {
            printSilent();
            addRead(ravennaStreams.take(Clock::now()), ListedStreams::Over::Rtsp);
            addRead(nmosStreams.take(Clock::now()), ListedStreams::Over::Nmos);
            if (json && json->isDenied()) {
                std::cout << deniedLine() << std::flush;
                return 1;
            }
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
        if (json) {
            for (const auto& session : sessions) std::cout << streamLine(session, json->networkInterface);
            std::cout << std::flush;
            continue;
        }
        if (!mac || Clock::now() - looked >= kLookAgainAfter) {
            mac = look();
            looked = Clock::now();
        }
        checkAndPrint(sessions, *mac, count);
        printed += sessions.size();
    }
    if (!json && printed == 0 && !anyUnreadable) {
        std::cout << "no streams announced in " << duration.count() << " s" << std::endl;
    }
    std::cout << lastDante << std::flush;
    return 0;
}

const char* overText(ListedStreams::Over over) {
    switch (over) {
        case ListedStreams::Over::Sap: return "SAP";
        case ListedStreams::Over::Rtsp: return "RTSP";
        case ListedStreams::Over::Nmos: return "NMOS";
    }
    return "";
}

std::optional<Offer> pickOffer(const std::vector<Offer>& offers, const std::string& name, std::string* error) {
    const std::string quoted = "\"" + forLog(name, kMaxNameLength) + "\"";
    const auto fits = [](const Offer& offer) { return offer.session.sdpText.size() <= kMaxOfferBytes; };
    const auto wereRead = std::count_if(offers.begin(), offers.end(), [](const Offer& offer) {
        return offer.over != ListedStreams::Over::Sap;
    });
    if (static_cast<size_t>(wereRead) > SAPSessionTable::kMaxSessions) {
        if (error) *error = tooMany("descriptions of " + quoted + " were found over RTSP and NMOS");
        return std::nullopt;
    }
    std::vector<Offer> found;
    std::string differ;
    for (const Offer& offer : offers) {
        const bool outdated = std::any_of(offers.begin(), offers.end(), [&offer](const Offer& other) {
            return isNewerVersion(other.session, offer.session);
        });
        if (outdated) continue;
        const auto known = std::find_if(found.begin(), found.end(), [&](const Offer& other) {
            if (!isSameStream(other.session, offer.session)) return false;
            const std::string difference = playDifference(other.session.sdp, offer.session.sdp);
            if (differ.empty()) differ = difference;
            return difference.empty();
        });
        if (known == found.end()) {
            found.push_back(offer);
        } else if (!fits(*known) && fits(offer)) {
            *known = offer;
        }
    }
    if (found.size() == 1 && fits(found.front())) return found.front();
    if (!error) return std::nullopt;
    if (found.size() == 1) {
        *error = "the description of " + quoted + " is over " + std::to_string(kMaxOfferBytes) + " bytes";
        return std::nullopt;
    }
    if (found.empty()) {
        *error = "no stream named " + quoted;
        return std::nullopt;
    }
    const std::string& group = found.front().session.sdp.connectionAddress;
    const bool oneGroup = std::all_of(found.begin(), found.end(), [&group](const Offer& offer) {
        return offer.session.sdp.connectionAddress == group;
    });
    *error = oneGroup ? "more than one description of " + quoted + " on " + forLog(group, kMaxNameLength) +
                            (differ.empty() ? "" : ", with another " + differ) +
                            "; add it by its group, with its port and format, and remove it first if it is already set up:"
                      : "more than one stream is named " + quoted + "; give its group as well:";
    for (const Offer& offer : found) {
        *error += "\n  " + sessionLine(offer.session) + "  payload type " +
                  std::to_string(offer.session.sdp.payloadType) + ", over " + overText(offer.over);
    }
    return std::nullopt;
}

std::optional<Offer> findSession(const std::string& name, const std::string& group,
                                 const std::string& interfaceAddress, std::chrono::seconds timeout,
                                 const MdnsFinder& ravenna, const NmosFinders& nmos, std::string* error,
                                 std::string* notRead) {
    using Clock = std::chrono::steady_clock;
    // Why a stream that may be the one asked for can't be read, or empty
    const auto whyUnreadable = [&](const std::string& sdpText, const std::string& sender, const std::string& problem) {
        const Outline said = outlineOf(sdpText);
        // Without a group in it, it may still be the one asked for
        if (said.name != name || (!group.empty() && !said.group.empty() && said.group != group)) return std::string();
        return "can't add \"" + forLog(name, kMaxNameLength) + "\" from " + sender + ": " + unreadableText(problem);
    };
    std::string unreadable;      // over SAP: written on the listener's thread, and read once that has ended
    std::string unreadableRead;  // over RTSP and NMOS
    SAPListener::Config config;
    config.interfaceAddress = interfaceAddress;
    SAPListener listener(config);
    listener.registerUnreadableCallback([&](const SAPAnnouncement& packet, const std::string& problem) {
        const std::string why = whyUnreadable(packet.sessionDescription, packet.sourceAddress, problem);
        if (!why.empty()) unreadable = why;
    });
    if (!startListening(listener, error)) return std::nullopt;
    RavennaStreams ravennaStreams(ravenna, interfaceAddress);
    NmosStreams nmosStreams(nmos, interfaceAddress);
    std::vector<Offer> read;  // over RTSP and NMOS
    const auto keep = [&](const RavennaStreams::Found& found, ListedStreams::Over over) {
        for (const auto& session : sessionsNamed(found.sessions, name, group)) {
            // A flood can't grow memory. pickOffer() refuses one over the limit.
            if (read.size() <= SAPSessionTable::kMaxSessions) read.push_back({session, over});
        }
        for (const auto& stream : found.unreadable) {
            const std::string why = whyUnreadable(stream.sdpText, stream.sourceAddress, stream.problem);
            if (!why.empty()) unreadableRead = why;
        }
        if (notRead && notRead->size() < kMaxNotReadBytes) *notRead += found.failures;
    };
    const auto announced = [&] { return sessionsNamed(listener.discoveredSessions(), name, group); };
    // Without a group, two devices may announce the same name tens of
    // seconds apart, so only the whole wait shows there is one
    const auto start = Clock::now();
    bool stoppedEarly = false;
    for (auto now = start; now < start + timeout; now = Clock::now()) {
        keep(ravennaStreams.take(now), ListedStreams::Over::Rtsp);
        keep(nmosStreams.take(now), ListedStreams::Over::Nmos);
        stoppedEarly = !group.empty() && now >= start + kOtherWaysWait && !(read.empty() && announced().empty());
        if (stoppedEarly) break;
        std::this_thread::sleep_for(kPollInterval);
    }
    listener.stop();
    // Side by side, so the two together take no longer than one
    auto nmosRest = std::async(std::launch::async, [&nmosStreams, stoppedEarly] {
        return nmosStreams.finish(kFinishAsking, stoppedEarly);
    });
    keep(ravennaStreams.finish(kFinishAsking, stoppedEarly), ListedStreams::Over::Rtsp);
    keep(nmosRest.get(), ListedStreams::Over::Nmos);
    if (listener.overflowed()) {
        if (error) *error = tooMany("streams are announced");
        return std::nullopt;
    }

    std::vector<Offer> offers;
    for (const auto& session : announced()) offers.push_back({session, ListedStreams::Over::Sap});
    offers.insert(offers.end(), read.begin(), read.end());
    // Which answer came first is chance, and pickOffer() takes the first
    std::stable_sort(offers.begin(), offers.end(), [](const Offer& a, const Offer& b) { return a.over < b.over; });
    if (offers.empty()) {
        if (unreadable.empty()) unreadable = unreadableRead;
        if (error && !unreadable.empty()) {
            *error = unreadable;
        } else if (error) {
            *error = "no stream named \"" + forLog(name, kMaxNameLength) + "\"" + (group.empty() ? "" : " on " + group) +
                     " found in " +
                     std::to_string(std::chrono::round<std::chrono::seconds>(Clock::now() - start).count()) +
                     " s; aes67ctl browse lists the streams it finds, and those it can't read";
        }
        return std::nullopt;
    }
    return pickOffer(offers, name, error);
}

}  // namespace Ctl
}  // namespace AES67
