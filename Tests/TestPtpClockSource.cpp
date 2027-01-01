//
// TestPtpClockSource.cpp
// AES67 macOS Driver
// PTP as the clock source, end to end on lo0: a scripted master, the real
// time receiver, and the real MediaClock steered by the source. The media
// clock must run at the master's rate and in phase with its time (through
// the source's offset), without ever starting a new timeline.
//

#include "../NetworkEngine/Clock/PtpClockSource.h"
#include "NoticeCount.h"
#include "PtpTestMaster.h"
#include "TestWait.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <iostream>
#include <mutex>
#include <new>
#include <optional>
#include <system_error>
#include <thread>
#include <unistd.h>

using namespace AES67;
using namespace AES67::PtpTest;

namespace {

// 5 samples (~100 us) on a quiet machine, 25 on a loaded CI runner
const double kPhaseLimitSamples = AES67::TestWait::timingLimit(5.0, 25.0);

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

// The device's side: a media clock, written under a lock, and only on the
// timeline a rate was computed for
struct Device {
    MediaClock clock;
    std::mutex writeMutex;
    std::atomic<double> sampleRate{48000.0};
    std::atomic<int> rateWrites{0};
    std::atomic<int> staleWrites{0};
    std::atomic<int> changes{0};
    std::atomic<int64_t> fixedOffset{0};
    std::atomic<uint32_t> fixedGeneration{0};
    std::atomic<bool> carryOffset{false};  // a restart carries PTP's offset over

    Device() { restart(7000000); }

    void restart(int64_t at) {
        std::lock_guard<std::mutex> lock(writeMutex);
        restartHeld(at);
    }

    // With writeMutex held
    void restartHeld(int64_t at) {
        clock.reset(hostTimeNow(), at, MediaClock::samplesPerTick(sampleRate.load(), 1.0, HostTimebase::current()));
    }

