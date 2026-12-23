/// @file RtcpReporter.cpp

#include "RtcpReporter.h"
#include "../Clock/HostTime.h"
#include "../LogText.h"
#include "../NetworkInterfaceDetection.h"
#include "../ThreadGuard.h"
#include "../../Driver/DebugLog.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <utility>
#include <vector>

namespace AES67 {

namespace {

constexpr size_t kMaxLoggedName = 64;
constexpr size_t kMaxDatagram = 2048;  // more than fits one network packet

// The longest the thread sleeps, so it notices new streams and stopping
constexpr double kMaxWaitSeconds = 0.2;

// Datagrams read from a socket in one pass, and the pause after a pass that
// left some waiting. A flood fills the socket's buffer, not our time
constexpr int kMaxDatagramsPerPass = 64;
constexpr std::chrono::milliseconds kFloodPause{5};

double secondsNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// 96 random bits in base64, as RFC 7022 has for a CNAME that lasts as long as
/// the driver runs. It identifies nobody: no user, host or address in it. All
/// our streams share it, as they share a clock.
std::string randomCname() {
    static const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::random_device random;
    std::uniform_int_distribution<size_t> character(0, 63);
    std::string name;
    for (int i = 0; i < 16; ++i) name += kBase64[character(random)];
    return name;
}

bool isMulticast(const in_addr& address) {
    return IN_MULTICAST(ntohl(address.s_addr));
}

sockaddr_in rtcpAddress(const RtcpReporter::Stream& stream) {
    sockaddr_in address{};
    address.sin_len = sizeof(address);
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(stream.port + 1));
    inet_pton(AF_INET, stream.address.c_str(), &address.sin_addr);
    return address;
}

/// The TTL and interface for sending, which multicast and unicast take from
/// different options. False with the reason in errno.
bool setSendOptions(int fd, bool multicast, unsigned interfaceIndex, uint8_t ttl) {
    const int unicastTtl = ttl;
    bool ok = multicast ? ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) == 0
                        : ::setsockopt(fd, IPPROTO_IP, IP_TTL, &unicastTtl, sizeof(unicastTtl)) == 0;
    if (ok && interfaceIndex != 0) {
        ok = ::setsockopt(fd, IPPROTO_IP, multicast ? IP_MULTICAST_IFINDEX : IP_BOUND_IF, &interfaceIndex,
                          sizeof(interfaceIndex)) == 0;
    }
    return ok;
}

/// A socket that sends to `to`, or -1 with the reason in errno. From `source`,
/// as the stream's audio, unless that is 0.0.0.0.
int openSending(const sockaddr_in& to, unsigned interfaceIndex, uint8_t ttl, in_addr source) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    sockaddr_in from{};
    from.sin_len = sizeof(from);
    from.sin_family = AF_INET;
    from.sin_addr = source;
    if (setSendOptions(fd, isMulticast(to.sin_addr), interfaceIndex, ttl) &&
        (source.s_addr == 0 || ::bind(fd, reinterpret_cast<const sockaddr*>(&from), sizeof(from)) == 0)) {
        return fd;
    }
    const int error = errno;
    ::close(fd);
    errno = error;
    return -1;
}

/// Join `group`, for one source only unless it is 0.0.0.0. Without the source a
/// stream's RTCP would bring its group's other senders to this Mac.
bool join(int fd, const sockaddr_in& group, unsigned interfaceIndex, in_addr source) {
    if (interfaceIndex != 0) {
        group_source_req request{};
        request.gsr_interface = interfaceIndex;
        std::memcpy(&request.gsr_group, &group, sizeof(group));
        sockaddr_in from{};
        from.sin_len = sizeof(from);
        from.sin_family = AF_INET;
        from.sin_addr = source;
        std::memcpy(&request.gsr_source, &from, sizeof(from));
        return ::setsockopt(fd, IPPROTO_IP, MCAST_JOIN_SOURCE_GROUP, &request, sizeof(request)) == 0;
    }
    ip_mreq_source request{};
    request.imr_multiaddr = group.sin_addr;
    request.imr_sourceaddr = source;
    request.imr_interface.s_addr = htonl(INADDR_ANY);
    return ::setsockopt(fd, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP, &request, sizeof(request)) == 0;
}

