/// @file SAPAnnouncer.cpp

#include "SAPAnnouncer.h"
#include "../ThreadGuard.h"
#include "../../Driver/DebugLog.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>

namespace AES67 {

namespace {

constexpr uint8_t kVersion1 = 0x20;      // V=1 in the top three bits
constexpr uint8_t kDeletionBit = 0x04;   // T: session deletion
constexpr char kPayloadType[] = "application/sdp";
static_assert(SAPAnnouncer::kMaxSdpBytes + sizeof(kPayloadType) + 8 + 8 + 20 == 1500);

} // namespace

SAPAnnouncer::SAPAnnouncer(Config config)
    : config_(std::move(config))
    , thread_([this] { run(); })
{
}

SAPAnnouncer::~SAPAnnouncer() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : sessions_) {
            send(entry.second, true);
        }
        sessions_.clear();
        stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    for (const auto& entry : sockets_) {
        ::close(entry.second);
    }
}

uint16_t SAPAnnouncer::messageIdHash(const std::string& sdp) {
    // FNV-1a, folded to 16 bits; 0 is avoided (some receivers treat it as unset)
    uint32_t hash = 2166136261u;
    for (unsigned char c : sdp) {
        hash ^= c;
        hash *= 16777619u;
    }
    const auto folded = static_cast<uint16_t>((hash >> 16) ^ (hash & 0xFFFFu));
    return folded == 0 ? 1 : folded;
}

std::vector<uint8_t> SAPAnnouncer::buildPacket(const std::string& sdp, uint32_t originNetworkOrder, bool deletion) {
    std::vector<uint8_t> packet;
    packet.reserve(8 + sizeof(kPayloadType) + sdp.size());
    packet.push_back(static_cast<uint8_t>(kVersion1 | (deletion ? kDeletionBit : 0)));
    packet.push_back(0);  // no authentication data
    const uint16_t hash = messageIdHash(sdp);
    packet.push_back(static_cast<uint8_t>(hash >> 8));
    packet.push_back(static_cast<uint8_t>(hash & 0xFF));
    const auto* origin = reinterpret_cast<const uint8_t*>(&originNetworkOrder);
    packet.insert(packet.end(), origin, origin + 4);
    packet.insert(packet.end(), kPayloadType, kPayloadType + sizeof(kPayloadType));  // includes the NUL
    packet.insert(packet.end(), sdp.begin(), sdp.end());
    return packet;
}

bool SAPAnnouncer::announce(const StreamID& id, const std::string& sdp, const std::string& interfaceAddress,
                            uint8_t ttl, bool newSocket, bool fromAddress) {
    if (sdp.size() > kMaxSdpBytes) {
        withdraw(id);  // it describes the stream as it was
        return false;
    }
    const Route route{interfaceAddress, ttl, fromAddress};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (newSocket) {
            closeSocket(route);  // the next send opens it again
        }
        auto existing = sessions_.find(id);
        if (existing != sessions_.end() && existing->second.sdp != sdp) {
            send(existing->second, true);
        }
        Session session{sdp, route, std::chrono::steady_clock::now() + jitteredInterval()};
        send(session, false);
        sessions_[id] = std::move(session);
        closeUnusedSockets();  // the session's old address, if it moved
    }
    wake_.notify_all();
    return true;
}

void SAPAnnouncer::withdraw(const StreamID& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(id);
    if (it == sessions_.end()) {
        return;
    }
    send(it->second, true);
    sessions_.erase(it);
    closeUnusedSockets();
}

size_t SAPAnnouncer::sessionCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

void SAPAnnouncer::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        if (sessions_.empty()) {
            wake_.wait(lock);
            continue;
        }
        auto earliest = sessions_.begin()->second.nextDue;
        for (const auto& entry : sessions_) {
            earliest = std::min(earliest, entry.second.nextDue);
        }
        if (wake_.wait_until(lock, earliest) == std::cv_status::no_timeout) {
            continue;  // sessions or stopping changed: re-plan
        }
        // The lock stays held throughout. A pass that throws backs off and
        // tries again (#113).
        const bool passed = runGuarded("SAPAnnouncer", [this] {
            const auto now = std::chrono::steady_clock::now();
            // Every path that stops a transmitter must withdraw its session (#148)
            for (auto& entry : sessions_) {
                if (entry.second.nextDue <= now) {
                    send(entry.second, false);
                    entry.second.nextDue = now + jitteredInterval();
                }
            }
        });
        if (!passed) {
            wake_.wait_for(lock, kThreadFaultBackoff, [this] { return stopping_; });
        }
    }
}

