/// @file Types.h
/// @brief Common types and structures used throughout the AES67 driver.

#pragma once

#include <cstdint>
#include <string>
#include <array>
#include <chrono>
#include <atomic>
#include <uuid/uuid.h>

namespace AES67 {

// ============================================================================
// Stream Identification
// ============================================================================

/// UUID-based identifier for AES67 streams. Comparable and map-ordered.
class StreamID {
public:
    /// Generate a null (zero) StreamID.
    StreamID();
    explicit StreamID(const uint8_t uuid[16]);
    explicit StreamID(const std::string& uuidString);

    bool operator==(const StreamID& other) const;
    bool operator!=(const StreamID& other) const;
    bool operator<(const StreamID& other) const;

    std::string toString() const;
    bool isNull() const;

    /// Return a null StreamID (all zeros).
    static StreamID null();
    /// Generate a new random StreamID.
    static StreamID generate();

private:
    std::array<uint8_t, 16> uuid_;
};

// ============================================================================
// Audio Formats
// ============================================================================

/// Audio encoding formats supported by AES67 streams.
enum class AudioEncoding {
    L16,     ///< 16-bit linear PCM (AES67 standard)
    L24,     ///< 24-bit linear PCM (AES67 standard)
    DoP,     ///< DSD over PCM
    Unknown
};

/// Standard AES67/AES3 sample rates in Hz.
enum class SampleRate : uint32_t {
    SR_44100  = 44100,
    SR_48000  = 48000,
    SR_88200  = 88200,
    SR_96000  = 96000,
    SR_176400 = 176400,
    SR_192000 = 192000,
    SR_352800 = 352800,
    SR_384000 = 384000
};

// ============================================================================
// Statistics
// ============================================================================

/// Non-atomic snapshot of stream statistics, safe to read from any thread.
struct StatisticsSnapshot {
    uint64_t packetsReceived{0};    // from the stream's own sender
    uint64_t packetsLost{0};
    uint64_t malformedPackets{0};   // received, but not usable by the stream
    uint64_t outOfOrderPackets{0};
    int64_t lastPacketTimeNs{0};    // steady_clock; 0 before the first packet
    uint64_t bytesReceived{0};
    uint64_t packetsSent{0};        // handed to the network; failed sends are only in sendErrors
    uint64_t sendErrors{0};
    uint64_t bytesSent{0};

    double getPacketLossPercent() const {
        if (packetsReceived == 0) return 0.0;
        return (static_cast<double>(packetsLost) / (packetsReceived + packetsLost)) * 100.0;
    }

    int64_t timeSinceLastPacketMs() const {
        if (lastPacketTimeNs == 0) return -1;
        auto now = std::chrono::steady_clock::now();
        int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now.time_since_epoch()).count();
        return (nowNs - lastPacketTimeNs) / 1000000; // ns to ms
    }
};

/// Live counters of one stream, updated by its own thread without locks.
/// Readers take a snapshot(); the fields mean what they do there.
struct Statistics {
    std::atomic<uint64_t> packetsReceived{0};
    std::atomic<uint64_t> packetsLost{0};
    std::atomic<uint64_t> malformedPackets{0};
    std::atomic<uint64_t> outOfOrderPackets{0};
    std::atomic<int64_t> lastPacketTimeNs{0};
    std::atomic<uint64_t> bytesReceived{0};
    std::atomic<uint64_t> packetsSent{0};
    std::atomic<uint64_t> sendErrors{0};
    std::atomic<uint64_t> bytesSent{0};

    void reset();
    StatisticsSnapshot snapshot() const;
};

// ============================================================================
// Network Types
// ============================================================================

/// IPv4 network address with port and TTL for multicast.
struct NetworkAddress {
    std::string ip;
    uint16_t port;
    uint8_t ttl{32};   ///< Time-to-live for multicast (default 32 hops)

    bool isValid() const;
    bool isMulticast() const;
    bool isAES67Multicast() const;  // 239.x.x.x range

    std::string toString() const;
};

/// PTP (IEEE 1588) clock configuration for stream synchronisation.
struct PTPConfig {
    int domain{0};              ///< PTP domain number (-1 = no PTP)
    std::string masterMAC;      ///< Master clock MAC address
    bool enabled{true};
};

