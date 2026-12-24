//
// StreamConfig.cpp
// AES67 macOS Driver - Build #10
// Stream configuration persistence implementation
//

#include "StreamConfig.h"
#include "LogText.h"
#include "NetworkUtils.h"
#include "ReadFile.h"
#include "../Driver/DebugLog.h"
#include <algorithm>
#include <sys/stat.h>
#include <ctime>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <limits>
#include <map>
#include <pwd.h>
#include <random>
#include <unistd.h>
#include <utility>

namespace AES67 {

// ============================================================================
// PersistedStreamConfig Implementation
// ============================================================================

bool PersistedStreamConfig::isValid() const {
    bool sdpValid = sdp.isValid();
    bool mappingValid = mapping.isValid();

    if (!sdpValid) {
        AES67_LOG("PersistedStreamConfig: SDP is invalid");
    }
    if (!mappingValid) {
        AES67_LOG("PersistedStreamConfig: Mapping is invalid");
    }

    return sdpValid && mappingValid;
}

// ============================================================================
// StreamConfigManager Implementation
// ============================================================================

StreamConfigManager::StreamConfigManager() {
    // An explicit AES67_CONFIG_PATH is used even before it exists: falling
    // through to another file would load (and then save over) a config the
    // caller didn't ask for
    const char* envPath = std::getenv("AES67_CONFIG_PATH");
    std::string existingConfig = findExistingConfig();
    if (envPath && envPath[0] != '\0') {
        configPath_ = envPath;
        AES67_LOGF("StreamConfigManager: Using AES67_CONFIG_PATH: %s", configPath_.c_str());
    } else if (!existingConfig.empty()) {
        configPath_ = existingConfig;
        AES67_LOGF("StreamConfigManager: Found config at: %s", configPath_.c_str());
    } else {
        // Default to system-wide location for new configs
        configPath_ = "/Library/Application Support/AES67Driver/" + defaultConfigFile_;
        AES67_LOGF("StreamConfigManager: No existing config found, will use: %s", configPath_.c_str());
    }

    // Log available interfaces for debugging
    auto interfaces = NetworkUtils::getActiveInterfacesWithIPs();
    AES67_LOGF("StreamConfigManager: Available network interfaces (%zu):", interfaces.size());
    for (const auto& iface : interfaces) {
        AES67_LOGF("  - %s: %s", iface.first.c_str(), iface.second.c_str());
    }
}

std::vector<std::string> StreamConfigManager::getConfigSearchPaths() {
    std::vector<std::string> paths;

    // 1. Environment variable override (highest priority)
    const char* envPath = std::getenv("AES67_CONFIG_PATH");
    if (envPath && envPath[0] != '\0') {
        paths.push_back(envPath);
        AES67_LOGF("StreamConfigManager: AES67_CONFIG_PATH set to: %s", envPath);
        return paths;
    }

    // 2. User-level config (~/.config/AES67Driver or ~/Library/Application Support)
    const char* home = std::getenv("HOME");
    if (!home) {
        struct passwd* pw = getpwuid(getuid());
        if (pw) home = pw->pw_dir;
    }
    if (home && home[0] != '\0') {
        std::string userPath = std::string(home) + "/Library/Application Support/AES67Driver/streams.json";
        paths.push_back(userPath);
    }

    // 3. System-wide config (default)
    paths.push_back("/Library/Application Support/AES67Driver/streams.json");

    return paths;
}

std::string StreamConfigManager::findExistingConfig() {
    auto searchPaths = getConfigSearchPaths();

    for (const auto& path : searchPaths) {
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            AES67_LOGF("StreamConfigManager: Found config file at: %s", path.c_str());
            return path;
        }
    }

    return "";
}

namespace {

/// Parses a whole file's text.
std::optional<JsonValue> parseDocument(std::string_view text, std::string* error = nullptr) {
    return JsonValue::parse(withoutByteOrderMark(text), error);
}

/// Reads the streams file into `contents`. False, with the reason in errno, if
/// it can't be opened, a read fails part way or it is over kMaxFileBytes.
bool readWholeFile(const std::string& path, std::string& contents) {
    errno = readFileUpTo(path, StreamConfigManager::kMaxFileBytes, contents);
    return errno == 0;
}

std::string whyNotRead(int error) {
    return readErrorText(error, StreamConfigManager::kMaxFileBytes);
}

/// The version toJSON() writes, and the only one there has been.
constexpr const char* kFileVersion = "1.0";

/// See StreamConfigManager::unknownVersion().
std::optional<std::string> unknownVersionOf(const JsonValue& document) {
    const JsonValue* version = document.find("version");
    if (!version) return std::nullopt;
    // Edited by hand it can be a number: 1.0 or 1
    const std::string text = version->asString() ? *version->asString() : version->dump();
    if (text == kFileVersion || text == "1") return std::nullopt;
    return forLog(text, 32);
}

} // namespace

std::optional<std::string> StreamConfigManager::unknownVersion(const std::string& json) {
    const auto document = parseDocument(json);
    return document ? unknownVersionOf(*document) : std::nullopt;
}