/// Join or leave `group`. On interface 0 the kernel chooses which.
bool setMembership(int fd, const sockaddr_in& group, unsigned interfaceIndex, in_addr source, bool isJoining) {
    if (isJoining && source.s_addr != 0) return join(fd, group, interfaceIndex, source);
    if (interfaceIndex != 0) {
        group_req request{};
        request.gr_interface = interfaceIndex;
        std::memcpy(&request.gr_group, &group, sizeof(group));
        return ::setsockopt(fd, IPPROTO_IP, isJoining ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP, &request,
                            sizeof(request)) == 0;
    }
    ip_mreq request{};
    request.imr_multiaddr = group.sin_addr;
    request.imr_interface.s_addr = htonl(INADDR_ANY);
    return ::setsockopt(fd, IPPROTO_IP, isJoining ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, &request,
                        sizeof(request)) == 0;
}

/// Join or leave as RTPSocket does: the socket can already be out of the group,
/// or still in it.
bool changeMembership(int fd, const sockaddr_in& group, unsigned interfaceIndex, in_addr source, bool isJoining) {
    if (setMembership(fd, group, interfaceIndex, source, isJoining)) return true;
    if (!isJoining) return errno == EADDRNOTAVAIL;
    if (source.s_addr != 0 && errno == EADDRNOTAVAIL && setMembership(fd, group, interfaceIndex, source, false) &&
        setMembership(fd, group, interfaceIndex, source, true)) {
        return true;
    }
    return errno == EADDRINUSE;
}

/// A socket that hears `group`, or -1 with the reason in errno. Bound to the
/// group's address, so it takes no unicast packet from a receive stream that
/// uses the same port.
int openReceiving(const sockaddr_in& group, unsigned interfaceIndex, in_addr source) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    const int on = 1;
    const bool ok = ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) == 0 &&
                    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) == 0 &&
                    ::bind(fd, reinterpret_cast<const sockaddr*>(&group), sizeof(group)) == 0 &&
                    setMembership(fd, group, interfaceIndex, source, true);
    if (ok) return fd;
    const int error = errno;
    ::close(fd);
    errno = error;
    return -1;
}

/// A socket on a unicast receive stream's RTCP port, which its reports are sent
/// from too, or -1 with the reason in errno. Not shared: macOS gives a unicast
/// packet to one socket only, and it could be another program's.
int openUnicastReceiving(const sockaddr_in& address, unsigned interfaceIndex, uint8_t ttl) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (setSendOptions(fd, false, interfaceIndex, ttl) &&
        ::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        return fd;
    }
    const int error = errno;
    ::close(fd);
    errno = error;
    return -1;
}

} // namespace

void RtcpReporter::Socket::reset(int fd) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = fd;
}

RtcpReporter::RtcpReporter()
    : cname_(randomCname())
    , thread_([this] { run(); }) {}

RtcpReporter::~RtcpReporter() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    if (thread_.joinable()) thread_.join();
}

