//
// SimpleRTP.h
// AES67 macOS Driver - Build #8
// Minimal RTP implementation for AES67 (RFC 3550)
//

#pragma once

#include <atomic>
#include <cstdint>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <string>

namespace AES67 {
namespace RTP {

//
// RTP Header (RFC 3550 Section 5.1)
//
// 0                   1                   2                   3
// 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |V=2|P|X|  CC   |M|     PT      |       sequence number         |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |                           timestamp                           |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |           synchronization source (SSRC) identifier            |
// +=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+
//
#pragma pack(push, 1)
struct RTPHeader {
    // Byte 0
    uint8_t cc:4;          // CSRC count
    uint8_t extension:1;   // Extension bit
    uint8_t padding:1;     // Padding bit
    uint8_t version:2;     // Version (always 2)

    // Byte 1
    uint8_t payloadType:7; // Payload type
    uint8_t marker:1;      // Marker bit

    // Bytes 2-3
    uint16_t sequenceNumber;

    // Bytes 4-7
    uint32_t timestamp;

    // Bytes 8-11
    uint32_t ssrc;

    // Convert to network byte order
    void toNetworkOrder() {
        sequenceNumber = htons(sequenceNumber);
        timestamp = htonl(timestamp);
        ssrc = htonl(ssrc);
    }

    // Convert from network byte order
    void toHostOrder() {
        sequenceNumber = ntohs(sequenceNumber);
        timestamp = ntohl(timestamp);
        ssrc = ntohl(ssrc);
    }
};
#pragma pack(pop)

static_assert(sizeof(RTPHeader) == 12, "RTP header must be 12 bytes");

//
// RTP Payload Types (RFC 3551)
//
constexpr uint8_t PT_PCMU = 0;      // G.711 μ-law
constexpr uint8_t PT_GSM = 3;       // GSM
constexpr uint8_t PT_G723 = 4;      // G.723
constexpr uint8_t PT_PCMA = 8;      // G.711 A-law
constexpr uint8_t PT_L16_2CH = 10;  // L16 stereo
constexpr uint8_t PT_L16_1CH = 11;  // L16 mono
constexpr uint8_t PT_DYNAMIC = 96;  // Dynamic payload types start here

//
// AES67 uses dynamic payload types (96-127) for L16/L24
//
/// Signed distance from one 16-bit RTP sequence number to another, accounting
/// for wraparound: positive if `to` is after `from`, in [-32768, 32767].
inline int32_t sequenceDistance(uint16_t from, uint16_t to) {
    return static_cast<int16_t>(static_cast<uint16_t>(to - from));
}

constexpr uint8_t PT_AES67_L16 = 96;
constexpr uint8_t PT_AES67_L24 = 97;

//
// RTP Packet
//
struct RTPPacket {
    RTPHeader header;
    uint8_t* payload;
    size_t payloadSize;
    in_addr source{};  // the sender's address, set by RTPSocket::receive()

    RTPPacket() : payload(nullptr), payloadSize(0) {
        header.version = 2;
        header.padding = 0;
        header.extension = 0;
        header.cc = 0;
        header.marker = 0;
        header.payloadType = PT_AES67_L16;
        header.sequenceNumber = 0;
        header.timestamp = 0;
        header.ssrc = 0;
    }
};

/// Parses one received RTP packet (RFC 3550 5.1). The payload starts after
/// any CSRCs and header extension and excludes padding. Returns false if the
/// packet is shorter than its header says.
bool parsePacket(uint8_t* data, size_t length, RTPPacket& packet);

//
// RTP Socket - Simple UDP multicast wrapper
//
class RTPSocket {
public:
    RTPSocket();
    ~RTPSocket();

    // Receiver setup
    /// @param interfaceIndex Interface to join on (if_nametoindex); 0 lets the kernel choose.
    /// @param sender The only host to accept packets from; 0.0.0.0 accepts any.
    /// A multicast receiver reads only packets sent to its group, not others
    /// sent to its port. For a unicast one see setOnlyItsAddress().
    /// @param receiveBufferBytes SO_RCVBUF: how much may wait to be read.
    bool openReceiver(const char* multicastIP, uint16_t port, unsigned interfaceIndex = 0, in_addr sender = {},
                      int receiveBufferBytes = kMaxReceiveBufferBytes);
    static constexpr int kMaxReceiveBufferBytes = 4 * 1024 * 1024;

    /// Unicast receiver: whether to read only packets sent to the address it
    /// was opened for (#603), or those sent to any address of this Mac, as it
    /// does at first. Stays set when the socket is opened again. Another
    /// thread may be in receive().
    void setOnlyItsAddress(bool only) { onlyItsAddress_.store(only, std::memory_order_relaxed); }
    bool onlyItsAddress() const { return onlyItsAddress_.load(std::memory_order_relaxed); }

    /// Packets not read because of that, which were sent to another unicast or
    /// broadcast address. Never goes back to zero.
    uint64_t sentElsewhere() const { return sentElsewhere_.load(std::memory_order_relaxed); }