std::optional<std::string> StreamConfigManager::whyNotLoad(const std::string& contents) {
    if (contents.empty()) return std::nullopt;
    std::string error;
    const auto document = parseDocument(contents, &error);
    if (!document) return "isn't valid JSON (" + error + ")";
    if (const auto version = unknownVersionOf(*document)) {
        return "has version \"" + *version + "\", which this version doesn't know";
    }
    const JsonValue* streams = document->find("streams");
    if (!streams || !streams->asArray()) return "has no \"streams\" array";
    return std::nullopt;
}

std::optional<std::string> StreamConfigManager::whyNotReplace(const std::string& contents) {
    if (auto reason = whyNotLoad(contents)) return reason;
    const auto document = parseDocument(contents);
    if (!document || !document->asObject()) return std::nullopt;  // an empty file
    const auto& members = *document->asObject();
    const auto lists = std::count_if(members.begin(), members.end(),
                                     [](const JsonValue::Member& member) { return member.key == "streams"; });
    if (lists > 1) return "has more than one \"streams\" list, and only the last is read";
    return std::nullopt;
}

namespace {

/// A setting next to "streams" in the first config file found, whose path
/// goes in `path`. nullopt if there is none.
std::optional<JsonValue> loadSetting(const char* key, std::string& path) {
    path = StreamConfigManager::findExistingConfig();
    if (path.empty()) return std::nullopt;
    // A file that can't be read, isn't JSON or has an unknown version is
    // reported when the streams are loaded
    std::string contents;
    if (!readWholeFile(path, contents)) return std::nullopt;
    const auto document = parseDocument(contents);
    if (!document || unknownVersionOf(*document)) return std::nullopt;
    const JsonValue* value = document->find(key);
    if (!value) return std::nullopt;
    return *value;
}

} // namespace

std::string StreamConfigManager::loadDeviceName() {
    std::string path;
    const auto value = loadSetting("deviceName", path);
    if (!value) return "";
    const std::string* name = value->asString();
    if (name && name->empty()) return "";
    // forLog() changes a name that is too long or has control characters
    if (!name || name->find_first_not_of(' ') == std::string::npos || forLog(*name, kMaxDeviceNameBytes) != *name) {
        AES67_NOTICEF("WARNING: \"deviceName\" in %s must be text of at most %zu bytes without control characters; "
                      "the device keeps its usual name", path.c_str(), kMaxDeviceNameBytes);
        return "";
    }
    return *name;
}

double StreamConfigManager::loadLatencyMs() {
    std::string path;
    const auto value = loadSetting("latencyMs", path);
    if (!value) return kDefaultLatencyMs;
    const auto ms = value->asDouble();
    if (!ms || *ms < kMinLatencyMs || *ms > kMaxLatencyMs) {
        AES67_NOTICEF("WARNING: \"latencyMs\" in %s must be a number from %g to %g; using %g", path.c_str(),
                      kMinLatencyMs, kMaxLatencyMs, kDefaultLatencyMs);
        return kDefaultLatencyMs;
    }
    return *ms;
}

ClockSourceSetting StreamConfigManager::loadClockSource() {
    const std::string path = findExistingConfig();
    std::string contents;
    // As for the latency, the stream load reports a file it can't use
    if (path.empty() || !readWholeFile(path, contents)) return {};
    const auto document = parseDocument(contents);
    if (!document || unknownVersionOf(*document)) return {};
    const JsonValue* value = document->find("clockSource");
    if (!value) return {};
    const std::string* text = value->asString();
    const auto setting = text ? ClockSourceSetting::parse(*text) : std::nullopt;
    if (!setting) {
        AES67_NOTICEF("WARNING: \"clockSource\" in %s must be \"auto\", \"ptp\", \"mac\" or a receive stream's "
                      "address and port, such as \"239.69.1.1:5004\"; using \"auto\"", path.c_str());
        return {};
    }
    return *setting;
}

bool StreamConfigManager::loadRtcpEnabled() {
    // As in loadLatencyMs(), a file that can't be used is reported elsewhere
    const std::string path = findExistingConfig();
    std::string contents;
    if (path.empty() || !readWholeFile(path, contents)) return false;
    const auto document = parseDocument(contents);
    if (!document || unknownVersionOf(*document)) return false;
    const JsonValue* value = document->find("rtcp");
    if (!value) return false;
    const auto enabled = value->asBool();
    if (!enabled) {
        AES67_NOTICEF("WARNING: \"rtcp\" in %s must be true or false; RTCP stays off", path.c_str());
        return false;
    }
    return *enabled;
}

StreamConfigManager::~StreamConfigManager() = default;

std::string StreamConfigManager::getConfigPath() const {
    return configPath_;
}

void StreamConfigManager::setConfigPath(const std::string& path) {
    configPath_ = path;
}

