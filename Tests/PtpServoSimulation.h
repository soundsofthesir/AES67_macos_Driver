//
// PtpServoSimulation.h
// AES67 macOS Driver
// A simulated PTP master and network for the servo tests, in virtual time.
// The master's clock is skewed and can jump. The network adds a path delay,
// queueing (which only ever delays a packet), kernel timestamp noise and,
// optionally, congestion bursts, an asymmetric path and lost packets.
// Deterministic for a given seed.
//

#pragma once

#include "../NetworkEngine/PTP/PtpServo.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <utility>
#include <vector>

namespace PtpServoSim {

using AES67::Ptp::Servo;

constexpr uint64_t kTaiEpochNs = 1790000000ULL * 1000000000ULL;  // PTP time in 2026
constexpr uint64_t kWingEpochNs = 261432ULL * 1000000000ULL;     // a console's power-on time

// A travel time to add to a send time. With a short path and timestamp noise it
// can be below zero. Converting that straight to unsigned is undefined, and gives
// another number on Apple silicon than on x86, so it goes through a signed one
inline uint64_t wholeNs(double ns) {
    return static_cast<uint64_t>(static_cast<int64_t>(ns));
}

// A master clock: masterNs(host) = epoch + (1 + skew) * host
struct Master {
    uint64_t epochNs{kTaiEpochNs};
    double skewPpm{50.0};
    int64_t stepNs{0};  // a jump in the master's time (new grandmaster epoch)

    uint64_t at(uint64_t hostNs) const {
        return epochNs + static_cast<uint64_t>(std::llround(static_cast<double>(hostNs) * (1.0 + skewPpm * 1e-6))) +
               static_cast<uint64_t>(stepNs);
    }
};

// Periods in which every packet is held up by minNs to maxNs: a switch port
// or Wi-Fi link that stays busy for a few seconds
struct Congestion {
    double startSeconds{0.0};  // the first period starts here
    double everySeconds{0.0};  // 0: no congestion
    double seconds{0.0};
    double minNs{0.0};
    double maxNs{0.0};
    bool syncOnly{false};  // only the master-to-host direction is congested
};

// Spells in which Syncs do not come one interval apart (#193). The Syncs due
// in a spell wait until its end, then arrive gapNs apart, or never arrive
struct SyncBursts {
    enum class Cause {
        HeldByNetwork,  // sent on time and queued: t1 is when each was due, so each is late by its wait
        MasterStalled,  // sent together at the end of the spell, each with its true t1
        Dropped         // lost: a gap and no burst
    };
    double startSeconds{0.0};  // the first spell starts here
    double everySeconds{0.0};  // 0: none
    double seconds{0.0};
    Cause cause{Cause::HeldByNetwork};
    unsigned extra{0};       // the master sends this many more at the end of each spell
    double gapNs{20000.0};   // between the Syncs of a burst
};

struct Network {
    double delayNs{300000.0};    // symmetric path delay
    double jitterNs{500000.0};   // extra queueing, uniform 0..jitter, on most packets
    double cleanFraction{0.2};   // packets that see no queueing
    double outlierFraction{0.0}; // packets held up 50 ms
    double timestampNoiseNs{5000.0};  // kernel timestamp noise, either way, on every packet
    // Bursts in which every packet is held up (macOS: the CPU waking up)
    double burstEverySeconds{0.0};
    double burstSeconds{0.0};
    double burstMinNs{150000.0};  // held at least this long, up to jitterNs
    Congestion congestion;
    double asymmetryNs{0.0};   // extra delay on the master-to-host path only
    double lossFraction{0.0};  // Syncs and Delay_Reqs that never arrive
    // Syncs whose receive timestamp is early by spikeMinNs to spikeMaxNs (a
    // broken timestamp): the only way a Sync lands above the line
    double spikeFraction{0.0};
    double spikeMinNs{1e6};
    double spikeMaxNs{5e6};
    // A spell in which nothing arrives either way (the master goes quiet)
    double outageStartSeconds{0.0};
    double outageSeconds{0.0};  // 0: no outage
    // A busier path toward the master: Delay_Reqs see no queueing this often
    // (negative: as cleanFraction), and are otherwise held at least this long
    double delayReqCleanFraction{-1.0};
    double delayReqQueueFloorNs{0.0};
    // Instead of at random: Delay_Req number delayReqCleanFirst (from 1) sees
    // no queueing, then every delayReqCleanEvery-th after it; the rest are held
    // delayReqQueueFloorNs to jitterNs. 0: off
    unsigned delayReqCleanFirst{0};
    unsigned delayReqCleanEvery{0};
    // Syncs that see queueing are held at least this long, up to jitterNs
    double syncQueueFloorNs{0.0};
    // Every nth Sync sees no queueing, and no other, instead of at random. The
    // first one depends on the seed. 0: off
    unsigned syncCleanEvery{0};
    SyncBursts bursts;
    // Each Sync arrives this often, 20 us apart (#469), all with the same
    // queueing and equally early. The repeats have send times 20 us apart too,
    // or all the send time of the first
    unsigned copies{1};
    bool sameSendTime{false};
};

// Forged Delay_Resps that answer first (#149): from startSeconds, every nth
// claims oneWayNs of path delay, and each later one rampFactor of the one before
struct Forgery {
    unsigned every{0};  // 0: none
    double startSeconds{0.0};
    double oneWayNs{30000.0};
    double rampFactor{1.0};
};

// Runs of noisy Delay_Resps (#194): count in a row, each with t4 off by minNs
// to maxNs from that of an unqueued exchange. Below zero the delay looks
// shorter than it is, which queueing never does. t4 holds the path delay
// twice over, so the path delay it claims is off by half as much
struct NoisyDelayResps {
    double startSeconds{0.0};
    double everySeconds{0.0};  // 0: none
    unsigned count{0};
    double minNs{0.0};
    double maxNs{0.0};
};

// The packets above carry times that are right to within 5 us. A real Mac stamps
// a packet later than it comes, by a time that varies. These are the numbers that
// give the path delays recorded on a virtual Mac on 28 to 30 December 2026: late
// by about 120 us, with 25 us of standard deviation, and now and then hardly at all
struct RecordedStamps {
    static constexpr double kPathNs = 230000.0;  // of the network there, each way
    std::mt19937 rng;