void RtcpReporter::start(const StreamID& id, const Stream& stream) {
    const std::string name = forLog(stream.name, kMaxLoggedName);
    if (stream.port == UINT16_MAX) {
        AES67_NOTICEF("WARNING: RTCP: no reports for '%s': there is no port after %u", name.c_str(),
                      static_cast<unsigned>(stream.port));
        return;
    }
    unsigned interfaceIndex = 0;
    std::string description;
    if (!NetworkInterfaceDetection::socketInterfaceIndex(stream.networkInterface, stream.address, interfaceIndex,
                                                         description)) {
        AES67_LOGF("RTCP: no reports for '%s': interface %s", name.c_str(), description.c_str());
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto existing = entries_.find(id);
    if (existing != entries_.end()) {
        Entry& entry = *existing->second;
        if (entry.interfaceIndex != interfaceIndex && !openSockets(entry, interfaceIndex)) {
            entries_.erase(existing);
        }
        return;
    }
    // Under mutex_, as is every use of the session
    auto random = [this] { return std::uniform_real_distribution<double>(0.0, 1.0)(random_); };
    std::unique_ptr<Entry> entry(new Entry{
        stream, RtcpSession(stream.ssrc, cname_, stream.rtpBytesPerSecond, secondsNow(), std::move(random),
                            stream.role)});
    if (openSockets(*entry, interfaceIndex)) {
        entries_[id] = std::move(entry);
    }
}

bool RtcpReporter::openSockets(Entry& entry, unsigned interfaceIndex) {
    const sockaddr_in address = rtcpAddress(entry.stream);
    const std::string name = forLog(entry.stream.name, kMaxLoggedName);
    entry.interfaceIndex = interfaceIndex;
    // Unmarked reports still arrive: a failure only costs their priority
    const auto mark = [&](int fd) {
        if (setDscp(fd, entry.stream.dscp)) return;
        AES67_LOGF("RTCP: reports for '%s' are sent unmarked: cannot set DSCP %u (%s)", name.c_str(),
                   static_cast<unsigned>(entry.stream.dscp), std::strerror(errno));
    };
    if (isUnicastReceiver(entry)) {
        entry.receiving.reset(-1);  // the new one needs its port
        entry.receiving.reset(openUnicastReceiving(address, interfaceIndex, entry.stream.ttl));
        if (entry.receiving.fd() >= 0) {
            mark(entry.receiving.fd());
            return true;
        }
        AES67_NOTICEF("WARNING: RTCP: no reports for '%s': can't use port %u (%s)", name.c_str(),
                      static_cast<unsigned>(ntohs(address.sin_port)), std::strerror(errno));
        return false;
    }
    entry.sending.reset(openSending(address, interfaceIndex, entry.stream.ttl,
                                    NetworkInterfaceDetection::sendAddress(entry.stream.networkInterface)));
    if (entry.sending.fd() < 0) {
        AES67_NOTICEF("WARNING: RTCP: no reports for '%s': can't open a socket (%s)", name.c_str(),
                      std::strerror(errno));
        return false;
    }
    mark(entry.sending.fd());
    if (isMulticast(address.sin_addr)) {
        entry.receiving.reset(openReceiving(address, interfaceIndex, entry.stream.source));
        entry.isInGroup = entry.receiving.fd() >= 0;
        if (entry.receiving.fd() < 0) {
            AES67_NOTICEF("WARNING: RTCP: can't hear the reports on '%s' (%s)", name.c_str(), std::strerror(errno));
        }
    }
    return true;
}

bool RtcpReporter::isUnicastReceiver(const Entry& entry) {
    return entry.stream.role == RtcpSession::Role::Receiver && !isMulticast(rtcpAddress(entry.stream).sin_addr);
}

void RtcpReporter::stop(const StreamID& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        return;
    }
    const RtcpSession::SenderState state = stateOf(*it->second);
    if (const auto bye = it->second->session.leave(state)) {
        send(*it->second, *bye, state.reception);
    }
    entries_.erase(it);
}

std::optional<RtcpSession::Status> RtcpReporter::status(const StreamID& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return it->second->session.status();
}

bool RtcpReporter::leaveGroup(unsigned interfaceIndex, in_addr group) {
    return setInGroup(interfaceIndex, group, false);
}

bool RtcpReporter::joinGroup(unsigned interfaceIndex, in_addr group) {
    return setInGroup(interfaceIndex, group, true);
}

bool RtcpReporter::setInGroup(unsigned interfaceIndex, in_addr group, bool isInGroup) {
    std::lock_guard<std::mutex> lock(mutex_);
    int error = 0;
    for (const auto& [id, entry] : entries_) {
        if (entry->receiving.fd() < 0 || entry->isInGroup == isInGroup) continue;
        // With 0 the kernel chose the interface, and it may be this one
        if (entry->interfaceIndex != interfaceIndex && entry->interfaceIndex != 0) continue;
        const sockaddr_in address = rtcpAddress(entry->stream);
        if (address.sin_addr.s_addr != group.s_addr) continue;
        if (changeMembership(entry->receiving.fd(), address, entry->interfaceIndex, entry->stream.source, isInGroup)) {
            entry->isInGroup = isInGroup;
        } else {
            error = errno;
        }
    }
    if (error == 0) return true;
    errno = error;
    return false;
}

void RtcpReporter::run() {
    bool running = true;
    while (running) {
        if (!runGuarded("RtcpReporter", [&] { running = runOnce(); })) {
            std::this_thread::sleep_for(kThreadFaultBackoff);
        }
    }
}

bool RtcpReporter::runOnce() {
    // Wait without the lock. A stream stopped meanwhile closes its sockets,
    // which at worst ends the wait early: only this pass's list has them
    std::vector<pollfd> waiting;
    double wait = kMaxWaitSeconds;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return false;
        const double now = secondsNow();
        for (const auto& [id, entry] : entries_) {
            // poll() skips one that is -1
            waiting.push_back({entry->sending.fd(), POLLIN, 0});
            waiting.push_back({entry->receiving.fd(), POLLIN, 0});
            wait = std::min(wait, entry->session.due() - now);
        }
    }
    const int waitMs = static_cast<int>(std::ceil(std::max(wait, 0.0) * 1000.0));
    ::poll(waiting.data(), static_cast<nfds_t>(waiting.size()), waitMs);

    bool isFlooded = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [id, entry] : entries_) {
            const bool sendingLeft = readSocket(*entry, entry->sending.fd());
            const bool receivingLeft = readSocket(*entry, entry->receiving.fd());
            isFlooded = isFlooded || sendingLeft || receivingLeft;
            const double now = secondsNow();
            if (entry->session.due() <= now) {
                const RtcpSession::SenderState state = stateOf(*entry);
                const auto packet = entry->session.onTimer(now, state);
                if (packet && !send(*entry, *packet, state.reception)) entry->session.notSent();
            }
            logReceivers(*entry);
        }
    }
    if (isFlooded) std::this_thread::sleep_for(kFloodPause);
    return true;
}

