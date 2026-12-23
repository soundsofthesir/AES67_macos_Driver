/// @file SAPListener.h
/// @brief Session Announcement Protocol (RFC 2974) listener: the streams
/// other devices announce, for `aes67ctl browse` and adding one by name.
///
/// AES67, Dante and RAVENNA devices announce on 239.255.255.255:9875 about
/// every 30 s, and send a deletion when a stream goes. The listener keeps one
/// entry per session (SAPSessionTable) and drops one that stops being
/// announced without a deletion.

#ifndef SAP_LISTENER_H
#define SAP_LISTENER_H

#include "../../Driver/SDPParser.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {

/// One SAP packet, as parseAnnouncement() reads it.
struct SAPAnnouncement {
    std::string sessionDescription;  ///< the payload: an SDP, or for a deletion maybe only its o= line
    std::string sourceAddress;       ///< the IPv4 address the packet came from
    std::string originatingSource;   ///< the header's originating source; empty if IPv6
    uint16_t messageIdHash{0};
    bool deletion{false};            ///< T bit: the session has gone
};

/// A session heard on the network.
struct DiscoveredSession {
    SDPSession sdp;
    std::string sdpText;
    std::string sourceAddress;  ///< who sent the announcement
    std::chrono::steady_clock::time_point lastHeard;
};

/// The sessions announced so far, without sockets or threads, so tests can
/// drive it. Not thread-safe: SAPListener holds a lock around it.
///
/// A stream is the address its packets come from, its originating source, the
/// SDP o= line without its version (RFC 4566), and its address and port: some
/// devices give every stream the same o= line. A changed SDP replaces the stored one, and a higher session
/// version replaces older ones of the same o= line at any address. A
/// deletion removes the stream its SDP names, else those with its message
/// ID hash, else those with its o= line.
///
/// Announcements aren't authenticated (RFC 2974 leaves that optional and no
/// AES67 device uses it), so any host can add entries. It can change or
/// delete only those that came from its own address, unless it forges the
/// sender address of its UDP packets, which nothing here can detect.
class SAPSessionTable {
public:
    using Clock = std::chrono::steady_clock;

    /// RFC 2974 keeps a session for an hour. AES67 devices announce about
    /// every 30 s, so 10 minutes is many missed announcements, and a device
    /// that keeps to RFC 2974's 300 s minimum (400 s with jitter) still
    /// fits between two of its own.
    static constexpr std::chrono::minutes kDefaultTimeout{10};
    /// Kept per table, so a flood of announcements can't grow memory
    static constexpr size_t kMaxSessions = 256;

    enum class Change { None, Added, Changed, Removed };
    struct Result {
        Change change{Change::None};
        std::optional<DiscoveredSession> session;  ///< the stored session, when Added or Changed
        std::string problem{};                     ///< why an announced audio SDP can't be read, else empty
    };

    explicit SAPSessionTable(Clock::duration timeout = kDefaultTimeout, size_t capacity = kMaxSessions);

    /// Store, refresh or delete the session `packet` announces. An SDP that
    /// SDPParser can't read is not stored, but may still delete a session.
    Result apply(const SAPAnnouncement& packet, Clock::time_point now);

    /// Drop sessions not heard for the timeout.
    void expire(Clock::time_point now);

    /// The sessions, oldest heard first.
    std::vector<DiscoveredSession> sessions() const;

    /// Whether a session was ever dropped because the table was full
    bool overflowed() const { return overflowed_; }

private:
    struct Entry {
        DiscoveredSession session;
        uint16_t hash{0};
        std::string origin;
        std::string identity;
    };

    Clock::duration timeout_;
    size_t capacity_;
    bool overflowed_{false};
    std::map<std::string, Entry> entries_;
};

/// The o= line of `sdp` without its session version, which names a session
/// across its versions; empty if there is no readable o= line.
std::string sapSessionIdentity(const std::string& sdp);

using SAPSessionCallback = std::function<void(const DiscoveredSession&)>;
/// An announcement whose SDP can't be read, and why (from SDPParser, so it
/// may quote the SDP)
using SAPUnreadableCallback = std::function<void(const SAPAnnouncement&, const std::string&)>;

class SAPListener {
public:
    struct Config {
        /// AES67, Dante and RAVENNA use the administratively scoped group;
        /// 224.2.127.254 is RFC 2974's global one, which older devices use
        std::vector<std::string> groups{"239.255.255.255", "224.2.127.254"};
        uint16_t port{9875};
        /// IPv4 address of the interface to join on; empty lets the
        /// routing table choose
        std::string interfaceAddress;
        std::chrono::steady_clock::duration timeout{SAPSessionTable::kDefaultTimeout};
    };

    SAPListener() : SAPListener(Config{}) {}
    explicit SAPListener(Config config);
    ~SAPListener();

    SAPListener(const SAPListener&) = delete;
    SAPListener& operator=(const SAPListener&) = delete;

    /// Open the socket, join the groups and start listening. False, with
    /// `error` set, if the socket can't be set up or a group can't be joined.
    bool start(std::string* error = nullptr);

    /// Stop listening. Returns within about 200 ms.
    void stop();

    /// Called on the listener's thread, with no lock held, when a session is
    /// first heard or its SDP changes. Register before start(). A callback
    /// may call stop() but must not destroy the listener.
    void registerSessionCallback(const SAPSessionCallback& callback);

    /// Called like the session callback, each time an audio stream is
    /// announced with an SDP that can't be read. Register before start().
    void registerUnreadableCallback(const SAPUnreadableCallback& callback);

    /// The sessions heard and not yet deleted or timed out.
    std::vector<DiscoveredSession> discoveredSessions() const;

    /// Whether a session was dropped because more than
    /// SAPSessionTable::kMaxSessions were announced.
    bool overflowed() const;

    /// Parse one SAP packet (RFC 2974). The result has an empty
    /// sessionDescription if the packet isn't SAP version 1 carrying SDP.
    static SAPAnnouncement parseAnnouncement(const char* data, size_t length, const std::string& sourceAddress);

private:
    class Impl;
    std::unique_ptr<Impl> pimpl_;
};

} // namespace AES67

#endif // SAP_LISTENER_H
