//
// TestPtpClockControl.cpp
// AES67 macOS Driver
// Steering the media clock to PTP. A simulated master (its own epoch and
// skew) and a simulated servo estimate drive the control; the real
// MediaClock runs on the rates it sets. Phase is checked against the
// master's true time: PTP time in samples plus the control's offset must
// equal the media position. Deterministic (fixed seeds).
//

#include "../NetworkEngine/Clock/AnnouncedGrandmaster.h"
#include "../NetworkEngine/Clock/LockLineRepeat.h"
#include "../NetworkEngine/Clock/LockWordLog.h"
#include "../NetworkEngine/Clock/PtpClockControl.h"
#include "../NetworkEngine/Clock/TimelineRestart.h"
#include "../NetworkEngine/PTP/PtpOwnMaster.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <random>

using namespace AES67;

namespace {

int checksPassed = 0;
int checksFailed = 0;

#define CHECK(condition, message)                                              \
    do {                                                                       \
        if (condition) {                                                       \
            ++checksPassed;                                                    \
        } else {                                                               \
            ++checksFailed;                                                    \
            std::cerr << "  FAIL: " << message << " (" << __FILE__ << ":"      \
                      << __LINE__ << ")" << std::endl;                         \
        }                                                                      \
    } while (0)

constexpr uint64_t kTaiEpochNs = 1790000000ULL * 1000000000ULL;
constexpr uint64_t kTickNs = 125000000;  // updates 8 times a second

class Simulation {
public:
    struct Settings {
        double sampleRate{48000.0};
        double skewPpm{73.0};             // the master's rate against the host's
        double deviceStartPpm{-40.0};     // the media clock's rate before PTP takes over
        double estimatePhaseNoiseNs{0.0}; // either way, on each estimate
        double estimateRateNoisePpm{0.0};
        uint32_t seed{1};
        double unfollowedLimitSeconds{60.0};
    };

    explicit Simulation(Settings s) : control(controlConfig(s)), s_(s), rng_(s.seed) {
        hostTicks_ = timebase_.nanosToTicks(1000ULL * 1000000000ULL);
        clock.reset(hostTicks_, 5000000,
                    MediaClock::samplesPerTick(s_.sampleRate, 1.0 + s_.deviceStartPpm * 1e-6, timebase_));
    }

    MediaClock clock;
    PtpClockControl control;
    bool following{true};
    uint32_t servoGeneration{1};
    int64_t masterStepNs{0};  // moves the master's time (a step, or a new master)

    uint64_t hostNs() const { return timebase_.ticksToNanos(hostTicks_); }
    uint64_t masterNs(uint64_t host) const {
        return kTaiEpochNs + static_cast<uint64_t>(std::llround(static_cast<double>(host) * (1.0 + s_.skewPpm * 1e-6))) +
               static_cast<uint64_t>(masterStepNs);
    }

    // One update; the rate the control asked for, if any
    // @param carriedOffset As the device gives it: its mapping's PTP offset for the clock's timeline
    PtpClockControl::Update tick(std::optional<int64_t> carriedOffset = std::nullopt) {
        hostTicks_ += timebase_.nanosToTicks(kTickNs);
        PtpReference reference;
        reference.following = following;
        reference.generation = servoGeneration;
        std::uniform_real_distribution<double> unit(-1.0, 1.0);
        const uint64_t now = hostNs();
        reference.estimate.hostAnchorNs = now;
        reference.estimate.masterAnchorNs =
            masterNs(now) + static_cast<uint64_t>(std::llround(unit(rng_) * s_.estimatePhaseNoiseNs));
        reference.estimate.rate = (1.0 + s_.skewPpm * 1e-6) * (1.0 + unit(rng_) * s_.estimateRateNoisePpm * 1e-6);
        const auto update = control.update(clock.snapshot(), s_.sampleRate, hostTicks_, reference, carriedOffset);
        if (update.samplesPerTick) {
            clock.setRate(hostTicks_, *update.samplesPerTick);
        }
        lastUpdate_ = update;
        return update;
    }

    void run(double seconds) {
        const int ticks = static_cast<int>(std::lround(seconds * 1e9 / kTickNs));
        for (int i = 0; i < ticks; ++i) tick();
    }

