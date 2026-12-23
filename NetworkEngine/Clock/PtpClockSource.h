/// @file PtpClockSource.h
/// @brief PTP as the device's clock source: a time receiver steering the media clock.

#pragma once

#include "MediaClock.h"
#include "PtpClockControl.h"
#include "../PTP/PtpTimeReceiver.h"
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
/// new address, link down and up, an adapter replugged) the receiver starts
/// again on it as it is now, as streams do; meanwhile PTP lets go of the
/// clock, which keeps its rate unless a received stream steers it. PTP also
/// lets go when holdover expires, or when lock has been lost for as long as
/// the holdover limit (#153). The device applies each rate through
/// RateWriter, which must ignore a rate meant for a timeline that has since
/// restarted. While active() the device must not let other sources steer.
class PtpClockSource {
public:
    /// Apply `samplesPerTick` if the clock is still on timeline `clockGeneration`.
    using RateWriter = std::function<void(uint32_t clockGeneration, double samplesPerTick)>;
    /// Lock or clock domain changed (the device tells Core Audio).
    using ChangeListener = std::function<void()>;
    /// A new offset (media position minus PTP time, samples) for timeline
    /// `clockGeneration`: the device fixes its network time mapping at it.
    using OffsetWriter = std::function<void(uint32_t clockGeneration, int64_t offset)>;
    /// PTP's offset for timeline `clockGeneration`, if the device carried it
    /// over a timeline restart (NetworkTimeMapping::fixedOffsetFor).
    using OffsetReader = std::function<std::optional<int64_t>(uint32_t clockGeneration)>;
    /// PTP does not have the clock: the device's mapping is no longer fixed at
    /// PTP's offset (NetworkTimeMapping::release). Called on every pass while
    /// that is so, as the device may have carried the offset over a timeline
    /// restart in the moment that PTP let go.
    using OffsetReleaser = std::function<void()>;

    struct Config {
        Ptp::TimeReceiver::Config receiver;
        PtpClockControl::Config control;
        std::chrono::milliseconds period{125};
        std::chrono::milliseconds retryPeriod{2000};  // receiver start attempts
        NetworkMonitor::Config monitor;               // watches the receiver's interface
    };

    struct Status {
        Ptp::TimeReceiver::Status receiver;
        bool active{false};
        std::optional<int64_t> offset;  // media position minus PTP time, in samples
        double phaseErrorSamples{0.0};
    };

    PtpClockSource(Config config, const MediaClock& clock, const std::atomic<double>& sampleRate, RateWriter writer,
                   ChangeListener listener = {}, OffsetWriter offsetWriter = {}, OffsetReader offsetReader = {},
                   OffsetReleaser offsetReleaser = {});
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
    /// PTP is being followed: the clock is stable and on the grandmaster.
    bool locked() const { return locked_.load(std::memory_order_acquire); }
    /// Devices on the same grandmaster and domain share it. Set on the first
    /// lock, kept while unlocked or in holdover, changed when a different
    /// grandmaster is selected, and 0 once stopped or when no master is
    /// selected outside holdover (#110).
    uint32_t clockDomain() const { return clockDomain_.load(std::memory_order_acquire); }
    /// The PTP domain it runs on.
    uint8_t domain() const { return config_.receiver.domain; }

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
    bool interfaceExists() const;
    std::string interfaceName() const;  // for logs
    void restartReceiver();
    void publishLock(bool locked, uint32_t domain);

    const Config config_;
    const MediaClock& clock_;
    const std::atomic<double>& sampleRate_;
    const RateWriter writer_;
    const ChangeListener listener_;
    const OffsetWriter offsetWriter_;
    const OffsetReader offsetReader_;
    const OffsetReleaser offsetReleaser_;
    Ptp::TimeReceiver receiver_;
    PtpClockControl control_;  // run thread only

    std::atomic<bool> receiving_{false};
    std::atomic<uint64_t> receiverRestarts_{0};
    std::atomic<bool> interfaceChanged_{false};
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
