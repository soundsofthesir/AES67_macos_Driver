/// @file RecoveredClockSource.h
/// @brief Clock source that locks the device clock to a received stream (phase 3).

#pragma once

#include "ClockServo.h"
#include "HostTime.h"
#include "MediaClock.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace AES67 {

/// What became of a rate that a RateWriter was given.
struct RateWrite {
    bool applied{false};
    double inForce{1.0};  // the rate ratio the clock has now
};

/// Sets `clock` to the rate ratio `to`, if this source may steer it and it
/// still runs at `from`, the rate this source knows. Otherwise another source
/// has the clock, or has set it since (#514): the clock is left as it is.
/// Call as a writer of the clock (MediaClock.h).
RateWrite changeRate(MediaClock& clock, uint64_t host, double sampleRate, double from, double to, bool maySteer);

/// Chooses a reference stream and steers the device's media clock to it.
///
/// Receive threads report every accepted packet's margin; only the reference
/// stream's reports reach the servo. The first stream to report becomes the
/// reference. If it falls silent for kTakeoverSilenceSeconds, the next stream
/// to report takes over at the current rate (holdover, no step). Rate changes
/// are published through the writer, which the device implements as
/// changeRate() under its clock write lock. When the writer refuses a rate,
/// the servo starts again from the rate in force, so it adds up no error
/// while PTP has the clock and carries on without a step after it (#514).
///
/// The writer runs under this object's lock, so once reset() returns no rate
/// computed before it can still be written. The writer must not call back
/// into this object, and callers of reset() must not hold a lock the writer
/// takes.
///
/// Thread-safe: called from every stream's receive thread (never the IO thread).
/// Every packet of every stream comes through observe(), so while the
/// reference is alive, observe() takes the lock only for the reference's own
/// (#541). The other calls always take it, for any stream: streamReanchored()
/// once per re-anchor.
class RecoveredClockSource {
public:
    /// Called whenever the servo updates the rate ratio, with the one it had
    /// before. Says whether the clock took it, and the rate in force.
    using RateWriter = std::function<RateWrite(uint64_t hostTime, double from, double to)>;
    /// stable() changed (the device tells Core Audio). Called from the
    /// reporting receive thread, outside this object's lock.
    /// StopIO waits for that thread, and a caller of streamStopped() may hold
    /// locks, so it must not call Core Audio itself (#529).
    using StabilityListener = std::function<void()>;

    /// clockDomain() changed. Called as StabilityListener is.
    using DomainListener = std::function<void()>;

    static constexpr double kTakeoverSilenceSeconds = 1.0;

    RecoveredClockSource(ClockServo::Config config, RateWriter writer,
                         HostTimebase timebase = HostTimebase::current(), StabilityListener listener = {},
                         DomainListener domainListener = {});

    /// An accepted packet from `stream` arrived at `arrivalHostTime` with `margin` samples.
    /// `senderDomain` is its sender's clock domain (clockDomainFor()), or 0 to report none.
    void observe(const void* stream, uint64_t arrivalHostTime, double margin, uint32_t senderDomain = 0);

    /// `stream`'s margins jumped (its placement re-anchored, the shared
    /// network mapping moved, or the local timeline restarted): re-learn the
    /// reference margin without changing the rate. Counts if `stream` is the
    /// reference, or if there is none and it may be about to become it.
    void streamReanchored(const void* stream);

    /// `stream` stopped: release the reference if it held it (rate is held).
    void streamStopped(const void* stream);

    /// `stream` runs, but its packets stopped coming: as streamStopped(), but
    /// the servo keeps the margin it holds, so the stream can carry on. It
    /// has to settle again before stable() and clockDomain() say so.
    void streamSilent(const void* stream);

    /// The device timeline restarted at the nominal rate: start over.
    /// Margins are counted in samples, so the servo is rebuilt with gains for
    /// `sampleRate`; its time constant and damping stay the same in seconds.
    void reset(double sampleRate);

    /// The stream the clock follows, or null. Lock-free.
    const void* reference() const;
    double ratio() const;

    /// The rate is not being pulled: no reference stream steers it, or the
    /// reference's servo has settled. False from a reference's first report
    /// until it settles, and again when it re-anchors or hands over. Lock-free.
    /// reset() leaves it to the next report: a restart runs inside StartIO or
    /// a configuration change, where Core Audio must not be notified.
    bool stable() const { return stable_.load(std::memory_order_acquire); }

    /// The clock domain of the sender the clock follows: set once the servo
    /// has settled on it, kept while it re-learns the same sender, and 0 with
    /// another sender until that has settled too, or with none. Like
    /// stable(), it is left to the next report by reset(). Lock-free.
    uint32_t clockDomain() const { return clockDomain_.load(std::memory_order_acquire); }

    /// A non-zero ID for the clock of one sender of one stream. Core Audio
    /// takes devices with the same domain to need no drift correction, so it
    /// must never be the same for two senders. Everything known about the
    /// sender goes in: many use a fixed SSRC, and private addresses repeat.
    /// Two streams from one sender differ too, which only costs a correction
    /// that wasn't needed.
    static uint32_t clockDomainFor(const std::string& streamKey, uint32_t senderAddress, uint32_t ssrc);

private:
    double secondsOf(uint64_t hostTime) const;
    /// Another stream than `stream` is the reference and isn't silent at
    /// `arrivalHostTime`. Without mutex_ the answer can be out of date. A wrong
    /// true skips a report, and the next ones too until this thread sees the
    /// change. C++ sets no limit on that, but on real hardware it is far
    /// shorter than the time between packets. A false must be checked again
    /// with mutex_ held.
    bool followsAnother(const void* stream, uint64_t arrivalHostTime) const;
    void observeLocked(const void* stream, uint64_t arrivalHostTime, double margin, uint32_t senderDomain);
    struct Changes {
        bool stable{false};
        bool domain{false};
    };
    /// With mutex_ held: update stable_ and clockDomain_; says which changed.
    Changes publish();
    void notify(Changes changes) const;

    const RateWriter writer_;
    const StabilityListener listener_;
    const DomainListener domainListener_;
    const HostTimebase timebase_;

    mutable std::mutex mutex_;
    ClockServo::Config config_;  // sampleRate follows the last reset()
    ClockServo servo_;
    // Reference state, from these two fields and the arrival time:
    // - no reference: reference_ is null (start, reset, or the reference stopped);
    //   the next stream to report becomes it.
    // - following: reports from reference_ steer the servo; others are ignored.
    // - up for takeover: nothing from reference_ for more than
    //   kTakeoverSilenceSeconds since lastReferenceArrival_; the next other
    //   stream to report takes over at the current rate.
    // Both are written with mutex_ held and also read without it, in followsAnother().
    // Relaxed: only compared, never dereferenced, and no other data is read on the strength of it.
    std::atomic<const void*> reference_{nullptr};
    // Relaxed: one that doesn't belong to the reference_ just read gives at worst an out-of-date answer.
    std::atomic<uint64_t> lastReferenceArrival_{0};
    uint32_t senderDomain_{0};  // of the last sender reported with one
    uint32_t domain_{0};        // to publish in clockDomain_
    std::atomic<bool> stable_{true};
    std::atomic<uint32_t> clockDomain_{0};
};

} // namespace AES67