    // PTP time in samples plus the offset, minus the media position: the
    // truth, from the master's actual time
    double phaseErrorSamples() const {
        const MediaPosition p = ptpSamples(masterNs(hostNs()), s_.sampleRate);
        const MediaPosition m = clock.snapshot().positionAt(hostTicks_);
        return static_cast<double>(p.sample + *control.offset() - m.sample) + (p.fraction - m.fraction);
    }

    // The media clock's rate against the master's, in ppm
    double rateErrorPpm() const {
        const double nominal = MediaClock::samplesPerTick(s_.sampleRate, 1.0 + s_.skewPpm * 1e-6, timebase_);
        return (clock.snapshot().samplesPerTick / nominal - 1.0) * 1e6;
    }

    uint64_t hostTicks() const { return hostTicks_; }

    // A rate set by another source (the recovered clock, through the device)
    void setRateElsewhere(double ratio) { clock.setRate(hostTicks_, MediaClock::samplesPerTick(s_.sampleRate, ratio, timebase_)); }

private:
    static PtpClockControl::Config controlConfig(const Settings& s) {
        PtpClockControl::Config config;
        config.unfollowedLimitSeconds = s.unfollowedLimitSeconds;
        return config;
    }

    Settings s_;
    std::mt19937 rng_;
    HostTimebase timebase_{HostTimebase::current()};
    uint64_t hostTicks_{0};
    PtpClockControl::Update lastUpdate_;
};

void testPtpSamples() {
    std::cout << "PTP time in samples, exactly, at PTP-epoch magnitudes" << std::endl;
    const MediaPosition p = ptpSamples(kTaiEpochNs, 48000.0);
    CHECK(p.sample == 1790000000LL * 48000 && p.fraction == 0.0, "whole seconds are whole samples");
    const MediaPosition q = ptpSamples(kTaiEpochNs + 31250, 48000.0);  // 1.5 samples
    CHECK(q.sample == 1790000000LL * 48000 + 1 && std::fabs(q.fraction - 0.5) < 1e-9, "and fractions are kept");
    const MediaPosition r = ptpSamples(kTaiEpochNs + 1, 44100.0);
    CHECK(r.sample == 1790000000LL * 44100 && std::fabs(r.fraction - 44100e-9) < 1e-12, "at 44.1 kHz too");
}

void testWaitsForLock() {
    std::cout << "Before PTP is followed, the clock is left alone" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.following = false;
    const uint32_t generation = sim.clock.snapshot().generation;
    bool touched = false;
    for (int i = 0; i < 40; ++i) touched = touched || sim.tick().samplesPerTick.has_value();
    CHECK(!touched, "no rate is set");
    CHECK(!sim.control.active(), "PTP does not have the clock");
    CHECK(sim.clock.snapshot().generation == generation, "the timeline is untouched");
}

void testTakesOverWithoutAJump(double sampleRate) {
    std::cout << "Takes over at " << sampleRate / 1000 << " kHz without a jump, then runs in phase" << std::endl;
    Simulation::Settings s;
    s.sampleRate = sampleRate;
    Simulation sim(s);
    const uint32_t generation = sim.clock.snapshot().generation;
    const MediaPosition before = sim.clock.snapshot().positionAt(sim.hostTicks());
    const auto first = sim.tick();
    CHECK(first.offsetChanged && sim.control.active(), "PTP takes the clock and picks an offset");
    CHECK(std::fabs(sim.phaseErrorSamples()) <= 0.5 + 1e-6, "an offset within half a sample of the clock as it is ("
                                                                 << sim.phaseErrorSamples() << ")");
    const MediaPosition after = sim.clock.snapshot().positionAt(sim.hostTicks());
    const double advanced = static_cast<double>(after.sample - before.sample) + (after.fraction - before.fraction);
    CHECK(std::fabs(advanced - sampleRate * 0.125 * (1.0 - 40e-6)) < 0.01,
          "the media position just carries on (" << advanced << " samples in 125 ms)");
    sim.run(10);
    CHECK(std::fabs(sim.phaseErrorSamples()) < 0.01, "in phase within 10 s (" << sim.phaseErrorSamples() << ")");
    CHECK(std::fabs(sim.rateErrorPpm()) < 0.1, "at the master's rate (" << sim.rateErrorPpm() << " ppm)");
    CHECK(sim.clock.snapshot().generation == generation, "never a new timeline: Core Audio sees no glitch");
}

void testOffsetIsTheNearestWholeSample() {
    std::cout << "Whatever the sub-sample phase, the offset leaves at most half a sample to slew" << std::endl;
    double worst = 0;
    for (int k = 0; k < 16; ++k) {
        Simulation sim(Simulation::Settings{});
        sim.masterStepNs = k * 1302;  // sixteenths of a sample at 48 kHz
        sim.tick();
        worst = std::max(worst, std::fabs(sim.phaseErrorSamples()));
    }
    CHECK(worst <= 0.5 + 1e-6, "at most half a sample (" << worst << ")");
}

void testRidesNoisyEstimates() {
    std::cout << "Noisy estimates (+/-20 us, +/-0.5 ppm): stays within a sample, rate within the slew limit" << std::endl;
    Simulation::Settings s;
    s.estimatePhaseNoiseNs = 20000;
    s.estimateRateNoisePpm = 0.5;
    Simulation sim(s);
    sim.run(10);
    double worstPhase = 0;
    double worstRate = 0;
    for (int i = 0; i < 8 * 120; ++i) {
        sim.tick();
        worstPhase = std::max(worstPhase, std::fabs(sim.phaseErrorSamples()));
        worstRate = std::max(worstRate, std::fabs(sim.rateErrorPpm()));
    }
    std::cout << "  worst phase " << worstPhase << " samples, worst rate " << worstRate << " ppm" << std::endl;
    CHECK(worstPhase < 0.5, "within half a sample over 2 minutes (" << worstPhase << ")");
    CHECK(worstRate < 20, "the rate wanders by tens of ppm at most (" << worstRate << ")");
}

void testSlewsSmallErrorsAtACappedRate() {
    std::cout << "A 0.9 ms phase error is slewed out at no more than 100 ppm" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    const int64_t offset = *sim.control.offset();
    sim.masterStepNs = 900000;
    double worstRate = 0;
    bool offsetChanged = false;
    for (int i = 0; i < 8 * 30; ++i) {
        offsetChanged = offsetChanged || sim.tick().offsetChanged;
        worstRate = std::max(worstRate, std::fabs(sim.rateErrorPpm()));
    }
    CHECK(!offsetChanged && *sim.control.offset() == offset, "the offset is kept");
    CHECK(worstRate <= 100.0 + 1e-6, "the rate never moves more than 100 ppm (" << worstRate << ")");
    CHECK(worstRate > 99.0, "but uses the full 100 ppm while the error is large (" << worstRate << ")");
    CHECK(std::fabs(sim.phaseErrorSamples()) < 0.01, "and the error is gone in 30 s (" << sim.phaseErrorSamples() << ")");
}

void testLargeErrorsPickANewOffset() {
    std::cout << "A 5 ms phase error picks a new offset rather than slewing for a minute" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    const int64_t offset = *sim.control.offset();
    const uint32_t generation = sim.clock.snapshot().generation;
    sim.masterStepNs = 5000000;
    const auto update = sim.tick();
    CHECK(update.offsetChanged, "a new offset");
    CHECK(*sim.control.offset() == offset - 240, "5 ms earlier on the media clock (" << *sim.control.offset() - offset
                                                                                       << " samples)");
    CHECK(std::fabs(sim.phaseErrorSamples()) <= 0.5 + 1e-6, "in phase again at once");
    CHECK(sim.clock.snapshot().generation == generation, "still no new timeline");
}

void testANewPtpTimeline() {
    std::cout << "A new PTP timeline (another master, 0.6 ms apart): hold the rate, then a new offset" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    const int64_t offset = *sim.control.offset();
    // The servo starts over for the new master: not followed until it locks
    sim.following = false;
    sim.servoGeneration = 2;
    sim.masterStepNs = 600000;  // under the 1 ms limit: only the new timeline itself moves the offset
    sim.tick();  // takes out what is left of the phase correction (#508)
    const double rate = sim.clock.snapshot().samplesPerTick;
    CHECK(std::fabs(sim.rateErrorPpm()) < 0.001, "PTP's last rate is kept (" << sim.rateErrorPpm() << " ppm)");
    bool touched = false;
    for (int i = 0; i < 40; ++i) touched = touched || sim.tick().samplesPerTick.has_value();
    CHECK(!touched && sim.clock.snapshot().samplesPerTick == rate, "the rate is held while it is acquired");
    CHECK(!sim.control.active(), "and PTP lets go of the clock meanwhile (#153)");
    sim.following = true;
    const auto update = sim.tick();
    CHECK(update.offsetChanged && *sim.control.offset() == offset - 29,
          "a new offset for the new timeline (" << *sim.control.offset() - offset << " samples), not a slew");
    sim.run(10);
    CHECK(std::fabs(sim.phaseErrorSamples()) < 0.01, "in phase with it (" << sim.phaseErrorSamples() << ")");
}

// #153: once locked, PTP kept the clock after holdover expired or the servo
// reset, so the recovered clock could never take over
void testLetsGoWhenNoLongerFollowed() {
    std::cout << "#153: holdover expires (the servo resets): PTP lets go of the clock until it is followed again"
              << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    CHECK(sim.control.active(), "PTP has the clock while followed");
    const uint32_t clockGeneration = sim.clock.snapshot().generation;
    sim.following = false;
    sim.servoGeneration = 2;  // holdover expiry starts a new servo timeline
    sim.tick();
    const double rate = sim.clock.snapshot().samplesPerTick;
    CHECK(!sim.control.active() && !sim.control.offset(), "PTP lets go at once: no offset, not active");
    CHECK(std::fabs(sim.rateErrorPpm()) < 0.001, "at PTP's last rate (" << sim.rateErrorPpm() << " ppm)");
    bool touched = false;
    for (int i = 0; i < 40; ++i) touched = touched || sim.tick().samplesPerTick.has_value();
    CHECK(!touched && sim.clock.snapshot().samplesPerTick == rate, "and sets no rate, so another source may");
    CHECK(sim.clock.snapshot().generation == clockGeneration, "letting go starts no new device timeline");
    CHECK(!sim.control.active(), "still not active while unfollowed");
    sim.following = true;
    CHECK(sim.tick().offsetChanged && sim.control.active(), "followed again: PTP takes the clock with a new offset");
    sim.run(10);
    CHECK(std::fabs(sim.phaseErrorSamples()) < 0.01, "in phase (" << sim.phaseErrorSamples() << ")");
}

// Review of #153: a brief loss of lock on the same servo timeline (lock
// judged lost, or down-step evidence) must not hand the clock over, or the
// offset is picked again on relock and network time steps
void testKeepsTheClockThroughABriefLossOfLock() {
    std::cout << "Lock lost and regained on the same servo timeline: PTP keeps the clock and its offset" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    const int64_t offset = *sim.control.offset();
    sim.following = false;  // Locked to Acquiring, same generation
    sim.tick();
    const double rate = sim.clock.snapshot().samplesPerTick;
    CHECK(std::fabs(sim.rateErrorPpm()) < 0.001, "PTP's last rate is kept (" << sim.rateErrorPpm() << " ppm)");
    bool touched = false;
    bool active = sim.control.active();
    for (int i = 0; i < 8; ++i) {
        touched = touched || sim.tick().samplesPerTick.has_value();
        active = active && sim.control.active();
    }
    CHECK(active && *sim.control.offset() == offset, "PTP keeps the clock and its offset while unlocked");
    CHECK(!touched && sim.clock.snapshot().samplesPerTick == rate, "and holds the rate");
    sim.following = true;
    const auto update = sim.tick();
    CHECK(!update.offsetChanged && sim.control.active() && *sim.control.offset() == offset,
          "relocked: the same offset, no step in network time");
    sim.run(10);
    CHECK(std::fabs(sim.phaseErrorSamples()) < 0.01, "in phase (" << sim.phaseErrorSamples() << ")");
}

// Review of #153: lock lost on the same servo timeline and never regained
// (the master then went, or its Syncs stayed bad) kept the clock forever
void testLetsGoWhenLockStaysLost() {
    std::cout << "Lock lost on the same servo timeline for longer than the limit: PTP lets go" << std::endl;
    Simulation::Settings settings;
    settings.unfollowedLimitSeconds = 2.0;
    Simulation sim(settings);
    sim.run(10);
    const int64_t offset = *sim.control.offset();
    sim.following = false;  // Locked to Acquiring, same generation, and it stays so
    sim.run(1.5);
    CHECK(sim.control.active() && *sim.control.offset() == offset, "within the limit PTP keeps the clock");
    sim.run(1.0);
    CHECK(!sim.control.active() && !sim.control.offset(), "beyond it PTP lets go");
    const uint32_t generation = sim.clock.snapshot().generation;
    sim.setRateElsewhere(1.0 + 30e-6);
    const double recovered = sim.clock.snapshot().samplesPerTick;
    bool touched = false;
    for (int i = 0; i < 40; ++i) touched = touched || sim.tick().samplesPerTick.has_value();
    CHECK(!touched && sim.clock.snapshot().samplesPerTick == recovered && !sim.control.active(),
          "and the recovered rate stays applied");
    CHECK(sim.clock.snapshot().generation == generation, "with no new device timeline");
    sim.following = true;
    CHECK(sim.tick().offsetChanged && sim.control.active(), "lock regained: PTP takes the clock with a new offset");
}

// #508: lock lost while a phase error was being slewed out left up to 100 ppm
// in the clock's rate, 6 ms of drift a minute
void testLosingLockEndsTheCorrection(uint32_t servoGenerationAfter) {
    std::cout << "Lock lost during a 100 ppm phase correction, "
              << (servoGenerationAfter == 1 ? "same" : "new") << " servo timeline: the correction ends" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    sim.masterStepNs = 900000;
    sim.tick();
    CHECK(std::fabs(sim.rateErrorPpm()) > 99.0, "the full correction is on (" << sim.rateErrorPpm() << " ppm)");
    sim.following = false;
    sim.servoGeneration = servoGenerationAfter;
    sim.tick();
    CHECK(std::fabs(sim.rateErrorPpm()) < 0.001, "the clock runs at PTP's last rate (" << sim.rateErrorPpm() << " ppm)");
    sim.setRateElsewhere(1.0 + 30e-6);
    const double other = sim.clock.snapshot().samplesPerTick;
    bool touched = false;
    for (int i = 0; i < 40; ++i) touched = touched || sim.tick().samplesPerTick.has_value();
    CHECK(!touched && sim.clock.snapshot().samplesPerTick == other, "set once: a rate from another source stays");
}

void testLosingLockAtARestartSetsNoRate() {
    std::cout << "Lock lost as the device timeline restarts without PTP's offset: no rate is set" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    sim.masterStepNs = 900000;
    sim.tick();
    const double nominal = MediaClock::samplesPerTick(48000, 1.0, HostTimebase::current());
    sim.clock.reset(sim.hostTicks(), 9000000, nominal);
    sim.following = false;
    CHECK(!sim.tick().samplesPerTick && sim.clock.snapshot().samplesPerTick == nominal,
          "the new timeline keeps the rate it started at");
}

// #518: send streams went on naming the grandmaster after PTP let go of the clock
void testTheAnnouncedGrandmasterGoesWithTheClock() {
    std::cout << "#518: the announced grandmaster stays through a short loss of lock and goes when PTP lets go"
              << std::endl;
    const Ptp::ClockIdentity a{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x0A}};
    const Ptp::ClockIdentity b{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x0B}};
    Simulation::Settings settings;
    settings.unfollowedLimitSeconds = 2.0;
    Simulation sim(settings);
    std::optional<Ptp::ClockIdentity> selected = a;
    std::optional<Ptp::ClockIdentity> announced;
    int changes = 0;  // each announces the streams again
    const auto run = [&](double seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 8); ++i) {
            sim.tick();
            const auto next = nextAnnouncedGrandmaster(sim.control.active(), sim.following, selected, announced);
            changes += next != announced ? 1 : 0;
            announced = next;
        }
    };
    sim.following = false;
    run(1);
    CHECK(!announced && changes == 0, "a master that is not followed yet is not announced");
    sim.following = true;
    run(1);
    CHECK(announced == a && changes == 1, "announced on lock");

    sim.following = false;  // the same servo timeline, within the limit
    run(1.5);
    CHECK(announced == a, "kept through a short loss of lock");
    sim.following = true;
    run(1);
    CHECK(announced == a && changes == 1, "and relocking announces nothing again");
    selected.reset();  // its Announces timed out, and the servo holds over
    run(1);
    CHECK(announced == a && changes == 1, "kept through holdover without a master");

    sim.following = false;
    sim.servoGeneration = 2;  // holdover expires
    run(0.125);
    CHECK(!sim.control.active() && !announced && changes == 2, "gone as soon as PTP lets go");
    selected = a;
    run(1);
    CHECK(!announced && changes == 2, "and not back while the master is only being acquired");
    sim.following = true;
    run(1);
    CHECK(announced == a && changes == 3, "back on the next lock");

    sim.following = false;  // the same timeline, for longer than the limit
    run(3);
    CHECK(!sim.control.active() && !announced && changes == 4, "gone when lock stays lost");
    sim.following = true;
    selected = b;
    run(1);
    CHECK(announced == b && changes == 5, "another grandmaster is announced once it is followed");
}

