/// @file Nmos.h
/// @brief The streams NMOS devices offer, for browse (#384). Their senders
/// are read from the registries and devices found over mDNS, and each
/// sender's SDP from its manifest_href. Read only: nothing is registered,
/// connected or changed.
///
/// From AMWA IS-04 v1.3 (specs.amwa.tv/is-04): "Discovery: Registered
/// Operation", "Discovery: Peer-to-Peer Operation", "APIs", "APIs: Query
/// Parameters" and the Query API and Node API definitions. Not tried on a
/// real device here.

#pragma once

#include "Mdns.h"
#include "Ravenna.h"
#include <chrono>
#include <cstddef>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// How long until a registry is read again for new and changed senders. A
/// device's own list is read once: IS-04 asks not to poll those.
constexpr std::chrono::seconds kRegistryAgainAfter{30};

struct NmosFinders {
    MdnsFinder registries;  ///< their Query APIs
    MdnsFinder nodes;       ///< the devices' own Node APIs
};

/// Looks for both with macOS's mDNS on `interfaceName`. If that fails it
/// says so on stderr, and finds none.
NmosFinders nmosOn(const std::string& interfaceName);

/// The newest API version in `listed` (the api_ver TXT record, as
/// "v1.2,v1.3") that is known here, or "". Without the record it is v1.0.
std::string nmosApiVersion(const std::string& listed);

struct NmosSender {
    std::string label;
    std::string version;
    std::string href;   ///< where its SDP is, unchecked
    bool active{true};  ///< versions before v1.2 don't say
};

/// Reads the senders and then their SDPs, on threads of its own like
/// RavennaStreams, whose limits it shares. The destructor waits for the ones
/// still running, at most `timeout`.
class NmosStreams {
public:
    using Clock = std::chrono::steady_clock;
    using Found = RavennaStreams::Found;

    static constexpr size_t kAskedAtOnce = RavennaStreams::kAskedAtOnce;
    static constexpr size_t kAskedAtOncePerAddress = RavennaStreams::kAskedAtOncePerAddress;
    /// So a flood of made-up senders can't grow memory
    static constexpr size_t kMaxSenders = 1024;

    /// `interfaceAddress` is the one to connect over (see httpGet())
    NmosStreams(NmosFinders finders, std::string interfaceAddress,
                std::chrono::milliseconds timeout = kDescribeTimeout);

    /// What was read since the last call, and ask for more. Doesn't wait.
    Found take(Clock::time_point now);

    /// The rest, before browse ends, as RavennaStreams::finish()
    Found finish(std::chrono::milliseconds asking = kFinishAsking, bool stoppedEarly = false);

    /// Whether any answer is still to come
    bool waiting() const { return running() > 0; }

private:
    friend struct NmosStreamsTestAccess;  // Tests/Fuzz/FuzzNmos.cpp

    struct Service {
        MdnsService mdns;
        bool registry{false};
    };
    using Services = std::map<std::string, Service>;

    struct List {
        std::vector<NmosSender> senders;
        std::string problem;  ///< why some or all are missing, or ""
    };
    struct Api {
        std::string address;       ///< the one asked last
        std::future<List> reply;   ///< valid while its thread runs
        Clock::time_point at;      ///< when the last answer, or failure, was seen
        size_t failures{0};        ///< since the last answer
        bool answered{false};
        bool printed{false};
    };

    struct Description {
        std::optional<DiscoveredSession> session;
        std::string problem;  ///< the line to print; "" without a session: it has no audio
        std::optional<UnreadableStream> unreadable{};  ///< without its text
    };
    struct Stream {
        enum class State { Waiting, Asked, Read, Failed };
        NmosSender sender;
        std::string host;
        std::future<Description> reply;
        State state{State::Waiting};
        bool printed{false};
    };

    static List readSenders(const Service& service, const std::string& address, const std::string& interfaceAddress,
                            Clock::time_point deadline);
    static Description describe(const std::string& href, const std::string& interfaceAddress,
                                Clock::time_point deadline);
    static std::string apiLine(const Service& service, const std::string& address, const std::string& why);

    Services services() const;
    void collectLists(const Services& services, Clock::time_point now, Found& found);
    void collectStreams(Found& found);
    void add(const std::vector<NmosSender>& senders, Found& found);
    void askApis(const Services& services, Clock::time_point now, bool finishing);
    void askStreams();
    size_t running(const std::string& address = "") const;

    NmosFinders finders_;
    std::string interfaceAddress_;
    std::chrono::milliseconds timeout_;
    std::map<std::string, Api> apis_;
    std::map<std::string, Stream> streams_;  ///< by href, so a sender that two APIs list is read once
    bool full_{false};
};

}  // namespace Ctl
}  // namespace AES67
