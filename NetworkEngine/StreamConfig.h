//
// StreamConfig.h
// AES67 macOS Driver - Build #10
// Stream configuration persistence with JSON serialization
//

#pragma once

#include "../Shared/Types.h"
#include "../Driver/SDPParser.h"
#include "StreamChannelMapper.h"
#include "Json.h"
#include "Dscp.h"
#include "StreamTrim.h"
#include "Clock/ClockSourceSetting.h"
#include <mutex>
#include <string>
#include <vector>
#include <optional>
#include <filesystem>

namespace AES67 {

//
// Persisted Stream Configuration
//
// Complete stream configuration including SDP session and channel mapping
// Used for saving/loading stream configurations across driver restarts
//
struct PersistedStreamConfig {
    SDPSession sdp;
    ChannelMapping mapping;

    // Metadata
    bool enabled{true};              // Whether stream is active
    std::string description;         // User-provided description
    uint64_t createdTimestamp{0};    // When stream was added
    uint64_t modifiedTimestamp{0};   // Last modification

    // Network interface for multicast binding (e.g., "en0" or "192.168.1.10").
    // Empty string = the interface that routes the stream's group.
    std::string networkInterface;

    // Send streams: DSCP mark on their packets, 0 to 63. Saved only when not
    // the default.
    uint8_t dscp{kDscpRtp};

    // Level correction in dB, kMinTrimDb to kMaxTrimDb (#172). Saved only when
    // not 0.
    double trimDb{0.0};

    // Fields of the entry and its "sdp" and "mapping" objects that this
    // version doesn't know, written back as they were (#157)
    JsonValue::Object otherFields;
    JsonValue::Object otherSdpFields;
    JsonValue::Object otherMappingFields;

    // Validation
    bool isValid() const;
};

/// One entry of streams.json. `raw` is the entry as it was in the file;
/// `config` is empty when it couldn't be read (a field of the wrong type, a
/// number out of range, or an invalid stream). An entry the driver doesn't
/// load is written back from `raw`, so nothing in the file is lost.
struct SavedStreamEntry {
    std::optional<PersistedStreamConfig> config;
    JsonValue raw;
};

struct LoadedStreamConfig {
    enum class Status {
        Missing,  ///< no config file, or an empty one
        Corrupt,  ///< can't be read, not JSON, or not shaped like streams.json (the file stays as it is)
        UnknownVersion,  ///< of a version this driver doesn't know (see unknownVersion())
        Loaded,
    };
    Status status{Status::Missing};
    std::vector<SavedStreamEntry> entries;
    std::optional<std::string> text;  ///< the whole file; "" without one, nullopt if it can't be read
};

/// Held while this process writes a config file. The driver takes it before it
/// ends the process (Driver/ExitWithCoreAudio.h).
std::timed_mutex& configWriteMutex();

//
// Stream Configuration Manager
//
// Handles saving and loading stream configurations to/from disk
// Configurations are stored in JSON format at:
// /Library/Application Support/AES67Driver/streams.json
//
class StreamConfigManager {
public:
    /// The device's receive latency, "latencyMs" next to "streams" in the
    /// file: how far behind now received audio plays. The default is 8 of
    /// AES67's 1 ms packets (Docs/Step2-Clocking-Plan.md, decision 1).
    /// Lowest: a packet's first sample is a packet time old when it is sent,
    /// so 2 ms leaves 1 ms packets 1 ms for the network and the receive thread.
    static constexpr double kDefaultLatencyMs = 8.0;
    static constexpr double kMinLatencyMs = 2.0;
    static constexpr double kMaxLatencyMs = 20.0;

    /// Longest "deviceName", in bytes of UTF-8.
    static constexpr size_t kMaxDeviceNameBytes = 64;

    /// Largest streams.json that is read or written (#160). An entry with a
    /// full SDP is about 3 KB, and the device's 128 channels each way are at
    /// most 256 streams, which is under 1 MB.
    static constexpr size_t kMaxFileBytes = 4u << 20;

    StreamConfigManager();
    ~StreamConfigManager();

    //
    // Configuration File Management
    //

    /// Get the active configuration file path (first found in search order).
    std::string getConfigPath() const;

    /// Set a custom configuration file path (overrides search).
    void setConfigPath(const std::string& path);

    /// Ensure the configuration directory exists.
    bool ensureConfigDirectoryExists();

    /// Get all config search paths in order of priority.
    /// Search order:
    ///   1. AES67_CONFIG_PATH environment variable (if set, and then only that)
    ///   2. ~/Library/Application Support/AES67Driver/streams.json (user)
    ///   3. /Library/Application Support/AES67Driver/streams.json (system)
    static std::vector<std::string> getConfigSearchPaths();

    /// Find first existing config file from search paths.
    /// @return Path to existing config, or empty string if none found.
    static std::string findExistingConfig();

    /// "latencyMs" from the first config file found. The default if there is
    /// no file, no value or an unknown version, and, with a log line, if it isn't a number in range.
    static double loadLatencyMs();

    /// "clockSource" from the same file: what may steer the device clock.
    /// Automatic without one and, with a log line, if it isn't one of the values allowed.
    static ClockSourceSetting loadClockSource();

