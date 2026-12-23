#include "SAPListener.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <sstream>
#include <thread>

namespace AES67 {

namespace {

// SAP header (RFC 2974), byte 0: V(3) A(1) R(1) T(1) E(1) C(1)
constexpr uint8_t kAddressTypeBit = 0x10;  // A: IPv6 originating source
constexpr uint8_t kDeletionBit = 0x04;     // T: session deletion
constexpr uint8_t kEncryptedBit = 0x02;
constexpr uint8_t kCompressedBit = 0x01;
constexpr size_t kBaseHeaderSize = 4;
constexpr size_t kMaxPacketSize = 4096;
constexpr char kSdpPayloadType[] = "application/sdp";

// How long the listen loop waits for a packet before checking for stop()
constexpr int kPollMilliseconds = 200;

bool startsWith(const char* data, size_t length, const char* prefix) {
    const size_t n = std::strlen(prefix);
    return length >= n && std::memcmp(data, prefix, n) == 0;
}

std::string ipv4Text(const void* networkOrder) {
    char text[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, networkOrder, text, sizeof(text));
    return text;
}

bool fail(std::string* error, const std::string& text) {
    if (error) *error = text;
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// Packet parsing
// ---------------------------------------------------------------------------

SAPAnnouncement SAPListener::parseAnnouncement(const char* data, size_t length, const std::string& sourceAddress) {
    SAPAnnouncement result;
    result.sourceAddress = sourceAddress;
    if (length < kBaseHeaderSize || length > kMaxPacketSize) return result;

    const auto flags = static_cast<uint8_t>(data[0]);
    if (((flags >> 5) & 0x07) != 1) return result;                // only SAP version 1
    if (flags & (kEncryptedBit | kCompressedBit)) return result;  // neither is supported
    const bool ipv6Origin = (flags & kAddressTypeBit) != 0;
    const size_t authBytes = static_cast<size_t>(static_cast<uint8_t>(data[1])) * 4;
    const size_t originBytes = ipv6Origin ? 16 : 4;
    size_t payloadStart = kBaseHeaderSize + originBytes + authBytes;
    if (payloadStart >= length) return result;

    // The payload type is optional: a payload that starts as an SDP (or, in
    // a deletion, as its o= line) has none
    const char* payload = data + payloadStart;
    if (!startsWith(payload, length - payloadStart, "v=0") && !startsWith(payload, length - payloadStart, "o=")) {
        const void* end = std::memchr(payload, '\0', length - payloadStart);
        if (end == nullptr) return result;
        const auto typeLength = static_cast<size_t>(static_cast<const char*>(end) - payload);
        if (std::string(payload, typeLength) != kSdpPayloadType) return result;
        payloadStart += typeLength + 1;
        payload = data + payloadStart;
    }
    const size_t payloadLength = length - payloadStart;
    const bool deletion = (flags & kDeletionBit) != 0;
    // An announcement carries a whole SDP; a deletion may carry only o=
    if (!startsWith(payload, payloadLength, "v=0") && !(deletion && startsWith(payload, payloadLength, "o="))) {
        return result;
    }

    result.sessionDescription.assign(payload, payloadLength);
    result.deletion = deletion;
    result.messageIdHash = static_cast<uint16_t>((static_cast<uint8_t>(data[2]) << 8) | static_cast<uint8_t>(data[3]));
    if (!ipv6Origin) result.originatingSource = ipv4Text(data + kBaseHeaderSize);
    return result;
}

std::string sapSessionIdentity(const std::string& sdp) {
    std::istringstream lines(sdp);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("o=", 0) != 0) continue;
        // o=<username> <sess-id> <sess-version> <nettype> <addrtype> <address>
        std::istringstream fields(line.substr(2));
        std::vector<std::string> parts;
        std::string part;
        while (fields >> part) parts.push_back(part);
        if (parts.size() != 6) return {};
        return parts[0] + " " + parts[1] + " " + parts[3] + " " + parts[4] + " " + parts[5];
    }
    return {};
}

// ---------------------------------------------------------------------------
// SAPSessionTable
// ---------------------------------------------------------------------------

SAPSessionTable::SAPSessionTable(Clock::duration timeout, size_t capacity)
    : timeout_(timeout), capacity_(std::max<size_t>(capacity, 1)) {}

SAPSessionTable::Result SAPSessionTable::apply(const SAPAnnouncement& packet, Clock::time_point now) {
    if (packet.sessionDescription.empty()) return {};
    // Our own announcer once wrote 0.0.0.0 here (#125); the sender is the
    // better name for the origin then
    const std::string source = packet.originatingSource.empty() || packet.originatingSource == "0.0.0.0"
                                   ? packet.sourceAddress
                                   : packet.originatingSource;
    // With the address the packet came from, as any host can write another's
    // originating source and o= line (#580)
    const std::string origin = packet.sourceAddress + " " + source;
    const std::string identity = sapSessionIdentity(packet.sessionDescription);
    std::string problem;
    const auto sdp = SDPParser::parseString(packet.sessionDescription, &problem);
    // Keyed on the stream's address as well: some devices give every stream
    // they announce the same o= line
    const auto keyFor = [&](const SDPSession& session) {
        return origin + "\n" + (identity.empty() ? "#" + std::to_string(packet.messageIdHash) : identity) + "\n" +
               session.connectionAddress + ":" + std::to_string(session.port);
    };
    const auto eraseWhere = [&](const auto& matches) {
        size_t erased = 0;
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (matches(it->second)) {
                it = entries_.erase(it);
                ++erased;
            } else {
                ++it;
            }
        }
        return erased;
    };