bool RtcpReporter::readSocket(Entry& entry, int fd) {
    if (fd < 0) return false;
    uint8_t datagram[kMaxDatagram];
    for (int i = 0; i < kMaxDatagramsPerPass; ++i) {
        sockaddr_in from{};
        socklen_t fromSize = sizeof(from);
        const ssize_t size = ::recvfrom(fd, datagram, sizeof(datagram), MSG_DONTWAIT,
                                        reinterpret_cast<sockaddr*>(&from), &fromSize);
        if (size < 0) return false;
        // One that fills the buffer may have been cut off
        if (static_cast<size_t>(size) == sizeof(datagram)) continue;
        const in_addr source = entry.stream.source;
        if (source.s_addr != 0 && source.s_addr != from.sin_addr.s_addr) continue;
        const Counters counters = entry.stream.counters(hostTimeNow());
        entry.session.onPacket(datagram, static_cast<size_t>(size), from.sin_addr.s_addr, secondsNow(),
                               counters.reception, from.sin_port);
    }
    return true;
}

RtcpSession::SenderState RtcpReporter::stateOf(const Entry& entry) {
    // The report pairs one moment's wall clock and RTP time: read both clocks
    // together
    timespec wall{};
    ::clock_gettime(CLOCK_REALTIME, &wall);
    const Counters counters = entry.stream.counters(hostTimeNow());
    return {counters.packets, counters.octets,
            Rtcp::ntpTimestamp(static_cast<uint64_t>(wall.tv_sec), static_cast<uint32_t>(wall.tv_nsec)),
            counters.rtpTimestamp, counters.reception};
}

bool RtcpReporter::send(Entry& entry, const std::vector<uint8_t>& packet,
                        const std::optional<RtpReception>& reception) {
    const bool isAnswer = isUnicastReceiver(entry);
    sockaddr_in to = rtcpAddress(entry.stream);
    if (isAnswer) {
        const auto sender = entry.session.answerTo(secondsNow(), reception);
        if (!sender) return false;  // nobody to send it to
        to.sin_addr.s_addr = sender->address;
        to.sin_port = sender->port;
    }
    if (::sendto(isAnswer ? entry.receiving.fd() : entry.sending.fd(), packet.data(), packet.size(), MSG_DONTWAIT,
                 reinterpret_cast<const sockaddr*>(&to), sizeof(to)) < 0) {
        AES67_LOGF("RTCP: sending a report for '%s' failed (%s)",
                   forLog(entry.stream.name, kMaxLoggedName).c_str(), std::strerror(errno));
        return false;
    }
    return true;
}

void RtcpReporter::logReceivers(Entry& entry) {
    if (entry.stream.role != RtcpSession::Role::Sender) return;  // StreamManager logs what those hear
    const RtcpSession::Status status = entry.session.status();
    if (!entry.receiverLog.isDue({status.receiversHeard, status.receiversLeft, status.lossReports},
                                 std::chrono::steady_clock::now())) {
        return;
    }
    const std::string name = forLog(entry.stream.name, kMaxLoggedName);
    if (status.receivers.empty()) {
        AES67_NOTICEF("RTCP: no receiver of '%s' is reporting any more", name.c_str());
        return;
    }
    const auto worst = std::max_element(
        status.receivers.begin(), status.receivers.end(),
        [](const auto& a, const auto& b) { return a.report.fractionLost < b.report.fractionLost; });
    char address[INET_ADDRSTRLEN] = "";
    const in_addr from{worst->address};
    ::inet_ntop(AF_INET, &from, address, sizeof(address));
    AES67_NOTICEF("RTCP: %zu receiver(s) of '%s' reporting; most loss at %s: %.1f%% since its last report, %d packets "
                  "in all, jitter %u samples",
                  status.receivers.size(), name.c_str(), address, worst->report.fractionLost * 100.0 / 256.0,
                  static_cast<int>(worst->report.cumulativeLost), static_cast<unsigned>(worst->report.jitter));
}

} // namespace AES67