// ============================================================================
// Stream Information
// ============================================================================

/// Complete description of an active or configured AES67 stream.
struct StreamInfo {
    StreamID id;
    std::string name;
    std::string description;

    // Network
    NetworkAddress source;
    NetworkAddress multicast;

    // Audio format
    AudioEncoding encoding;
    uint32_t sampleRate;
    uint16_t numChannels;
    uint8_t payloadType;

    // Timing
    uint32_t ptime;         ///< Packet time in microseconds
    uint32_t framecount;    ///< Samples per RTP packet

    // PTP
    PTPConfig ptp;

    // Statistics
    StatisticsSnapshot stats;

    // State
    bool isActive{false};
    bool isConnected{false};
    std::chrono::steady_clock::time_point startTime;

    bool isValid() const;
};

// ============================================================================
// Device Configuration
// ============================================================================

/// Global device configuration with audio, network, and path settings.
struct DeviceConfig {
    static constexpr size_t kMaxChannels = 128;   ///< Device channels each way. The driver's other names for it are set from this

    // Audio settings
    double sampleRate{48000.0};
    uint32_t bufferSize{64};

    // Network settings
    bool ptpEnabled{true};
    bool sapDiscoveryEnabled{true};

    // Ring buffer settings (deprecated)
    size_t ringBufferSize{512};  // Minimum size (power of 2)

    // Device identification
    std::string deviceName{"AES67 Device"};
    std::string manufacturerName{"AES67 Driver"};
    std::string deviceUID{"AES67-Device-001"};

    // Paths
    std::string configPath{"/Library/Application Support/AES67Driver/config.json"};
    std::string mappingsPath{"/Library/Application Support/AES67Driver/mappings.json"};

    bool isValid() const;
};

// ============================================================================
// Error Types
// ============================================================================

/// Error codes used throughout the driver subsystems.
enum class ErrorCode {
    Success = 0,

    // Network errors
    NetworkSocketError,
    NetworkBindError,
    NetworkMulticastJoinError,
    NetworkSendError,
    NetworkReceiveError,

    // SDP errors
    SDPParseError,
    SDPInvalidFormat,
    SDPMissingField,
    SDPInvalidValue,

    // Mapping errors
    MappingOverlap,
    MappingOutOfRange,
    MappingNoChannelsAvailable,
    MappingInvalidStream,

    // Stream errors
    StreamNotFound,
    StreamAlreadyExists,
    StreamSampleRateMismatch,
    StreamInvalidConfiguration,

    // PTP errors
    PTPNotAvailable,
    PTPNotLocked,
    PTPDomainInvalid,

    // Audio errors
    AudioDeviceNotFound,
    AudioFormatNotSupported,
    AudioBufferOverrun,
    AudioBufferUnderrun,

    // Generic errors
    InvalidParameter,
    OutOfMemory,
    FileNotFound,
    FileReadError,
    FileWriteError,
    NotImplemented,
    InternalError
};

/// Error with code, message, and optional context string.
struct Error {
    ErrorCode code;
    std::string message;
    std::string context;

    Error(ErrorCode c, const std::string& msg = "", const std::string& ctx = "")
        : code(c), message(msg), context(ctx) {}

    bool isSuccess() const { return code == ErrorCode::Success; }
    std::string toString() const;
};

// ============================================================================
// Utility Functions
// ============================================================================

/// Utility functions for sample rate conversion, IP validation, and formatting.
namespace Utils {
    uint32_t sampleRateToHz(SampleRate sr);
    SampleRate hzToSampleRate(uint32_t hz);

    bool isValidIPv4(const std::string& ip);
    bool isMulticastIP(const std::string& ip);
    /// Check if IP is in the AES67 multicast range (239.x.x.x).
    bool isAES67MulticastIP(const std::string& ip);

    /// Current time in nanoseconds since epoch (steady clock).
    uint64_t getNanoseconds();
    uint64_t getMicroseconds();
    uint64_t getMilliseconds();

    /// Format byte count as human-readable string (e.g. "1.5 MB").
    std::string formatBytes(uint64_t bytes);
    std::string formatDuration(std::chrono::milliseconds ms);
}

} // namespace AES67
