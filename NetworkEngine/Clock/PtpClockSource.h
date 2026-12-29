/// @file PtpClockSource.h
/// @brief PTP as the device's clock source: a time receiver steering the media clock.

#pragma once

#include "LockLineRepeat.h"
#include "LockWordLog.h"
#include "MediaClock.h"
#include "PtpClockControl.h"
#include "../PTP/PtpOwnTimeFile.h"
#include "../PTP/PtpTimeReceiver.h"
#include "../NetworkInterfaceDetection.h"
#include "../NetworkMonitor.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <string>
#include <mutex>
#include <optional>
#include <thread>

namespace AES67 {

/// Runs a PTP time receiver and, a few times a second, steers the media
/// clock to it (PtpClockControl). When the receiver's interface changes (a
/// new address, link down and up, an adapter replugged) the receiver opens
/// its sockets again on it as it is now and keeps its servo, which holds over
/// until Syncs return (#139). If the interface is gone, or its sockets cannot
/// be opened, the receiver stops and PTP lets go of the clock, which keeps
/// PTP's last rate unless a received stream steers it. PTP also lets go when
/// holdover expires, or when lock has been lost for as long as the holdover
/// limit (#153). The device applies each rate through
/// RateWriter, which must ignore a rate meant for a timeline that has since
/// restarted. While active() the device must not let other sources steer.
class PtpClockSource {
public:
    /// Apply `samplesPerTick` if the clock is still on timeline `clockGeneration`.
    using RateWriter = std::function<void(uint32_t clockGeneration, double samplesPerTick)>;
    /// Lock, clock domain or the announced grandmaster changed (the device
    /// tells Core Audio and the send streams).
    using ChangeListener = std::function<void()>;
    /// A new offset (media position minus PTP time, samples) for timeline
    /// `clockGeneration`: the device fixes its network time mapping at it.
    using OffsetWriter = std::function<void(uint32_t clockGeneration, int64_t offset)>;
    /// PTP's offset for timeline `clockGeneration`, if the device carried it
    /// over a timeline restart (NetworkTimeMapping::fixedOffsetFor).
    using OffsetReader = std::function<std::optional<int64_t>(uint32_t clockGeneration)>;

    struct Config {
        Ptp::TimeReceiver::Config receiver;
        PtpClockControl::Config control;
        std::chrono::milliseconds lockLineInterval{LockLineRepeat::kInterval};  // shorter in tests
        std::chrono::milliseconds period{125};
        std::chrono::milliseconds retryPeriod{2000};  // receiver start attempts
        NetworkMonitor::Config monitor;               // watches the receiver's interface
        std::string ownTimePath;                      // for OwnTimeFile; "": a restart doesn't keep the Mac's own time
    };

    struct Status {
        Ptp::TimeReceiver::Status receiver;
        bool active{false};
        std::optional<int64_t> offset;  // media position minus PTP time, in samples
        double phaseErrorSamples{0.0};
        // What send streams name as their clock: set on lock, kept until PTP
        // lets go of the clock (AnnouncedGrandmaster.h)
        std::optional<Ptp::ClockIdentity> announcedGrandmaster;
    };

    PtpClockSource(Config config, const MediaClock& clock, const std::atomic<double>& sampleRate, RateWriter writer,
                   ChangeListener listener = {}, OffsetWriter offsetWriter = {}, OffsetReader offsetReader = {});
    ~PtpClockSource();
    PtpClockSource(const PtpClockSource&) = delete;
    PtpClockSource& operator=(const PtpClockSource&) = delete;

    /// Start, and keep trying to start the receiver until it can (the
    /// interface may come up after Core Audio does).
    void start();
    /// The receiver is running (its interface existed and its sockets opened).
    bool receiving() const { return receiving_.load(std::memory_order_acquire); }
    /// Times its interface changed while receiving: each reopens the
    /// receiver's sockets, keeping its servo, or stops it if that fails.
    uint64_t receiverRestarts() const { return receiverRestarts_.load(std::memory_order_acquire); }
    void stop();

