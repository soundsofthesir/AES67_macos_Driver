/// @file PtpOwnTimeFile.cpp

#include "PtpOwnTimeFile.h"
#include "../ReadFile.h"
#include "../../Driver/DebugLog.h"
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <locale>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace AES67 {
namespace Ptp {

namespace {

constexpr const char* kFormat = "aes67-ptp-time-1";
constexpr size_t kMaxFileBytes = 1024;  // one line of about 200
constexpr double kMaxRateError = 1e-3;  // over the highest maxRateErrorPpm that ptp.json may set
// The year 2262. A PTP message can hold a later time. A Mac that took one over from
// such a master goes on with it, but not after a restart
constexpr uint64_t kMaxMasterNs = UINT64_MAX / 2;

std::string checksumOf(const std::string& text) {
    uint64_t hash = 14695981039346656037ULL;  // FNV-1a
    for (const char c : text) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 1099511628211ULL;
    }
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    return hex;
}

/// @return "", or why it failed. The old file is then untouched.
std::string replaceFile(const std::string& path, const std::string& contents) {
    const std::string temp = path + ".new";
    const auto failedTo = [&](const char* step) { return std::string("can't ") + step + ": " + std::strerror(errno); };
    ::unlink(temp.c_str());  // left by a crash
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return failedTo("create it");
    std::string failure;
    size_t written = 0;
    while (failure.empty() && written < contents.size()) {
        const ssize_t n = ::write(fd, contents.data() + written, contents.size() - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
        } else if (n == 0 || errno != EINTR) {
            failure = failedTo("write it");
        }
    }
    if (::close(fd) != 0 && failure.empty()) failure = failedTo("close it");
    if (failure.empty() && ::rename(temp.c_str(), path.c_str()) != 0) failure = failedTo("rename it");
    if (!failure.empty()) ::unlink(temp.c_str());
    return failure;
}

} // namespace

std::string SavedTime::toText() const {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out.precision(17);  // a double comes back exactly
    out << kFormat << ' ' << bootSession << ' ' << static_cast<unsigned>(domain) << ' ' << identity << ' '
        << time.line.hostAnchorNs << ' ' << time.line.masterAnchorNs << ' ' << time.line.rate << ' ' << time.asleepNs
        << ' ' << time.masterAtNs.value_or(0) << ' ';
    const std::string text = out.str();
    return text + checksumOf(text) + "\n";
}

std::optional<SavedTime> SavedTime::parse(const std::string& text) {
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    SavedTime saved;
    std::string format;
    unsigned domain = 0;
    uint64_t masterAtNs = 0;
    if (!(in >> format >> saved.bootSession >> domain >> saved.identity >> saved.time.line.hostAnchorNs >>
          saved.time.line.masterAnchorNs >> saved.time.line.rate >> saved.time.asleepNs >> masterAtNs)) {
        return std::nullopt;
    }
    if (format != kFormat || domain > 255) return std::nullopt;
    saved.domain = static_cast<uint8_t>(domain);
    if (masterAtNs != 0) saved.time.masterAtNs = masterAtNs;
    // With the checksum: damage anywhere shows
    if (saved.toText() != text) return std::nullopt;
    return saved;
}

std::string SavedTime::problem(const std::string& bootNow, uint8_t domainNow, uint64_t nowNs, uint64_t asleepNs) const {
    if (bootNow.empty() || bootSession != bootNow) return "it is from before the Mac last started";
    if (domain != domainNow) {
        return "it is for domain " + std::to_string(domain) + ", not " + std::to_string(domainNow);
    }
    // Two readings of the sleep can differ a little
    constexpr uint64_t kSlack = OwnMaster::kShortestSleepNs;
    if (time.line.hostAnchorNs > nowNs || time.asleepNs > asleepNs + kSlack ||
        time.masterAtNs.value_or(0) > nowNs + asleepNs + kSlack) {
        return "it is from the future";
    }
    if (time.line.masterAnchorNs >= kMaxMasterNs) return "its time is after the year 2262";
    if (std::fabs(time.line.rate - 1.0) > kMaxRateError) return "its rate is one that no clock has";
    return "";
}

OwnTimeFile::OwnTimeFile(std::string path, std::string bootSession, uint8_t domain)
    : path_(std::move(path)), bootSession_(std::move(bootSession)), domain_(domain) {}

std::string OwnTimeFile::thisBoot() {
#if defined(__APPLE__)
    char uuid[64] = "";
    size_t size = sizeof(uuid) - 1;
    if (::sysctlbyname("kern.bootsessionuuid", uuid, &size, nullptr, 0) == 0) return uuid;
#endif
    return "";
}

std::optional<SavedTime> OwnTimeFile::load(uint64_t nowNs, uint64_t asleepNs) {
    if (bootSession_.empty()) {
        AES67_NOTICEF("PTP: can't tell one start of the Mac from another: after a restart of Core Audio, this Mac's "
                      "time as the grandmaster starts from the system clock (%s)", path_.c_str());
        return std::nullopt;
    }
    const auto refuse = [this](const std::string& reason) {
        AES67_NOTICEF("PTP: %s isn't used: %s. This Mac's time as the grandmaster starts from the system clock",
                      path_.c_str(), reason.c_str());
        return std::nullopt;
    };
    // Only a file that this user wrote. The directory is this user's too, so nobody else can swap it meanwhile
    struct stat info {};
    if (::lstat(path_.c_str(), &info) != 0) {
        if (errno == ENOENT) return std::nullopt;
        return refuse(std::strerror(errno));
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid()) return refuse("the driver didn't write it");
    std::string text;
    if (const int error = readFileUpTo(path_, kMaxFileBytes, text, O_NOFOLLOW | O_NONBLOCK); error != 0) {
        return refuse(readErrorText(error, kMaxFileBytes));
    }
    const auto saved = SavedTime::parse(text);
    if (!saved) return refuse("it is damaged");
    if (const std::string problem = saved->problem(bootSession_, domain_, nowNs, asleepNs); !problem.empty()) {
        return refuse(problem);
    }
    onDisk_ = saved;
    return saved;
}

bool OwnTimeFile::due(const SavedTime& next) const {
    if (!onDisk_ || onDisk_->identity != next.identity || !onDisk_->time.sameTimeAs(next.time)) return true;
    const auto& before = onDisk_->time.masterAtNs;
    const auto& now = next.time.masterAtNs;
    if (before.has_value() != now.has_value()) return true;
    return now && *now >= *before + kEveryNs;
}

void OwnTimeFile::keep(const std::string& identity, const std::optional<OwnTime>& time, uint64_t nowNs) {
    if (bootSession_.empty() || (retryNs_ && nowNs < *retryNs_)) return;
    if (time) {
        const SavedTime next{bootSession_, domain_, identity, *time};
        if (!due(next)) return;
        const std::string failure = replaceFile(path_, next.toText());
        if (failure.empty()) {
            onDisk_ = next;
            retryNs_.reset();
            failureLogged_ = false;
            return;
        }
        failed(failure, nowNs);
        // The old file is still right if only the time in masterAtNs is old
        if (!onDisk_ || onDisk_->time.sameTimeAs(*time)) return;
    }
    if (!onDisk_) return;
    if (::unlink(path_.c_str()) != 0 && errno != ENOENT) {
        failed(std::string("can't remove it: ") + std::strerror(errno), nowNs);
        return;
    }
    onDisk_.reset();
}

void OwnTimeFile::failed(const std::string& what, uint64_t nowNs) {
    retryNs_ = nowNs + kEveryNs;
    if (failureLogged_) return;
    failureLogged_ = true;
    AES67_NOTICEF("PTP: %s: %s. After a restart of Core Audio, this Mac's time as the grandmaster may jump",
                  path_.c_str(), what.c_str());
}

} // namespace Ptp
} // namespace AES67
