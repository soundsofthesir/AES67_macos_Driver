/// @file Ravenna.h
/// @brief The streams RAVENNA devices list over mDNS, for browse (#379). Each
/// one's SDP is read from its device with an RTSP DESCRIBE. Nothing is set up
/// or played.
///
/// From "RAVENNA Operating Principles", Draft 1.0 (ALC NetworX, 2011),
/// sections 3.4 and 3.5, and github.com/bondagit/aes67-linux-daemon, which
/// does the same. Not tried on a real device here.

#pragma once

#include "Mdns.h"
#include "../../NetworkEngine/Discovery/SAPListener.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// How long a device gets to connect and answer a DESCRIBE in full
constexpr std::chrono::milliseconds kDescribeTimeout{3000};
/// How long until a device that gave no description is asked again
constexpr std::chrono::seconds kDescribeAgainAfter{30};

/// How long finish() goes on asking
constexpr std::chrono::seconds kFinishAsking{5};

/// Why finish() left something unread
inline std::string outOfTime(bool stoppedEarly) {
    return stoppedEarly ? "before the search stopped" : "in time: try a longer --seconds";
}

/// Looks for RAVENNA sessions with macOS's mDNS on `interfaceName`. If that
/// fails it says so on stderr, and finds none.
MdnsFinder ravennaOn(const std::string& interfaceName);

/// "rtsp://10.46.70.50:554/by-name/Stage%201". The name comes from the
/// network, so all but letters, digits and "-._~" is percent-encoded.
std::string ravennaUrl(const std::string& address, uint16_t port, const std::string& name);

/// "its description can't be read: " and `problem`, which SDPParser gave
std::string unreadableText(const std::string& problem);

/// Whether `text` is an SDP without an audio stream, such as a video one
bool isSdpWithoutAudio(const std::string& text);

/// A stream whose description can't be read
struct UnreadableStream {
    std::string sdpText;
    std::string sourceAddress;  ///< who gave the description
    std::string problem;        ///< why, as SDPParser gave it
    std::string text;           ///< the lines to print
};

/// Reads the SDP of each session `finder` finds, on threads of its own, so a
/// device that doesn't answer holds up neither the others nor browse. The
/// destructor waits for the ones still running, at most `timeout`.
class RavennaStreams {
public:
    using Clock = std::chrono::steady_clock;

    /// Asked at once in all, and of one address: a device with many sessions
    /// that never answers must leave room for the others
    static constexpr size_t kAskedAtOnce = 16;
    static constexpr size_t kAskedAtOncePerAddress = 4;

    struct Found {
        std::vector<DiscoveredSession> sessions;
        std::string failures;  ///< lines to print: the sessions without a description, and why, each once
        std::vector<UnreadableStream> unreadable{};  ///< each once
    };

    /// `interfaceAddress` is the one to connect over (see RTSPClient)
    RavennaStreams(MdnsFinder finder, std::string interfaceAddress,
                   std::chrono::milliseconds timeout = kDescribeTimeout);

    /// What was read since the last call, and ask for new sessions. Doesn't
    /// wait. One that goes away and comes back is new.
    Found take(Clock::time_point now);

    /// The rest, before browse ends: asks for the sessions found by now and
    /// not read yet, and waits for the answers. It stops asking after
    /// `asking`, so it takes at most that and the timeout, and `failures`
    /// then names those still not asked. `stoppedEarly` says that the time
    /// wasn't used up, so a longer one wouldn't help them.
    Found finish(std::chrono::milliseconds asking = kFinishAsking, bool stoppedEarly = false);

    /// Whether any answer is still to come
    bool waiting() const;

private:
    struct Reply {
        std::optional<DiscoveredSession> session;
        std::string sdpText{};  ///< the description, if it can't be read
        std::string problem{};  ///< and why
        bool withoutAudio{false};
    };
    struct Asked {
        std::string address;        ///< the one asked last
        std::future<Reply> reply;   ///< valid while its thread runs
        Clock::time_point at;       ///< when the last answer, or failure, was seen
        size_t failures{0};
        std::optional<UnreadableStream> unreadable;  ///< what one of the addresses gave
        bool answered{false};
        bool printed{false};
    };

    static Reply describe(const std::string& url, const std::string& address, const std::string& interfaceAddress,
                          std::chrono::milliseconds timeout);
    void collect(const std::vector<MdnsService>& services, Clock::time_point now, Found& found);
    void ask(const std::vector<MdnsService>& services, Clock::time_point now, bool finishing);
    size_t running(const std::string& address = "") const;

    MdnsFinder finder_;
    std::string interfaceAddress_;
    std::chrono::milliseconds timeout_;
    std::map<std::string, Asked> asked_;
};

}  // namespace Ctl
}  // namespace AES67
