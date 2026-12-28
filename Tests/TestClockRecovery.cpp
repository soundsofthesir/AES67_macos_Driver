//
// TestClockRecovery.cpp
// AES67 macOS Driver
// Step 2, phase 3: the device clock follows a received stream's clock.
// ClockServo steers the media clock rate so the reference stream's margin
// (how far ahead of playout its packets land) stays constant; the
// RecoveredClockSource chooses the reference stream and publishes the rate.
// Simulations run in virtual time and are deterministic (fixed RNG seeds).
//

#include "../NetworkEngine/Clock/ClockServo.h"
#include "../NetworkEngine/Clock/ClockSourceSetting.h"
#include "../NetworkEngine/Clock/RecoveredClockSource.h"
#include "../NetworkEngine/RTP/RtpPlacement.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "RxTestSupport.h"
#include "TestPorts.h"
#include "TestSkip.h"
#include "TestWait.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;
using namespace AES67::TestSupport;

// This binary's RTP ports are 22000-22999 (the table in Tests/CMakeLists.txt). A
// second copy running at the same time takes another lane (TestPorts.h, #254).
static uint16_t testPort(int lane0Port) {
    return AES67::TestSupport::rowPort(AES67::TestSupport::kClockRecoveryRtpRow, lane0Port);
}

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

constexpr double kSampleRate = 48000.0;
constexpr uint32_t kFrames = 48;
constexpr int64_t kLinkOffset = 384;

// ---------------------------------------------------------------------------
// End-to-end simulation: a sender whose clock runs at (1 + ppm) relative to
// the Mac's host clock sends 1 ms packets with positive network jitter. The
// local media clock advances at ratio * nominal, steered (or not) by the
// servo. Every packet goes through the real RtpPlacement.
// ---------------------------------------------------------------------------
struct SimResult {
    uint64_t packets{0};
    uint64_t accepted{0};
    uint64_t reanchors{0};
    uint64_t drops{0};
    double maxLatencyErrorAfterSettle{0.0};  // |true latency - initial latency|, samples
    double peakLatencyError{0.0};
    double finalRatio{1.0};
    bool settled{false};
    double maxRatioStepAfterSettle{0.0};
};

SimResult simulate(double senderPpm, double hours, bool servoEnabled, double maxJitterSeconds = 0.0005,
                   uint32_t seed = 1) {
    ClockServo::Config servoConfig;
    servoConfig.sampleRate = kSampleRate;
    ClockServo servo(servoConfig);

    NetworkTimeMapping mapping;
    RtpPlacement::Config placementConfig;
    placementConfig.linkOffsetFrames = kLinkOffset;
    RtpPlacement placement(placementConfig, mapping);

    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> jitter(0.0, maxJitterSeconds);
    std::bernoulli_distribution undelayed(0.2);  // some packets see no queuing at all

    const double senderRate = kSampleRate * (1.0 + senderPpm * 1e-6);
    const double baseDelay = 0.0002;
    const double settleSeconds = 300.0;
    const auto packets = static_cast<uint64_t>(hours * 3600.0 * 1000.0);

    SimResult r;
    double ratio = 1.0;
    double localPosition = 1e6;  // local media position (samples)
    double lastTime = 0.0;
    double referenceLatency = 0.0;
    bool haveReference = false;

    for (uint64_t k = 0; k < packets; ++k) {
        const double sendTime = static_cast<double>(k * kFrames) / senderRate;
        const double arrival = sendTime + baseDelay + (undelayed(rng) ? 0.0 : jitter(rng));
        if (arrival > lastTime) {
            localPosition += (arrival - lastTime) * kSampleRate * ratio;
            lastTime = arrival;
        }
        const auto localArrival = static_cast<int64_t>(std::floor(localPosition));
        const auto result = placement.place(static_cast<uint32_t>(k * kFrames), 0x5EED, kFrames, localArrival);
        ++r.packets;
        if (result.reanchored) ++r.reanchors;
        if (result.verdict != RtpPlacement::Verdict::Accepted) {
            ++r.drops;
            continue;
        }
        ++r.accepted;

        const double margin = static_cast<double>(result.position + kFrames) - (localPosition - kLinkOffset);
        if (servoEnabled) {
            if (auto next = servo.observe(arrival, margin)) {
                if (arrival > settleSeconds) r.maxRatioStepAfterSettle = std::max(r.maxRatioStepAfterSettle, std::fabs(*next - ratio));
                ratio = *next;
            }
        }

        // Independent measurement of the latency the listener experiences:
        // the margin this packet would have had with no jitter. Measuring the
        // jittered margins directly would report jitter as latency change.
        const double undelayedArrival = sendTime + baseDelay;
        const double undelayedLocal = localPosition - (lastTime - undelayedArrival) * kSampleRate * ratio;
        const double latency = static_cast<double>(result.position + kFrames) - (undelayedLocal - kLinkOffset);
        if (!haveReference) {
            referenceLatency = latency;
            haveReference = true;
        }
        const double error = std::fabs(latency - referenceLatency);
        r.peakLatencyError = std::max(r.peakLatencyError, error);
        if (arrival > settleSeconds) r.maxLatencyErrorAfterSettle = std::max(r.maxLatencyErrorAfterSettle, error);
    }
    r.finalRatio = ratio;
    r.settled = servo.settled();
    return r;
}

void testDriftWithoutServoReanchors() {
    std::cout << "Control: without the servo, drift re-anchors (phase 2 behaviour)" << std::endl;
    const SimResult r = simulate(+100.0, 1.0, false);
    CHECK(r.reanchors > 10, "a 100 ppm sender should re-anchor repeatedly without clock recovery (got " << r.reanchors << ")");
}

void runEightHours(double ppm) {
    const SimResult r = simulate(ppm, 8.0, true);
    CHECK(r.reanchors == 0, ppm << " ppm, 8 h: no re-anchors (got " << r.reanchors << ")");
    CHECK(r.drops == 0, ppm << " ppm, 8 h: no dropped packets (got " << r.drops << ")");
    CHECK(r.accepted == r.packets, ppm << " ppm, 8 h: every packet plays");
    CHECK(r.maxLatencyErrorAfterSettle <= 1.0,
          ppm << " ppm, 8 h: latency constant to +/-1 sample once settled (worst " << r.maxLatencyErrorAfterSettle << ")");
    CHECK(std::fabs((r.finalRatio - 1.0) * 1e6 - ppm) < 0.5,
          ppm << " ppm, 8 h: clock locked to the sender (ratio " << (r.finalRatio - 1.0) * 1e6 << " ppm)");
    CHECK(r.maxRatioStepAfterSettle < 5e-6,
          ppm << " ppm, 8 h: rate changes stay smooth (largest step " << r.maxRatioStepAfterSettle * 1e6 << " ppm)");
}

