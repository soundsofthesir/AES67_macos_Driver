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

/// Looks for RAVENNA sessions with macOS's mDNS on `interfaceName`. If that
/// fails it says so on stderr, and finds none.
MdnsFinder ravennaOn(const std::string& interfaceName);

/// "rtsp://10.46.70.50:554/by-name/Stage%201". The name comes from the
/// network, so all but letters, digits and "-._~" is percent-encoded.
std::string ravennaUrl(const std::string& address, uint16_t port, const std::string& name);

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
        std::string failures;  ///< lines to print: the sessions that gave no description, each once
    };

    explicit RavennaStreams(MdnsFinder finder, std::chrono::milliseconds timeout = kDescribeTimeout);

    /// What was read since the last call. Doesn't wait. With `askMore`, new
    /// sessions are asked for as well. One that goes away and comes back is new.
    Found take(Clock::time_point now, bool askMore = true);

    /// Whether any answer is still to come
    bool waiting() const;

private:
    using Reply = std::optional<DiscoveredSession>;
    struct Asked {
        std::string address;        ///< the one asked last
        std::future<Reply> reply;   ///< valid while its thread runs
        Clock::time_point at;       ///< when the last answer, or failure, was seen
        size_t failures{0};
        bool answered{false};
        bool printed{false};
    };

    void ask(const std::vector<MdnsService>& services, Clock::time_point now);
    size_t running(const std::string& address = "") const;

    MdnsFinder finder_;
    std::chrono::milliseconds timeout_;
    std::map<std::string, Asked> asked_;
};

}  // namespace Ctl
}  // namespace AES67