void testADeviceTimelineRestart() {
    std::cout << "A device timeline restart (IO start, new sample rate): a new offset on the next update" << std::endl;
    Simulation sim(Simulation::Settings{});
    sim.run(10);
    sim.clock.reset(sim.hostTicks(), 9000000, MediaClock::samplesPerTick(48000, 1.0, HostTimebase::current()));
    sim.following = false;
    sim.tick();
    CHECK(!sim.control.active(), "the old offset is dropped with the old timeline");
    sim.following = true;
    CHECK(sim.tick().offsetChanged && sim.control.active(), "and a new one picked once PTP is followed");
    sim.run(10);
    CHECK(std::fabs(sim.phaseErrorSamples()) < 0.01, "in phase (" << sim.phaseErrorSamples() << ")");
}

// #103: the device carries PTP's offset over a restart at the same rate. The
// control then has to pick that same offset, or transmit timestamps would
// step by a sample at its next update
void testARestartThatKeepsPtpTime(double estimatePhaseNoiseNs) {
    std::cout << "A device timeline restart that carries PTP's offset, estimates within " << estimatePhaseNoiseNs
              << " ns: the control keeps it" << std::endl;
    Simulation::Settings settings;
    settings.estimatePhaseNoiseNs = estimatePhaseNoiseNs;
    Simulation sim(settings);
    NetworkTimeMapping mapping;
    sim.run(10);
    const int64_t gap = int64_t{1} << 20;
    const double nominal = MediaClock::samplesPerTick(48000, 1.0, HostTimebase::current());
    size_t same = 0;
    double worstPhase = 0.0;
    const int restarts = 40;
    for (int i = 0; i < restarts; ++i) {
        sim.run(0.5 + 0.125 * (i % 5));
        const int64_t before = *sim.control.offset();
        mapping.fix(before, sim.clock.snapshot().generation);
        restartTimeline(sim.clock, mapping, sim.hostTicks(), nominal, gap, true);
        const auto carried = mapping.fixedOffsetFor(sim.clock.snapshot().generation);
        sim.tick(carried);
        if (carried && sim.control.active() && *sim.control.offset() == *carried && *carried == before + gap) ++same;
        worstPhase = std::max(worstPhase, std::fabs(sim.phaseErrorSamples()));
    }
    CHECK(same == static_cast<size_t>(restarts), "the control's offset is the carried one after every restart (" << same << " of "
                                                                                              << restarts << ")");
    // Noisy estimates move the clock on their own (the control slews towards
    // each one): allow half the noise, which a restart must not add to
    const double allowedPhase = 0.05 + 0.5 * estimatePhaseNoiseNs * 1e-9 * 48000.0;
    CHECK(worstPhase < allowedPhase,
          "and the clock stays in phase with PTP (" << worstPhase << " samples, " << allowedPhase << " allowed)");
}

