/// @file PtpClockSource.cpp

#include "PtpClockSource.h"
#include "AnnouncedGrandmaster.h"
#include "HostTime.h"
#include "../PTP/PtpLogLines.h"
#include "../SendDescription.h"
#include "../ThreadGuard.h"
#include "../../Driver/DebugLog.h"

namespace AES67 {

namespace {

// A lock lost on the same servo timeline is held as long as holdover is (#153)
PtpClockControl::Config controlConfigFor(const PtpClockSource::Config& config) {
    PtpClockControl::Config control = config.control;
    control.unfollowedLimitSeconds = config.receiver.servo.holdoverLimitSeconds;
    return control;
}

// The confirmed grandmaster, not the latest Announce's: a new one behind the
// same sender is advertised when the servo resets for it
std::optional<Ptp::ClockIdentity> selectedGrandmaster(const Ptp::TimeReceiver::Status& received) {
    if (!received.master) {
        return std::nullopt;
    }
    return received.grandmaster ? *received.grandmaster : received.master->announce.grandmasterIdentity;
}

uint64_t hostNowNanos() { return HostTimebase::current().ticksToNanos(hostTimeNow()); }

LockWord lockWordOf(const Ptp::TimeReceiver::Status& received) {
    if (received.isGrandmaster) return LockWord::Locked;
    if (received.state == Ptp::Servo::State::Holdover || !received.master) return LockWord::NoSync;
    return received.state == Ptp::Servo::State::Locked && received.isTimeConfirmed ? LockWord::Locked
                                                                                   : LockWord::Unconfirmed;
}

// The grandmaster the lock line names
Ptp::ClockIdentity grandmasterInLockLine(const Ptp::TimeReceiver::Status& received) {
    return received.isGrandmaster ? received.master->sender.clock : received.master->announce.grandmasterIdentity;
}

} // namespace

PtpClockSource::PtpClockSource(Config config, const MediaClock& clock, const std::atomic<double>& sampleRate,
                               RateWriter writer, ChangeListener listener, OffsetWriter offsetWriter,
                               OffsetReader offsetReader)
    : config_(std::move(config)),
      clock_(clock),
      sampleRate_(sampleRate),
      writer_(std::move(writer)),
      listener_(std::move(listener)),
      offsetWriter_(std::move(offsetWriter)),
      offsetReader_(std::move(offsetReader)),
      receiver_(config_.receiver),
      control_(controlConfigFor(config_)) {
    if (!config_.ownTimePath.empty()) {
        ownTimeFile_.emplace(config_.ownTimePath, Ptp::OwnTimeFile::thisBoot(), config_.receiver.domain);
    }
}

PtpClockSource::~PtpClockSource() { stop(); }

uint32_t PtpClockSource::clockDomainFor(const Ptp::ClockIdentity& grandmaster, uint8_t domain) {
    // FNV-1a over the identity and domain; 0 means "no domain" to Core Audio
    uint32_t hash = 2166136261u;
    auto mix = [&hash](uint8_t byte) {
        hash ^= byte;
        hash *= 16777619u;
    };
    for (const uint8_t byte : grandmaster.bytes) mix(byte);
    mix(domain);
    return hash == 0 ? 1 : hash;
}

uint32_t PtpClockSource::nextClockDomain(const Ptp::TimeReceiver::Status& received, bool locked, uint8_t domain,
                                         uint32_t current) {
    if (const auto grandmaster = selectedGrandmaster(received)) {
        const uint32_t selected = clockDomainFor(*grandmaster, domain);
        // The first domain comes with the first lock; after that it follows
        // the selected grandmaster, locked or not (#110)
        return locked || current != 0 ? selected : 0;
    }
    // No master selected (its Announces timed out): keep the last
    // grandmaster's domain while the servo holds over on its line
    return received.state == Ptp::Servo::State::Holdover ? current : 0;
}

void PtpClockSource::start() {
    if (thread_.joinable()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        stopping_ = false;
    }
    monitor_ = std::make_unique<NetworkMonitor>(config_.monitor, [this](const std::string&, const std::string&) {
        {
            std::lock_guard<std::mutex> lock(wakeMutex_);
            interfaceChanged_ = true;
        }
        wake_.notify_all();
    });
    monitor_->watch(config_.receiver.networkInterface, config_.receiver.group);
    thread_ = std::thread([this] { run(); });
}

void PtpClockSource::stop() {
    monitor_.reset();  // no more changes reported
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    receiver_.stop();
    receiving_.store(false, std::memory_order_release);
    activeTimeline_.store(0, std::memory_order_release);
    locked_.store(false, std::memory_order_release);
    clockDomain_.store(0, std::memory_order_release);
    std::lock_guard<std::mutex> lock(statusMutex_);
    status_ = Status{};
}

bool PtpClockSource::active() const {
    const uint64_t timeline = activeTimeline_.load(std::memory_order_acquire);
    if ((timeline & kActiveBit) == 0) {
        return false;
    }
    const uint32_t current = clock_.snapshot().generation;
    if (static_cast<uint32_t>(timeline) == current) {
        return true;
    }
    // The device timeline restarted since the last update: PTP keeps the
    // clock only if the device carried its offset over
    return offsetReader_ && offsetReader_(current).has_value();
}

PtpClockSource::Status PtpClockSource::status() const {
    std::lock_guard<std::mutex> lock(statusMutex_);
    return status_;
}

void PtpClockSource::run() {
    // When the interface last changed under the receiver, until it starts again.
    // The loss of a lock has a line of its own, so a missing interface isn't
    // logged after one
    bool wasLocked = false;
    // Logged on the first failure and whenever the reason changes, not on every retry
    const auto logStartFailure = [this](const std::string& reason) {
        if (reason == loggedStartFailure_) return;
        loggedStartFailure_ = reason;
        AES67_NOTICEF("%s '%s', retrying: %s", Ptp::LogLines::kCannotStart, interfaceName().c_str(), reason.c_str());
    };
    std::unique_lock<std::mutex> lock(wakeMutex_);
    while (!stopping_) {
        lock.unlock();
        // A pass that throws waits the retry period and tries again (#113)
        const bool passed = runGuarded("PtpClockSource", [&] {
            if (ownTimeFile_ && !ownTimeLoaded_) {
                ownTimeLoaded_ = true;
                if (const auto saved = ownTimeFile_->load(hostNowNanos(), hostTimeAsleepNanos())) {
                    receiver_.resume(saved->identity, saved->time);
                }
            }
            if (interfaceChanged_.exchange(false)) {
                if (receiving_.load(std::memory_order_relaxed)) wasLocked = locked_.load(std::memory_order_relaxed);
                restartReceiver();
            }
            if (!receiving_.load(std::memory_order_relaxed)) {
                if (!interfaceExists()) {
                    if (!wasLocked) {
                        logStartFailure(config_.receiver.networkInterface.empty()
                                            ? "no network interface has a route to the PTP group"
                                            : "there is no such network interface now");
                    }
                } else if (receiver_.start()) {
                    // Without a master no other line follows, and aes67ctl status would
                    // go on showing "interface not usable" or the failed start
                    if (wasLocked) {
                        AES67_NOTICEF("%s interface '%s' came back", Ptp::LogLines::kUnlockedSince,
                                      interfaceName().c_str());
                        wasLocked = false;
                    } else if (!loggedStartFailure_.empty()) {
                        AES67_NOTICEF("%s PTP started on '%s'", Ptp::LogLines::kUnlockedSince,
                                      interfaceName().c_str());
                    }
                    loggedStartFailure_.clear();
                    receiving_.store(true, std::memory_order_release);
                    AES67_LOGF("PTP: receiving on '%s', domain %u, as %s", interfaceName().c_str(),
                               static_cast<unsigned>(config_.receiver.domain),
                               receiver_.identity().clock.toString().c_str());
                } else {
                    logStartFailure(receiver_.startFailure());
                }
            }
            if (receiving_.load(std::memory_order_relaxed)) {
                step();
            }
        });
        const bool receiving = passed && receiving_.load(std::memory_order_relaxed);
        lock.lock();
        wake_.wait_for(lock, receiving ? config_.period : config_.retryPeriod,
                       [this] { return stopping_ || interfaceChanged_.load(); });
    }
}

bool PtpClockSource::interfaceExists() const {
    const std::string& setting = config_.receiver.networkInterface;
    const std::string& group = config_.receiver.group;
    return config_.monitor.provider ? config_.monitor.provider(setting, group).has_value()
                                    : NetworkInterfaceDetection::currentState(setting, group).has_value();
}

void PtpClockSource::restartReceiver() {
    if (!receiving_.load(std::memory_order_relaxed)) {
        return;  // not started yet: the next attempt uses the interface as it is
    }
    receiverRestarts_.fetch_add(1, std::memory_order_acq_rel);
    // Its sockets joined the interface as it was: open them again. The
    // servo is kept and holds over, so a link flap or a new address keeps
    // the timeline and the clock (#139)
    if (interfaceExists() && receiver_.reopen()) {
        AES67_LOGF("PTP: interface '%s' changed: listening again, the servo holds over", interfaceName().c_str());
        return;
    }
    // Gone, or the sockets cannot be opened: until it locks again the clock
    // keeps its rate unless a received stream steers it, and Core Audio is
    // told it is not locked.
    AES67_LOGF("PTP: interface '%s' changed and cannot be listened on: stopping the receiver",
               interfaceName().c_str());
    receiver_.stop();
    receiving_.store(false, std::memory_order_release);
    // Let go of the clock, as on holdover expiry: the receiver comes back on
    // a new servo timeline, and if the interface is gone for good a received
    // stream steers the clock meanwhile (#153). Not followed from here on:
    // take the phase correction out of the rate first, as no step() will
    // (#508). Guarded: the rest must be published even if the writer throws
    runGuarded("PtpClockSource", [this] { steer(clock_.snapshot(), PtpReference{}); });
    activeTimeline_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(statusMutex_);
        status_.active = false;
        status_.offset.reset();
        status_.receiver.otherDomain.reset();  // nothing is heard on any domain now
    }
    // No step() sees this loss of lock. aes67ctl status shows the last of these
    // lines (#563). Not on a retry: the receiver isn't running then
    if (locked_.load(std::memory_order_acquire)) {
        AES67_NOTICEF("%s; PTP lets go of the clock", Ptp::LogLines::kInterfaceNotUsable);
    }
    publishLock(false, 0, std::nullopt);
}