    /// "deviceName" from the first config file found: the device's name in
    /// Core Audio (#172). Empty if there is no file, no value or an unknown
    /// version, and, with a log line, if it isn't a name the device can have.
    static std::string loadDeviceName();

    /// "rtcp" from the first config file found: whether streams send
    /// RTCP reports. False without it, and, with a log line, if it isn't true
    /// or false.
    static bool loadRtcpEnabled();

    //
    // Save/Load Operations
    //

    /// Write all stream configurations, followed by `kept` (entries from the
    /// file that weren't loaded, written back unchanged). The file's own
    /// settings, such as "latencyMs", stay as they are in it now. The file is
    /// replaced atomically: on any error the old file is left as it was. It
    /// is an error too if the old file can't be read or whyNotReplace() names
    /// a reason to keep it, if the new one would be over kMaxFileBytes, or if
    /// another user could redirect the write: the file is a symlink, or its
    /// directory belongs to or can be written by others (#160). Each is logged,
    /// and on failure `error` says why, worded to follow "streams are not saved: ".
    /// On success `written` is the file's new text. This takes no lock. The
    /// caller tries to take a ConfigLock first, as StreamsFile::save() does,
    /// which also saves when it can't have the lock.
    bool saveConfig(const std::vector<PersistedStreamConfig>& configs,
                    const std::vector<JsonValue>& kept = {}, std::string* error = nullptr,
                    std::string* written = nullptr);

    /// Read the config file, through a symlink too. It never writes: a
    /// corrupt file stays as it is, and so does the user's <path>.bak (#629).
    LoadedStreamConfig loadConfig();

    /// The file's text now: "" without a file, nullopt if it can't be read.
    std::optional<std::string> readText() const;

    /// Whether there is nothing in the file that a save could lose.
    bool isFileMissingOrEmpty() const;

    // Save a single stream configuration (append or update)
    bool saveStream(const PersistedStreamConfig& config);

    // Remove a stream from saved configuration
    bool removeStream(const StreamID& id);

    //
    // JSON Serialization
    //

    // Convert stream configs (and kept entries) to JSON text, with
    // `settings` (see fileSettings()) before them
    static std::string toJSON(const std::vector<PersistedStreamConfig>& configs,
                              const std::vector<JsonValue>& kept = {},
                              const JsonValue::Object& settings = {});

    /// What a file's text holds besides "version" and "streams", to write
    /// back with toJSON(). Empty if it isn't a JSON object.
    static JsonValue::Object fileSettings(const std::string& json);

    /// The file's "version" if this driver doesn't know it, fit for a log
    /// line. Such a file is neither loaded nor saved over: a newer driver
    /// wrote it, and its fields may mean something else. nullopt for a file
    /// to go on with: version 1.0, no version, or not a JSON object.
    ///
    /// Fields that a driver may ignore don't need a new version, as unknown
    /// fields are kept. When 1.0 is no longer the only version, fromJSON() is
    /// where to convert an older file.
    static std::optional<std::string> unknownVersion(const std::string& json);

    /// Why no streams can be read from a file holding `contents`, worded to
    /// follow its path: it isn't JSON, its version is unknown, or it has no
    /// "streams" array. nullopt if they can, or if the file is empty.
    static std::optional<std::string> whyNotLoad(const std::string& contents);

    /// Why a file holding `contents` must not be saved over, worded like
    /// whyNotLoad(). A save can't tell what it would lose if that has a reason
    /// (#157), and it would drop all but the last of several "streams" lists
    /// (#629). nullopt if it can be saved over; an empty file can.
    static std::optional<std::string> whyNotReplace(const std::string& contents);

    /// Parse a whole file. nullopt if it isn't a JSON object with a "streams"
    /// array, or its version is unknown; a bad entry only makes that entry
    /// unreadable.
    static std::optional<std::vector<SavedStreamEntry>> fromJSON(const std::string& json);

    static JsonValue configToJSON(const PersistedStreamConfig& config);

    /// nullopt if a field has the wrong type or doesn't fit, or the result
    /// isn't a valid stream. Missing fields keep their defaults.
    static std::optional<PersistedStreamConfig> configFromJSON(const JsonValue& json);

    //
    // Helper Functions
    //

    // Create a persisted config from SDP and mapping
    static PersistedStreamConfig createConfig(
        const SDPSession& sdp,
        const ChannelMapping& mapping,
        const std::string& description = ""
    );

    /// Replace `path` with `contents` atomically: a reader sees the old file
    /// or the whole new one, and on failure the old file is untouched. The new
    /// file keeps the old one's permissions, plus read for everyone. A symlink
    /// at `path` is refused. On failure `error` says why.
    static bool writeFileAtomically(const std::string& path, const std::string& contents,
                                    std::string* error = nullptr);

    // Get current Unix timestamp (seconds since epoch)
    static uint64_t getCurrentTimestamp();

private:
    std::string configPath_;
    std::string defaultConfigFile_{"streams.json"};

    static JsonValue sdpToJSON(const SDPSession& sdp);
    static JsonValue mappingToJSON(const ChannelMapping& mapping);
};

} // namespace AES67