bool StreamConfigManager::ensureConfigDirectoryExists() {
    // Extract directory from config path
    size_t lastSlash = configPath_.find_last_of('/');
    if (lastSlash == std::string::npos) {
        return false;
    }

    std::string dir = configPath_.substr(0, lastSlash);

    // Check if directory already exists
    struct stat st;
    if (stat(dir.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }

    // Directory doesn't exist — create parent first, then target.
    // For /Library/Application Support/AES67Driver/ the parent should already exist,
    // but handle the case where it doesn't gracefully.
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        AES67_LOGF("StreamConfigManager: Failed to create directory '%s': %s",
                   dir.c_str(), ec.message().c_str());
        return false;
    }

    // Set directory permissions to 755 (rwxr-xr-x)
    chmod(dir.c_str(), 0755);

    return true;
}

namespace {

/// A file descriptor that closes itself.
class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {}
    ~Descriptor() { close(); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return fd_; }
    /// close()'s result, with its errno.
    int close() {
        const int fd = std::exchange(fd_, -1);
        return fd < 0 ? 0 : ::close(fd);
    }

private:
    int fd_;
};

bool isTrustedOwner(uid_t owner) {
    return owner == 0 || owner == geteuid();
}

/// Why the driver must not write in `dir`, open as `fd`, or "": another user
/// could then choose which file a save replaces (#160). A symlink on the way
/// there is fine if root or this user made it: /tmp and /var are symlinks on
/// macOS. Write permission for the directory's group is fine too, as its
/// owner chose that group.
std::string whyUnsafeDirectory(int fd, const std::string& dir) {
    struct stat st;
    if (fstat(fd, &st) != 0) return "can't check " + dir + ": " + strerror(errno);
    if (!isTrustedOwner(st.st_uid)) return dir + " belongs to another user (uid " + std::to_string(st.st_uid) + ")";
    if ((st.st_mode & S_IWOTH) && !(st.st_mode & S_ISVTX)) return dir + " can be written by every user";
    for (size_t end = dir.find('/', 1);; end = dir.find('/', end + 1)) {
        const std::string part = dir.substr(0, end);
        if (lstat(part.c_str(), &st) == 0 && S_ISLNK(st.st_mode) && !isTrustedOwner(st.st_uid)) {
            return part + " is a symlink that another user made (uid " + std::to_string(st.st_uid) + ")";
        }
        if (end == std::string::npos) return "";
    }
}

/// Creates a new file in the directory `dirFd`, with a name made from `name`.
/// @return its descriptor and name, or -1 with the reason in errno.
std::pair<int, std::string> createTempFile(int dirFd, const std::string& name) {
    constexpr int kAttempts = 100;
    std::random_device random;
    for (int i = 0; i < kAttempts; ++i) {
        const std::string temp = name + "." + std::to_string(random());
        const int fd = openat(dirFd, temp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) return {fd, temp};
    }
    return {-1, ""};
}

struct ReplaceOptions {
    mode_t addedMode{0};             ///< permissions to add to the old file's
    bool checkDirectory{false};      ///< refuse if whyUnsafeDirectory()
};

/// Write `contents` to a temporary file next to `path`, flush it to disk and
/// rename it over `path`. rename() is atomic, so a reader sees either the old
/// file or the whole new one; on any failure the old file is untouched. The
/// new file keeps the old one's mode unless `options` says otherwise. A
/// symlink at `path` is refused (#160). Every step after opening the directory
/// is relative to it, so nobody can swap the path for another in between.
/// @return "", or why it failed.
std::string replaceFileAtomically(const std::string& path, const std::string& contents, const ReplaceOptions& options) {
    const std::lock_guard<std::timed_mutex> writing(configWriteMutex());
    const auto failed = [&](const std::string& step) { return "can't " + step + ": " + strerror(errno); };
    const size_t lastSlash = path.find_last_of('/');
    const std::string dir = lastSlash == std::string::npos ? "." : path.substr(0, lastSlash == 0 ? 1 : lastSlash);
    const std::string name = lastSlash == std::string::npos ? path : path.substr(lastSlash + 1);

    const Descriptor dirFd(open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dirFd.get() < 0) return failed("open " + dir);
    if (options.checkDirectory) {
        const std::string unsafe = whyUnsafeDirectory(dirFd.get(), dir);
        if (!unsafe.empty()) return unsafe;
    }

    // 0644 for a new file: the manager app reads it as another user
    mode_t mode = 0644;
    struct stat old;
    if (fstatat(dirFd.get(), name.c_str(), &old, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(old.st_mode)) return path + " is a symlink; replace it with a regular file or remove it";
        mode = static_cast<mode_t>((old.st_mode & 07777) | options.addedMode);
    }

    const std::pair<int, std::string> temp = createTempFile(dirFd.get(), name);
    if (temp.first < 0) return failed("create a temporary file in " + dir);
    Descriptor file(temp.first);
    const auto abandon = [&](const std::string& step) {
        const std::string why = failed(step);
        unlinkat(dirFd.get(), temp.second.c_str(), 0);
        return why;
    };

    size_t written = 0;
    while (written < contents.size()) {
        const ssize_t n = write(file.get(), contents.data() + written, contents.size() - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return abandon("write the new file");
        written += static_cast<size_t>(n);
    }
    if (fchmod(file.get(), mode) != 0) return abandon("set the new file's permissions");
    // fsync alone leaves the data in the drive's cache on macOS
    if (fcntl(file.get(), F_FULLFSYNC) != 0 && fsync(file.get()) != 0) return abandon("flush the new file");
    if (file.close() != 0) return abandon("close the new file");
    if (renameat(dirFd.get(), temp.second.c_str(), dirFd.get(), name.c_str()) != 0) return abandon("replace " + path);
    // The rename is a change to the directory entry: until the directory is
    // flushed, a crash can still roll it back. The new file is already in
    // place, so a failure here is logged rather than reported as a failed save.
    if (fcntl(dirFd.get(), F_FULLFSYNC) != 0 && fsync(dirFd.get()) != 0) {
        AES67_LOGF("StreamConfigManager: Failed to flush directory %s: %s", dir.c_str(), strerror(errno));
    }
    return "";
}

} // namespace