void testEightHoursAtPlusMinus100ppm() {
    std::cout << "Success criterion 1: 8 h at +/-100 ppm, no re-anchors, latency +/-1 sample" << std::endl;
    runEightHours(+100.0);
    runEightHours(-100.0);
}

void testTransientsStayInsideTheWindow() {
    std::cout << "Acquisition transients stay well inside the playout window" << std::endl;
    const SimResult small = simulate(+100.0, 0.25, true);
    CHECK(small.peakLatencyError < 40.0, "100 ppm: peak latency error should be small (got " << small.peakLatencyError << " samples)");
    const SimResult large = simulate(+1000.0, 0.25, true);
    CHECK(large.reanchors == 0, "1000 ppm: even a large offset must not re-anchor (got " << large.reanchors << ")");
    CHECK(large.peakLatencyError < kLinkOffset * 0.75,
          "1000 ppm: peak latency error should stay inside the window (got " << large.peakLatencyError << " samples)");

    // 3 ms of jitter leaves some 100 ms windows with no undelayed packet;
    // those must not kick the rate
    const SimResult jittery = simulate(+50.0, 0.25, true, 0.003, 7);
    CHECK(jittery.reanchors == 0 && jittery.maxLatencyErrorAfterSettle <= 1.0,
          "3 ms jitter: still locked (re-anchors " << jittery.reanchors << ", error " << jittery.maxLatencyErrorAfterSettle << ")");
    CHECK(jittery.maxRatioStepAfterSettle < 5e-6,
          "3 ms jitter: starved windows must not kick the rate (largest step " << jittery.maxRatioStepAfterSettle * 1e6 << " ppm)");
}

// ---------------------------------------------------------------------------
// #636: two devices that send to each other. Each paces and stamps its packets
// with its media clock and steers that clock by the packets it receives.
// ---------------------------------------------------------------------------
class TwoWayDevice {
public:
    TwoWayDevice(double crystalPpm, double startPosition, uint32_t seed)
        : hostRate_(1.0 + crystalPpm * 1e-6)
        , position_(startPosition)
        , nextTimestamp_(static_cast<int64_t>(startPosition))
        , rng_(seed)
    {
    }

    /// Clock rate against true time, in ppm from nominal
    double ppm() const { return (hostRate_ * ratio_ - 1.0) * 1e6; }
    bool settled() const { return servo_.settled(); }
    uint64_t dropped() const { return dropped_; }

    double nextSend() const {
        return time_ + (static_cast<double>(nextTimestamp_ + kFrames) - position_) / rate();
    }
    double nextArrival() const { return arriving_.empty() ? 1e300 : arriving_.front().time; }

    /// Sends the packet that is due at `now`, unless `peer` is null
    void send(double now, TwoWayDevice* peer) {
        advance(now);
        if (peer) peer->expect(now, nextTimestamp_);
        nextTimestamp_ += kFrames;
    }

    void receive(double now) {
        advance(now);
        const auto timestamp = static_cast<uint32_t>(arriving_.front().timestamp);
        arriving_.pop_front();
        const auto result = placement_.place(timestamp, 0x5EED, kFrames, static_cast<int64_t>(std::floor(position_)));
        if (result.verdict != RtpPlacement::Verdict::Accepted || result.reanchored) ++dropped_;
        const double margin = static_cast<double>(result.position + kFrames) - (position_ - kLinkOffset);
        if (const auto next = servo_.observe(now * hostRate_, margin)) ratio_ = *next;
    }

private:
    struct Packet {
        double time;
        int64_t timestamp;
    };

    static RtpPlacement::Config placementConfig() {
        RtpPlacement::Config config;
        config.linkOffsetFrames = kLinkOffset;
        return config;
    }

    double rate() const { return kSampleRate * hostRate_ * ratio_; }

    void advance(double now) {
        position_ += (now - time_) * rate();
        time_ = now;
    }

    // One packet in five meets no queue on the way
    void expect(double sent, int64_t timestamp) {
        const double queued = undelayed_(rng_) ? 0.0 : jitter_(rng_);
        const double last = arriving_.empty() ? 0.0 : arriving_.back().time;
        arriving_.push_back({std::max(sent + 0.0002 + queued, last), timestamp});
    }

    const double hostRate_;
    double position_;
    double ratio_{1.0};
    double time_{0.0};
    int64_t nextTimestamp_;
    uint64_t dropped_{0};
    std::deque<Packet> arriving_;
    ClockServo servo_;
    NetworkTimeMapping mapping_;
    RtpPlacement placement_{placementConfig(), mapping_};
    std::mt19937 rng_;
    std::uniform_real_distribution<double> jitter_{0.0, 0.0001};
    std::bernoulli_distribution undelayed_{0.2};
};

void testTwoDevicesThatFollowEachOther() {
    std::cout << "#636: two devices that follow each other keep a rate near nominal" << std::endl;
    // B follows A at once. A hears B from 8 s, while B still settles, so the
    // two margins they hold don't cancel out
    constexpr double kFirstHeard = 8.0;
    constexpr double kEnd = 3600.0;
    TwoWayDevice a(+40.0, 1e6, 1);
    TwoWayDevice b(-30.0, 5e6, 2);

    double worst = 0.0;
    for (double now = 0.0; now < kEnd;) {
        const double sends = std::min(a.nextSend(), b.nextSend());
        const double arrives = std::min(a.nextArrival(), b.nextArrival());
        if (arrives <= sends) {
            now = arrives;
            (a.nextArrival() <= b.nextArrival() ? a : b).receive(now);
        } else if (a.nextSend() <= b.nextSend()) {
            now = sends;
            a.send(now, &b);
        } else {
            now = sends;
            b.send(now, now >= kFirstHeard ? &a : nullptr);
        }
        worst = std::max(worst, std::fabs(a.ppm()));
    }
    std::cout << "  shared rate after an hour: " << a.ppm() << " ppm, at most " << worst << " ppm" << std::endl;
    CHECK(worst < 300.0, "the rate they share must not run away (got to " << worst << " ppm)");
    CHECK(std::fabs(a.ppm() - b.ppm()) < 5.0,
          "they still run at one rate (" << a.ppm() << " and " << b.ppm() << " ppm)");
    CHECK(a.settled() && b.settled(), "and both have settled");
    CHECK(a.dropped() == 0 && b.dropped() == 0,
          "every packet plays, in its place (" << a.dropped() << " and " << b.dropped() << " didn't)");
}

void testFarSenderIsFollowedAndSettles() {
    std::cout << "#636: a sender far from nominal is followed at its rate, and the servo settles" << std::endl;
    for (const double ppm : {200.0, -1000.0}) {
        const SimResult r = simulate(ppm, 0.25, true);
        CHECK(r.settled && std::fabs((r.finalRatio - 1.0) * 1e6 - ppm) < 0.5,
              ppm << " ppm: settled at the sender's rate (" << (r.finalRatio - 1.0) * 1e6 << " ppm)");
        CHECK(r.reanchors == 0 && r.drops == 0, ppm << " ppm: every packet plays");
    }
}