    std::unique_ptr<PtpClockSource> makeSource(std::optional<double> holdoverLimitSeconds = std::nullopt,
                                               bool grandmaster = false,
                                               const std::string& ownTimePath = "") {
        PtpClockSource::Config config;
        config.receiver = receiverConfig();
        config.receiver.grandmaster = grandmaster;
        config.receiver.grandmasterAfterSeconds = 0.5;
        config.ownTimePath = ownTimePath;
        if (holdoverLimitSeconds) {
            config.receiver.servo.holdoverLimitSeconds = *holdoverLimitSeconds;
        }
        return std::make_unique<PtpClockSource>(
            config, clock, sampleRate,
            [this](uint32_t generation, double samplesPerTick) {
                std::lock_guard<std::mutex> lock(writeMutex);
                if (clock.snapshot().generation != generation) {
                    ++staleWrites;
                    return;
                }
                clock.setRate(hostTimeNow(), samplesPerTick);
                ++rateWrites;
            },
            [this] { ++changes; },
            [this](uint32_t generation, int64_t offset) {
                fixedGeneration = generation;
                fixedOffset = offset;
            },
            [this](uint32_t) { return carryOffset ? std::optional<int64_t>(fixedOffset.load()) : std::nullopt; });
    }
};

bool waitFor(const std::function<bool()>& condition, double seconds) {
    return TestWait::waitUntil(condition, std::chrono::milliseconds(static_cast<int>(seconds * 1000)));
}

// The master's true time in samples plus the offset, minus the media position
double phaseErrorSamples(const Device& device, const PtpClockSource& source, const ScriptedMaster& master) {
    const uint64_t now = hostTimeNow();
    const MediaPosition ptp = ptpSamples(master.clockAt(HostTimebase::current().ticksToNanos(now)), 48000.0);
    const MediaPosition media = device.clock.snapshot().positionAt(now);
    return static_cast<double>(ptp.sample + *source.status().offset - media.sample) + (ptp.fraction - media.fraction);
}

double rateErrorPpm(const Device& device, double skewPpm) {
    const double nominal = MediaClock::samplesPerTick(48000.0, 1.0 + skewPpm * 1e-6, HostTimebase::current());
    return (device.clock.snapshot().samplesPerTick / nominal - 1.0) * 1e6;
}

void testLeavesTheClockAloneWithoutAMaster() {
    std::cout << "No master: the clock is left alone" << std::endl;
    Device device;
    auto source = device.makeSource();
    source->start();
    CHECK(waitFor([&] { return source->receiving(); }, 2), "starts receiving");
    std::this_thread::sleep_for(std::chrono::seconds(2));
    CHECK(!source->active() && !source->locked() && source->clockDomain() == 0, "not active, not locked, no domain");
    CHECK(device.rateWrites == 0 && device.changes == 0, "no rate written, nothing to report");
    source->stop();
}

// The app names PTP's interface after it has gone only if PTP can't choose
void testTellsAFixedInterface() {
    std::cout << "Whether its interface is fixed" << std::endl;
    Device device;
    const auto isFixed = [&](const std::string& interface) {
        PtpClockSource::Config config;
        config.receiver = receiverConfig();
        config.receiver.networkInterface = interface;
        return PtpClockSource(config, device.clock, device.sampleRate, [](uint32_t, double) {}).hasFixedInterface();
    };
    CHECK(!isFixed(""), "not without a setting");
    CHECK(!isFixed("auto"), "not on auto");
    CHECK(isFixed("en0"), "an interface of its own");
}

void testKeepsTryingWithoutItsInterface() {
    std::cout << "Its interface missing: keeps trying, touches nothing" << std::endl;
    Device device;
    PtpClockSource::Config config;
    config.receiver = receiverConfig();
    config.receiver.networkInterface = "aes67test9";  // no such interface
    config.retryPeriod = std::chrono::milliseconds(100);
    PtpClockSource source(config, device.clock, device.sampleRate, [&](uint32_t, double) { ++device.rateWrites; });
    const int before = TestSupport::noticesLogged;
    source.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(!source.receiving() && !source.active() && device.rateWrites == 0, "not receiving, no rate written");
    source.stop();
    const int logged = TestSupport::noticesLogged - before;
    CHECK(logged == 1, "one notice says so, not one for each try (" << logged << ")");
}

// #577: also when it goes later. While PTP is locked the loss of lock is
// logged instead (testRejoinsWhenItsInterfaceChanges)
void testInterfaceLossWithoutLockIsLoggedOnce() {
    std::cout << "#577: an interface that goes while PTP isn't locked is logged once" << std::endl;
    Device device;
    std::atomic<bool> isGone{false};
    PtpClockSource::Config config;
    config.receiver = receiverConfig();
    config.retryPeriod = std::chrono::milliseconds(100);
    config.monitor.interval = std::chrono::milliseconds(100);
    config.monitor.provider = [&](const std::string& setting, const std::string& destination) {
        return isGone ? std::nullopt : NetworkInterfaceDetection::currentState(setting, destination);
    };
    PtpClockSource source(config, device.clock, device.sampleRate, [](uint32_t, double) {});
    source.start();
    CHECK(waitFor([&] { return source.receiving(); }, 5), "starts receiving");
    const int before = TestSupport::noticesLogged;
    isGone = true;
    CHECK(waitFor([&] { return !source.receiving(); }, 5), "gone: not receiving");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int logged = TestSupport::noticesLogged - before;
    CHECK(logged == 1, "one notice, not one for each try (" << logged << ")");

    // aes67ctl status shows the last notice, so the failure can't stay the last one
    isGone = false;
    CHECK(waitFor([&] { return source.receiving(); }, 5), "back: receiving again");
    source.stop();
    const int afterReturn = TestSupport::noticesLogged - before;
    CHECK(afterReturn == 2, "one more notice says that it started (" << afterReturn << ")");
}

void testFollowsAMaster() {
    std::cout << "Follows a +100 ppm master: its rate, in phase, no new timeline" << std::endl;
    Device device;
    const uint32_t generation = device.clock.snapshot().generation;
    ScriptedMaster master(ScriptedMaster::Settings{});
    auto source = device.makeSource();
    const int failedBefore = checksFailed;
    source->start();
    CHECK(waitFor([&] { return source->receiving(); }, 2), "starts receiving");
    CHECK(waitFor([&] { return source->locked(); }, 20), "locks");
    std::this_thread::sleep_for(std::chrono::seconds(3));  // slew out the takeover's half sample and settle
    const double phase = phaseErrorSamples(device, *source, master);
    const double rate = rateErrorPpm(device, 100.0);
    std::cout << "  phase " << phase << " samples, rate " << rate << " ppm" << std::endl;
    CHECK(source->active(), "PTP has the clock");
    CHECK(std::fabs(phase) < kPhaseLimitSamples, "within " << kPhaseLimitSamples << " samples of the master's time (" << phase << ")");
    // Seconds after lock PTP may still be pulling in a few samples of phase,
    // which moves the rate by tens of ppm (100 ppm at most, by design)
    CHECK(std::fabs(rate) < 50, "at its rate within 50 ppm (" << rate << ")");
    CHECK(device.clock.snapshot().generation == generation, "the device timeline never restarted");
    CHECK(source->clockDomain() == PtpClockSource::clockDomainFor(master.identity().clock, 0) &&
              source->clockDomain() != 0,
          "the clock domain is the grandmaster's");
    CHECK(device.changes >= 1, "the device was told lock and domain changed");
    CHECK(device.fixedOffset == *source->status().offset && device.fixedGeneration == generation,
          "and given the offset, for its timeline");
    // Always on CI, to see how close runners come to the limits
    if (checksFailed > failedBefore || AES67::TestWait::relaxedTiming()) {
        std::cerr << describe(source->status().receiver, master) << std::endl;
    }
    source->stop();
    CHECK(!source->locked() && source->clockDomain() == 0, "stopped: neither locked nor in a domain");
    // #244: status() kept the last receiver status, active and offset
    const PtpClockSource::Status stopped = source->status();
    CHECK(!source->active() && !stopped.active && !stopped.offset && !stopped.receiver.estimate &&
              !stopped.receiver.master && stopped.phaseErrorSamples == 0.0,
          "stopped: not active, and status() reports nothing from before");
}

// #613: with a short time between them, as a day is too long for a test
void testLockLinesAreRepeated() {
    std::cout << "#613: the lines about a lock that lasts are logged again" << std::endl;
    Device device;
    PtpClockSource::Config config;
    config.receiver = receiverConfig();
    config.receiver.grandmaster = true;  // locks without a master to follow
    config.receiver.grandmasterAfterSeconds = 0.5;
    config.lockLineInterval = std::chrono::milliseconds(300);
    PtpClockSource source(config, device.clock, device.sampleRate, [](uint32_t, double) {}, [&] { ++device.changes; });
    source.start();
    CHECK(waitFor([&] { return source.status().announcedGrandmaster.has_value(); }, 10), "locked, and announced");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // the lines of the lock itself
    const int changes = device.changes;
    const int before = TestSupport::noticesLogged;
    CHECK(waitFor([&] { return TestSupport::noticesLogged >= before + 6; }, 10), "two lines, again and again");
    CHECK(source.locked() && device.changes == changes, "and the device isn't told of a new lock");
    source.stop();
    const int stopped = TestSupport::noticesLogged;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(TestSupport::noticesLogged == stopped, "none once it is stopped");
}

// What people read changes with the check of the time; what Core Audio is told doesn't
void testTheWordChangesAndTheLockDoesNot() {
    std::cout << "A time that isn't confirmed changes the word, and nothing for the device" << std::endl;
    Device device;
    ScriptedMaster master(ScriptedMaster::Settings{});
    PtpClockSource::Config config;
    config.receiver = receiverConfig();
    config.receiver.timeCheck = wideTimeCheck(2.0, 1.0);
    PtpClockSource source(config, device.clock, device.sampleRate, [](uint32_t, double) {}, [&] { ++device.changes; });
    const auto isConfirmed = [&] { return source.status().receiver.isTimeConfirmed; };
    const int atStart = TestSupport::noticesLogged;
    source.start();
    CHECK(waitFor([&] { return source.locked() && source.active(); }, 20), "locks and has the clock");
    CHECK(waitFor(isConfirmed, 10), "the time is confirmed soon after");
    // The path delay has a line too. The status changes just before "locked" is
    // logged, so waiting for only two lines could leave that one to be counted below
    const auto logged = [](int since) { return TestSupport::noticesLogged - since; };
    CHECK(waitFor([&] { return logged(atStart) >= 3; }, 1),
          "a line for the path delay and for each of the two words (" << logged(atStart) << ")");

    const int changes = device.changes;
    const uint32_t domain = source.clockDomain();
    const uint32_t generation = source.status().receiver.generation;
    const int before = TestSupport::noticesLogged;
    master.setAnswering(false);
    CHECK(waitFor([&] { return !isConfirmed(); }, 10), "no more answers: not confirmed");
    CHECK(waitFor([&] { return logged(before) == 1; }, 1), "which is logged (" << logged(before) << ")");
    CHECK(source.status().receiver.state == Ptp::Servo::State::Locked, "while the servo is Locked as before");
    master.setAnswering(true);
    CHECK(waitFor(isConfirmed, 10), "answers again: confirmed again");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(logged(before) == 1, "logged at most once a minute (" << logged(before) << ")");
    CHECK(source.locked() && source.active() && source.clockDomain() == domain && device.changes == changes &&
              source.status().receiver.generation == generation,
          "the lock, the clock, its domain and what the device is told stay as they were");
    source.stop();
}

// #244: active() reported the old timeline's state until the next update
// (up to 125 ms) after the device timeline restarted
void testActiveFollowsTheDeviceTimeline() {
    std::cout << "#244: active() follows a device timeline restart at once" << std::endl;
    Device device;
    ScriptedMaster master(ScriptedMaster::Settings{});
    auto source = device.makeSource();
    source->start();
    CHECK(waitFor([&] { return source->locked() && source->active(); }, 20), "locks and has the clock");
    {
        // Holding the rate writer's lock keeps this deterministic: an update
        // that sees the new timeline while PTP is followed writes a rate
        // (blocked here) before it reports active
        std::lock_guard<std::mutex> lock(device.writeMutex);
        device.restartHeld(device.clock.snapshot().sampleAt(hostTimeNow()) + (1 << 20));
        CHECK(!source->active(), "a restart that did not carry the offset: PTP no longer has the clock");
    }
    CHECK(waitFor([&] { return source->active(); }, 2), "until it takes the new timeline over");
    device.carryOffset = true;
    device.restart(device.clock.snapshot().sampleAt(hostTimeNow()) + (1 << 20));
    CHECK(source->active(), "a restart that carried the offset: PTP keeps the clock");
    source->stop();
}

void testADeviceTimelineRestart() {
    std::cout << "The device timeline restarts (IO start): PTP takes it over again" << std::endl;
    Device device;
    ScriptedMaster master(ScriptedMaster::Settings{});
    auto source = device.makeSource();
    source->start();
    CHECK(waitFor([&] { return source->receiving(); }, 2), "starts receiving");
    CHECK(waitFor([&] { return source->locked(); }, 20), "locks");
    const int64_t before = *source->status().offset;
    device.restart(device.clock.snapshot().sampleAt(hostTimeNow()) + (1 << 20));
    CHECK(waitFor([&] { return source->status().offset && *source->status().offset != before; }, 2),
          "a new offset for the new timeline");
    CHECK(waitFor([&] { return device.fixedGeneration == device.clock.snapshot().generation; }, 1) &&
              device.fixedOffset == *source->status().offset,
          "given to the device for the new timeline");
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const double phase = phaseErrorSamples(device, *source, master);
    CHECK(source->active() && std::fabs(phase) < kPhaseLimitSamples, "in phase on it (" << phase << ")");
    source->stop();
}

// The interface changes under it (cable replugged, new address, link down
// and up): the receiver opens its sockets again on the interface as it is
// now and keeps its servo, so it stays locked on the same timeline (#139).
// The interface going away still stops it and lets go of the clock
void testRejoinsWhenItsInterfaceChanges() {
    std::cout << "Its interface changes: it listens again and keeps lock; it goes: it lets go" << std::endl;
    std::mutex stateMutex;
    std::optional<NetworkInterfaceDetection::InterfaceState> state = NetworkInterfaceDetection::currentState("lo0");
    CHECK(state.has_value(), "lo0 has a state");

    Device device;
    ScriptedMaster master(ScriptedMaster::Settings{});
    PtpClockSource::Config config;
    config.receiver = receiverConfig();
    config.retryPeriod = std::chrono::milliseconds(100);
    config.receiver.timeCheck.returnSeconds = 1000.0;  // or its line could be the one counted below
    config.monitor.interval = std::chrono::milliseconds(100);
    config.monitor.provider = [&](const std::string&, const std::string&) {
        std::lock_guard<std::mutex> lock(stateMutex);
        return state;
    };
    std::atomic<int> changes{0};
    PtpClockSource source(
        config, device.clock, device.sampleRate,
        [&](uint32_t generation, double samplesPerTick) {
            std::lock_guard<std::mutex> lock(device.writeMutex);
            if (device.clock.snapshot().generation == generation) device.clock.setRate(hostTimeNow(), samplesPerTick);
        },
        [&] { ++changes; });
    source.start();
    CHECK(waitFor([&] { return source.locked(); }, 20), "locks");
    const uint32_t generation = source.status().receiver.generation;

    {
        std::lock_guard<std::mutex> lock(stateMutex);
        state->ipv4 = "127.0.0.99";  // a new address, as after DHCP or a replug
    }
    // #139: only the sockets are opened again; the servo holds over and
    // keeps its timeline, so Core Audio never sees the lock drop
    std::atomic<bool> lostLock{false};
    std::atomic<bool> watching{true};
    std::thread watcher([&] {
        while (watching) {
            if (!source.locked()) lostLock = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    CHECK(waitFor([&] { return source.receiverRestarts() == 1; }, 2), "the receiver listens again");
    const uint64_t syncsBefore = source.status().receiver.syncs;
    CHECK(waitFor([&] { return source.status().receiver.syncs > syncsBefore + 16; }, 5),
          "and hears the master on the new sockets");
    std::this_thread::sleep_for(std::chrono::seconds(1));
    watching = false;
    watcher.join();
    CHECK(!lostLock, "Core Audio never sees the lock drop (Locked or holding over throughout)");
    CHECK(source.status().receiver.state == Ptp::Servo::State::Locked, "locked, not holding over, once Syncs return");
    CHECK(source.status().receiver.generation == generation,
          "on the same timeline (" << source.status().receiver.generation << " after " << generation << ")");
    CHECK(source.active(), "PTP keeps the clock");

    std::optional<NetworkInterfaceDetection::InterfaceState> saved;
    const int noticesBefore = TestSupport::noticesLogged;
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        saved = state;
        state.reset();  // the interface is gone
    }
    CHECK(waitFor([&] { return !source.receiving(); }, 2), "gone: not receiving");
    // receiving() turns false before the rest is published: wait for it
    CHECK(waitFor([&] { return !source.locked() && source.clockDomain() == 0; }, 1),
          "and not reported locked while it cannot hear the master");
    CHECK(waitFor([&] { return !source.active() && !source.status().active && !source.status().offset; }, 1),
          "and PTP lets go of the clock, so a received stream can steer it (#153)");
    const auto last = source.status().receiver.estimate;
    const double correction = last ? rateErrorPpm(device, (last->rate - 1.0) * 1e6) : 0.0;
    CHECK(last && std::fabs(correction) < 0.001,
          "at PTP's last rate, with no phase correction left in it (" << correction << " ppm, #508)");
    CHECK(waitFor([&] { return !source.status().announcedGrandmaster; }, 1), "and its grandmaster is not announced");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // a few tries
    const int notices = TestSupport::noticesLogged - noticesBefore;
    CHECK(notices == 1, "a loss while locked is logged once (" << notices << ", #563, #577)");
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        state = saved;
    }
    CHECK(waitFor([&] { return source.receiving(); }, 2), "back: receiving again");
    CHECK(TestSupport::noticesLogged > noticesBefore + notices,
          "and that is logged, so aes67ctl status doesn't go on saying that the interface isn't usable");
    CHECK(waitFor([&] { return source.locked() && source.active(); }, 20), "and PTP takes the clock again");
    source.stop();
}

// #321: with the interface gone nothing is heard on any domain, so the status
// must not go on naming one
void testInterfaceLossClearsTheOtherDomain() {
    std::cout << "#321: its interface goes: the status names no other domain" << std::endl;
    std::mutex stateMutex;
    std::optional<NetworkInterfaceDetection::InterfaceState> state = NetworkInterfaceDetection::currentState("lo0");
    CHECK(state.has_value(), "lo0 has a state");

    Device device;
    ScriptedMaster::Settings other;
    other.domain = 1;
    ScriptedMaster master(other);
    PtpClockSource::Config config;
    config.receiver = receiverConfig();
    config.receiver.otherDomainAfterSeconds = 0.5;
    config.retryPeriod = std::chrono::milliseconds(100);
    config.monitor.interval = std::chrono::milliseconds(100);
    config.monitor.provider = [&](const std::string&, const std::string&) {
        std::lock_guard<std::mutex> lock(stateMutex);
        return state;
    };
    PtpClockSource source(config, device.clock, device.sampleRate, [](uint32_t, double) {});
    source.start();
    CHECK(waitFor([&] { return source.status().receiver.otherDomain.has_value(); }, 10), "domain 1 is named");
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        state.reset();
    }
    CHECK(waitFor([&] { return !source.receiving(); }, 5), "gone: not receiving");
    // receiving() turns false before the status is changed: wait for it
    CHECK(waitFor([&] { return !source.status().receiver.otherDomain; }, 2), "and no domain is named");
    source.stop();
}

// An exception in its thread (an interface lookup, or the device's rate
// writer) terminated the driver host (#113). It is logged, and the source
// tries again: it still starts receiving, locks and steers the clock.
void testSurvivesExceptionsInItsThread() {
    std::cout << "#113: exceptions in its thread neither stop it nor the driver host" << std::endl;
    Device device;
    ScriptedMaster master(ScriptedMaster::Settings{});
    std::atomic<int> lookups{0};
    std::atomic<int> writeThrowsLeft{2};
    PtpClockSource::Config config;
    config.receiver = receiverConfig();
    config.retryPeriod = std::chrono::milliseconds(100);
    config.monitor.interval = std::chrono::milliseconds(100);
    config.monitor.provider = [&](const std::string& setting, const std::string& destination) {
        // The first lookup is start()'s own, on this thread; the next few throw
        const int lookup = ++lookups;
        if (lookup > 1 && lookup <= 4) {
            throw std::system_error(std::make_error_code(std::errc::not_enough_memory));
        }
        return NetworkInterfaceDetection::currentState(setting, destination);
    };
    PtpClockSource source(config, device.clock, device.sampleRate, [&](uint32_t generation, double samplesPerTick) {
        if (writeThrowsLeft.fetch_sub(1) > 0) {
            throw std::bad_alloc();
        }
        std::lock_guard<std::mutex> lock(device.writeMutex);
        if (device.clock.snapshot().generation == generation) device.clock.setRate(hostTimeNow(), samplesPerTick);
        ++device.rateWrites;
    });
    source.start();
    CHECK(waitFor([&] { return source.receiving(); }, 5), "starts receiving after lookups that threw");
    CHECK(waitFor([&] { return source.locked(); }, 20), "locks");
    CHECK(waitFor([&] { return device.rateWrites > 0; }, 5), "writes the rate once the writer stops throwing");
    CHECK(writeThrowsLeft <= 0, "the writer did throw");
    source.stop();
}

// #110: the clock domain dropped to 0 on every loss of lock and on an
// Announce timeout during holdover, so HAL clients saw it flap
void testClockDomainRule() {
    std::cout << "#110: the clock domain stays with the grandmaster through unlock and holdover" << std::endl;
    using State = Ptp::Servo::State;
    const auto status = [](State state, std::optional<uint8_t> grandmasterByte) {
        Ptp::TimeReceiver::Status s;
        s.state = state;
        if (grandmasterByte) {
            Ptp::Candidate candidate;
            candidate.announce.grandmasterIdentity =
                Ptp::ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, *grandmasterByte}};
            s.master = candidate;
        }
        return s;
    };
    const uint32_t a = PtpClockSource::clockDomainFor(
        Ptp::ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x0A}}, 0);
    const uint32_t b = PtpClockSource::clockDomainFor(
        Ptp::ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x0B}}, 0);
    CHECK(a != b && a != 0 && b != 0, "two grandmasters, two domains");

    CHECK(PtpClockSource::nextClockDomain(status(State::Acquiring, 0x0A), false, 0, 0) == 0,
          "acquiring a first master: no domain yet");
    CHECK(PtpClockSource::nextClockDomain(status(State::Locked, 0x0A), true, 0, 0) == a, "locked: its domain");
    CHECK(PtpClockSource::nextClockDomain(status(State::Acquiring, 0x0A), false, 0, a) == a,
          "lock lost, same grandmaster: the domain is kept");
    CHECK(PtpClockSource::nextClockDomain(status(State::Holdover, std::nullopt), true, 0, a) == a,
          "Announces timed out during holdover: the domain is kept");
    CHECK(PtpClockSource::nextClockDomain(status(State::Acquiring, 0x0B), false, 0, a) == b,
          "a different grandmaster selected: its domain");
    CHECK(PtpClockSource::nextClockDomain(status(State::Acquiring, std::nullopt), false, 0, a) == 0,
          "no master and holdover expired: no domain");
    // #139: one Announce naming another grandmaster behind the same sender
    // does not move the domain; the confirmed grandmaster does
    auto pending = status(State::Locked, 0x0B);
    pending.grandmaster = Ptp::ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x0A}};
    CHECK(PtpClockSource::nextClockDomain(pending, true, 0, a) == a,
          "another grandmaster named once: the confirmed grandmaster's domain stays");
}

