/// @file PtpOwnTimeFile.h
/// @brief Brings the Mac's own PTP time over a restart of Core Audio (#601).

#pragma once

#include "PtpTimeToKeep.h"
#include <cstdint>
#include <optional>
#include <string>

namespace AES67 {
namespace Ptp {

/// What the file holds. Host time starts again when the Mac does, so it is of
/// use only in the same boot.
struct SavedTime {
    std::string bootSession;
    uint8_t domain{0};
    std::string identity;  // ClockIdentity::toString()
    OwnTime time;

    /// One line of text, which ends with a checksum.
    std::string toText() const;
    /// @return nothing if the text is not exactly what toText() writes.
    static std::optional<SavedTime> parse(const std::string& text);

    /// Why this Mac can't go on with it now, or "". It must be from this boot
    /// and domain, not from the future, and have a rate that a real clock can have.
    std::string problem(const std::string& bootNow, uint8_t domainNow, uint64_t nowNs, uint64_t asleepNs) const;
};

/// The file is written when this Mac becomes the grandmaster, then every
/// kEveryNs while it is, so that a restart can tell that it was a moment ago,
/// and once when another master is heard. It is removed once a followed
/// master's time has replaced the Mac's own.
///
/// A new file is renamed over the old one, so a reader sees all of one of them.
/// It isn't flushed to the disk: after a power cut it would be from another
/// boot anyway. If it can't be written, the next start is as without it.
///
/// Only the thread that starts the receiver may use it: a slow disk must not
/// hold up the PTP thread.
class OwnTimeFile {
public:
    static constexpr uint64_t kEveryNs = 60000000000ULL;

    /// @param bootSession thisBoot(). If empty, the file is neither read nor written.
    OwnTimeFile(std::string path, std::string bootSession, uint8_t domain);

    /// The time from before a restart, if there is one to go on with. If there
    /// is a file but it can't be used, the log says why.
    std::optional<SavedTime> load(uint64_t nowNs, uint64_t asleepNs);

    /// Makes the file match `time`. Call regularly: it does nothing most times.
    void keep(const std::string& identity, const std::optional<OwnTime>& time, uint64_t nowNs);

    /// Another text after every start of the Mac; empty if it can't be read.
    static std::string thisBoot();

private:
    bool due(const SavedTime& next) const;
    void failed(const std::string& what, uint64_t nowNs);

    const std::string path_;
    const std::string bootSession_;
    const uint8_t domain_;
    std::optional<SavedTime> onDisk_;  // as far as we know
    std::optional<uint64_t> retryNs_;  // after a failure
    bool failureLogged_{false};        // since the last time it worked
};

} // namespace Ptp
} // namespace AES67