// ---------------------------------------------------------------------------
// RecoveredClockSource: reference selection and publishing
// ---------------------------------------------------------------------------
// A clock that takes every rate
RateWrite takeRate(uint64_t, double, double ratio) { return {true, ratio}; }

struct WriterLog {
    std::vector<double> ratios;
    std::vector<uint64_t> hosts;
};

void testReferenceSelection() {
    std::cout << "Recovered clock follows one reference stream" << std::endl;

    const HostTimebase timebase{1, 1};  // 1 tick = 1 ns
    WriterLog log;
    ClockServo::Config config;
    RecoveredClockSource source(config, [&](uint64_t host, double from, double ratio) {
        log.hosts.push_back(host);
        log.ratios.push_back(ratio);
        return takeRate(host, from, ratio);
    }, timebase);

    int streamA = 0;
    int streamB = 0;
    // A arrives first and becomes the reference; B's (wildly different)
    // margins must never reach the servo
    for (int i = 0; i < 3000; ++i) {
        const uint64_t host = static_cast<uint64_t>(i) * 1000000;  // 1 ms
        source.observe(&streamA, host, 384.0 - i * 0.0048);        // A drifting slowly
        source.observe(&streamB, host + 1, 100000.0 + i);          // B nonsense
    }
    CHECK(source.reference() == &streamA, "the first stream to report should be the reference");
    CHECK(!log.ratios.empty(), "the servo should publish rates");
    bool sane = true;
    for (double ratio : log.ratios) sane = sane && std::fabs(ratio - 1.0) < 500e-6;
    CHECK(sane, "rates should come from A alone, not B's nonsense margins");

    // A goes silent: after the takeover delay B becomes the reference,
    // keeping the current rate (no step)
    const double before = source.ratio();
    const uint64_t later = 3000ULL * 1000000 + static_cast<uint64_t>(RecoveredClockSource::kTakeoverSilenceSeconds * 1.5e9);
    source.observe(&streamB, later, 384.0);
    CHECK(source.reference() == &streamB, "a silent reference should be replaced");
    CHECK(source.ratio() == before, "takeover must keep the current rate");

    // A timeline restart returns to nominal rate with no reference
    source.reset(config.sampleRate);
    CHECK(source.reference() == nullptr && source.ratio() == 1.0, "reset should clear the reference and the rate");
}

// #541: who may take over, and when. One host tick is 1 ns
void testTakeoverRules() {
    std::cout << "#541: a stream takes over only from a reference silent for more than 1 s" << std::endl;
    RecoveredClockSource source(ClockServo::Config{}, takeRate, HostTimebase{1, 1});
    int a = 0;
    int b = 0;
    constexpr uint64_t kMs = 1000000;
    constexpr auto kSilence = static_cast<uint64_t>(RecoveredClockSource::kTakeoverSilenceSeconds * 1e9);

    uint64_t last = 0;
    for (int i = 1; i <= 3000; ++i) {
        last = static_cast<uint64_t>(i) * kMs;
        source.observe(&a, last, 384.0 - i * 0.0048);
    }
    const double rate = source.ratio();
    CHECK(rate != 1.0, "A steers the rate");
    source.observe(&b, last - kMs, 0.0);
    CHECK(source.reference() == &a, "a packet from before A's last is no sign of silence");
    for (uint64_t t = kMs; t <= kSilence; t += kMs) source.observe(&b, last + t, 0.0);
    CHECK(source.reference() == &a, "not at exactly 1 s, and B's own reports don't count for A");
    source.observe(&b, last + kSilence + 1, 0.0);
    CHECK(source.reference() == &b && source.ratio() == rate, "just after it B takes over, at the same rate");
    CHECK(!source.stable(), "and has to settle first");

    source.observe(&a, last + kSilence + 2, 384.0);
    CHECK(source.reference() == &b, "A is back, but B is the reference now");

    source.streamStopped(&b);
    CHECK(source.reference() == nullptr, "B stopped: no reference");
    source.observe(&a, last + kSilence + 3, 384.0);
    CHECK(source.reference() == &a, "after a stop the next to report follows at once");
    source.streamSilent(&a);
    source.observe(&b, last + kSilence + 4, 384.0);
    CHECK(source.reference() == &b, "so it does after streamSilent()");
    source.reset(kSampleRate);
    source.observe(&a, last + kSilence + 5, 384.0);
    CHECK(source.reference() == &a, "and after a restart of the timeline");
}

// #541: the writer runs with the lock held, so a report that returns while it
// runs took no lock
void testOtherStreamsTakeNoLock() {
    std::cout << "#541: a stream that isn't the reference doesn't wait for the one that is" << std::endl;
    std::function<void(uint64_t)> whileLocked;
    RecoveredClockSource source(ClockServo::Config{}, [&](uint64_t host, double from, double ratio) {
        whileLocked(host);
        return takeRate(host, from, ratio);
    }, HostTimebase{1, 1});
    int a = 0;
    int b = 0;
    std::atomic<bool> returned{false};
    bool returnedInTime = false;
    std::thread other;
    whileLocked = [&](uint64_t host) {
        if (other.joinable()) return;  // once is enough
        other = std::thread([&, host] {
            source.observe(&b, host + 1, 100000.0);
            returned = true;
        });
        returnedInTime = TestWait::waitUntil([&] { return returned.load(); });
    };
    for (int i = 0; i < 3000; ++i) source.observe(&a, static_cast<uint64_t>(i) * 1000000, 384.0);
    CHECK(other.joinable(), "the servo should publish a rate");
    if (other.joinable()) other.join();
    CHECK(returnedInTime, "the other stream's report should return while the lock is held");
    CHECK(source.reference() == &a, "and change nothing");
}

// The rates the servo publishes for one margin history given in seconds, on a
// device restarted at `sampleRate`
std::vector<double> ratiosAtSampleRate(double sampleRate) {
    std::vector<double> ratios;
    RecoveredClockSource source(ClockServo::Config{}, [&](uint64_t host, double from, double ratio) {
        ratios.push_back(ratio);
        return takeRate(host, from, ratio);
    }, HostTimebase{1, 1});
    source.reset(sampleRate);
    int stream = 0;
    // 8 ms of margin shrinking by 100 us per second: the local clock is 100 ppm fast
    for (int i = 0; i < 20000; ++i) {
        const double marginSeconds = 0.008 - i * 1e-7;
        source.observe(&stream, static_cast<uint64_t>(i) * 1000000, marginSeconds * sampleRate);
    }
    return ratios;
}