    /// PTP has the clock: it set the offset for the device's current
    /// timeline, or the device carried PTP's offset over to it (#244).
    bool active() const;
    /// PTP is being followed: the clock is stable and on the grandmaster. Also
    /// while the time isn't confirmed (Ptp::TimeCheck): that changes only what
    /// people read, not what Core Audio is told.
    bool locked() const { return locked_.load(std::memory_order_acquire); }
    /// Devices on the same grandmaster and domain share it. Set on the first
    /// lock, kept while unlocked or in holdover, changed when a different
    /// grandmaster is selected, and 0 once stopped or when no master is
    /// selected outside holdover (#110).
    uint32_t clockDomain() const { return clockDomain_.load(std::memory_order_acquire); }
    /// The PTP domain it runs on.
    uint8_t domain() const { return config_.receiver.domain; }
    /// The path delay is measured to the neighbour, not to the master.
    bool usesPeerDelay() const { return config_.receiver.peerDelay; }
    /// Its settings name the interface. Otherwise it follows the route to the PTP group.
    bool hasFixedInterface() const { return !NetworkInterfaceDetection::isAuto(config_.receiver.networkInterface); }

    /// As of the last update; all defaults once stopped.
    Status status() const;

    /// A stable non-zero ID for a grandmaster on a domain.
    static uint32_t clockDomainFor(const Ptp::ClockIdentity& grandmaster, uint8_t domain);
    /// The clock domain to publish next, given the receiver's status, whether
    /// PTP is followed, the PTP domain and the domain published now.
    static uint32_t nextClockDomain(const Ptp::TimeReceiver::Status& received, bool locked, uint8_t domain,
                                    uint32_t current);

private:
    friend struct PtpClockSourceTestAccess;  // Tests/TestCriticalPathRegressions.cpp

    void run();
    void step();
    void steer(const MediaClock::Snapshot& clock, const PtpReference& reference);
    bool interfaceExists() const;
    std::string interfaceName() const;  // for logs
    void restartReceiver();
    void logLock(const Ptp::TimeReceiver::Status& received, LockWord word,
                 const std::optional<Ptp::ClockIdentity>& grandmaster);
    void publishLock(bool locked, uint32_t domain, const std::optional<Ptp::ClockIdentity>& grandmaster);

    const Config config_;
    const MediaClock& clock_;
    const std::atomic<double>& sampleRate_;
    const RateWriter writer_;
    const ChangeListener listener_;
    const OffsetWriter offsetWriter_;
    const OffsetReader offsetReader_;
    Ptp::TimeReceiver receiver_;
    std::optional<Ptp::OwnTimeFile> ownTimeFile_;  // run thread only, as is ownTimeLoaded_
    bool ownTimeLoaded_{false};
    PtpClockControl control_;  // run thread only

    std::atomic<bool> receiving_{false};
    std::atomic<uint64_t> receiverRestarts_{0};
    std::atomic<bool> interfaceChanged_{false};
    LockLineRepeat lockLine_{config_.lockLineInterval};  // run thread only
    LockWordLog lockWords_;                              // run thread only
    std::string loggedStartFailure_;  // run thread only: the last start failure logged
    std::unique_ptr<NetworkMonitor> monitor_;
    // kActiveBit plus the clock generation PTP set the offset for; 0 while not active
    static constexpr uint64_t kActiveBit = 1ULL << 32;
    std::atomic<uint64_t> activeTimeline_{0};
    std::atomic<bool> locked_{false};
    std::atomic<uint32_t> clockDomain_{0};

    mutable std::mutex statusMutex_;
    Status status_;

    std::mutex wakeMutex_;
    std::condition_variable wake_;
    bool stopping_{false};
    std::thread thread_;
};

} // namespace AES67