std::timed_mutex& configWriteMutex() {
    // Never destroyed: a save may still run while the process ends
    static std::timed_mutex& mutex = *new std::timed_mutex;
    return mutex;
}

bool StreamConfigManager::saveConfig(const std::vector<PersistedStreamConfig>& configs,
                                     const std::vector<JsonValue>& kept, std::string* error,
                                     std::string* written) {
    const auto failed = [error](std::string why) {
        if (error) *error = std::move(why);
        return false;
    };
    if (!ensureConfigDirectoryExists()) {
        AES67_LOG("StreamConfigManager: Failed to create config directory");
        return failed("can't create the directory of " + configPath_);
    }

    // Without reading the old file there is no telling what a save would lose
    std::string existing;
    const int readError = readWholeFile(configPath_, existing) ? 0 : errno;
    if (readError != 0 && readError != ENOENT) {
        const std::string why = "can't read " + configPath_ + " (" + whyNotRead(readError) + ")";
        AES67_NOTICEF("WARNING: %s: streams are not saved", why.c_str());
        return failed(why);
    }
    if (const auto reason = whyNotReplace(existing)) {
        AES67_NOTICEF("WARNING: %s %s: streams are not saved", configPath_.c_str(), reason->c_str());
        return failed(configPath_ + " " + *reason);
    }
    std::string text = toJSON(configs, kept, fileSettings(existing)) + "\n";
    // The next start would refuse to read it, and load no streams at all
    if (text.size() > kMaxFileBytes) {
        const std::string why = configPath_ + " would be " + std::to_string(text.size()) +
                                " bytes, and the limit is " + std::to_string(kMaxFileBytes);
        AES67_NOTICEF("WARNING: streams are not saved: %s", why.c_str());
        return failed(why);
    }
    ReplaceOptions options;
    options.checkDirectory = true;
    const std::string problem = replaceFileAtomically(configPath_, text, options);
    if (!problem.empty()) {
        AES67_NOTICEF("WARNING: streams are not saved: %s", problem.c_str());
        return failed(problem);
    }

    AES67_LOGF("StreamConfigManager: Saved %zu stream configurations (+%zu not loaded) to %s",
               configs.size(), kept.size(), configPath_.c_str());
    if (written) *written = std::move(text);
    return true;
}

std::optional<std::string> StreamConfigManager::readText() const {
    std::string contents;
    if (!readWholeFile(configPath_, contents) && errno != ENOENT && errno != ENOTDIR) return std::nullopt;
    return contents;
}

bool StreamConfigManager::isFileMissingOrEmpty() const {
    const auto text = readText();
    return text && text->empty();
}

namespace {

/// Names each direction the driver doesn't know, such as "sendOnly": its stream receives (#623).
void warnOfUnknownDirections(const std::vector<SavedStreamEntry>& entries) {
    static constexpr size_t kMaxLoggedText = 64;
    for (const auto& entry : entries) {
        if (!entry.config) continue;  // logged as unreadable
        const SDPSession& sdp = entry.config->sdp;
        const auto known = {"recvonly", "sendonly", "sendrecv", "inactive"};
        if (std::find(known.begin(), known.end(), sdp.direction) != known.end()) continue;
        AES67_NOTICEF("WARNING: stream '%s' has the unknown direction \"%s\", so it is a receive stream. "
                      "To send, it needs \"sendonly\"",
                      forLog(sdp.sessionName, kMaxLoggedText).c_str(), forLog(sdp.direction, kMaxLoggedText).c_str());
    }
}

} // namespace

