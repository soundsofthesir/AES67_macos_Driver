/// @file RecoveredClockSource.cpp

#include "RecoveredClockSource.h"
#include <cmath>

namespace AES67 {

RateWrite changeRate(MediaClock& clock, uint64_t host, double sampleRate, double from, double to, bool maySteer) {
    // Far above what rounding does to a ratio, far below a step in the rate
    constexpr double kSameRatio = 1e-12;
    const double nominal = MediaClock::samplesPerTick(sampleRate, 1.0, HostTimebase::current());
    const double inForce = clock.snapshot().samplesPerTick / nominal;
    if (!maySteer || std::fabs(inForce - from) > kSameRatio) {
        return {false, inForce};
    }
    clock.setRate(host, nominal * to);
    return {true, to};
}

RecoveredClockSource::RecoveredClockSource(ClockServo::Config config, RateWriter writer, HostTimebase timebase,
                                           StabilityListener listener, DomainListener domainListener)
    : writer_(std::move(writer))
    , listener_(std::move(listener))
    , domainListener_(std::move(domainListener))
    , timebase_(timebase)
    , config_(config)
    , servo_(config)
{
}

double RecoveredClockSource::secondsOf(uint64_t hostTime) const {
    return static_cast<double>(hostTime) / timebase_.ticksPerSecond();
}

uint32_t RecoveredClockSource::clockDomainFor(const std::string& streamKey, uint32_t senderAddress, uint32_t ssrc) {
    // FNV-1a, as PtpClockSource::clockDomainFor(); 0 means "no domain" to Core Audio
    uint32_t hash = 2166136261u;
    auto mix = [&hash](uint8_t byte) {
        hash ^= byte;
        hash *= 16777619u;
    };
    for (const char c : streamKey) mix(static_cast<uint8_t>(c));
    for (const uint32_t value : {senderAddress, ssrc}) {
        for (int shift = 0; shift < 32; shift += 8) mix(static_cast<uint8_t>(value >> shift));
    }
    return hash == 0 ? 1 : hash;
}

RecoveredClockSource::Changes RecoveredClockSource::publish() {
    const bool stable = reference_.load(std::memory_order_relaxed) == nullptr || servo_.settled();
    Changes changes;
    changes.stable = stable_.exchange(stable, std::memory_order_acq_rel) != stable;
    changes.domain = clockDomain_.exchange(domain_, std::memory_order_acq_rel) != domain_;
    return changes;
}

void RecoveredClockSource::notify(Changes changes) const {
    if (changes.stable && listener_) {
        listener_();
    }
    if (changes.domain && domainListener_) {
        domainListener_();
    }
}

bool RecoveredClockSource::followsAnother(const void* stream, uint64_t arrivalHostTime) const {
    const void* const reference = reference_.load(std::memory_order_relaxed);
    if (reference == nullptr || reference == stream) {
        return false;
    }
    const uint64_t last = lastReferenceArrival_.load(std::memory_order_relaxed);
    const bool silent = arrivalHostTime > last && secondsOf(arrivalHostTime - last) > kTakeoverSilenceSeconds;
    return !silent;
}

void RecoveredClockSource::observe(const void* stream, uint64_t arrivalHostTime, double margin,
                                   uint32_t senderDomain) {
    if (followsAnother(stream, arrivalHostTime)) {
        return;  // nothing to change or publish, so no lock (#541)
    }
    Changes changed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        observeLocked(stream, arrivalHostTime, margin, senderDomain);
        changed = publish();
    }
    notify(changed);
}

void RecoveredClockSource::observeLocked(const void* stream, uint64_t arrivalHostTime, double margin,
                                         uint32_t senderDomain) {
    // Again, now with the lock: another stream may have taken over, or the
    // reference may have come back, while this one waited for it
    if (followsAnother(stream, arrivalHostTime)) {
        return;
    }
    const void* const previous = reference_.load(std::memory_order_relaxed);
    if (previous != stream) {
        reference_.store(stream, std::memory_order_relaxed);
        if (previous != nullptr) {
            // Holdover handover: keep the current rate, re-learn the margin
            servo_.reacquire();
        }
    }
    if (senderDomain != 0 && senderDomain != senderDomain_) {
        // Another sender, or the first: settle on its clock before taking its domain
        servo_.reacquire();
        senderDomain_ = senderDomain;
    }
    lastReferenceArrival_.store(arrivalHostTime, std::memory_order_relaxed);
    const double from = servo_.ratio();
    const std::optional<double> ratio = servo_.observe(secondsOf(arrivalHostTime), margin);
    if (ratio && writer_) {
        const RateWrite write = writer_(arrivalHostTime, from, *ratio);
        if (!write.applied) {
            // Not this stream's rate, so not its sender's domain either
            servo_.startFrom(write.inForce);
            domain_ = 0;
        }
    }
    if (servo_.settled()) {
        domain_ = senderDomain;
    } else if (domain_ != senderDomain) {
        domain_ = 0;  // another sender: not in its domain until settled
    }
}

void RecoveredClockSource::streamReanchored(const void* stream) {
    Changes changed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // With no reference too: a stream back from a silence reports the jump
        // before its first margin makes it the reference again. After reset()
        // or streamStopped() there is nothing left to forget
        const void* const reference = reference_.load(std::memory_order_relaxed);
        if (reference == nullptr || stream == reference) {
            servo_.reacquire();
        }
        changed = publish();
    }
    notify(changed);
}

void RecoveredClockSource::streamStopped(const void* stream) {
    Changes changed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stream == reference_.load(std::memory_order_relaxed)) {
            reference_.store(nullptr, std::memory_order_relaxed);
            domain_ = 0;
            servo_.reacquire();
        }
        changed = publish();
    }
    notify(changed);
}

void RecoveredClockSource::streamSilent(const void* stream) {
    Changes changed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stream == reference_.load(std::memory_order_relaxed)) {
            reference_.store(nullptr, std::memory_order_relaxed);
            domain_ = 0;
            servo_.unsettle();
        }
        changed = publish();
    }
    notify(changed);
}

void RecoveredClockSource::reset(double sampleRate) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.sampleRate = sampleRate;
    servo_ = ClockServo(config_);
    reference_.store(nullptr, std::memory_order_relaxed);
    domain_ = 0;
    lastReferenceArrival_.store(0, std::memory_order_relaxed);
}

const void* RecoveredClockSource::reference() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reference_.load(std::memory_order_relaxed);
}

double RecoveredClockSource::ratio() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return servo_.ratio();
}

} // namespace AES67