std::chrono::steady_clock::duration SAPAnnouncer::jitteredInterval() {
    // RFC 2974: randomise each interval by +/-1/3 so announcers do not synchronise
    std::uniform_real_distribution<double> factor(2.0 / 3.0, 4.0 / 3.0);
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double, std::milli>(static_cast<double>(config_.interval.count()) * factor(random_)));
}

int SAPAnnouncer::socketFor(const Route& route) {
    const std::string& interfaceAddress = route.interfaceAddress;
    auto it = sockets_.find(route);
    if (it != sockets_.end()) {
        return it->second;
    }
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        AES67_LOGF("SAPAnnouncer: socket() failed (errno=%d: %s)", errno, std::strerror(errno));
        return -1;
    }
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &route.ttl, sizeof(route.ttl));
    if (!interfaceAddress.empty()) {
        in_addr address{};
        address.s_addr = ::inet_addr(interfaceAddress.c_str());
        if (::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &address, sizeof(address)) < 0) {
            // It would send by the default route instead, and stay there once the address is back
            AES67_LOGF("SAPAnnouncer: IP_MULTICAST_IF %s failed (errno=%d: %s)", interfaceAddress.c_str(), errno,
                       std::strerror(errno));
            ::close(fd);
            return -1;
        }
        sockaddr_in from{};
        from.sin_family = AF_INET;
        from.sin_addr = address;
        if (route.fromAddress && ::bind(fd, reinterpret_cast<const sockaddr*>(&from), sizeof(from)) < 0) {
            AES67_LOGF("SAPAnnouncer: can't send from %s (errno=%d: %s)", interfaceAddress.c_str(), errno,
                       std::strerror(errno));
            ::close(fd);
            return -1;
        }
    }
    sockets_[route] = fd;
    return fd;
}

void SAPAnnouncer::closeSocket(const Route& route) {
    const auto it = sockets_.find(route);
    if (it != sockets_.end()) {
        ::close(it->second);
        sockets_.erase(it);
    }
}

void SAPAnnouncer::closeUnusedSockets() {
    // An interface change gives a session a new address; without this each
    // address it had been on kept a socket open (#72)
    for (auto it = sockets_.begin(); it != sockets_.end();) {
        const bool used = std::any_of(sessions_.begin(), sessions_.end(), [&](const auto& entry) {
            return entry.second.route == it->first;
        });
        if (used) {
            ++it;
        } else {
            ::close(it->second);
            it = sockets_.erase(it);
        }
    }
}

namespace {

// The address the routing table sends to `destination` from, in network byte
// order, or 0 if there is no route. Without an interface address the
// originating source would otherwise be 0.0.0.0, and listeners that tell
// sessions apart by origin and hash could mix up two hosts' (#125).
uint32_t defaultSourceAddress(const sockaddr_in& destination) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    sockaddr_in local{};
    socklen_t length = sizeof(local);
    const bool found = ::connect(fd, reinterpret_cast<const sockaddr*>(&destination), sizeof(destination)) == 0 &&
                       ::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) == 0;
    ::close(fd);
    return found ? local.sin_addr.s_addr : 0;
}

}  // namespace

void SAPAnnouncer::send(const Session& session, bool deletion) {
    sockaddr_in destination{};
    destination.sin_family = AF_INET;
    destination.sin_port = htons(config_.port);
    destination.sin_addr.s_addr = ::inet_addr(config_.group.c_str());
    const std::string& interfaceAddress = session.route.interfaceAddress;
    const uint32_t origin = interfaceAddress.empty() ? defaultSourceAddress(destination)
                                                     : ::inet_addr(interfaceAddress.c_str());
    const auto packet = buildPacket(session.sdp, origin, deletion);
    // The socket may be on an interface that has gone, though its address is
    // back on a new one: if a send fails, try once more from a new socket
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int fd = socketFor(session.route);
        if (fd < 0 || ::sendto(fd, packet.data(), packet.size(), 0, reinterpret_cast<const sockaddr*>(&destination),
                               sizeof(destination)) >= 0) {
            return;
        }
        AES67_LOGF("SAPAnnouncer: sendto failed (errno=%d: %s)", errno, std::strerror(errno));
        closeSocket(session.route);
    }
}

} // namespace AES67