void testKeepsTheDomainWhenAnnouncesStop() {
    std::cout << "#110: Announces stop while locked: holdover keeps the domain" << std::endl;
    Device device;
    auto master = std::make_unique<ScriptedMaster>(ScriptedMaster::Settings{});
    const uint32_t expected = PtpClockSource::clockDomainFor(master->identity().clock, 0);
    auto source = device.makeSource();
    source->start();
    CHECK(waitFor([&] { return source->locked() && source->clockDomain() == expected; }, 20), "locks, in its domain");
    master->stop();
    CHECK(waitFor([&] { return !source->status().receiver.master; }, 5), "the master's Announces time out");
    CHECK(source->status().receiver.state == Ptp::Servo::State::Holdover, "in holdover");
    CHECK(source->locked() && source->clockDomain() == expected, "still locked, and the domain is unchanged");
    CHECK(source->active(), "and PTP keeps the clock through holdover (#153)");
    CHECK(source->status().announcedGrandmaster == master->identity().clock, "and its grandmaster stays announced");
    source->stop();
}

// #153: after holdover expired PTP kept the clock, so ApplyRecoveredRate
// (which steps aside while active()) never let a received stream steer it
void testLetsGoWhenHoldoverExpires() {
    std::cout << "#153: the master stops and holdover expires: PTP lets go of the clock and says so" << std::endl;
    Device device;
    auto master = std::make_unique<ScriptedMaster>(ScriptedMaster::Settings{});
    auto source = device.makeSource(1.0);
    const uint32_t generation = device.clock.snapshot().generation;
    source->start();
    CHECK(waitFor([&] { return source->locked() && source->active(); }, 20), "locks and has the clock");
    CHECK(waitFor([&] { return source->status().announcedGrandmaster == master->identity().clock; }, 1),
          "and its grandmaster is announced");
    const int changes = device.changes;
    master->stop();
    // status() follows just after active(): wait for both
    CHECK(waitFor([&] { return !source->active() && !source->status().active && !source->status().offset; }, 10),
          "holdover expires: PTP lets go of the clock, and status() reports no offset");
    CHECK(source->status().receiver.state != Ptp::Servo::State::Holdover, "out of holdover");
    // Published just after active(): the source's thread may not be there yet
    CHECK(waitFor([&] { return !source->locked() && device.changes > changes; }, 1),
          "not locked, and the device was told");
    CHECK(!source->status().announcedGrandmaster, "#518: with no grandmaster to announce");
    const int writes = device.rateWrites;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(device.rateWrites == writes, "PTP writes no more rates, so the recovered clock steers alone");
    CHECK(device.clock.snapshot().generation == generation, "handing the clock back starts no new device timeline");
    source->stop();
}