LoadedStreamConfig StreamConfigManager::loadConfig() {
    LoadedStreamConfig result;

    std::string& json = result.text.emplace();
    if (!readWholeFile(configPath_, json)) {
        if (errno == ENOENT || errno == ENOTDIR) {
            AES67_LOGF("StreamConfigManager: Config file not found: %s", configPath_.c_str());
            return result;
        }
        // There but unreadable (permissions, sandbox): still the user's
        // config, which must not be saved over
        AES67_NOTICEF("WARNING: can't read %s (%s): no streams are loaded. Fix it, then run \"sudo aes67ctl reload\"",
                      configPath_.c_str(), whyNotRead(errno).c_str());
        result.text.reset();
        result.status = LoadedStreamConfig::Status::Corrupt;
        return result;
    }
    if (json.empty()) {
        AES67_LOGF("StreamConfigManager: Config file is empty: %s", configPath_.c_str());
        return result;
    }

    if (const auto version = unknownVersion(json)) {
        AES67_NOTICEF("WARNING: %s has version \"%s\", which this driver doesn't know: no streams are loaded, and "
                      "the file is left as it is. Replace it, then run \"sudo aes67ctl reload\"",
                      configPath_.c_str(), version->c_str());
        result.status = LoadedStreamConfig::Status::UnknownVersion;
        return result;
    }

    auto entries = fromJSON(json);
    if (entries) {
        result.status = LoadedStreamConfig::Status::Loaded;
        result.entries = std::move(*entries);
        AES67_LOGF("StreamConfigManager: Read %zu stream entries from %s", result.entries.size(), configPath_.c_str());
        warnOfUnknownDirections(result.entries);
        return result;
    }

    // Corrupt. The file stays as it is, and saveConfig() refuses to replace it
    // (#157), so it needs no copy (#629)
    result.status = LoadedStreamConfig::Status::Corrupt;
    AES67_NOTICEF("WARNING: %s %s: no streams are loaded, and the file is left as it is. Fix it, then run "
                  "\"sudo aes67ctl reload\"", configPath_.c_str(), whyNotLoad(json).value_or("can't be used").c_str());
    return result;
}

// ============================================================================
// JSON Serialization
// ============================================================================

std::string StreamConfigManager::toJSON(const std::vector<PersistedStreamConfig>& configs,
                                        const std::vector<JsonValue>& kept,
                                        const JsonValue::Object& settings) {
    JsonValue streams = JsonValue::array();
    for (const auto& config : configs) {
        streams.push(configToJSON(config));
    }
    for (const auto& entry : kept) {
        streams.push(entry);
    }

    JsonValue document = JsonValue::object();
    document.add("version", JsonValue::string(kFileVersion));
    for (const auto& setting : settings) {
        document.add(setting.key, setting.value);
    }
    return document.add("streams", std::move(streams)).dump();
}

JsonValue::Object StreamConfigManager::fileSettings(const std::string& json) {
    JsonValue::Object settings;
    const auto document = parseDocument(json);
    if (!document || !document->asObject()) return settings;
    for (const auto& member : *document->asObject()) {
        if (member.key != "version" && member.key != "streams") settings.push_back(member);
    }
    return settings;
}

namespace {

void addAll(JsonValue& json, const JsonValue::Object& members) {
    for (const auto& member : members) json.add(member.key, member.value);
}

/// SDP text that is the same for nearly every stream: written only when it
/// isn't, and read back if it is there.
constexpr std::pair<const char*, std::string SDPSession::*> kRarelySetSdpText[] = {
    {"sessionIDText", &SDPSession::sessionIDText},
    {"sessionVersionText", &SDPSession::sessionVersionText},
    {"originNetworkType", &SDPSession::originNetworkType},
    {"originAddressType", &SDPSession::originAddressType},
    {"connectionType", &SDPSession::connectionType},
    {"connectionNetwork", &SDPSession::connectionNetwork},
    {"mediaType", &SDPSession::mediaType},
    {"transport", &SDPSession::transport},
};

} // namespace

JsonValue StreamConfigManager::configToJSON(const PersistedStreamConfig& config) {
    JsonValue json = JsonValue::object();
    json.add("enabled", JsonValue::boolean(config.enabled))
        .add("description", JsonValue::string(config.description))
        .add("createdTimestamp", JsonValue::number(config.createdTimestamp))
        .add("modifiedTimestamp", JsonValue::number(config.modifiedTimestamp))
        .add("networkInterface", JsonValue::string(config.networkInterface));
    if (config.dscp != kDscpRtp) {
        json.add("dscp", JsonValue::number(static_cast<uint64_t>(config.dscp)));
    }
    if (config.trimDb != 0.0) json.add("trimDb", JsonValue::number(config.trimDb));
    JsonValue sdp = sdpToJSON(config.sdp);
    addAll(sdp, config.otherSdpFields);
    JsonValue mapping = mappingToJSON(config.mapping);
    addAll(mapping, config.otherMappingFields);
    json.add("sdp", std::move(sdp)).add("mapping", std::move(mapping));
    addAll(json, config.otherFields);
    return json;
}