// #563: host time stands still in sleep, so the Mac's time as the grandmaster does too
void testTheOwnTimeAfterSleep() {
    std::cout << "#563: the Mac's own time as the grandmaster moves on by its sleep" << std::endl;
    constexpr uint64_t kSecond = 1000000000ULL;
    constexpr uint64_t kBegan = 1000 * kSecond;
    constexpr uint64_t kSleptBefore = 500 * kSecond;
    constexpr uint64_t kShortest = Ptp::OwnMaster::kShortestSleepNs;
    Ptp::OwnMaster own(1);
    CHECK(own.addSleep(kSleptBefore) == 0, "not the grandmaster: nothing to move");
    own.begin(kBegan, kTaiEpochNs, kSleptBefore);
    const auto timeAt = [&](uint64_t hostNs) { return own.timeAt(hostNs).totalNanoseconds(); };
    CHECK(own.addSleep(kSleptBefore) == 0 && timeAt(kBegan + kSecond) == kTaiEpochNs + kSecond,
          "sleep from before it began doesn't count");
    CHECK(own.addSleep(kSleptBefore + kShortest - 1) == 0 && own.addSleep(kSleptBefore - kSecond) == 0 &&
              timeAt(kBegan + kSecond) == kTaiEpochNs + kSecond,
          "nor does a small difference between readings, or a lower one");
    CHECK(own.addSleep(kSleptBefore + 30 * kSecond) == 30 * kSecond, "30 s asleep");
    CHECK(timeAt(kBegan + kSecond) == kTaiEpochNs + 31 * kSecond, "are in the time it gives out");
    CHECK(own.addSleep(kSleptBefore + 30 * kSecond) == 0 && own.addSleep(kSleptBefore + 29 * kSecond) == 0 &&
              timeAt(kBegan + kSecond) == kTaiEpochNs + 31 * kSecond,
          "once, and it never goes back");
    CHECK(own.addSleep(kSleptBefore + 30 * kSecond + kShortest) == kShortest, "the next sleep counts from there");
    own.end();
    own.begin(kBegan, kTaiEpochNs, kSleptBefore + 90 * kSecond);
    CHECK(own.addSleep(kSleptBefore + 90 * kSecond) == 0 && timeAt(kBegan) == kTaiEpochNs,
          "beginning again starts from the sleep until then");
}