void testGainsFollowTheSampleRate() {
    std::cout << "The servo responds the same in seconds at every sample rate (#121)" << std::endl;

    const std::vector<double> at48k = ratiosAtSampleRate(48000.0);
    CHECK(!at48k.empty() && at48k.back() < 1.0 - 20e-6,
          "the 48 kHz servo should be steering (ratio " << (at48k.empty() ? 1.0 : at48k.back()) << ")");
    for (double sampleRate : {44100.0, 96000.0, 192000.0}) {
        const std::vector<double> ratios = ratiosAtSampleRate(sampleRate);
        double worst = 0.0;
        for (size_t i = 0; i < std::min(ratios.size(), at48k.size()); ++i) {
            worst = std::max(worst, std::fabs(ratios[i] - at48k[i]));
        }
        CHECK(ratios.size() == at48k.size() && worst < 1e-9,
              "at " << sampleRate << " Hz the rate should follow the 48 kHz design (differs by up to " << worst * 1e6
                    << " ppm)");
    }
}

void testReanchorReacquires() {
    std::cout << "A re-anchored reference keeps its rate and re-learns its margin" << std::endl;

    const HostTimebase timebase{1, 1};
    ClockServo::Config config;
    RecoveredClockSource source(config, takeRate, timebase);
    int stream = 0;
    // Settle at a slowly shrinking margin (Mac clock 100 ppm fast)
    for (int i = 0; i < 20000; ++i) source.observe(&stream, static_cast<uint64_t>(i) * 1000000, 384.0 - i * 0.0048);
    const double settled = source.ratio();
    CHECK(settled < 1.0, "a shrinking margin should slow the local clock (ratio " << settled << ")");

    // The placement re-anchored: margins jump back up. The servo must not
    // read that jump as error.
    source.streamReanchored(&stream);
    for (int i = 20000; i < 20300; ++i) source.observe(&stream, static_cast<uint64_t>(i) * 1000000, 384.0);
    CHECK(std::fabs(source.ratio() - settled) < 2e-6, "a re-anchor must not kick the rate (moved "
                                                          << (source.ratio() - settled) * 1e6 << " ppm)");
}

// #153: without PTP the device reported a constant stable clock while a
// received stream was still pulling its rate
void testStableOnlyOnceSettled() {
    std::cout << "#153: the recovered clock is stable only once its servo has settled" << std::endl;

    int notifications = 0;
    RecoveredClockSource source(ClockServo::Config{}, takeRate, HostTimebase{1, 1},
                                [&] { ++notifications; });
    CHECK(source.stable() && notifications == 0, "with no reference stream nothing pulls the rate: stable");

    int stream = 0;
    // The sender's clock is 100 ppm slow against the Mac's. Closed loop: the
    // margin moves by sampleRate * (ratio - sender) a second, so at the
    // nominal rate it shrinks by 4.8 samples a second
    const double senderRatio = 1.0 - 100e-6;
    double margin = 384.0;
    int i = 0;
    auto run = [&](int packets) {
        for (int end = i + packets; i < end; ++i) {
            source.observe(&stream, static_cast<uint64_t>(i) * 1000000, margin);
            margin -= 48000.0 * (source.ratio() - senderRatio) * 0.001;
        }
    };
    run(1);
    CHECK(!source.stable() && notifications == 1, "a reference stream's first packet: not stable, and the device is told");
    run(20000);
    CHECK(!source.stable(), "20 s in, still settling (ratio " << source.ratio() << ")");
    run(180000);
    CHECK(source.stable() && notifications == 2, "settled by 200 s, and the device is told");

    source.streamReanchored(&stream);
    CHECK(!source.stable() && notifications == 3, "a re-anchor: not stable again while the margin is re-learned");
    run(30000);
    CHECK(source.stable() && notifications == 4, "stable again once re-learned (ratio held at " << source.ratio() << ")");

    source.streamStopped(&stream);
    CHECK(source.stable() && notifications == 4, "stopped: the rate is held, nothing pulls it");

    ClockServo servo;
    CHECK(!servo.settled(), "a new servo has not settled");
}

// #170: a clock recovered from a chosen stream is in its sender's domain
void testSenderClockDomain() {
    std::cout << "#170: the recovered clock's domain is its sender's, once settled on it" << std::endl;

    const auto domainFor = RecoveredClockSource::clockDomainFor;
    const uint32_t first = domainFor("239.69.1.1:5004", 0x0100000A, 7);
    CHECK(first != 0 && first == domainFor("239.69.1.1:5004", 0x0100000A, 7), "two Macs on one sender: the same");
    const uint32_t second = domainFor("239.69.1.1:5004", 0x0200000A, 7);
    CHECK(first != second, "another sender address, with the same fixed SSRC: another domain");
    CHECK(first != domainFor("239.69.1.1:5004", 0x0100000A, 8), "another SSRC: another domain");
    CHECK(first != domainFor("239.69.1.2:5004", 0x0100000A, 7), "another stream: another domain");

    int notifications = 0;
    RecoveredClockSource source(ClockServo::Config{}, takeRate, HostTimebase{1, 1}, {},
                                [&] { ++notifications; });
    int stream = 0;
    uint64_t ms = 0;
    // A steady margin: settled after about 10 s
    const auto run = [&](int packets, uint32_t domain) {
        for (int i = 0; i < packets; ++i) source.observe(&stream, ++ms * 1000000, 384.0, domain);
    };
    run(5000, first);
    CHECK(source.clockDomain() == 0 && notifications == 0, "none while settling");
    run(10000, first);
    CHECK(source.clockDomain() == first && notifications == 1, "the sender's once settled, and the device is told");
    source.streamReanchored(&stream);
    run(1000, first);
    CHECK(source.clockDomain() == first && notifications == 1, "kept while the same sender is re-learned");
    run(1000, second);
    CHECK(source.clockDomain() == 0 && notifications == 2, "none with a new sender not settled on yet");
    run(15000, second);
    CHECK(source.clockDomain() == second && notifications == 3, "then the new sender's");

    const double ratio = source.ratio();
    source.streamSilent(&stream);
    CHECK(source.clockDomain() == 0 && notifications == 4 && source.stable() && source.ratio() == ratio,
          "silent: in no domain, stable, at the rate it had");
    run(1000, second);
    CHECK(source.clockDomain() == 0 && !source.stable(), "back: in no domain and not stable until settled again");
    run(15000, second);
    CHECK(source.clockDomain() == second && notifications == 5, "then in its sender's domain again");
    source.streamStopped(&stream);
    CHECK(source.clockDomain() == 0 && notifications == 6, "stopped: in no domain");

    run(15000, second);
    source.reset(48000.0);
    CHECK(notifications == 7, "a timeline restart itself doesn't notify Core Audio");
    run(1, second);
    CHECK(source.clockDomain() == 0 && notifications == 8, "after it, none until settled again");

    run(15000, 0);
    CHECK(source.stable() && source.clockDomain() == 0, "no domain without a chosen stream, as before");
}