    // Transmitter setup
    /// @param interfaceIndex Interface to send on (if_nametoindex); 0 lets the routing table choose.
    /// @param ttl Multicast TTL. 0 keeps packets on this host (loopback only).
    /// @param source This Mac's address to send from; 0.0.0.0 lets the kernel choose.
    bool openTransmitter(const char* multicastIP, uint16_t port, unsigned interfaceIndex = 0, uint8_t ttl = 32,
                         in_addr source = {});

    /// Why the last open that failed did, for the user, with the system's
    /// error: "the port can't be opened (Permission denied)".
    const std::string& openFailure() const { return openFailure_; }

    /// The socket's multicast TTL as the kernel reports it (0 if not open).
    uint8_t multicastTTL() const;

    /// Marks sent packets with `dscp` (0 to 63). @return false if it is out
    /// of range or the kernel refuses (errno says why).
    bool setDscp(uint8_t dscp);

    /// The DSCP on sent packets as the kernel reports it (-1 if not open).
    int dscp() const;

    /// How often send() tries a packet that a signal interrupted (EINTR) or
    /// that found the send buffer full (EAGAIN).
    static constexpr int kSendAttempts = 3;

    // Send RTP packet
    /// Never blocks. @return the bytes sent, or -1 with errno set: the packet
    /// is dropped.
    ssize_t send(const RTPPacket& packet);

    /// receive() read a datagram that is not a whole RTP packet: too short,
    /// cut off by the buffer, or a header that does not fit its length.
    static constexpr ssize_t kUnreadable = -2;

    // Receive RTP packet
    /// @return the datagram's size, 0 if none was waiting or it was not for
    ///         this stream (see openReceiver()), kUnreadable, or -1
    ///         on a socket error.
    /// @param kernelHostTime If non-null, receives the kernel's arrival time in
    ///        host ticks (SO_TIMESTAMP_MONOTONIC), or 0 if unavailable.
    ssize_t receive(RTPPacket& packet, uint8_t* buffer, size_t bufferSize, uint64_t* kernelHostTime = nullptr);

    /// Receiver: leave the multicast group on the open socket, or join it
    /// again as openReceiver() did, for the same sender if it named one. Does
    /// nothing and succeeds if that is already so. Another thread may be in
    /// receive() meanwhile, but not in open or close().
    /// @return false, with errno set, if the socket is still in the group
    ///         (leave) or still out of it (join).
    bool leaveGroup();
    bool joinGroup();
    /// Whether the last open, leaveGroup() or joinGroup() left it in the group
    bool inGroup() const { return inGroup_; }
    /// Whether the last leaveGroup() found that the socket was already out of
    /// the group, or that the interface is gone
    bool lostMembership() const { return lostMembership_; }

    /// Whether this is an open multicast receiver that joined on a known
    /// interface. With none, joining again could land on another one.
    bool canRejoin() const { return isOpen() && isReceiver_ && joinedInterfaceIndex_ != 0 && isMulticast(); }
    in_addr group() const { return multicastAddr_.sin_addr; }
    unsigned interfaceIndex() const { return joinedInterfaceIndex_; }

    // Close socket
    void close();

    // Socket status checks
    bool isOpen() const { return sockfd_ >= 0; }
    bool isValid() const;

    // Get socket file descriptor for poll()
    int getFd() const { return sockfd_; }

private:
    bool isMulticast() const;

    // One setsockopt() each. False with the reason in errno
    bool addMembership() const;
    bool dropMembership() const;

    /// Closes the socket and keeps why for openFailure(). @return false
    bool failOpen(const char* what, int error);

    int sockfd_;
    struct sockaddr_in multicastAddr_;
    bool isReceiver_;
    in_addr sender_{};  // receiver: the only host to accept packets from (0.0.0.0: any)
    std::atomic<bool> onlyItsAddress_{false};
    std::atomic<uint64_t> sentElsewhere_{0};
    unsigned joinedInterfaceIndex_{0};  // interface the group was joined on (for the leave)
    bool inGroup_{false};
    bool lostMembership_{false};
    std::string openFailure_;
};

//
// L16 Audio Encoder/Decoder (16-bit PCM, network byte order)
//
class L16Codec {
public:
    // Encode float samples to L16 (big-endian 16-bit PCM)
    static void encode(const float* samples, size_t numSamples, uint8_t* output);

    // Decode L16 to float samples
    static void decode(const uint8_t* input, size_t numBytes, float* samples);
};

//
// L24 Audio Encoder/Decoder (24-bit PCM, network byte order)
//
class L24Codec {
public:
    // Encode float samples to L24 (big-endian 24-bit PCM)
    static void encode(const float* samples, size_t numSamples, uint8_t* output);

    // Decode L24 to float samples
    static void decode(const uint8_t* input, size_t numBytes, float* samples);
};

} // namespace RTP
} // namespace AES67