void PtpClockSource::publishLock(bool locked, uint32_t domain, const std::optional<Ptp::ClockIdentity>& grandmaster) {
    // All set unconditionally: any may have changed. The grandmaster can go
    // on its own, when lock was lost a while ago and PTP now lets go
    bool grandmasterChanged = false;
    {
        std::lock_guard<std::mutex> lock(statusMutex_);
        grandmasterChanged = status_.announcedGrandmaster != grandmaster;
        status_.announcedGrandmaster = grandmaster;
    }
    const bool lockChanged = locked_.exchange(locked, std::memory_order_acq_rel) != locked;
    const bool domainChanged = clockDomain_.exchange(domain, std::memory_order_acq_rel) != domain;
    if ((lockChanged || domainChanged || grandmasterChanged) && listener_) {
        listener_();
    }
}

void PtpClockSource::steer(const MediaClock::Snapshot& clock, const PtpReference& reference) {
    // The device writes a carried offset before it publishes the timeline
    // it is for, so it is there for any snapshot of that timeline
    const auto carried = offsetReader_ ? offsetReader_(clock.generation) : std::nullopt;
    const auto update = control_.update(clock, sampleRate_.load(), hostTimeNow(), reference, carried);
    if (update.offsetChanged) {
        AES67_LOGF("PTP: media position = PTP time %+lld samples (timeline %u, PTP timeline %u, %.2f samples to slew)",
                   static_cast<long long>(*control_.offset()), clock.generation, reference.generation,
                   control_.phaseErrorSamples());
        if (offsetWriter_) {
            offsetWriter_(clock.generation, *control_.offset());
        }
    }
    if (update.samplesPerTick) {
        writer_(clock.generation, *update.samplesPerTick);
    }
}