// #170: a chosen stream back from a silence at another place in the timeline
// reports the jump while nothing is the reference
void testReturnAtAnotherMarginKeepsTheRate() {
    std::cout << "#170: a stream back from a silence at another margin doesn't step the rate" << std::endl;
    RecoveredClockSource source(ClockServo::Config{}, takeRate, HostTimebase{1, 1});
    int stream = 0;
    uint64_t ms = 0;
    double worst = 0.0;
    double held = 1.0;
    const auto run = [&](int packets, double margin) {
        for (int i = 0; i < packets; ++i) {
            source.observe(&stream, ++ms * 1000000, margin, 7);
            worst = std::max(worst, std::fabs(source.ratio() - held));
        }
    };
    run(15000, 384.0);
    CHECK(source.stable() && source.clockDomain() == 7, "settled, in the sender's domain");

    source.streamSilent(&stream);
    held = source.ratio();
    worst = 0.0;
    ms += 6000;
    source.streamReanchored(&stream);
    run(5000, 0.0);
    CHECK(worst < 1e-9, "the rate must not step (moved " << worst * 1e6 << " ppm)");
    CHECK(source.reference() == &stream && !source.stable() && source.clockDomain() == 0,
          "followed, but not stable and in no domain until settled");
    run(10000, 0.0);
    CHECK(worst < 1e-9 && source.stable() && source.clockDomain() == 7, "then settled at the new margin");
}

void testOutageDoesNotKickTheRate() {
    std::cout << "An outage in the reference stream does not kick the rate" << std::endl;

    // Twin servos two seconds into acquisition, while the error is still large
    ClockServo::Config config;
    ClockServo interrupted(config);
    ClockServo continuous(config);
    double lastSeconds = 0.0;
    for (int i = 0; i < 2000; ++i) {
        lastSeconds = i * 0.001;
        interrupted.observe(lastSeconds, 384.0 - i * 0.0048);
        continuous.observe(lastSeconds, 384.0 - i * 0.0048);
    }
    // The same packet closes the open window: on time for one, after a 30 s
    // outage for the other. A gap carries no new information, so both must
    // make the same update; weighting the error by the gap's length did not.
    const double resumeMargin = 384.0 - 2000 * 0.0048;
    continuous.observe(lastSeconds + config.windowSeconds, resumeMargin);
    interrupted.observe(lastSeconds + 30.0, resumeMargin);
    CHECK(std::fabs(interrupted.ratio() - continuous.ratio()) < 1e-9,
          "an outage must update the rate like any other window (differs by "
              << (interrupted.ratio() - continuous.ratio()) * 1e6 << " ppm)");
}

void testConcurrentObservers() {
    std::cout << "Concurrent observers (run under ThreadSanitizer)" << std::endl;

    std::atomic<uint64_t> writes{0};
    ClockServo::Config config;
    RecoveredClockSource source(config, [&](uint64_t host, double from, double ratio) {
        writes.fetch_add(1);
        return takeRate(host, from, ratio);
    }, HostTimebase{1, 1});
    std::vector<int> streams(4);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 20000; ++i) source.observe(&streams[t], static_cast<uint64_t>(i) * 1000000, 384.0);
        });
    }
    for (auto& th : threads) th.join();
    CHECK(source.reference() != nullptr, "one stream should hold the reference");
    CHECK(writes.load() > 0, "rates should have been published");
}

// #541: the reference is read without the lock while it is taken over,
// stopped and reset
void testConcurrentTakeovers() {
    std::cout << "#541: concurrent takeovers, stops and restarts (run under ThreadSanitizer)" << std::endl;
    RecoveredClockSource source(ClockServo::Config{}, takeRate, HostTimebase{1, 1});
    std::vector<int> streams(4);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            // 0.4 s apart: some reports find the reference silent, others don't
            for (int i = 0; i < 20000; ++i) source.observe(&streams[t], static_cast<uint64_t>(i) * 400000000, 384.0);
        });
    }
    threads.emplace_back([&] {
        for (int i = 0; i < 2000; ++i) {
            source.streamStopped(&streams[i % 4]);
            source.streamReanchored(&streams[(i + 1) % 4]);
            if (i % 10 == 0) source.reset(kSampleRate);
        }
    });
    for (auto& th : threads) th.join();
    source.observe(&streams[2], 20002ULL * 400000000 + 2000000000, 384.0);
    CHECK(source.reference() == &streams[2], "a stream still takes over afterwards");
}

// ---------------------------------------------------------------------------
// End to end through a real RTPReceiver on multicast loopback: a sender whose
// clock runs 1500 ppm fast. The servo is faster than the device's (1 rad/s,
// settles in seconds) so the test stays short.
// ---------------------------------------------------------------------------
struct LoopbackRun {
    RTPReceiver::PlacementStatistics stats;
    StatisticsSnapshot packets;
    double meanRatio{1.0};  // rate the clock actually ran at over the last 3 s
    size_t heard{0};
    size_t gaps{0};
    size_t gapRuns{0};  // separate stretches those silent samples form
    uint32_t sent{0};
    uint32_t lateSends{0};
    double maxBehindMs{0.0};
    // Counted by the test, not the receiver: packets that reached this host,
    // packets the receive thread took up, and how many of each were late
    size_t arrived{0};
    size_t arrivedLate{0};
    size_t taken{0};
    size_t takenLate{0};
    double firstLogDelayMs{NAN};  // how much later than the receiver the test's log has the first packet
};

struct PacketTime {
    uint32_t timestamp{0};
    uint64_t hostTime{0};
};

// What the receiver's hook says, on its thread
struct TakenLog {
    std::vector<PacketTime> packets;  // when the thread took each one up
    PacketTime first;                 // when the first one arrived, as the receiver has it
};

// Packets too far behind the sender's own schedule, which starts at the first
// arrival. The receiver plays the first packet a link offset (8 ms) after it
// arrived. A later one is missed in part from 7 ms behind and dropped from 8.
// The servo moves those points a little, so 6 ms already counts here.
size_t packetsBehind(const std::vector<PacketTime>& times, const PacketTime& first, double senderPpm) {
    constexpr double kLateFrames = kTestLinkOffset - 2.0 * kFramesPerPacket;
    const double framesPerTick = kSampleRate * (1.0 + senderPpm * 1e-6) / HostTimebase::current().ticksPerSecond();
    return static_cast<size_t>(std::count_if(times.begin(), times.end(), [&](const PacketTime& time) {
        const auto ticks = static_cast<int64_t>(time.hostTime - first.hostTime);
        const auto sentFrames = static_cast<int32_t>(time.timestamp - first.timestamp);
        return static_cast<double>(ticks) * framesPerTick - sentFrames > kLateFrames;
    }));
}