JsonValue StreamConfigManager::sdpToJSON(const SDPSession& sdp) {
    JsonValue json = JsonValue::object();
    json.add("sessionName", JsonValue::string(sdp.sessionName))
        .add("sessionInfo", JsonValue::string(sdp.sessionInfo))
        .add("sessionID", JsonValue::number(static_cast<uint64_t>(sdp.sessionID)))
        .add("sessionVersion", JsonValue::number(static_cast<uint64_t>(sdp.sessionVersion)))
        .add("originUsername", JsonValue::string(sdp.originUsername))
        .add("originAddress", JsonValue::string(sdp.originAddress))
        .add("connectionAddress", JsonValue::string(sdp.connectionAddress))
        .add("ttl", JsonValue::number(static_cast<uint64_t>(sdp.ttl)))
        .add("port", JsonValue::number(static_cast<uint64_t>(sdp.port)))
        .add("payloadType", JsonValue::number(static_cast<uint64_t>(sdp.payloadType)))
        .add("encoding", JsonValue::string(sdp.encoding))
        .add("sampleRate", JsonValue::number(static_cast<uint64_t>(sdp.sampleRate)))
        .add("numChannels", JsonValue::number(static_cast<uint64_t>(sdp.numChannels)))
        .add("ptime", JsonValue::number(sdp.ptime))
        .add("framecount", JsonValue::number(static_cast<uint64_t>(sdp.framecount)))
        .add("sourceAddress", JsonValue::string(sdp.sourceAddress))
        .add("ptpDomain", JsonValue::number(static_cast<int64_t>(sdp.ptpDomain)))
        .add("ptpMasterMAC", JsonValue::string(sdp.ptpMasterMAC))
        .add("mediaClockType", JsonValue::string(sdp.mediaClockType))
        .add("direction", JsonValue::string(sdp.direction));
    // Written only when set, so the entries of streams without them stay as
    // they were. A receive stream added from an announcement can name more
    // than one grandmaster (#376).
    if (sdp.ptpVersion != SDPSession{}.ptpVersion) {
        json.add("ptpVersion", JsonValue::string(sdp.ptpVersion));
    }
    if (!sdp.otherRefClocks.empty()) {
        JsonValue references = JsonValue::array();
        for (const auto& value : sdp.otherRefClocks) references.push(JsonValue::string(value));
        json.add("otherRefClocks", std::move(references));
    }
    const SDPSession usual;
    for (const auto& [key, field] : kRarelySetSdpText) {
        if (sdp.*field != usual.*field) json.add(key, JsonValue::string(sdp.*field));
    }
    if (sdp.timeStart != 0) json.add("timeStart", JsonValue::number(sdp.timeStart));
    if (sdp.timeStop != 0) json.add("timeStop", JsonValue::number(sdp.timeStop));
    if (!sdp.customAttributes.empty()) {
        JsonValue attributes = JsonValue::object();
        for (const auto& [name, value] : sdp.customAttributes) attributes.add(name, JsonValue::string(value));
        json.add("customAttributes", std::move(attributes));
    }
    return json;
}

JsonValue StreamConfigManager::mappingToJSON(const ChannelMapping& mapping) {
    return JsonValue::object()
        .add("streamID", JsonValue::string(mapping.streamID.toString()))
        .add("streamName", JsonValue::string(mapping.streamName))
        .add("streamChannelCount", JsonValue::number(static_cast<uint64_t>(mapping.streamChannelCount)))
        .add("deviceChannelStart", JsonValue::number(static_cast<uint64_t>(mapping.deviceChannelStart)))
        .add("deviceChannelCount", JsonValue::number(static_cast<uint64_t>(mapping.deviceChannelCount)));
}

// ============================================================================
// JSON Deserialization
// ============================================================================

namespace {

/// Reads optional fields of one JSON object. A missing field leaves its
/// target as it was; a field of the wrong type or out of range marks the
/// whole object unreadable, and the first such field is logged.
class FieldReader {
public:
    FieldReader(const JsonValue& object, const char* what) : object_(object), what_(what) {}

    bool ok() const { return ok_; }

    template <typename T>
    void unsignedInt(const char* key, T& out) {
        const JsonValue* value = member(key);
        if (!value) return;
        const auto n = value->asUInt64();
        if (!n || *n > std::numeric_limits<T>::max()) return fail(key);
        out = static_cast<T>(*n);
    }

    /// An integer from 0 to `max`; anything else is logged with the range.
    void unsignedInt(const char* key, uint8_t& out, uint8_t max) {
        const JsonValue* value = member(key);
        if (!value) return;
        const auto n = value->asUInt64();
        if (!n || *n > max) {
            if (ok_) AES67_LOGF("StreamConfigManager: %s field \"%s\" must be 0 to %u", what_, key, unsigned{max});
            ok_ = false;
            return;
        }
        out = static_cast<uint8_t>(*n);
    }

    void signedInt(const char* key, int& out) {
        const JsonValue* value = member(key);
        if (!value) return;
        const auto n = value->asInt64();
        if (!n || *n < std::numeric_limits<int>::min() || *n > std::numeric_limits<int>::max()) return fail(key);
        out = static_cast<int>(*n);
    }

    void number(const char* key, double& out) {
        const JsonValue* value = member(key);
        if (!value) return;
        const auto n = value->asDouble();
        if (!n) return fail(key);
        out = *n;
    }