    double unit() { return static_cast<double>(rng()) / 4294967296.0; }
    // How late a packet is stamped. Not from <random>, which draws other numbers on Linux
    double lateNs() {
        double sum = -6.0;
        for (int i = 0; i < 12; ++i) sum += unit();
        const double usualNs = std::max(20000.0, 120000.0 + 25000.0 * sum);
        return unit() < 0.003 ? 20000.0 + unit() * (usualNs - 20000.0) : usualNs;
    }
    // Of a network where every other packet waits for up to busyNs
    double queueingNs(double busyNs) { return unit() < 0.5 ? 0.0 : unit() * busyNs; }
};

struct Run {
    double rateErrorPpm{1e9};
    double phaseErrorNs{1e18};
    double pathDelayNs{0};
    Servo::State state{Servo::State::Acquiring};
    uint32_t generation{0};
};

class Simulation {
public:
    Simulation(Master master, Network network, double syncHz, uint32_t seed = 1, Servo::Config config = {})
        : servo(config), master_(master), network_(network), syncHz_(syncHz), rng_(seed), noisyRng_(seed), syncs_(seed) {
        const SyncBursts& b = network_.bursts;
        if (b.everySeconds > 0) burstEndNs_ = static_cast<uint64_t>((b.startSeconds + b.seconds) * 1e9);
    }

    Servo servo;
    double delayReqHz{1.0};  // 0: no Delay_Reqs are answered, not even the first
    Forgery forgery;
    NoisyDelayResps noisyDelayResps;
    std::optional<int8_t> logSyncInterval;  // what the Syncs say their interval is, if anything
    // Told of each packet that the servo gets, as (t2, t1) and (t3, t4)
    std::function<void(uint64_t, uint64_t)> onSync;
    std::function<void(uint64_t, uint64_t)> onDelay;