    if (packet.deletion) {
        // A deletion may carry only the o= line, without the stream's address
        size_t erased = sdp ? entries_.erase(keyFor(*sdp)) : 0;
        if (erased == 0) {
            erased = eraseWhere([&](const Entry& e) { return e.origin == origin && e.hash == packet.messageIdHash; });
        }
        if (erased == 0 && !identity.empty()) {
            erased = eraseWhere([&](const Entry& e) { return e.origin == origin && e.identity == identity; });
        }
        return erased == 0 ? Result{} : Result{Change::Removed, std::nullopt};
    }

    if (!sdp) {
        // A session with only video is no stream that can't be read
        const bool audio = packet.sessionDescription.find("\nm=audio") != std::string::npos;
        return {Change::None, std::nullopt, audio ? problem : std::string{}};
    }
    const std::string key = keyFor(*sdp);
    const auto existing = entries_.find(key);
    if (existing != entries_.end() && existing->second.session.sdpText == packet.sessionDescription) {
        existing->second.session.lastHeard = now;
        existing->second.hash = packet.messageIdHash;  // the same SDP under another hash is no change
        return {};
    }
    // A newer version of a session replaces the older ones, wherever they
    // were sent: a stream that moves to another address is still one stream
    size_t superseded = 0;
    if (!identity.empty()) {
        const std::string version = sessionVersionDigits(*sdp);
        superseded = eraseWhere([&](const Entry& e) {
            return e.origin == origin && e.identity == identity &&
                   isNewerSessionVersion(version, sessionVersionDigits(e.session.sdp));
        });
    }
    const bool added = existing == entries_.end() && superseded == 0;
    if (entries_.count(key) == 0 && entries_.size() >= capacity_) {
        const auto oldest = std::min_element(entries_.begin(), entries_.end(), [](const auto& a, const auto& b) {
            return a.second.session.lastHeard < b.second.session.lastHeard;
        });
        entries_.erase(oldest);
        overflowed_ = true;
    }
    Entry entry;
    entry.session.sdp = *sdp;
    entry.session.sdpText = packet.sessionDescription;
    entry.session.sourceAddress = packet.sourceAddress;
    entry.session.lastHeard = now;
    entry.hash = packet.messageIdHash;
    entry.origin = origin;
    entry.identity = identity;
    entries_[key] = entry;
    return {added ? Change::Added : Change::Changed, entry.session};
}

void SAPSessionTable::expire(Clock::time_point now) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        it = now - it->second.session.lastHeard >= timeout_ ? entries_.erase(it) : std::next(it);
    }
}

std::vector<DiscoveredSession> SAPSessionTable::sessions() const {
    std::vector<DiscoveredSession> result;
    result.reserve(entries_.size());
    for (const auto& item : entries_) result.push_back(item.second.session);
    std::stable_sort(result.begin(), result.end(),
                     [](const auto& a, const auto& b) { return a.lastHeard < b.lastHeard; });
    return result;
}

// ---------------------------------------------------------------------------
// SAPListener
// ---------------------------------------------------------------------------

class SAPListener::Impl {
public:
    explicit Impl(Config config) : config_(std::move(config)), table_(config_.timeout) {}

    ~Impl() { stop(); }

