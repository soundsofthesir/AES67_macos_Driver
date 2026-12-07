/// @file RecoveredClockSource.cpp

#include "RecoveredClockSource.h"

namespace AES67 {

RecoveredClockSource::RecoveredClockSource(ClockServo::Config config, RateWriter writer, HostTimebase timebase,
                                           StabilityListener listener)
    : writer_(std::move(writer))
    , listener_(std::move(listener))
    , timebase_(timebase)
    , config_(config)
    , servo_(config)
{
}

double RecoveredClockSource::secondsOf(uint64_t hostTime) const {
    return static_cast<double>(hostTime) / timebase_.ticksPerSecond();
}

bool RecoveredClockSource::updateStable() {
    const bool stable = reference_ == nullptr || servo_.settled();
    return stable_.exchange(stable, std::memory_order_acq_rel) != stable;
}

void RecoveredClockSource::notifyIf(bool changed) const {
    if (changed && listener_) {
        listener_();
    }
}

void RecoveredClockSource::observe(const void* stream, uint64_t arrivalHostTime, double margin) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        observeLocked(stream, arrivalHostTime, margin);
        changed = updateStable();
    }
    notifyIf(changed);
}

void RecoveredClockSource::observeLocked(const void* stream, uint64_t arrivalHostTime, double margin) {
    if (reference_ == nullptr) {
        reference_ = stream;
    } else if (stream != reference_) {
        const bool referenceSilent = arrivalHostTime > lastReferenceArrival_ &&
            secondsOf(arrivalHostTime - lastReferenceArrival_) > kTakeoverSilenceSeconds;
        if (!referenceSilent) {
            return;
        }
        // Holdover handover: keep the current rate, re-learn the margin
        reference_ = stream;
        servo_.reacquire();
    }
    lastReferenceArrival_ = arrivalHostTime;
    const std::optional<double> ratio = servo_.observe(secondsOf(arrivalHostTime), margin);
    if (ratio && writer_) {
        writer_(arrivalHostTime, *ratio);
    }
}

void RecoveredClockSource::streamReanchored(const void* stream) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stream == reference_) {
            servo_.reacquire();
        }
        changed = updateStable();
    }
    notifyIf(changed);
}

void RecoveredClockSource::streamStopped(const void* stream) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stream == reference_) {
            reference_ = nullptr;
            servo_.reacquire();
        }
        changed = updateStable();
    }
    notifyIf(changed);
}

void RecoveredClockSource::reset(double sampleRate) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.sampleRate = sampleRate;
    servo_ = ClockServo(config_);
    reference_ = nullptr;
    lastReferenceArrival_ = 0;
}

const void* RecoveredClockSource::reference() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return reference_;
}

double RecoveredClockSource::ratio() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return servo_.ratio();
}

} // namespace AES67
