/// @file SAPAnnouncer.h
/// @brief Session Announcement Protocol (RFC 2974) sender for TX streams.
///
/// Receivers that discover streams by SAP (Dante Controller among them) list a
/// stream only while it is announced. Each session is announced at once, then
/// re-announced at a randomised interval, and a deletion is sent when it is
/// withdrawn or the announcer is destroyed.

#pragma once

#include "../../Shared/Types.h"
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace AES67 {

class SAPAnnouncer {
public:
    struct Config {
        // The group AES67 devices announce on (administratively scoped
        // 239.255.0.0/16, as Dante and RAVENNA use) and the SAP port
        std::string group{"239.255.255.255"};
        uint16_t port{9875};
        // Nominal re-announcement period; each one is randomised by +/-1/3
        // (RFC 2974). AES67 devices commonly use about 30 s.
        std::chrono::milliseconds interval{30000};
    };

    /// Largest SDP that is announced (#160): what a 1500-byte network packet
    /// leaves after the IPv4 (20 bytes), UDP (8) and SAP (8) headers and the
    /// payload type (16). A larger one would be split into fragments, which
    /// some receivers and switches drop without a sign of it here.
    static constexpr size_t kMaxSdpBytes = 1500 - 20 - 8 - 8 - 16;

    // Delegating rather than `Config config = Config{}`: a nested struct's
    // default member initializers are not usable in the enclosing class's
    // default arguments.
    SAPAnnouncer() : SAPAnnouncer(Config{}) {}
    explicit SAPAnnouncer(Config config);
    ~SAPAnnouncer();

    SAPAnnouncer(const SAPAnnouncer&) = delete;
    SAPAnnouncer& operator=(const SAPAnnouncer&) = delete;

    /// Announce `sdp` for `id` now and keep re-announcing it. Replacing a
    /// session with different content deletes the old announcement first.
    /// @return false if `sdp` is over kMaxSdpBytes. It is then not announced,
    ///         and what was announced for `id` before is withdrawn.
    /// @param interfaceAddress IPv4 address to send from (also the SAP
    ///        originating source); empty uses the default route.
    /// @param ttl Multicast TTL, normally the session's own (0 = this host only).
    /// @param newSocket Send from a new socket: the interface changed. One
    ///        that went and came back with the same address leaves the open
    ///        socket on the interface as it was.
    /// @param fromAddress interfaceAddress was asked for, and the packets must
    ///        come from it. Without this it only picks the interface, and the
    ///        kernel picks one of the interface's addresses.
    bool announce(const StreamID& id, const std::string& sdp, const std::string& interfaceAddress, uint8_t ttl,
                  bool newSocket = false, bool fromAddress = false);

    /// Send a deletion for `id` and stop announcing it.
    void withdraw(const StreamID& id);

    size_t sessionCount() const;

    /// 16-bit message ID hash of an SDP: changes whenever the SDP does, never 0.
    static uint16_t messageIdHash(const std::string& sdp);

    /// A complete SAP packet: header, IPv4 originating source (network byte
    /// order), "application/sdp" payload type, then the SDP.
    static std::vector<uint8_t> buildPacket(const std::string& sdp, uint32_t originNetworkOrder, bool deletion);

private:
    /// What a socket is opened for. Sessions with the same share one.
    struct Route {
        std::string interfaceAddress;
        uint8_t ttl;
        bool fromAddress;

        bool operator<(const Route& other) const {
            return std::tie(interfaceAddress, ttl, fromAddress) <
                   std::tie(other.interfaceAddress, other.ttl, other.fromAddress);
        }
        bool operator==(const Route& other) const { return !(*this < other) && !(other < *this); }
    };

    struct Session {
        std::string sdp;
        Route route;
        std::chrono::steady_clock::time_point nextDue;
    };

    void run();
    void send(const Session& session, bool deletion);  // caller holds mutex_
    int socketFor(const Route& route);  // caller holds mutex_
    void closeSocket(const Route& route);  // caller holds mutex_
    void closeUnusedSockets();  // caller holds mutex_
    std::chrono::steady_clock::duration jitteredInterval();  // caller holds mutex_

    const Config config_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_{false};
    std::map<StreamID, Session> sessions_;
    std::map<Route, int> sockets_;
    std::mt19937 random_{std::random_device{}()};
    std::thread thread_;
};

} // namespace AES67