void PtpClockSource::step() {
    const Ptp::TimeReceiver::Status received = receiver_.status();
    PtpReference reference;
    reference.following = received.estimate.has_value() && (received.state == Ptp::Servo::State::Locked ||
                                                             received.state == Ptp::Servo::State::Holdover);
    reference.generation = received.generation;
    if (received.estimate) {
        reference.estimate = *received.estimate;
    }

    const MediaClock::Snapshot clock = clock_.snapshot();
    steer(clock, reference);
    // On this thread, which holds no lock here, and not on the receiver's (#601)
    if (ownTimeFile_) ownTimeFile_->keep(receiver_.identity().clock.toString(), received.ownTime, hostNowNanos());

    const bool locked = reference.following;
    const uint32_t domain = nextClockDomain(received, locked, config_.receiver.domain,
                                            clockDomain_.load(std::memory_order_acquire));
    activeTimeline_.store(control_.active() ? kActiveBit | clock.generation : 0, std::memory_order_release);
    bool wasGrandmaster = false;
    std::optional<Ptp::ClockIdentity> grandmaster;
    {
        std::lock_guard<std::mutex> lock(statusMutex_);
        wasGrandmaster = status_.receiver.isGrandmaster;
        status_.receiver = received;
        status_.active = control_.active();
        status_.offset = control_.offset();
        status_.phaseErrorSamples = control_.phaseErrorSamples();
        grandmaster = nextAnnouncedGrandmaster(control_.active(), reference.following, selectedGrandmaster(received),
                                               status_.announcedGrandmaster);
    }
    const bool wasLocked = locked_.load(std::memory_order_acquire);
    const LockWord word = lockWordOf(received);
    const auto now = std::chrono::steady_clock::now();
    if (locked) {
        const bool isNew = !wasLocked || (received.isGrandmaster && !wasGrandmaster);  // that also straight from holdover
        if (isNew || lockWords_.isDue(word, received.generation, now)) {
            logLock(received, word, grandmaster);
            lockWords_.logged(word, received.generation, now);
        }
        // Not for a change of the word: often enough, it would keep the daily lines from ever being due
        if (isNew) lockLine_.logged(now);
    } else if (wasLocked) {
        AES67_NOTICEF("%s; PTP lets go of the clock",
                      received.master ? Ptp::LogLines::kAcquiring : Ptp::LogLines::kNoMaster);
    }
    publishLock(locked, domain, grandmaster);

    // Again once a day (#613). Not in holdover, and not while an Announce names
    // a new grandmaster that isn't followed yet
    const bool isSteady = locked && received.state == Ptp::Servo::State::Locked && received.master &&
                          (!grandmaster || *grandmaster == grandmasterInLockLine(received));
    if (lockLine_.isDue(isSteady, now)) {
        logLock(received, word, grandmaster);
        lockWords_.logged(word, received.generation, now);
        lockLine_.logged(now);
        // aes67ctl sdp looks for this line after the lock line. StreamManager
        // logged it when it was told, in publishLock()
        if (grandmaster) {
            const SdpPtpClock announced{SDPSession{}.ptpVersion, grandmaster->toString(), config_.receiver.domain};
            AES67_NOTICEF("%s", grandmasterLogLine(announced, true).c_str());
        }
    }
}