    bool start(std::string* error) {
        if (thread_.joinable()) return fail(error, "already listening");
        const int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) return fail(error, std::string("can't open a socket: ") + std::strerror(errno));
        if (!setUp(fd, error)) {
            close(fd);
            return false;
        }
        fd_ = fd;
        running_ = true;
        thread_ = std::thread(&Impl::listen, this);
        return true;
    }

    void stop() {
        running_ = false;
        // From a callback: the loop ends after it returns, and the
        // destructor joins
        if (thread_.joinable() && std::this_thread::get_id() == thread_.get_id()) return;
        if (thread_.joinable()) thread_.join();
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }

    void registerSessionCallback(const SAPSessionCallback& callback) {
        std::lock_guard<std::mutex> lock(callbacksMutex_);
        callbacks_.push_back(callback);
    }

    void registerUnreadableCallback(const SAPUnreadableCallback& callback) {
        std::lock_guard<std::mutex> lock(callbacksMutex_);
        unreadableCallbacks_.push_back(callback);
    }

    std::vector<DiscoveredSession> discoveredSessions() {
        std::lock_guard<std::mutex> lock(tableMutex_);
        table_.expire(SAPSessionTable::Clock::now());
        return table_.sessions();
    }

    bool overflowed() {
        std::lock_guard<std::mutex> lock(tableMutex_);
        return table_.overflowed();
    }

private:
    bool setUp(int fd, std::string* error) {
        // Other SAP listeners on this Mac keep receiving too
        const int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(config_.port);
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
            return fail(error, "can't listen on port " + std::to_string(config_.port) + ": " + std::strerror(errno));
        }
        in_addr interfaceAddress{};
        interfaceAddress.s_addr = htonl(INADDR_ANY);
        if (!config_.interfaceAddress.empty() &&
            inet_pton(AF_INET, config_.interfaceAddress.c_str(), &interfaceAddress) != 1) {
            return fail(error, "not an IPv4 address: " + config_.interfaceAddress);
        }
        for (const auto& group : config_.groups) {
            ip_mreq membership{};
            membership.imr_interface = interfaceAddress;
            if (inet_pton(AF_INET, group.c_str(), &membership.imr_multiaddr) != 1 ||
                setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership)) < 0) {
                return fail(error, "can't join " + group + ": " + std::strerror(errno));
            }
        }
        return true;
    }

    void listen() {
        // One byte over the largest packet parsed, so a bigger one is
        // refused instead of read cut short
        std::vector<char> buffer(kMaxPacketSize + 1);
        while (running_) {
            pollfd waiting{fd_, POLLIN, 0};
            const int ready = poll(&waiting, 1, kPollMilliseconds);
            if (ready <= 0) continue;
            sockaddr_in from{};
            socklen_t fromLength = sizeof(from);
            const ssize_t n =
                recvfrom(fd_, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr*>(&from), &fromLength);
            if (n < 0 && errno != EINTR && errno != EAGAIN) {
                // A socket that keeps failing would otherwise spin
                std::this_thread::sleep_for(std::chrono::milliseconds(kPollMilliseconds));
            }
            if (n <= 0) continue;
            const SAPAnnouncement packet =
                parseAnnouncement(buffer.data(), static_cast<size_t>(n), ipv4Text(&from.sin_addr));
            SAPSessionTable::Result result;
            {
                std::lock_guard<std::mutex> lock(tableMutex_);
                const auto now = SAPSessionTable::Clock::now();
                table_.expire(now);
                result = table_.apply(packet, now);
            }
            if (result.session) notify(callbacks_, *result.session);
            if (!result.problem.empty()) notify(unreadableCallbacks_, packet, result.problem);
        }
    }

    // Callbacks are copied out, so one may call back into the listener
    template <typename Callback, typename... Args>
    void notify(const std::vector<Callback>& registered, const Args&... args) {
        std::vector<Callback> callbacks;
        {
            std::lock_guard<std::mutex> lock(callbacksMutex_);
            callbacks = registered;
        }
        for (const auto& callback : callbacks) callback(args...);
    }

    const Config config_;
    int fd_{-1};
    std::atomic<bool> running_{false};
    std::thread thread_;

    std::mutex callbacksMutex_;
    std::vector<SAPSessionCallback> callbacks_;
    std::vector<SAPUnreadableCallback> unreadableCallbacks_;

    std::mutex tableMutex_;
    SAPSessionTable table_;
};

SAPListener::SAPListener(Config config) : pimpl_(std::make_unique<Impl>(std::move(config))) {}

SAPListener::~SAPListener() = default;

bool SAPListener::start(std::string* error) { return pimpl_->start(error); }

void SAPListener::stop() { pimpl_->stop(); }

void SAPListener::registerSessionCallback(const SAPSessionCallback& callback) {
    pimpl_->registerSessionCallback(callback);
}

void SAPListener::registerUnreadableCallback(const SAPUnreadableCallback& callback) {
    pimpl_->registerUnreadableCallback(callback);
}

std::vector<DiscoveredSession> SAPListener::discoveredSessions() const { return pimpl_->discoveredSessions(); }

bool SAPListener::overflowed() const { return pimpl_->overflowed(); }

} // namespace AES67