// The schedule is the receiver's. The kernel stamps a packet for each socket in
// turn, for the test's log after the receiver, and a machine can be held up in
// between. If that was the first packet, a schedule from the log is too late,
// and a packet that the receiver was right to drop looks prompt.
void countLate(LoopbackRun& run, const std::vector<PacketTime>& arrived, const TakenLog& taken, double senderPpm) {
    run.arrived = arrived.size();
    run.taken = taken.packets.size();
    run.arrivedLate = packetsBehind(arrived, taken.first, senderPpm);
    run.takenLate = packetsBehind(taken.packets, taken.first, senderPpm);
    const auto first = std::find_if(arrived.begin(), arrived.end(), [&](const PacketTime& time) {
        return time.timestamp == taken.first.timestamp;
    });
    if (first == arrived.end()) return;
    const auto ticks = static_cast<int64_t>(first->hostTime - taken.first.hostTime);
    run.firstLogDelayMs = static_cast<double>(ticks) * 1000.0 / HostTimebase::current().ticksPerSecond();
}

// The checks on a run's packets (#364). A machine that holds a thread up makes
// packets late, and silence with them. The receiver's own counts say how much
// silence that explains. The arrival times say whether its drops were late, so
// it can't excuse a good packet it threw away.
uint64_t droppedPackets(const LoopbackRun& run) { return run.stats.lateDrops + run.stats.earlyDrops; }

bool everyPacketReceived(const LoopbackRun& run) {
    return run.packets.packetsReceived == run.sent && run.packets.packetsLost == 0;
}

bool dropsArrivedLate(const LoopbackRun& run) { return droppedPackets(run) <= run.arrivedLate; }

// One more is allowed: the thread can be held up between the test's look at
// the clock and the write, which only the receiver sees
bool missedWereTakenLate(const LoopbackRun& run) {
    return droppedPackets(run) + run.stats.missedPlayout <= run.takenLate + 1;
}

// A receive thread that is slow through its own fault takes packets up late as
// well, so the check above excuses it. In 431 CI runs about 8 packets at most
// arrived in time but missed playout. The longest hold-up in them was 64 ms, of
// a sender. On the receive thread that would miss the 57 packets that waited
// over 7 ms. 60 of the 8000 allows for one of those, not for a slow receiver.
constexpr uint64_t kMostMissed = 60;

bool fewMissed(const LoopbackRun& run) { return run.stats.missedPlayout <= kMostMissed; }

// One packet to spare: a hold-up between the receiver's look at the read point
// and its write leaves silence that nothing counts
size_t silenceLimit(const LoopbackRun& run) {
    return (droppedPackets(run) + run.stats.missedPlayout + 1) * kFramesPerPacket;
}

// Where the silence came from (#364). A late drop reached this host too late,
// by the kernel's arrival time. A missed playout arrived in time but the
// receive thread wrote it after playout had read some or all of it. A lost
// packet never reached the receiver.
std::string lossSummary(const LoopbackRun& run) {
    std::ostringstream out;
    out << run.gaps << " silent samples of " << run.heard << " in " << run.gapRuns << " stretches; "
        << run.packets.packetsReceived << " of " << run.sent << " packets received, " << run.packets.packetsLost
        << " lost, " << run.packets.malformedPackets << " refused, " << run.stats.lateDrops << " late, "
        << run.stats.earlyDrops << " early, " << run.stats.foreignDrops << " foreign, " << run.stats.missedPlayout
        << " missed playout; " << run.lateSends << " sent late, worst " << run.maxBehindMs << " ms behind; "
        << run.arrivedLate << " of " << run.arrived << " arrived late, " << run.takenLate << " of " << run.taken
        << " taken up late; the test's log has the first packet " << run.firstLogDelayMs
        << " ms later than the receiver";
    return out.str();
}

LoopbackRun receiveDriftingSender(const char* group, uint16_t port, double senderPpm, double seconds, bool recover) {
    RxHarness harness;
    ClockServo::Config fast;
    fast.naturalFrequency = 1.0;
    RecoveredClockSource recovery(fast, [&](uint64_t, double from, double to) {
        return changeRate(harness.clock, hostTimeNow(), kSampleRate, from, to, true);
    });
    RxContext context = harness.context();
    if (recover) context.clockRecovery = &recovery;

    SDPSession sdp;
    sdp.sessionName = "Drifting sender";
    sdp.connectionAddress = group;
    sdp.port = port;
    sdp.numChannels = 2;
    sdp.sampleRate = 48000;
    sdp.encoding = "L24";
    sdp.payloadType = kPayloadTypeL24;
    sdp.ptime = 1;
    sdp.framecount = kFramesPerPacket;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = "Drifting sender";
    mapping.streamChannelCount = 2;
    mapping.deviceChannelStart = 0;
    mapping.deviceChannelCount = 2;

    TakenLog taken;  // before the receiver, whose thread fills it

    // On lo0 by name, both ends: joining on the default interface needs a
    // route for the group, and a machine without one at that moment (a VPN
    // or a network change) refuses the join with EADDRNOTAVAIL (#256)
    RTPReceiver receiver(sdp, mapping, context, "lo0");
#ifdef AES67_LOAD_TEST_HOOK
    receiver.placementContextForTesting = &taken;
    receiver.placementObserverForTesting = [](void* context, uint32_t timestamp, uint64_t arrivalHost,
                                              RtpPlacement::Verdict, bool) {
        auto& log = *static_cast<TakenLog*>(context);
        if (log.packets.empty()) log.first = {timestamp, arrivalHost};
        log.packets.push_back({timestamp, hostTimeNow()});
    };
#endif
    ArrivalLog arrivalLog(group, port, INADDR_LOOPBACK);
    std::vector<PacketTime> arrived;
    const auto readArrivals = [&] {
        for (const ArrivalLog::Arrival& arrival : arrivalLog.read()) {
            if (arrival.hostTime != 0) arrived.push_back({arrival.timestamp, arrival.hostTime});
        }
    };

    PlayoutReader reader(harness, 0);
    LoopbackSender sender(group, port, "lo0");
    AudioThreadPriority::configureForRealTime();
    const auto period = std::chrono::nanoseconds(static_cast<int64_t>(1e6 / (1.0 + senderPpm * 1e-6)));
    const auto packets = static_cast<uint32_t>(seconds * 1000.0);
    taken.packets.reserve(packets);
    arrived.reserve(packets);
    CHECK(receiver.start(), "receiver should start");
    const uint32_t measureFrom = packets > 3000 ? packets - 3000 : 0;
    uint64_t measureHost = 0;
    double measurePosition = 0.0;
    const auto positionNow = [&](uint64_t host) {
        const MediaPosition p = harness.clock.snapshot().positionAt(host);
        return static_cast<double>(p.sample) + p.fraction;
    };
    const uint64_t startHost = hostTimeNow();
    SendPacer pacer(period);
    for (uint32_t i = 0; i < packets; ++i) {
        if (i == measureFrom) {
            measureHost = hostTimeNow();
            measurePosition = positionNow(measureHost);
        }
        sender.sendL24(static_cast<uint16_t>(i), i * kFramesPerPacket, 2, 0.5f);
        if (i % 100 == 99) readArrivals();  // the socket can't hold the whole run
        pacer.wait();
    }
    const uint64_t endHost = hostTimeNow();
    const double elapsedSeconds = static_cast<double>(endHost - measureHost) / HostTimebase::current().ticksPerSecond();
    AudioThreadPriority::restoreNormalPriority();
    waitForDatagrams(receiver, packets);  // checked by everyPacketReceived()
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    const auto region = heardRegion(reader.stop());
    LoopbackRun run;
    run.stats = receiver.getPlacementStatistics();
    run.packets = receiver.getStatistics();
    receiver.stop();
    run.meanRatio = (positionNow(endHost) - measurePosition) / (kSampleRate * elapsedSeconds);
    run.heard = region.size();
    run.gaps = region.size() - countNonSilent(region);
    // The region starts and ends with sound, so every stretch has a sample before it
    for (size_t i = 1; i < region.size(); ++i) {
        if (region[i] == 0.0f && region[i - 1] != 0.0f) ++run.gapRuns;
    }
    run.sent = packets;
    run.lateSends = pacer.lateSends();
    run.maxBehindMs = pacer.maxBehindMs();
    readArrivals();
    countLate(run, arrived, taken, senderPpm);
    // An earlier time would make prompt packets look late, and excuse a drop
    CHECK(taken.first.hostTime >= startHost, "the receiver's time for the first packet isn't before it was sent");
    CHECK(recovery.reference() == nullptr, "a stopped receiver should release the reference");
    return run;
}