// #563: the Mac's own streams take their time from the offset the control picks
void testOneNewOffsetAfterSleepAsGrandmaster() {
    std::cout << "#563: the Mac's own streams get the time after its sleep in one step" << std::endl;
    constexpr uint64_t kSleepNs = 30000000000ULL;
    const HostTimebase timebase = HostTimebase::current();
    uint64_t ticks = timebase.nanosToTicks(1000ULL * 1000000000ULL);
    MediaClock clock;
    clock.reset(ticks, 5000000, MediaClock::samplesPerTick(48000.0, 1.0, timebase));
    Ptp::OwnMaster own(1);
    own.begin(timebase.ticksToNanos(ticks), kTaiEpochNs, 0);
    PtpClockControl control;
    PtpReference reference;
    reference.following = true;
    reference.generation = 1;
    const auto newOffsets = [&] {
        int count = 0;
        for (int i = 0; i < 80; ++i) {
            ticks += timebase.nanosToTicks(kTickNs);
            reference.estimate = own.clock();
            const auto update = control.update(clock.snapshot(), 48000.0, ticks, reference);
            if (update.samplesPerTick) clock.setRate(ticks, *update.samplesPerTick);
            if (update.offsetChanged) ++count;
        }
        return count;
    };
    CHECK(newOffsets() == 1 && control.active(), "an offset when it begins");
    const int64_t before = *control.offset();
    CHECK(own.addSleep(kSleepNs) == kSleepNs, "it sleeps for 30 s");
    ++reference.generation;  // as TimeReceiver::followSleep() does
    CHECK(newOffsets() == 1 && control.active(), "one new offset, and PTP keeps the clock");
    const int64_t moved = before - *control.offset();
    CHECK(std::llabs(moved - 30 * 48000) <= 1, "the streams' time moves on by 30 s (" << moved << " samples)");
}