// Without an answer from the driver, aes67ctl status shows the last of these lines
void PtpClockSource::logLock(const Ptp::TimeReceiver::Status& received, LockWord word,
                             const std::optional<Ptp::ClockIdentity>& announced) {
    if (received.isGrandmaster) {
        AES67_NOTICEF("%s %s%s, which is the grandmaster: domain %u had none", Ptp::LogLines::kLockedTo,
                      grandmasterInLockLine(received).toString().c_str(), Ptp::LogLines::kViaThisMac,
                      static_cast<unsigned>(config_.receiver.domain));
    } else if (word == LockWord::NoSync) {
        // The master may be gone, so the one that the clock still follows is the last one announced
        const std::string following = announced ? Ptp::LogLines::kFollowing + announced->toString() : "";
        AES67_NOTICEF("%s%s", Ptp::LogLines::kNoSync, following.c_str());
    } else {
        const std::string start = word == LockWord::Locked
                                      ? std::string(Ptp::LogLines::kLockedTo) + " "
                                      : std::string(Ptp::LogLines::kUnconfirmed) + Ptp::LogLines::kFollowing;
        AES67_NOTICEF("%s%s via %s, path delay %.1f us, rate %+.2f ppm", start.c_str(),
                      grandmasterInLockLine(received).toString().c_str(),
                      received.master->sender.clock.toString().c_str(), received.pathDelayNs / 1000.0,
                      received.estimate ? (received.estimate->rate - 1.0) * 1e6 : 0.0);
    }
}

std::string PtpClockSource::interfaceName() const {
    return config_.receiver.networkInterface.empty() ? "auto" : config_.receiver.networkInterface;
}

} // namespace AES67