    /// A number from `min` to `max`; anything else is logged with the range.
    void number(const char* key, double& out, double min, double max) {
        const JsonValue* value = member(key);
        if (!value) return;
        const auto n = value->asDouble();
        if (!n || !(*n >= min && *n <= max)) {
            if (ok_) AES67_LOGF("StreamConfigManager: %s field \"%s\" must be %g to %g", what_, key, min, max);
            ok_ = false;
            return;
        }
        out = *n;
    }

    void text(const char* key, std::string& out) {
        const JsonValue* value = member(key);
        if (!value) return;
        const std::string* s = value->asString();
        if (!s) return fail(key);
        out = *s;
    }

    /// A string that is one of `allowed`.
    void text(const char* key, std::string& out, std::initializer_list<const char*> allowed) {
        std::string value = out;
        text(key, value);
        if (std::find(allowed.begin(), allowed.end(), value) == allowed.end()) return fail(key);
        out = std::move(value);
    }

    /// An array of at most `max` strings.
    void texts(const char* key, std::vector<std::string>& out, size_t max) {
        const JsonValue* value = member(key);
        if (!value) return;
        const JsonValue::Array* items = value->asArray();
        if (!items || items->size() > max) return fail(key);
        std::vector<std::string> result;
        for (const auto& item : *items) {
            const std::string* s = item.asString();
            if (!s) return fail(key);
            result.push_back(*s);
        }
        out = std::move(result);
    }

    /// An object whose members are all strings.
    void texts(const char* key, std::map<std::string, std::string>& out) {
        const JsonValue* members = object(key);
        if (!members) return;
        std::map<std::string, std::string> result;
        for (const auto& item : *members->asObject()) {
            const std::string* s = item.value.asString();
            if (!s) return fail(key);
            result[item.key] = *s;
        }
        out = std::move(result);
    }

    void flag(const char* key, bool& out) {
        const JsonValue* value = member(key);
        if (!value) return;
        const auto b = value->asBool();
        if (!b) return fail(key);
        out = *b;
    }

    /// A nested object, or nullptr (and unreadable) if it is something else.
    const JsonValue* object(const char* key) {
        const JsonValue* value = member(key);
        if (!value) return nullptr;
        if (!value->asObject()) fail(key);
        return value->asObject() ? value : nullptr;
    }

    /// A field older versions wrote and nothing uses now: not in others().
    void retired(const char* key) { member(key); }

    /// The members nothing above has asked for.
    JsonValue::Object others() const {
        JsonValue::Object result;
        for (const auto& item : *object_.asObject()) {
            if (std::find(known_.begin(), known_.end(), item.key) == known_.end()) result.push_back(item);
        }
        return result;
    }

private:
    const JsonValue* member(const char* key) {
        known_.emplace_back(key);
        return object_.find(key);
    }

    void fail(const char* key) {
        if (ok_) AES67_LOGF("StreamConfigManager: Unreadable %s field \"%s\"", what_, key);
        ok_ = false;
    }

    const JsonValue& object_;
    const char* what_;
    std::vector<std::string> known_;
    bool ok_{true};
};

bool readSdp(const JsonValue& json, SDPSession& sdp, JsonValue::Object& others) {
    FieldReader r(json, "sdp");
    r.text("sessionName", sdp.sessionName);
    r.text("sessionInfo", sdp.sessionInfo);
    r.unsignedInt("sessionID", sdp.sessionID);
    r.unsignedInt("sessionVersion", sdp.sessionVersion);
    r.text("originUsername", sdp.originUsername);
    r.text("originAddress", sdp.originAddress);
    r.text("connectionAddress", sdp.connectionAddress);
    r.unsignedInt("ttl", sdp.ttl);
    r.unsignedInt("port", sdp.port);
    r.unsignedInt("payloadType", sdp.payloadType);
    r.text("encoding", sdp.encoding);
    r.unsignedInt("sampleRate", sdp.sampleRate);
    r.unsignedInt("numChannels", sdp.numChannels);
    r.number("ptime", sdp.ptime);  // fractional ms allowed
    r.unsignedInt("framecount", sdp.framecount);
    r.text("sourceAddress", sdp.sourceAddress);
    r.signedInt("ptpDomain", sdp.ptpDomain);
    r.text("ptpMasterMAC", sdp.ptpMasterMAC);
    r.text("ptpVersion", sdp.ptpVersion, {"IEEE1588-2008", "IEEE1588-2019"});
    r.texts("otherRefClocks", sdp.otherRefClocks, kMaxOtherRefClocks);
    r.text("mediaClockType", sdp.mediaClockType);
    r.text("direction", sdp.direction);
    for (const auto& [key, field] : kRarelySetSdpText) r.text(key, sdp.*field);
    r.unsignedInt("timeStart", sdp.timeStart);
    r.unsignedInt("timeStop", sdp.timeStop);
    r.texts("customAttributes", sdp.customAttributes);
    others = r.others();
    return r.ok();
}

bool readMapping(const JsonValue& json, ChannelMapping& mapping, JsonValue::Object& others) {
    FieldReader r(json, "mapping");
    std::string streamID;
    r.text("streamID", streamID);
    mapping.streamID = StreamID(streamID);  // malformed reads as null, which isValid() refuses
    r.text("streamName", mapping.streamName);
    r.unsignedInt("streamChannelCount", mapping.streamChannelCount);
    r.unsignedInt("deviceChannelStart", mapping.deviceChannelStart);
    r.unsignedInt("deviceChannelCount", mapping.deviceChannelCount);
    r.retired("streamChannelOffset");  // #265
    r.retired("channelMap");
    others = r.others();
    return r.ok();
}

} // namespace