// #170: with one stream chosen, no other steers the clock. When it goes silent
// the clock runs on at its rate, and it is followed again when it is back
void testChosenStream() {
    std::cout << "#170: loopback: only the chosen stream steers the clock, also after a silence" << std::endl;
#ifndef __APPLE__
    TestSkip::skip("needs macOS's sockets and real-time threads");
    return;
#endif
    RxHarness harness;
    ClockServo::Config config;
    // Settle at once, whatever the machine's load does to the margins
    config.settleErrorSeconds = 1.0;
    config.settleSeconds = 0.3;
    RecoveredClockSource recovery(config, [&](uint64_t, double from, double to) {
        return changeRate(harness.clock, hostTimeNow(), kSampleRate, from, to, true);
    });
    const char* const chosenGroup = "239.69.96.32";
    const char* const otherGroup = "239.69.96.33";
    const uint16_t chosenPort = testPort(22064);
    const uint16_t otherPort = testPort(22066);
    RxContext context = harness.context();
    context.clockRecovery = &recovery;
    context.clockStream = ClockSourceSetting::streamKey(chosenGroup, chosenPort);

    const auto makeReceiver = [&](const char* group, uint16_t port, uint16_t deviceStart) {
        SDPSession sdp;
        sdp.sessionName = group;
        sdp.connectionAddress = group;
        sdp.port = port;
        sdp.payloadType = kPayloadTypeL24;
        ChannelMapping mapping;
        mapping.streamID = StreamID::generate();
        mapping.streamName = group;
        mapping.streamChannelCount = 2;
        mapping.deviceChannelStart = deviceStart;
        mapping.deviceChannelCount = 2;
        return std::make_unique<RTPReceiver>(sdp, mapping, context, "lo0");
    };
    const auto chosen = makeReceiver(chosenGroup, chosenPort, 0);
    const auto other = makeReceiver(otherGroup, otherPort, 2);
    CHECK(chosen->start() && other->start(), "both receivers should start");

    LoopbackSender chosenSender(chosenGroup, chosenPort, "lo0");
    LoopbackSender otherSender(otherGroup, otherPort, "lo0");
    const auto start = std::chrono::steady_clock::now();
    // Timestamps follow the time, so the silence is one to placement as well
    const auto send = [&](LoopbackSender& sender, int packets) {
        AudioThreadPriority::configureForRealTime();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        auto index = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
        SendPacer pacer;
        for (int i = 0; i < packets; ++i, ++index) {
            sender.sendL24(static_cast<uint16_t>(index), index * kFramesPerPacket, 2, 0.5f);
            pacer.wait();
        }
        AudioThreadPriority::restoreNormalPriority();
    };

    send(otherSender, 500);
    CHECK(other->getStatistics().packetsReceived > 0 && recovery.reference() == nullptr,
          "the other stream is received, but doesn't steer the clock");
    send(chosenSender, 1500);
    CHECK(recovery.reference() == chosen.get(), "the chosen stream steers it");
    const uint32_t domain = RecoveredClockSource::clockDomainFor(context.clockStream, 0, 0x12345678);
    CHECK(recovery.clockDomain() != 0 && recovery.clockDomain() != domain,
          "the domain is the sender's, its address included");

    const auto limit = std::chrono::milliseconds(static_cast<int>(RTPReceiver::kClockSilenceSeconds * 1000)) +
                       std::chrono::seconds(10);
    CHECK(TestWait::waitUntil([&] { return recovery.reference() == nullptr; }, limit), "silent: it lets go");
    const auto held = harness.clock.snapshot();
    CHECK(recovery.clockDomain() == 0 && recovery.stable(), "in no domain, and stable");
    send(otherSender, 1200);
    const auto after = harness.clock.snapshot();
    CHECK(recovery.reference() == nullptr && after.samplesPerTick == held.samplesPerTick &&
              after.generation == held.generation,
          "the other stream doesn't take over: the same rate and timeline");
    send(chosenSender, 500);
    CHECK(recovery.reference() == chosen.get(), "followed again once it is back");
    chosen->stop();
    other->stop();
}