    // Advance to `seconds`, exchanging Syncs at syncHz and Delay_Reqs at delayReqHz
    void runUntil(double seconds) {
        const auto end = static_cast<uint64_t>(seconds * 1e9);
        const auto syncInterval = static_cast<uint64_t>(1e9 / syncHz_);
        while (true) {
            const uint64_t nextSync = nextSyncNs_;
            const uint64_t nextDelay = delayReqHz > 0 ? nextDelayNs_ : std::numeric_limits<uint64_t>::max();
            const uint64_t next = std::min({nextSync, nextDelay, burstEndNs_});
            if (next > end) break;
            if (next == burstEndNs_) {
                releaseBurst();
                burstEndNs_ += static_cast<uint64_t>(network_.bursts.everySeconds * 1e9);
            } else if (next == nextSync) {
                // t1 when the master sends, t2 when it arrives
                if (inBurstSpell(nextSync)) {
                    waiting_.push_back(nextSync);
                } else if (!out(nextSync) && !lost()) {
                    const uint64_t t1 = master_.at(nextSync);
                    const double held = network_.delayNs + network_.asymmetryNs + queueing(nextSync, true);
                    const auto t2 = nextSync + wholeNs(held + noise());
                    const auto earlyNs = static_cast<uint64_t>(early(nextSync));
                    deliverSync(t2 - earlyNs, t1);
                    std::uniform_real_distribution<double> either(-network_.timestampNoiseNs, network_.timestampNoiseNs);
                    for (uint64_t copy = 1; copy < network_.copies; ++copy) {
                        const uint64_t after = copy * 20000;
                        deliverSync(nextSync + after + wholeNs(held + either(copyRng_)) - earlyNs,
                                    network_.sameSendTime ? t1 : t1 + after);
                    }
                }
                nextSyncNs_ += syncInterval;
            } else {
                // t3 when we send, t4 when the master receives
                if (!out(nextDelay) && !lost()) {
                    const uint64_t t3 = nextDelay;
                    uint64_t t4 =
                        master_.at(t3 + wholeNs(network_.delayNs + queueing(t3, false) + noise()));
                    // Drawn as above either way, so forging changes no other packet
                    if (forged(t3)) t4 = master_.at(t3) - static_cast<uint64_t>(network_.delayNs) +
                                         static_cast<uint64_t>(std::llround(2.0 * claimedNs_));
                    if (within(t3, noisyDelayResps.everySeconds, noisyDelayResps.count / delayReqHz,
                               noisyDelayResps.startSeconds)) {
                        std::uniform_real_distribution<double> off(noisyDelayResps.minNs, noisyDelayResps.maxNs);
                        t4 = master_.at(t3 + static_cast<uint64_t>(network_.delayNs)) +
                             static_cast<uint64_t>(std::llround(off(noisyRng_)));
                    }
                    servo.onDelay(t3, t4, 0.0);
                    if (onDelay) onDelay(t3, t4);
                }
                nextDelayNs_ += static_cast<uint64_t>(1e9 / delayReqHz);
            }
            nowNs_ = next;
        }
        nowNs_ = end;
    }

    Run measure() const {
        Run r;
        r.state = servo.state();
        r.generation = servo.generation();
        r.pathDelayNs = servo.pathDelayNs();
        if (const auto e = servo.estimate()) {
            r.rateErrorPpm = (e->rate - (1.0 + master_.skewPpm * 1e-6)) * 1e6;
            r.phaseErrorNs = static_cast<double>(static_cast<int64_t>(e->masterAt(nowNs_) - master_.at(nowNs_)));
        }
        return r;
    }

    Master& master() { return master_; }
    Network& network() { return network_; }
    uint64_t nowNs() const { return nowNs_; }
    void skipTo(double seconds) {  // nothing exchanged meanwhile (master lost, Mac asleep)
        nowNs_ = static_cast<uint64_t>(seconds * 1e9);
        nextSyncNs_ = std::max(nextSyncNs_, nowNs_);
        nextDelayNs_ = std::max(nextDelayNs_, nowNs_);
    }

private:
    // Whether this Delay_Resp is forged; if so, claimedNs_ is what it claims
    bool forged(uint64_t t3) {
        if (forgery.every == 0 || static_cast<double>(t3) / 1e9 < forgery.startSeconds) return false;
        if (++delayResps_ % forgery.every != 0) return false;
        claimedNs_ = claimedNs_ > 0 ? claimedNs_ * forgery.rampFactor : forgery.oneWayNs;
        return true;
    }

    void deliverSync(uint64_t t2, uint64_t t1) {
        if (logSyncInterval) servo.setSyncInterval(*logSyncInterval);  // as the receiver does for each Sync
        servo.onSync(t2, t1, 0.0);
        if (onSync) onSync(t2, t1);
    }

    bool inBurstSpell(uint64_t atNs) const {
        const SyncBursts& b = network_.bursts;
        return within(atNs, b.everySeconds, b.seconds, b.startSeconds);
    }

    // The end of a spell: the Syncs that waited arrive one after the other.
    // They travel together, so they share one queueing delay
    void releaseBurst() {
        const SyncBursts& b = network_.bursts;
        const std::vector<uint64_t> due = std::exchange(waiting_, {});
        const size_t count = (b.cause == SyncBursts::Cause::Dropped ? 0 : due.size()) + b.extra;
        if (count == 0) return;
        const double held = queueing(burstEndNs_, true);
        for (size_t i = 0; i < count; ++i) {
            const uint64_t leaves = burstEndNs_ + static_cast<uint64_t>(static_cast<double>(i) * b.gapNs);
            const bool late = b.cause == SyncBursts::Cause::HeldByNetwork && i < due.size();
            const uint64_t t1 = master_.at(late ? due[i] : leaves);
            deliverSync(leaves + wholeNs(network_.delayNs + network_.asymmetryNs + held + noise()), t1);
        }
    }