// #613: macOS drops old log lines, and aes67ctl reads the lock from them
void testLockLinesAreDueOnceADay() {
    std::cout << "#613: the lines about a lock that lasts are due again once a day" << std::endl;
    using std::chrono::hours;
    using std::chrono::milliseconds;
    const LockLineRepeat::Time start{hours(1000)};
    LockLineRepeat line;
    CHECK(!line.isDue(true, start + hours(100)), "never before the lock was logged");
    line.logged(start);
    CHECK(!line.isDue(true, start) && !line.isDue(true, start + hours(24) - milliseconds(1)), "not within a day");
    CHECK(line.isDue(true, start + hours(24)), "after a day");
    CHECK(!line.isDue(false, start + hours(24)), "not while the lock is gone");
    CHECK(line.isDue(true, start + hours(25)), "but once it is steady again");
    line.logged(start + hours(25));
    CHECK(!line.isDue(true, start + hours(48)), "the next day starts at the last line");
    CHECK(line.isDue(true, start + hours(49)), "and ends a day later");
}

void testTheLogFollowsTheLockWord() {
    std::cout << "Changes between \"locked\" and \"unlocked\" are logged, but not without limit" << std::endl;
    using std::chrono::seconds;
    const LockWordLog::Time start{std::chrono::hours(1000)};
    LockWordLog log;
    const auto say = [&](LockWord word, int at, uint32_t generation = 1) {
        const bool isDue = log.isDue(word, generation, start + seconds(at));
        if (isDue) log.logged(word, generation, start + seconds(at));
        return isDue;
    };
    CHECK(say(LockWord::Unconfirmed, 0) && !say(LockWord::Unconfirmed, 1), "the first word, once");
    CHECK(say(LockWord::Locked, 8) && !say(LockWord::Locked, 9), "locked, once");
    CHECK(say(LockWord::Unconfirmed, 10), "a doubt at once");
    CHECK(!say(LockWord::Locked, 20) && !say(LockWord::Locked, 67), "locked again not within a minute of the last time");
    CHECK(say(LockWord::Locked, 68), "but then");
    CHECK(say(LockWord::Unconfirmed, 70) && say(LockWord::Locked, 80, 2), "and at once on a new timeline");

    CHECK(say(LockWord::NoSync, 200, 2), "no Sync after locked, at once");
    CHECK(!say(LockWord::Unconfirmed, 210, 2), "another reason not within a minute of the last line");
    CHECK(say(LockWord::Locked, 218, 2), "which locked doesn't wait for");
    CHECK(say(LockWord::Unconfirmed, 300, 2) && !say(LockWord::NoSync, 359, 2) && say(LockWord::NoSync, 360, 2),
          "but a reason that lasts is logged after a minute");
    CHECK(!say(LockWord::Locked, 419, 2) && say(LockWord::Locked, 420, 2), "and then locked waits a minute too");

    int lines = 0;
    for (int at = 500; at < 4100; ++at) lines += say(at % 2 == 0 ? LockWord::Locked : LockWord::Unconfirmed, at, 2);
    CHECK(lines > 2 && lines <= 122, "a word that changes every second for an hour: " << lines << " lines");
    lines = 0;
    for (int at = 4200; at < 7800; ++at) {
        for (const LockWord word : {LockWord::NoSync, LockWord::Unconfirmed, LockWord::Locked, LockWord::Unconfirmed}) {
            lines += say(word, at, 2);
        }
    }
    CHECK(lines > 2 && lines <= 122, "nor more when the reason changes as often: " << lines << " lines");
    lines = 0;
    for (int at = 7900; at < 11500; ++at) {
        const LockWord reason = at / 60 % 2 == 0 ? LockWord::NoSync : LockWord::Unconfirmed;
        lines += say(reason, at, 2);
        lines += say(LockWord::Locked, at, 2);
    }
    CHECK(lines > 2 && lines <= 122, "nor when it changes each minute: " << lines << " lines");
}

} // namespace

int main() {
    testPtpSamples();
    testWaitsForLock();
    testTakesOverWithoutAJump(48000.0);
    testTakesOverWithoutAJump(96000.0);
    testTakesOverWithoutAJump(44100.0);
    testOffsetIsTheNearestWholeSample();
    testRidesNoisyEstimates();
    testSlewsSmallErrorsAtACappedRate();
    testLargeErrorsPickANewOffset();
    testANewPtpTimeline();
    testLetsGoWhenNoLongerFollowed();
    testKeepsTheClockThroughABriefLossOfLock();
    testLetsGoWhenLockStaysLost();
    testLosingLockEndsTheCorrection(1);
    testLosingLockEndsTheCorrection(2);
    testLosingLockAtARestartSetsNoRate();
    testTheAnnouncedGrandmasterGoesWithTheClock();
    testADeviceTimelineRestart();
    testARestartThatKeepsPtpTime(0.0);
    testARestartThatKeepsPtpTime(200000.0);
    testTheOwnTimeAfterSleep();
    testOneNewOffsetAfterSleepAsGrandmaster();
    testLockLinesAreDueOnceADay();
    testTheLogFollowsTheLockWord();

    std::cout << "\nPTP clock control: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