// #380: with no master on the network the Mac's own time has the clock
void testTheMacAsGrandmaster() {
    std::cout << "#380: no master: the Mac is the grandmaster, on its own rate and in its own domain" << std::endl;
    Device device;
    const uint32_t generation = device.clock.snapshot().generation;
    auto source = device.makeSource(std::nullopt, true);
    source->start();
    CHECK(waitFor([&] { return source->locked() && source->active(); }, 10), "locked, and has the clock");
    const PtpClockSource::Status status = source->status();
    CHECK(status.receiver.isGrandmaster && status.offset && device.fixedOffset == *status.offset,
          "as the grandmaster, with an offset given to the device");
    const uint32_t own = PtpClockSource::clockDomainFor(*receiverConfig().identity, 0);
    CHECK(waitFor([&] { return source->clockDomain() == own; }, 2), "the clock domain is its own identity's");
    CHECK(waitFor([&] { return device.rateWrites > 0 && std::fabs(rateErrorPpm(device, 0.0)) < 1.0; }, 20),
          "the clock runs at host time's rate (" << rateErrorPpm(device, 0.0) << " ppm off)");
    CHECK(device.clock.snapshot().generation == generation, "the device timeline never restarted");
    source->stop();
}

// #601: a new source is what a restart of Core Audio leaves of the old one
void testARestartKeepsTheOwnTime() {
    std::cout << "#601: after a restart the Mac goes on with the time it gave out" << std::endl;
    const std::string path = TestSupport::laneTempPath("aes67_", "ptp-time");
    ::unlink(path.c_str());
    const auto timeOfOneRun = [&] {
        Device device;
        auto source = device.makeSource(std::nullopt, true, path);
        source->start();
        CHECK(waitFor([&] { return source->locked() && ::access(path.c_str(), F_OK) == 0; }, 10),
              "the grandmaster, and its time is saved");
        const auto time = source->status().receiver.ownTime;
        source->stop();
        return time;
    };
    const auto before = timeOfOneRun();
    const auto after = timeOfOneRun();
    CHECK(before && after && after->sameTimeAs(*before), "the same time");
    ::unlink(path.c_str());
    const auto fresh = timeOfOneRun();
    CHECK(before && fresh && !fresh->sameTimeAs(*before), "without the file it starts afresh");
    ::unlink(path.c_str());
}

} // namespace

int main() {
    testLeavesTheClockAloneWithoutAMaster();
    testTellsAFixedInterface();
    testKeepsTryingWithoutItsInterface();
    testInterfaceLossWithoutLockIsLoggedOnce();
    testFollowsAMaster();
    testLockLinesAreRepeated();
    testTheWordChangesAndTheLockDoesNot();
    testADeviceTimelineRestart();
    testActiveFollowsTheDeviceTimeline();
    testRejoinsWhenItsInterfaceChanges();
    testInterfaceLossClearsTheOtherDomain();
    testSurvivesExceptionsInItsThread();
    testClockDomainRule();
    testKeepsTheDomainWhenAnnouncesStop();
    testLetsGoWhenHoldoverExpires();
    testTheMacAsGrandmaster();
    testARestartKeepsTheOwnTime();

    std::cout << "\nPTP clock source: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