// #364: late packets on a held-up machine pass, and each fault of a receiver
// fails the one check that is there for it
void testLoopbackChecks() {
    std::cout << "#364: the loopback checks tell late packets from a receiver's fault" << std::endl;
    LoopbackRun good;
    good.sent = 8000;
    good.packets.packetsReceived = 8000;
    const auto verdicts = [](const LoopbackRun& run) {
        std::string failed;
        if (!everyPacketReceived(run)) failed += "lost ";
        if (!dropsArrivedLate(run)) failed += "dropped ";
        if (!missedWereTakenLate(run)) failed += "missed ";
        if (!fewMissed(run)) failed += "slow ";
        if (run.gaps > silenceLimit(run)) failed += "silent ";
        return failed;
    };
    CHECK(verdicts(good).empty(), "a clean run passes");

    LoopbackRun heldUp = good;  // the failure of #364, with the 7 packets it must have missed
    heldUp.stats.lateDrops = 21;
    heldUp.stats.missedPlayout = 7;
    heldUp.gaps = 1340;
    heldUp.arrivedLate = 21;
    heldUp.takenLate = 28;
    CHECK(verdicts(heldUp).empty(), "late packets pass (" << verdicts(heldUp) << ")");

    LoopbackRun lost = good;
    lost.packets.packetsReceived = 7999;
    lost.packets.packetsLost = 1;
    CHECK(verdicts(lost) == "lost ", "a lost packet fails (" << verdicts(lost) << ")");

    LoopbackRun silent = heldUp;
    silent.gaps = 29 * kFramesPerPacket + 1;
    CHECK(verdicts(silent) == "silent ", "silence that no count explains fails (" << verdicts(silent) << ")");

    LoopbackRun dropped = heldUp;  // one of the 7 taken up late had arrived in time
    dropped.stats.lateDrops = 22;
    dropped.stats.missedPlayout = 6;
    CHECK(verdicts(dropped) == "dropped ", "dropping a packet that came in time fails (" << verdicts(dropped) << ")");

    LoopbackRun misplaced = heldUp;
    misplaced.stats.missedPlayout = 9;
    CHECK(verdicts(misplaced) == "missed ", "writing prompt packets too late fails (" << verdicts(misplaced) << ")");

    LoopbackRun heldOnce = good;  // the receive thread, for 64 ms
    heldOnce.stats.missedPlayout = 57;
    heldOnce.takenLate = 58;
    heldOnce.gaps = 57 * kFramesPerPacket;
    CHECK(verdicts(heldOnce).empty(), "one long hold-up passes (" << verdicts(heldOnce) << ")");

    LoopbackRun slow = good;  // held for 20 ms in every 100
    slow.stats.missedPlayout = 1000;
    slow.takenLate = 1000;
    slow.gaps = 1000 * kFramesPerPacket;
    CHECK(verdicts(slow) == "slow ", "a slow receive thread fails (" << verdicts(slow) << ")");

    // The times: a sender 1500 ppm fast gains 12 ms in 8 s, so by the nominal
    // rate its last packets would never look late
    const auto behind = [](double heldMs) {
        std::vector<PacketTime> times;
        for (uint32_t i = 0; i < 8000; ++i) {
            const double ms = 1000.0 + i / 1.0015 + (i == 7990 ? heldMs : 0.0);
            times.push_back({i * kFramesPerPacket,
                             static_cast<uint64_t>(ms / 1000.0 * HostTimebase::current().ticksPerSecond())});
        }
        return packetsBehind(times, times.front(), 1500.0);
    };
    CHECK(behind(0.0) == 0 && behind(5.5) == 0, "packets with time to spare are not late");
    CHECK(behind(6.5) == 1, "a packet about to miss playout is late");

    // The counts of a nightly run on 27 December 2026. The sender's longest
    // hold-up was 16.4 ms, and its 9 packets from 8 ms behind were dropped. With the
    // log's time for the first packet 2.9 ms late, only 8 of them looked late
    TakenLog taken;
    std::vector<PacketTime> arrived;
    const auto hostAt = [](double ms) {
        return static_cast<uint64_t>(ms / 1000.0 * HostTimebase::current().ticksPerSecond());
    };
    for (uint32_t i = 0; i < 8000; ++i) {
        const double due = 1000.0 + i / 1.0015;
        const double sent = i >= 5000 ? std::max(due, 1000.0 + 5000 / 1.0015 + 16.4) : due;
        taken.packets.push_back({i * kFramesPerPacket, hostAt(sent)});
        arrived.push_back({i * kFramesPerPacket, hostAt(sent + (i == 0 ? 2.9 : 0.0))});
    }
    taken.first = taken.packets.front();
    LoopbackRun nightly = good;
    nightly.stats.lateDrops = 9;
    nightly.gaps = 9 * kFramesPerPacket;
    countLate(nightly, arrived, taken, 1500.0);
    CHECK(nightly.arrivedLate == 11 && nightly.takenLate == 11,
          "the packets from 6 ms behind are late (" << nightly.arrivedLate << " and " << nightly.takenLate << ")");
    CHECK(verdicts(nightly).empty(), "a first packet that the log has late changes nothing (" << verdicts(nightly) << ")");
    CHECK(std::fabs(nightly.firstLogDelayMs - 2.9) < 0.001,
          "and the summary says how late (" << nightly.firstLogDelayMs << " ms)");
}

void testLoopbackDriftingSender() {
    std::cout << "Loopback: a 1500 ppm fast sender through a real receiver" << std::endl;
#ifndef __APPLE__
    TestSkip::skip("needs macOS's sockets and real-time threads");
    return;
#endif
    constexpr double kPpm = 1500.0;

    const LoopbackRun control = receiveDriftingSender("239.69.96.30", testPort(22060), kPpm, 8.0, false);
    std::cout << "  control: " << control.stats.reanchors << " re-anchors; recovered: ";
    CHECK(control.stats.reanchors >= 1,
          "control: without recovery the drift should force a re-anchor (got " << control.stats.reanchors << ")");

    const LoopbackRun recovered = receiveDriftingSender("239.69.96.31", testPort(22062), kPpm, 8.0, true);
    const std::string why = lossSummary(recovered);
    std::cout << recovered.stats.reanchors << " re-anchors, mean rate " << (recovered.meanRatio - 1.0) * 1e6 << " ppm, "
              << why << std::endl;
    CHECK(recovered.stats.reanchors == 0, "recovered: no re-anchors (got " << recovered.stats.reanchors << ")");
    CHECK(recovered.arrived == recovered.sent && recovered.taken == recovered.sent,
          "recovered: the test timed every packet (" << why << ")");
    CHECK(everyPacketReceived(recovered), "recovered: no packet lost (" << why << ")");
    CHECK(dropsArrivedLate(recovered), "recovered: only packets that arrived late are dropped (" << why << ")");
    CHECK(missedWereTakenLate(recovered), "recovered: only packets taken up late miss playout (" << why << ")");
    CHECK(fewMissed(recovered),
          "recovered: at most " << kMostMissed << " packets that came in time miss playout (" << why << ")");
    CHECK(recovered.gaps <= silenceLimit(recovered) && recovered.heard > 6 * 48000,
          "recovered: continuous audio (" << why << "; limit " << silenceLimit(recovered) << " silent samples)");
    CHECK(std::fabs((recovered.meanRatio - 1.0) * 1e6 - kPpm) < 100.0,
          "recovered: device clock runs at the sender's rate (" << (recovered.meanRatio - 1.0) * 1e6 << " ppm)");
}

} // namespace

int main() {
    testDriftWithoutServoReanchors();
    testEightHoursAtPlusMinus100ppm();
    testTransientsStayInsideTheWindow();
    testTwoDevicesThatFollowEachOther();
    testFarSenderIsFollowedAndSettles();
    testReferenceSelection();
    testTakeoverRules();
    testOtherStreamsTakeNoLock();
    testGainsFollowTheSampleRate();
    testReanchorReacquires();
    testStableOnlyOnceSettled();
    testSenderClockDomain();
    testReturnAtAnotherMarginKeepsTheRate();
    testOutageDoesNotKickTheRate();
    testConcurrentObservers();
    testConcurrentTakeovers();
    testChosenStream();
    testLoopbackChecks();
    testLoopbackDriftingSender();

    std::cout << "\nClock recovery: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return TestSkip::exitCode(checksFailed);
}