std::optional<std::vector<SavedStreamEntry>> StreamConfigManager::fromJSON(const std::string& json) {
    std::string error;
    auto document = parseDocument(json, &error);
    if (!document) {
        AES67_LOGF("StreamConfigManager: Config is not valid JSON (%s)", error.c_str());
        return std::nullopt;
    }

    if (const auto version = unknownVersionOf(*document)) {
        AES67_LOGF("StreamConfigManager: Config has unknown version \"%s\"", version->c_str());
        return std::nullopt;
    }

    const JsonValue* streams = document->find("streams");
    if (!streams || !streams->asArray()) {
        AES67_LOG("StreamConfigManager: Config has no \"streams\" array");
        return std::nullopt;
    }

    std::vector<SavedStreamEntry> entries;
    for (const auto& item : *streams->asArray()) {
        entries.push_back(SavedStreamEntry{configFromJSON(item), item});
    }
    return entries;
}

namespace {

/// Gives a send stream a session ID of its own if its entry has none, or has
/// another sender's as text, copied from a receive stream. It is made from the
/// stream's UUID, so the driver and aes67ctl get the same one at every load.
void takeOwnSession(PersistedStreamConfig& config) {
    SDPSession& sdp = config.sdp;
    if (sdp.direction != "sendonly" && sdp.direction != "sendrecv") return;
    sdp.sessionIDText.clear();
    sdp.sessionVersionText.clear();
    if (sdp.sessionID != 0) return;
    uint32_t hash = 2166136261u;  // FNV-1a
    for (const char c : config.mapping.streamID.toString()) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
    sdp.sessionID = std::max(hash, 1u);
}

} // namespace

std::optional<PersistedStreamConfig> StreamConfigManager::configFromJSON(const JsonValue& json) {
    if (!json.asObject()) {
        AES67_LOG("StreamConfigManager: Stream entry is not an object");
        return std::nullopt;
    }

    PersistedStreamConfig config;
    FieldReader r(json, "stream");
    r.flag("enabled", config.enabled);
    r.text("description", config.description);
    r.unsignedInt("createdTimestamp", config.createdTimestamp);
    r.unsignedInt("modifiedTimestamp", config.modifiedTimestamp);
    // Kept as written ("en0", an IPv4 address, or "auto"/""): streams
    // resolve it each time they start. Resolving it here froze the
    // address of the moment, and saving then made it permanent.
    // No interface specified: left empty, which means the interface that
    // routes the stream's group when it starts
    r.text("networkInterface", config.networkInterface);
    r.unsignedInt("dscp", config.dscp, kDscpMax);
    r.number("trimDb", config.trimDb, kMinTrimDb, kMaxTrimDb);

    const JsonValue* sdp = r.object("sdp");
    const JsonValue* mapping = r.object("mapping");
    r.retired("jitterBufferDepth");  // #41
    config.otherFields = r.others();
    if (!r.ok()) return std::nullopt;

    if (sdp && !readSdp(*sdp, config.sdp, config.otherSdpFields)) {
        AES67_LOG("StreamConfigManager: Failed to parse SDP from JSON");
        return std::nullopt;
    }
    if (mapping && !readMapping(*mapping, config.mapping, config.otherMappingFields)) {
        AES67_LOG("StreamConfigManager: Failed to parse mapping from JSON");
        return std::nullopt;
    }

    if (!config.isValid()) {
        AES67_LOG("StreamConfigManager: Parsed config is invalid");
        return std::nullopt;
    }
    takeOwnSession(config);

    return config;
}

// ============================================================================
// Helper Functions
// ============================================================================

bool StreamConfigManager::writeFileAtomically(const std::string& path, const std::string& contents,
                                              std::string* error) {
    // aes67ctl writes as root what the driver and the keepalive service read as
    // other users (#347). Read only: this must not let anyone else write.
    ReplaceOptions options;
    options.addedMode = 0444;
    const std::string problem = replaceFileAtomically(path, contents, options);
    if (error) *error = problem;
    return problem.empty();
}

PersistedStreamConfig StreamConfigManager::createConfig(
    const SDPSession& sdp,
    const ChannelMapping& mapping,
    const std::string& description
) {
    PersistedStreamConfig config;
    config.sdp = sdp;
    config.mapping = mapping;
    config.description = description;
    config.enabled = true;
    config.createdTimestamp = getCurrentTimestamp();
    config.modifiedTimestamp = config.createdTimestamp;

    return config;
}

uint64_t StreamConfigManager::getCurrentTimestamp() {
    return static_cast<uint64_t>(std::time(nullptr));
}

} // namespace AES67