    double noise() {
        std::uniform_real_distribution<double> either(-network_.timestampNoiseNs, network_.timestampNoiseNs);
        return either(rng_);
    }

    bool out(uint64_t atNs) const {
        const double t = static_cast<double>(atNs) / 1e9 - network_.outageStartSeconds;
        return network_.outageSeconds > 0 && t >= 0 && t < network_.outageSeconds;
    }

    // Draws from the generator only when loss is on, so runs without it
    // see the same packets as before loss existed
    bool lost() {
        if (network_.lossFraction <= 0) return false;
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        return unit(rng_) < network_.lossFraction;
    }

    // How early a Sync's receive timestamp is. Draws from the generator only
    // when spikes are on, so runs without them see the same packets as before
    // From 1 s on, so a timestamp never goes below zero
    double early(uint64_t atNs) {
        if (network_.spikeFraction <= 0 || atNs < 1000000000ULL) return 0.0;
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        if (unit(rng_) >= network_.spikeFraction) return 0.0;
        return network_.spikeMinNs + unit(rng_) * (network_.spikeMaxNs - network_.spikeMinNs);
    }

    // In a period that starts every `everySeconds` from `startSeconds` and lasts `seconds`
    static bool within(uint64_t atNs, double everySeconds, double seconds, double startSeconds = 0.0) {
        const double t = static_cast<double>(atNs) / 1e9 - startSeconds;
        return everySeconds > 0 && t >= 0 && std::fmod(t, everySeconds) < seconds;
    }

    double queueing(uint64_t atNs, bool towardHost) {
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        // Every Delay_Req counts toward the fixed clean schedule, also one
        // held by congestion or a burst below
        const bool scheduled = !towardHost && network_.delayReqCleanEvery > 0;
        const unsigned n = scheduled ? ++delayReqs_ : 0;
        const Congestion& c = network_.congestion;
        if ((towardHost || !c.syncOnly) && within(atNs, c.everySeconds, c.seconds, c.startSeconds)) {
            return c.minNs + unit(rng_) * (c.maxNs - c.minNs);
        }
        if (within(atNs, network_.burstEverySeconds, network_.burstSeconds)) {
            return network_.burstMinNs + unit(rng_) * heldAbove(network_.burstMinNs);
        }
        const double u = unit(rng_);
        const bool towardMaster = !towardHost;
        const double clean = towardMaster && network_.delayReqCleanFraction >= 0 ? network_.delayReqCleanFraction
                                                                                : network_.cleanFraction;
        const double floor = towardMaster ? network_.delayReqQueueFloorNs : network_.syncQueueFloorNs;
        if (towardHost && network_.syncCleanEvery > 0) {
            return ++syncs_ % network_.syncCleanEvery == 0 ? 0.0 : floor + u * heldAbove(floor);
        }
        if (scheduled) {
            const bool unqueued = n >= network_.delayReqCleanFirst &&
                                  (n - network_.delayReqCleanFirst) % network_.delayReqCleanEvery == 0;
            return unqueued ? 0.0 : floor + u * heldAbove(floor);
        }
        if (u < network_.outlierFraction) return 50e6;
        if (u < network_.outlierFraction + clean) return 0.0;
        return floor + unit(rng_) * heldAbove(floor);
    }

    // How much longer than `floor` a held packet may wait: up to jitterNs, and
    // never less than zero, so a floor above jitterNs holds every one at the floor
    double heldAbove(double floor) const { return std::max(0.0, network_.jitterNs - floor); }

    Master master_;
    Network network_;
    double syncHz_;
    std::mt19937 rng_;
    std::mt19937 copyRng_{469};  // its own, so the first of each is the Sync a run without repeats sees
    std::mt19937 noisyRng_;  // its own, so noisy Delay_Resps change no other packet
    uint64_t nowNs_{0};
    uint64_t delayResps_{0};
    unsigned delayReqs_{0};  // Delay_Reqs sent, counted only with a fixed clean schedule
    uint32_t syncs_{0};      // Syncs sent, counted only with syncCleanEvery
    double claimedNs_{0.0};
    uint64_t nextSyncNs_{1000000};
    uint64_t nextDelayNs_{500000000};
    uint64_t burstEndNs_{std::numeric_limits<uint64_t>::max()};
    std::vector<uint64_t> waiting_;  // when each Sync of this spell was due
};

}  // namespace PtpServoSim
