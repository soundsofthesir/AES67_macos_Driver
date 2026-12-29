//
// TestPtpTimeReceiver.cpp
// AES67 macOS Driver
// The PTP time receiver (slave) against scripted masters on lo0. Everything
// runs on the loopback interface with test ports, so nothing reaches the
// network. Each master has its own clock (offset epoch, skewed rate); the
// receiver must follow the right one and know its time.
//

#include "../NetworkEngine/PTP/PtpTimeReceiver.h"
#include "NoticeCount.h"
#include "PtpTestMaster.h"
#include "SocketFaults.h"
#include "TestSkip.h"
#include "TestWait.h"
#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/NetworkInterfaceDetection.h"
#include <arpa/inet.h>
#include <poll.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <vector>

using namespace AES67;
using namespace AES67::Ptp;
using namespace AES67::PtpTest;

namespace AES67 {
namespace Ptp {

/// Changes what an open Socket takes its group and interface to be, so that
/// leaving or joining fails as it does when the interface goes away (#197)
struct SocketTestAccess {
    static Socket::Options& options(Socket& s) { return s.options_; }
};

/// Drives one TimeReceiver's packet handling without sockets or a thread,
/// so the Delay_Req loopback wiring (#122) can be checked exactly
struct TimeReceiverTestAccess {
    /// Following `master` at `masterAddress`, with no Delay_Req outstanding
    static void follow(TimeReceiver& r, const PortIdentity& self, uint32_t selfAddress, const PortIdentity& master,
                       uint32_t masterAddress) {
        r.self_ = self;
        r.selfAddress_ = selfAddress;
        r.servo_.emplace(r.config_.servo);
        r.master_ = master;
        r.servoMaster_ = master;
        r.addresses_.onAnnounce(master, masterAddress);
        r.addresses_.select(master);
        r.delayTimes_.clear();
    }
    /// As if sendDelayRequestIfDue() had sent `sequenceId` between the two times
    static void sent(TimeReceiver& r, uint16_t sequenceId, uint64_t beforeNs, uint64_t afterNs) {
        r.delayTimes_.sent(sequenceId, beforeNs, afterNs);
        r.pathDelayMonitor_.sent(PtpTest::hostNanos());
        r.delaySequence_ = static_cast<uint16_t>(sequenceId + 1);
    }
    /// One packet as drain() hands it on
    static void receive(TimeReceiver& r, const std::vector<uint8_t>& bytes, uint64_t hostTicks, uint32_t source) {
        r.receive(bytes.data(), bytes.size(), hostTicks, source);
    }
    /// As start() leaves it, without sockets or a thread
    static void begin(TimeReceiver& r, const PortIdentity& self, uint32_t selfAddress) {
        r.self_ = self;
        r.selfAddress_ = selfAddress;
        r.groupAddress_ = selfAddress;
        BestMaster::Config bestMaster = r.config_.bestMaster;
        bestMaster.domain = r.config_.domain;
        bestMaster.self = self.clock;
        r.bestMaster_.emplace(bestMaster);
        r.servo_.emplace(r.config_.servo);
    }
    static constexpr size_t kMaxPacketsPerDrain = TimeReceiver::kMaxPacketsPerDrain;
    static void drainEvent(TimeReceiver& r) { r.drain(r.event_); }
    /// What one pass of the thread does about being the grandmaster (#380)
    static void decideGrandmaster(TimeReceiver& r, uint64_t nowNs) { r.decideGrandmaster(nowNs); }
    /// And about the Mac's sleep, with the time asleep so far (#563)
    static void followSleep(TimeReceiver& r, uint64_t asleepNs) { r.followSleep(asleepNs); }
    /// And about the check of the servo's time
    static void checkTime(TimeReceiver& r, uint64_t nowNs, uint64_t asleepNs = 0) { r.checkTime(nowNs, asleepNs); }
    static bool isGrandmaster(const TimeReceiver& r) { return r.ownMaster_.active(); }
    static unsigned groupInterface(const TimeReceiver& r) { return r.groupInterface_; }
    static const Servo& servo(const TimeReceiver& r) { return *r.servo_; }
    static void tick(TimeReceiver& r, uint64_t nowNs) { r.servo_->tick(nowNs); }
    static std::optional<PortIdentity> master(const TimeReceiver& r) { return r.master_; }
    static std::optional<uint64_t> pendingT3(const TimeReceiver& r) { return r.delayTimes_.t3(); }
    static const PathDelayMonitor::Report& pathDelayReport(const TimeReceiver& r) {
        return r.pathDelayMonitor_.report();
    }
    /// A Delay_Req sent at sentNs that has no answer when the next is due; a Sync came meanwhile
    static void unanswered(TimeReceiver& r, uint64_t sentNs, uint64_t dueNs, bool unicast = false) {
        r.delayTimes_.sent(r.delaySequence_++, sentNs, sentNs);
        r.pathDelayMonitor_.sent(sentNs);
        r.pathDelayMonitor_.syncReceived(dueNs);
        r.lastRequestUnicast_ = unicast;
        r.judgeLastDelayReq(dueNs);
        r.delayTimes_.clear();  // the next request takes its place
    }
    static void sendDelayReq(TimeReceiver& r, uint64_t nowNs) {
        r.nextDelayNs_ = 0;
        r.sendDelayRequestIfDue(nowNs);
    }
    /// As if the last change of state was long ago: the next one is not held back
    static void forgetLastChange(TimeReceiver& r) { r.pathDelayMonitor_ = PathDelayMonitor{}; }
    static bool checkingPath(const TimeReceiver& r) { return r.pathCheck_.has_value(); }
    /// Where a unicast Delay_Req goes
    static std::optional<uint32_t> masterAddress(const TimeReceiver& r) { return r.addresses_.selectedAddress(); }
    static bool fallenBack(const TimeReceiver& r) { return r.route_.fallenBack(); }
    static int fallbackSendError(const TimeReceiver& r) { return r.route_.sendError(); }
    static const TimeReceiver::Status& counters(const TimeReceiver& r) { return r.counters_; }
    /// As start() leaves it, with its sockets open, without a thread (#197)
    static bool open(TimeReceiver& r, uint64_t nowNs) {
        if (!r.openSockets()) return false;
        r.silence_.begin(nowNs);
        return true;
    }
    static Socket& event(TimeReceiver& r) { return r.event_; }
    static Socket& general(TimeReceiver& r) { return r.general_; }
    static std::string publishedInterface(TimeReceiver& r) {
        r.publish();
        return r.status().networkInterface;
    }
    static void rejoinAfterSilence(TimeReceiver& r, uint64_t nowNs) { r.rejoinAfterSilence(nowNs); }
    /// Still true after rejoinAfterSilence() only if that neither left the group nor logged the silence
    static bool rejoinDue(const TimeReceiver& r, uint64_t nowNs) { return r.silence_.rejoinDue(nowNs); }
    static bool failureLogged(const TimeReceiver& r) { return r.rejoinFailureLogged_; }
    static bool joinPending(const TimeReceiver& r) { return r.joinDueNs_.has_value(); }
    /// Whether a packet counts as heard from the network
    static bool hears(TimeReceiver& r, const std::vector<uint8_t>& bytes, uint32_t source) {
        r.silence_.begin(1);
        r.receive(bytes.data(), bytes.size(), 0, source);
        return r.silence_.lastHeardNs() != 1;
    }
    /// As if the sockets were opened at nowNs (#321)
    static void beginOtherDomains(TimeReceiver& r, uint64_t nowNs) { r.otherDomains_.begin(nowNs); }
    /// What one pass of the thread does about other domains
    static std::optional<OtherDomain> otherDomain(TimeReceiver& r, uint64_t nowNs) {
        r.lookAtOtherDomains(nowNs);
        r.publish();
        return r.status().otherDomain;
    }
    /// As if sendPeerDelayRequestIfDue() had sent `sequenceId` between the two times (#349)
    static void sentPeerRequest(TimeReceiver& r, uint16_t sequenceId, uint64_t beforeNs, uint64_t afterNs) {
        r.peerDelay_.sent(sequenceId, beforeNs, afterNs);
    }
    static TimeReceiver::Status published(TimeReceiver& r) {
        r.publish();
        return r.status();
    }
    static bool hasPeerNeighbour(const TimeReceiver& r) { return r.peerDelay_.neighbour().has_value(); }
    static void drainAll(TimeReceiver& r) {
        for (Socket* socket : {&r.event_, &r.general_, &r.peerEvent_, &r.peerGeneral_}) r.drain(*socket);
    }
    static Socket& peerEvent(TimeReceiver& r) { return r.peerEvent_; }
    static Socket& peerGeneral(TimeReceiver& r) { return r.peerGeneral_; }
    static void setLastRequestUnicast(TimeReceiver& r, bool unicast) { r.lastRequestUnicast_ = unicast; }
};

} // namespace Ptp
} // namespace AES67

namespace {

// 100 us on a quiet machine; a loaded CI runner's scheduling shows up as
// phase error, so it gets 500 us (still far from an unlocked receiver)
const double kPhaseLimitNs = AES67::TestWait::timingLimit(100000.0, 500000.0);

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


// Wait up to `seconds` for the receiver to lock, then measure how far its
// idea of the master's time is from the master's actual time
struct Result {
    bool locked{false};
    double phaseErrorNs{1e18};
    double rateErrorPpm{1e9};
    TimeReceiver::Status status;
};

Result waitForLock(TimeReceiver& receiver, const ScriptedMaster& master, double seconds) {
    Result r;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(seconds * 1000));
    while (std::chrono::steady_clock::now() < deadline) {
        r.status = receiver.status();
        if (r.status.state == Servo::State::Locked && r.status.estimate) {
            std::this_thread::sleep_for(std::chrono::seconds(1));  // settle a little further
            r.status = receiver.status();
            const uint64_t now = hostNanos();
            r.locked = r.status.state == Servo::State::Locked;
            if (r.status.estimate) {
                r.phaseErrorNs = static_cast<double>(static_cast<int64_t>(r.status.estimate->masterAt(now) - master.clockAt(now)));
                r.rateErrorPpm = (r.status.estimate->rate - 1.0) * 1e6 - 100.0;
            }
            // A loaded machine can stall the master past the holdover timeout
            // during the settle: keep waiting for a lock that holds
            if (r.locked) {
                return r;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return r;
}

// Generous: these normally take a second or two; a loaded machine or a
// sanitizer build gets the rest
constexpr std::chrono::seconds kStateTimeout{10};

bool follows(TimeReceiver& receiver, const ScriptedMaster& master) {
    const auto status = receiver.status();
    return status.master && status.master->sender == master.identity();
}

void testFollowsATwoStepMaster() {
    std::cout << "Two-step master, multicast Delay_Req, correction fields" << std::endl;
    ScriptedMaster::Settings s;
    s.followUpCorrectionNs = 200000;   // 200 us: a wrong sign shows as 400 us
    s.delayRespCorrectionNs = 150000;  // 150 us: a wrong sign shows as 150 us of phase
    ScriptedMaster master(s);
    TimeReceiver receiver(receiverConfig());
    const int failedBefore = checksFailed;
    CHECK(receiver.start(), "the receiver should start");
    const Result r = waitForLock(receiver, master, 20);
    std::cout << "  phase " << r.phaseErrorNs / 1000 << " us, rate " << r.rateErrorPpm << " ppm, path delay "
              << r.status.pathDelayNs / 1000 << " us" << std::endl;
    CHECK(r.locked, "locks to the master");
    CHECK(std::fabs(r.phaseErrorNs) < kPhaseLimitNs, "knows the master's time within " << kPhaseLimitNs / 1000 << " us (" << r.phaseErrorNs << " ns)");
    CHECK(std::fabs(r.rateErrorPpm) < 20, "and its rate (+100 ppm) within 20 ppm (" << r.rateErrorPpm << ")");
    CHECK(r.status.master && r.status.master->sender == master.identity(), "the master is the one announcing");
    CHECK(r.status.delayResponses > 0 && master.multicastDelayRequests() > 0 && master.unicastDelayRequests() == 0,
          "Delay_Req is sent to the multicast group");
    // Always on CI, to see how close runners come to the limits
    if (checksFailed > failedBefore || AES67::TestWait::relaxedTiming()) {
        std::cerr << describe(receiver.status(), master) << std::endl;
    }
    receiver.stop();
}

void testHybridModeSendsUnicastDelayRequests() {
    std::cout << "Hybrid mode: Delay_Req by unicast to the master" << std::endl;
    ScriptedMaster master(ScriptedMaster::Settings{});
    TimeReceiver receiver(receiverConfig(true));
    CHECK(receiver.start(), "the receiver should start");
    const Result r = waitForLock(receiver, master, 20);
    CHECK(r.locked && std::fabs(r.phaseErrorNs) < kPhaseLimitNs, "locks within " << kPhaseLimitNs / 1000 << " us (" << r.phaseErrorNs << " ns)");
    CHECK(master.unicastDelayRequests() > 0 && master.multicastDelayRequests() == 0,
          "every Delay_Req goes unicast to the master's address (unicast " << master.unicastDelayRequests()
              << ", multicast " << master.multicastDelayRequests() << ")");
    receiver.stop();
}

void testFollowsAOneStepMaster() {
    std::cout << "One-step master (time in the Sync itself)" << std::endl;
    ScriptedMaster::Settings s;
    s.twoStep = false;
    s.followUpCorrectionNs = 120000;  // carried in the Sync
    ScriptedMaster master(s);
    TimeReceiver receiver(receiverConfig());
    const int failedBefore = checksFailed;
    CHECK(receiver.start(), "the receiver should start");
    const Result r = waitForLock(receiver, master, 20);
    CHECK(r.locked, "locks to the master within 20 s");
    CHECK(std::fabs(r.phaseErrorNs) < kPhaseLimitNs,
          "knows the master's time within " << kPhaseLimitNs / 1000 << " us (" << r.phaseErrorNs << " ns)");
    // The master's own Sync times show whether it was the one held up (#256)
    if (checksFailed > failedBefore || AES67::TestWait::relaxedTiming()) {
        std::cerr << describe(receiver.status(), master) << std::endl;
    }
    receiver.stop();
}

void testIgnoresAWorseMastersSyncs() {
    std::cout << "A worse master's Syncs (5 s apart in time) are ignored" << std::endl;
    ScriptedMaster::Settings good;
    good.priority1 = 100;
    ScriptedMaster master(good);
    TimeReceiver receiver(receiverConfig());
    CHECK(receiver.start(), "the receiver should start");
    CHECK(TestWait::waitUntil([&] { return follows(receiver, master); }, kStateTimeout), "selects the good master");
    ScriptedMaster::Settings rogue;
    rogue.identityByte = 0x02;
    rogue.priority1 = 200;
    rogue.epochNs = good.epochNs + 5000000000ULL;
    ScriptedMaster other(rogue);
    const Result r = waitForLock(receiver, master, 20);
    CHECK(r.locked && std::fabs(r.phaseErrorNs) < kPhaseLimitNs, "follows the better master's time (" << r.phaseErrorNs << " ns)");
    CHECK(r.status.master && r.status.master->sender == master.identity(), "and has selected it");
    CHECK(r.status.generation == 1, "never mixing in the other master's time (generation " << r.status.generation << ")");
    receiver.stop();
}

void testSwitchesToABetterMaster() {
    std::cout << "A better master appears: switch, with a new timeline" << std::endl;
    ScriptedMaster::Settings first;
    first.priority1 = 200;
    ScriptedMaster a(first);
    TimeReceiver receiver(receiverConfig());
    CHECK(receiver.start(), "the receiver should start");
    const Result before = waitForLock(receiver, a, 20);
    CHECK(before.locked, "locks to the first master");

    ScriptedMaster::Settings second;
    second.identityByte = 0x03;
    second.priority1 = 50;
    // 3 ms apart: under the servo's 10 ms step threshold, so only the switch
    // itself can keep the two masters' times from being blended
    second.epochNs = first.epochNs + 3000000ULL;
    second.skewPpm = 100.0;
    ScriptedMaster b(second);
    // Two announces qualify it
    CHECK(TestWait::waitUntil([&] { return follows(receiver, b); }, kStateTimeout), "selects the better master");
    const Result after = waitForLock(receiver, b, 20);
    CHECK(after.status.master && after.status.master->sender == b.identity(), "switches to the better master");
    CHECK(after.status.generation == before.status.generation + 1, "starting a new timeline");
    CHECK(after.locked && std::fabs(after.phaseErrorNs) < kPhaseLimitNs, "and locks to its time (" << after.phaseErrorNs << " ns)");
    receiver.stop();
}

void testHoldoverWhenTheMasterGoes() {
    std::cout << "The master goes: holdover; it returns: same timeline" << std::endl;
    ScriptedMaster::Settings s;
    auto master = std::make_unique<ScriptedMaster>(s);
    TimeReceiver receiver(receiverConfig());
    CHECK(receiver.start(), "the receiver should start");
    const Result before = waitForLock(receiver, *master, 20);
    CHECK(before.locked, "locks");
    master->stop();
    // The announce timeout is 0.75 s
    TimeReceiver::Status quiet;
    CHECK(TestWait::waitUntil(
              [&] {
                  quiet = receiver.status();
                  return quiet.state == Servo::State::Holdover && !quiet.master;
              },
              kStateTimeout),
          "holdover with no master (state " << int(quiet.state) << ")");
    master = std::make_unique<ScriptedMaster>(s);
    const Result after = waitForLock(receiver, *master, 20);
    CHECK(after.locked && after.status.generation == before.status.generation,
          "the same master returning resumes the same timeline (generation " << after.status.generation << ")");
    receiver.stop();
}

void testHoldoverWhenSyncsStop() {
    std::cout << "Syncs stop, Announces go on: holdover, then acquiring when holdover runs out" << std::endl;
    ScriptedMaster master(ScriptedMaster::Settings{});
    TimeReceiver::Config config = receiverConfig();
    config.servo.holdoverLimitSeconds = 2.0;
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    const Result before = waitForLock(receiver, master, 20);
    CHECK(before.locked, "locks");
    master.stopSyncs();
    // The Sync timeout is 1 s at 16 per second. Holdover lasts 2 s here, and
    // the wait looks every millisecond, so it cannot pass unseen
    TimeReceiver::Status quiet;
    CHECK(TestWait::waitUntil(
              [&] {
                  quiet = receiver.status();
                  return quiet.state == Servo::State::Holdover && quiet.master;
              },
              kStateTimeout),
          "holdover, with the master still announcing (state " << int(quiet.state) << ")");
    TimeReceiver::Status gaveUp;
    CHECK(TestWait::waitUntil(
              [&] {
                  gaveUp = receiver.status();
                  return gaveUp.state == Servo::State::Acquiring && !gaveUp.estimate;
              },
              kStateTimeout),
          "acquiring once holdover runs out (state " << int(gaveUp.state) << ")");
    receiver.stop();
}

} // namespace

// The kernel stamps receive times in native ticks; an x86_64 build under
// Rosetta sees mach_absolute_time() in nanoseconds, 41.67x as many. Every
// receive time must come back in the same ticks as hostTimeNow().
void testKernelReceiveTimeIsHostTime() {
    std::cout << "Kernel receive times are in host ticks" << std::endl;
    Socket socket;
    Socket::Options options;
    options.port = TestSupport::rowPort(TestSupport::kPtpRow, AES67_PTP_TEST_EVENT_PORT + 5);  // this binary's range, unused by the masters
    options.bindAddress = "127.0.0.1";
    CHECK(socket.open(options), "opens a loopback socket");
    const uint8_t byte = 1;
    const uint64_t before = hostTimeNow();
    CHECK(socket.sendTo("127.0.0.1", options.port, &byte, 1), "sends to itself");
    uint8_t buffer[16];
    uint64_t received = 0;
    uint32_t source = 0;
    long bytes = 0;
    TestWait::waitUntil([&] { return (bytes = socket.receive(buffer, sizeof(buffer), received, source)) != 0; });
    const uint64_t after = hostTimeNow();
    CHECK(bytes == 1 && received != 0, "receives with a kernel timestamp");
    CHECK(received >= before && received <= after,
          "stamped between the send and the read (" << received << " not in " << before << ".." << after << ")");
}

// #154: without an option PTP still runs, and the socket says which one is missing
void testSaysWhichSocketOptionsFailed() {
    std::cout << "A refused socket option is reported, and PTP still starts" << std::endl;
    Socket socket;
    Socket::Options options;
    options.port = TestSupport::rowPort(TestSupport::kPtpRow, AES67_PTP_TEST_EVENT_PORT + 5);
    options.bindAddress = "127.0.0.1";
    CHECK(socket.open(options) && socket.timestampFailure().empty() && socket.optionFailures().empty(),
          "nothing to report when every option is set (" << socket.optionFailures() << ")");
    {
        TestSupport::RefuseOption refuse(SOL_SOCKET, SO_TIMESTAMP_MONOTONIC);
        CHECK(socket.open(options), "opens without kernel receive times");
        CHECK(!socket.timestampFailure().empty(), "and says so");
        const uint8_t byte = 1;
        CHECK(socket.sendTo("127.0.0.1", options.port, &byte, 1), "sends to itself");
        uint8_t buffer[16];
        uint64_t ticks = 1;
        uint32_t source = 0;
        long bytes = 0;
        TestWait::waitUntil([&] { return (bytes = socket.receive(buffer, sizeof(buffer), ticks, source)) != 0; });
        CHECK(bytes == 1 && ticks == 0, "a packet comes in without a kernel time");
        TimeReceiver receiver(receiverConfig());
        CHECK(receiver.start(), "PTP starts without kernel receive times");
        receiver.stop();
    }
    {
        TestSupport::RefuseOption refuse(IPPROTO_IP, IP_MULTICAST_TTL);
        CHECK(socket.open(options), "opens without the TTL");
        CHECK(socket.optionFailures().find("IP_MULTICAST_TTL: ") == 0, "and names it (" << socket.optionFailures() << ")");
        CHECK(socket.timestampFailure().empty(), "the last open's failure is forgotten");
    }
}

// #48: both sockets mark their packets EF (46) unless ptp.json says otherwise
void testMarksPacketsWithDscp() {
    std::cout << "PTP packets carry DSCP EF, or the configured value" << std::endl;
    TimeReceiver standard(receiverConfig());
    CHECK(standard.start(), "the receiver should start");
    CHECK(standard.eventDscp() == 46 && standard.generalDscp() == 46,
          "both sockets mark EF (event " << standard.eventDscp() << ", general " << standard.generalDscp() << ")");
    standard.stop();

    TimeReceiver::Config config = receiverConfig();
    config.dscp = 10;
    TimeReceiver custom(config);
    CHECK(custom.start(), "the receiver should start");
    CHECK(custom.eventDscp() == 10 && custom.generalDscp() == 10,
          "both sockets use the configured value (event " << custom.eventDscp() << ", general " << custom.generalDscp() << ")");
    custom.stop();
}

// #122: with kernelSendTimes on, our own Delay_Req looped back from our own
// address in our domain gives t3, and the Delay_Resp is answered with it.
// Off (the default), or from another address or domain, t3 stays the time
// read before sendto()
struct LoopbackCase {
    const char* name;
    bool kernelSendTimes;
    uint8_t domain;           // of the looped-back Delay_Req
    bool fromSelf;            // from our own address
    bool stamped;             // carries a kernel stamp
    bool expectKernel;
};

void runLoopbackCase(const LoopbackCase& c) {
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const PortIdentity self{ClockIdentity{{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x02}}, 1};
    const uint32_t masterAddress = inet_addr("192.168.1.10");
    const uint32_t selfAddress = inet_addr("192.168.1.20");
    const uint32_t otherAddress = inet_addr("192.168.1.66");
    constexpr uint16_t kSequence = 7;

    TimeReceiver::Config config;
    config.kernelSendTimes = c.kernelSendTimes;
    TimeReceiver receiver(config);
    TimeReceiverTestAccess::follow(receiver, self, selfAddress, master, masterAddress);

    // The loopback's kernel stamp falls inside the sendto() window
    const uint64_t ticks = hostTimeNow();
    const uint64_t kernelNs = HostTimebase::current().ticksToNanos(ticks);
    const uint64_t beforeNs = kernelNs - 20000;
    TimeReceiverTestAccess::sent(receiver, kSequence, beforeNs, kernelNs + 20000);

    TimeReceiverTestAccess::receive(receiver, buildDelayReq(self, c.domain, kSequence, false), c.stamped ? ticks : 0,
                                    c.fromSelf ? selfAddress : otherAddress);
    const uint64_t expected = c.expectKernel ? kernelNs : beforeNs;
    CHECK(TimeReceiverTestAccess::pendingT3(receiver) == expected,
          c.name << ": t3 is the " << (c.expectKernel ? "kernel stamp" : "time before sendto()"));

    TimeReceiverTestAccess::receive(receiver, buildDelayResp(master, 0, kSequence, 0, Timestamp{100, 0}, self), 0,
                                    masterAddress);
    const auto& counters = TimeReceiverTestAccess::counters(receiver);
    CHECK(counters.delayResponses == 1, c.name << ": the Delay_Resp is answered");
    CHECK(counters.kernelSendTimes == (c.expectKernel ? 1u : 0u),
          c.name << ": " << (c.expectKernel ? "with" : "without") << " the kernel t3");
    CHECK(!TimeReceiverTestAccess::pendingT3(receiver), c.name << ": nothing is outstanding afterwards");
}

void testLoopedBackDelayReqGivesT3() {
    std::cout << "Our own looped-back Delay_Req gives t3 only when turned on" << std::endl;
    const LoopbackCase cases[] = {
        {"setting on", true, 0, true, true, true},
        {"setting off", false, 0, true, true, false},
        {"another domain", true, 1, true, true, false},
        {"another address", true, 0, false, true, false},
        {"no kernel stamp", true, 0, true, false, false},
    };
    for (const auto& c : cases) runLoopbackCase(c);
}

// #149: a Delay_Resp counts only from the address the master announces
// from. A host copying the master's identity, our port and the sequence
// number still can't answer for it. The servo never sees such a reply, so
// the path delay is left alone
void testDelayRespOnlyFromTheMastersAddress() {
    std::cout << "A Delay_Resp from another address is not used" << std::endl;
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const PortIdentity self{ClockIdentity{{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x02}}, 1};
    const uint32_t masterAddress = inet_addr("192.168.1.10");
    const uint32_t otherAddress = inet_addr("192.168.1.66");
    const auto bytes = buildDelayResp(master, 0, 7, 0, Timestamp{100, 0}, self);
    const auto resp = parse(bytes.data(), bytes.size());
    CHECK(resp.has_value(), "the Delay_Resp parses");
    if (!resp) return;
    using Check = TimeReceiver::DelayRespCheck;
    CHECK(TimeReceiver::checkDelayResp(*resp, masterAddress, master, masterAddress, self, 7) == Check::Answers,
          "from the master's address, for our port and sequence number: used");
    CHECK(TimeReceiver::checkDelayResp(*resp, otherAddress, master, masterAddress, self, 7) == Check::WrongAddress,
          "the same reply from another address: not used");
    CHECK(TimeReceiver::checkDelayResp(*resp, masterAddress, master, std::nullopt, self, 7) == Check::WrongAddress,
          "with no address known for the master: not used");
    CHECK(TimeReceiver::checkDelayResp(*resp, masterAddress, master, masterAddress, self, 8) == Check::NotOurs,
          "another sequence number: not ours");
}

// #149: the master's address is fixed when it is selected. An Announce with
// its identity from another address, which anyone can send, does not move
// it, so Delay_Resps from that address are still not used
void testForgedAnnounceDoesNotMoveTheMastersAddress() {
    std::cout << "An Announce copying the master's identity does not move its address" << std::endl;
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const PortIdentity other{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x03}}, 1};
    const PortIdentity self{ClockIdentity{{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x02}}, 1};
    const uint32_t masterAddress = inet_addr("192.168.1.10");
    const uint32_t forgerAddress = inet_addr("192.168.1.66");
    const uint32_t otherAddress = inet_addr("192.168.1.20");
    MasterAddresses addresses;
    addresses.onAnnounce(master, masterAddress);
    addresses.select(master);
    CHECK(addresses.selectedAddress() == masterAddress, "the master is held to the address it announced from");

    addresses.onAnnounce(master, forgerAddress);
    addresses.select(master);  // the same master again, as a forged Announce may cause
    CHECK(addresses.selectedAddress() == masterAddress, "an Announce with its identity from elsewhere changes nothing");
    const auto bytes = buildDelayResp(master, 0, 7, 0, Timestamp{100, 0}, self);
    const auto resp = parse(bytes.data(), bytes.size());
    CHECK(resp.has_value(), "the Delay_Resp parses");
    if (!resp) return;
    using Check = TimeReceiver::DelayRespCheck;
    CHECK(TimeReceiver::checkDelayResp(*resp, forgerAddress, master, addresses.selectedAddress(), self, 7) ==
              Check::WrongAddress,
          "a Delay_Resp from the forger's address is still not used");
    CHECK(TimeReceiver::checkDelayResp(*resp, masterAddress, master, addresses.selectedAddress(), self, 7) ==
              Check::Answers,
          "the master's own Delay_Resp is still used");

    addresses.onAnnounce(other, otherAddress);
    addresses.select(other);
    CHECK(addresses.selectedAddress() == otherAddress, "a new master is held to its own address");
    addresses.select(std::nullopt);
    CHECK(!addresses.selectedAddress(), "no master, no address");
}

// #313: a forger copies the selected master's identity into an Announce with
// a short announce interval. If BestMaster took it, the real master (once a
// second) would time out, and the forger's next two Announces would select
// the master again at the forger's address. MasterAddresses drops them, so
// the master stays selected at its own address. A master that really moves
// is dropped once silent at the old address, and selected again at the new one
struct AnnounceFeed {
    MasterAddresses addresses;
    BestMaster bestMaster;
    uint16_t sequence{0};

    // As TimeReceiver::onAnnounce and its tick do
    void announce(const PortIdentity& sender, uint32_t address, int8_t logInterval, double now) {
        AnnounceBody body;
        body.grandmasterIdentity = sender.clock;
        const auto bytes = buildAnnounce(sender, 0, sequence++, logInterval, body);
        const auto message = parse(bytes.data(), bytes.size());
        if (!message || !addresses.onAnnounce(sender, address)) return;
        const bool changed = bestMaster.onAnnounce(*message, now);
        addresses.forgetUntracked(bestMaster);
        if (changed) selectionChanged();
    }
    void tick(double now) {
        const bool changed = bestMaster.tick(now);
        addresses.forgetUntracked(bestMaster);
        if (changed) selectionChanged();
    }
    void selectionChanged() {
        const auto selected = bestMaster.selected();
        addresses.select(selected ? std::optional<PortIdentity>(selected->sender) : std::nullopt);
    }
    bool selects(const PortIdentity& master) const {
        const auto selected = bestMaster.selected();
        return selected && selected->sender == master;
    }
};

void testForgedAnnounceCannotReselectTheMaster() {
    std::cout << "A forged Announce cannot time the master out and pin it to the forger's address" << std::endl;
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const uint32_t masterAddress = inet_addr("192.168.1.10");
    const uint32_t forgerAddress = inet_addr("192.168.1.66");
    const uint32_t movedAddress = inet_addr("192.168.1.11");
    AnnounceFeed feed;
    feed.announce(master, masterAddress, 0, 0.0);
    feed.announce(master, masterAddress, 0, 1.0);
    CHECK(feed.selects(master) && feed.addresses.selectedAddress() == masterAddress,
          "the master is selected at its address");

    // One forged Announce at 1/8 s, then silence until the real master's
    // timeout under that interval (3 x 1/8 s) has passed, then two more
    feed.announce(master, forgerAddress, -3, 1.1);
    for (double t = 1.2; t < 1.9; t += 0.02) feed.tick(t);
    feed.announce(master, forgerAddress, -3, 1.9);
    feed.announce(master, forgerAddress, -3, 1.95);
    feed.tick(1.96);
    CHECK(feed.selects(master), "the master is still selected");
    CHECK(feed.addresses.selectedAddress() == masterAddress,
          "and still held to its own address, not the forger's");

    // The master moves: silent at the old address, announcing from the new one
    double t = 2.0;
    for (int step = 0; step < 400 && feed.selects(master); ++step) {
        t = 2.0 + step * 0.02;
        if (step % 50 == 0) feed.announce(master, movedAddress, 0, t);
        feed.tick(t);
    }
    CHECK(!feed.selects(master), "a master silent at its address is dropped");
    for (int i = 0; i < 3 && !feed.selects(master); ++i) {
        t += 1.0;
        feed.announce(master, movedAddress, 0, t);
        feed.tick(t);
    }
    CHECK(feed.selects(master) && feed.addresses.selectedAddress() == movedAddress,
          "and selected again at its new address");
}

// #329: Announces with many new identities must not grow MasterAddresses.
// It keeps only the masters BestMaster tracks, so it stays within
// maxForeignMasters, and the selected master keeps its pinned address
void testAnnounceFloodKeepsMasterAddressesBounded() {
    std::cout << "A flood of Announce identities cannot grow the master address table" << std::endl;
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const PortIdentity self{ClockIdentity{{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x02}}, 1};
    const uint32_t masterAddress = inet_addr("192.168.1.10");
    const uint32_t forgerAddress = inet_addr("192.168.1.66");
    AnnounceFeed feed;
    const std::size_t limit = BestMaster::Config{}.maxForeignMasters;
    feed.announce(master, masterAddress, 0, 0.0);
    feed.announce(master, masterAddress, 0, 1.0);
    CHECK(feed.selects(master) && feed.addresses.selectedAddress() == masterAddress,
          "the master is selected at its address");

    // 5000 identities, each worse than the master (higher clock identity)
    // and each sending one Announce, all within one second
    double t = 1.0;
    for (int i = 0; i < 5000; ++i) {
        t = 1.0 + i * 0.0001;
        const PortIdentity flooder{ClockIdentity{{0xEE, 0x00, 0x00, 0xFF, 0xFE, static_cast<uint8_t>(i >> 16),
                                                  static_cast<uint8_t>(i >> 8), static_cast<uint8_t>(i)}},
                                   1};
        feed.announce(flooder, forgerAddress, 0, t);
        if (feed.addresses.size() > limit) break;
    }
    CHECK(feed.addresses.size() <= limit, "the address table stays within maxForeignMasters");
    CHECK(feed.addresses.size() == feed.bestMaster.masterCount(), "and holds only the masters BestMaster tracks");
    CHECK(feed.selects(master) && feed.addresses.selectedAddress() == masterAddress,
          "the master is still selected at its own address");

    // The master keeps announcing; the flooders fall silent and are dropped
    for (int s = 2; s <= 8; ++s) {
        feed.announce(master, masterAddress, 0, s);
        feed.tick(s + 0.5);
    }
    CHECK(feed.addresses.size() == 1, "once the flooders are dropped only the master's address is left");
    feed.announce(master, forgerAddress, 0, 8.6);
    CHECK(feed.selects(master) && feed.addresses.selectedAddress() == masterAddress,
          "an Announce with the master's identity from elsewhere still does not move it");
    const auto bytes = buildDelayResp(master, 0, 7, 0, Timestamp{100, 0}, self);
    const auto resp = parse(bytes.data(), bytes.size());
    CHECK(resp.has_value(), "the Delay_Resp parses");
    if (!resp) return;
    using Check = TimeReceiver::DelayRespCheck;
    CHECK(TimeReceiver::checkDelayResp(*resp, masterAddress, master, feed.addresses.selectedAddress(), self, 7) ==
              Check::Answers,
          "the master's own Delay_Resp is used");
    CHECK(TimeReceiver::checkDelayResp(*resp, forgerAddress, master, feed.addresses.selectedAddress(), self, 7) ==
              Check::WrongAddress,
          "a Delay_Resp from the flooder's address is not");
}

// #139: masters, Syncs and Delay_Req exchanges fed straight into a receiver
// with no sockets or thread. Host times are synthetic; one-step Syncs at 8
// per second, each followed by an exchange. A master's time is
// epoch + host + offset; its Syncs and our Delay_Reqs take pathNs plus any
// queueing to arrive
struct SyncFeed {
    TimeReceiver receiver;
    PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    uint64_t hostNs{1000000000ULL};  // receive time of the next Sync
    uint16_t sequence{0};
    uint16_t delaySequence{0};
    static constexpr uint64_t kIntervalNs = 125000000;
    static constexpr uint64_t kEpochNs = 1790000000ULL * 1000000000ULL;

    explicit SyncFeed(const TimeReceiver::Config& config = {}) : receiver(config) {
        TimeReceiverTestAccess::begin(receiver, self, inet_addr("192.168.1.20"));
    }
    static PortIdentity sender(uint8_t byte) { return PortIdentity{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0, 0, byte}}, 1}; }
    static ClockIdentity grandmaster(uint8_t byte) { return ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0, 0xAA, byte}}; }
    static uint32_t addressOf(const PortIdentity& from) {
        return inet_addr("192.168.1.10") + (static_cast<uint32_t>(from.clock.bytes[7]) << 24);
    }
    static Timestamp timestampOf(uint64_t ns) { return Timestamp{ns / 1000000000ULL, static_cast<uint32_t>(ns % 1000000000ULL)}; }

    void announce(const PortIdentity& from, const ClockIdentity& gm, uint16_t stepsRemoved) {
        AnnounceBody body;
        body.grandmasterIdentity = gm;
        body.stepsRemoved = stepsRemoved;
        TimeReceiverTestAccess::receive(receiver, buildAnnounce(from, 0, sequence++, 0, body), 0, addressOf(from));
    }
    struct Path {
        uint64_t delayNs{0};
        uint64_t syncQueueNs{0};   // every Sync held this long on top
        uint64_t delayQueueNs{0};  // every Delay_Req held this long on top
        bool answers{true};        // the master answers Delay_Req
        int copies{1};             // how often the master sends each Sync, kRepeatNs apart
        int exchanges{1};          // after a Sync, kRepeatNs apart
        uint64_t exchangeEvery{1}; // only after every so many Syncs
        int8_t logDelayReqInterval{-3};  // how often the master says it wants a Delay_Req
    };
    static constexpr uint64_t kRepeatNs = 20000;
    // Syncs and exchanges for `seconds`
    void syncs(const PortIdentity& from, double seconds, int64_t offsetNs, const Path& path) {
        const uint64_t end = hostNs + static_cast<uint64_t>(seconds * 1e9);
        const uint64_t master = kEpochNs + static_cast<uint64_t>(offsetNs);
        for (; hostNs < end; hostNs += kIntervalNs) {
            uint64_t t2 = hostNs;
            for (int copy = 0; copy < path.copies; ++copy) {
                t2 = hostNs + static_cast<uint64_t>(copy) * kRepeatNs;
                const uint64_t t1 = master + t2 - path.delayNs - path.syncQueueNs;
                TimeReceiverTestAccess::receive(receiver, buildSync(from, 0, sequence++, -3, false, timestampOf(t1)),
                                                HostTimebase::current().nanosToTicks(t2), 0);
            }
            if (!path.answers || hostNs / kIntervalNs % path.exchangeEvery != 0) continue;
            for (int exchange = 0; exchange < path.exchanges; ++exchange) {
                // Sent as the Sync arrives; the master's time when it gets there
                const uint64_t t3 = t2 + static_cast<uint64_t>(exchange) * kRepeatNs;
                const uint64_t t4 = master + t3 + path.delayNs + path.delayQueueNs;
                TimeReceiverTestAccess::sent(receiver, delaySequence, t3, t3);
                TimeReceiverTestAccess::receive(
                    receiver, buildDelayResp(from, 0, delaySequence, path.logDelayReqInterval, timestampOf(t4), self), 0,
                    addressOf(from));
                ++delaySequence;
            }
        }
    }
    const Servo& servo() const { return TimeReceiverTestAccess::servo(receiver); }
    bool follows(const PortIdentity& s) const { return TimeReceiverTestAccess::master(receiver) == s; }
    // How far the servo's time is from a master's at the latest Sync
    double phaseErrorNs(int64_t offsetNs) const {
        const auto estimate = servo().estimate();
        if (!estimate) return 1e18;
        const uint64_t at = hostNs - kIntervalNs;
        return static_cast<double>(static_cast<int64_t>(estimate->masterAt(at) - (kEpochNs + at + static_cast<uint64_t>(offsetNs))));
    }
};

// A boundary clock keeps sending but now forwards another grandmaster, 200 us
// apart: too little for the servo to see as a step. BestMaster keys on the
// sender, so before #139 nothing reset and the new time was blended in. Two
// Announces in a row must name the new grandmaster: one is not enough
void testGrandmasterChangeBehindTheSameSender() {
    std::cout << "#139: a new grandmaster behind the same sender starts a new timeline" << std::endl;
    SyncFeed feed;
    const PortIdentity boundary = SyncFeed::sender(0x01);
    const SyncFeed::Path path{50000};
    feed.announce(boundary, SyncFeed::grandmaster(1), 1);
    feed.announce(boundary, SyncFeed::grandmaster(1), 1);
    CHECK(feed.follows(boundary), "the boundary clock is selected");
    feed.syncs(boundary, 12, 0, path);
    CHECK(feed.servo().state() == Servo::State::Locked, "locked to the first grandmaster");
    CHECK(std::fabs(feed.phaseErrorNs(0)) < 2000, "on its time (" << feed.phaseErrorNs(0) << " ns)");
    const uint32_t generation = feed.servo().generation();

    feed.announce(boundary, SyncFeed::grandmaster(2), 1);
    CHECK(feed.servo().generation() == generation, "one Announce naming another grandmaster changes nothing");
    feed.announce(boundary, SyncFeed::grandmaster(1), 1);
    feed.announce(boundary, SyncFeed::grandmaster(2), 1);
    CHECK(feed.servo().generation() == generation, "nor two that are not in a row");
    feed.announce(boundary, SyncFeed::grandmaster(2), 1);
    CHECK(feed.follows(boundary), "the same sender stays selected");
    CHECK(feed.servo().generation() == generation + 1 && feed.servo().state() == Servo::State::Acquiring,
          "two in a row start a new timeline (generation " << feed.servo().generation() << " after " << generation
                                                           << ")");
    feed.syncs(boundary, 12, 200000, path);
    CHECK(feed.servo().state() == Servo::State::Locked && feed.servo().generation() == generation + 1,
          "and it locks to the new grandmaster on it");
    CHECK(std::fabs(feed.phaseErrorNs(200000)) < 2000, "on its time (" << feed.phaseErrorNs(200000) << " ns)");
    feed.announce(boundary, SyncFeed::grandmaster(2), 1);
    feed.announce(boundary, SyncFeed::grandmaster(2), 1);
    CHECK(feed.servo().generation() == generation + 1, "the same grandmaster again changes nothing");
}

// The receiver's side of TimeCheck: which packets it gets, and when it starts afresh
struct CheckedFeed {
    SyncFeed feed;
    PortIdentity first = SyncFeed::sender(0x01);
    uint64_t asleepNs{0};

    explicit CheckedFeed(const TimeReceiver::Config& config = {}) : feed(config) {
        feed.announce(first, SyncFeed::grandmaster(1), 2);
        feed.announce(first, SyncFeed::grandmaster(1), 2);
    }
    // One pass of the thread after each Sync
    void syncs(const PortIdentity& from, double seconds, int64_t offsetNs, const SyncFeed::Path& path) {
        for (double t = 0; t < seconds; t += 0.125) {
            feed.syncs(from, 0.125, offsetNs, path);
            TimeReceiverTestAccess::checkTime(feed.receiver, feed.hostNs - SyncFeed::kIntervalNs, asleepNs);
        }
    }
    TimeReceiver::Status status() { return TimeReceiverTestAccess::published(feed.receiver); }
    bool isLocked() { return status().state == Servo::State::Locked; }
    bool isConfirmed() { return status().isTimeConfirmed; }
};

void testTheStatusSaysWhetherTheTimeIsConfirmed() {
    std::cout << "The status says whether the last packets confirm the servo's time" << std::endl;
    const SyncFeed::Path path{50000};
    CheckedFeed mac;
    mac.syncs(mac.first, 12, 0, path);
    CHECK(mac.isLocked() && !mac.isConfirmed() && !mac.status().largestErrorNs, "locked, and not confirmed yet");
    mac.syncs(mac.first, 10, 0, path);
    CHECK(mac.isConfirmed(), "confirmed");
    const double boundNs = mac.status().largestErrorNs.value_or(-1.0);
    CHECK(std::fabs(boundNs - 50000.0 - TimeCheck::kTimestampNoiseNs) < 2000.0,
          "the largest possible error is the path delay and some for the timestamps (" << boundNs << " ns)");

    // The master goes back by 200 us: the servo takes it for Syncs that wait,
    // and refuses the answers to its Delay_Reqs
    mac.syncs(mac.first, 0.5, -200000, path);
    CHECK(mac.isLocked() && std::fabs(mac.feed.phaseErrorNs(-200000)) > 100000 && !mac.isConfirmed(),
          "a step back: Locked, " << mac.feed.phaseErrorNs(-200000) << " ns off, and not confirmed");

    SyncFeed::Path silent = path;
    silent.answers = false;
    CheckedFeed unanswered;
    unanswered.syncs(unanswered.first, 60, 0, silent);
    CHECK(unanswered.isLocked() && !unanswered.isConfirmed(), "a master that never answers is never confirmed");
}

void testAnotherSenderIsConfirmedAgain() {
    std::cout << "The time through another sender has to be confirmed again" << std::endl;
    const SyncFeed::Path path{50000};
    const PortIdentity second = SyncFeed::sender(0x02);
    CheckedFeed mac;
    mac.syncs(mac.first, 30, 0, path);
    CHECK(mac.isConfirmed(), "confirmed through the first");
    const uint32_t generation = mac.feed.servo().generation();
    mac.feed.announce(second, SyncFeed::grandmaster(1), 1);
    mac.feed.announce(second, SyncFeed::grandmaster(1), 1);
    TimeReceiverTestAccess::checkTime(mac.feed.receiver, mac.feed.hostNs, 0);
    CHECK(TimeReceiverTestAccess::checkingPath(mac.feed.receiver) && mac.isLocked() && !mac.isConfirmed(),
          "not while the second is measured, though the line is kept");
    mac.syncs(second, 5, 0, path);
    CHECK(!TimeReceiverTestAccess::checkingPath(mac.feed.receiver) && mac.feed.servo().generation() == generation &&
              !mac.isConfirmed(),
          "nor at once after it");
    mac.syncs(second, 10, 0, path);
    CHECK(mac.isConfirmed(), "but once its packets fit");
}

void testASlowMasterIsJudgedOverMoreTime() {
    std::cout << "A master that wants few Delay_Reqs is judged over more time" << std::endl;
    SyncFeed::Path path{50000};
    path.exchangeEvery = 64;  // one every 8 s, as it says
    path.logDelayReqInterval = 3;
    CheckedFeed mac;
    mac.syncs(mac.first, 100, 0, path);
    CHECK(mac.isConfirmed(), "confirmed");
    path.delayQueueNs = 200000;
    mac.syncs(mac.first, 60, 0, path);
    CHECK(mac.isConfirmed(), "still, after 60 s in which each of its few answers was to a Delay_Req that waited");
}

void testNewSocketsEndTheConfirmation() {
    std::cout << "Once the sockets are opened again the time has to be confirmed again" << std::endl;
    ScriptedMaster master(ScriptedMaster::Settings{});
    TimeReceiver::Config config = receiverConfig();
    config.timeCheck = {30.0, 5e6, 0.5, 2.0};  // wide enough for a busy machine
    TimeReceiver receiver(config);
    const auto isConfirmed = [&] { return receiver.status().isTimeConfirmed; };
    CHECK(receiver.start(), "the receiver should start");
    CHECK(TestWait::waitUntil(isConfirmed, std::chrono::seconds(30)), "confirmed");

    master.setAnswerError(10000000);
    CHECK(receiver.reopen() && !isConfirmed(), "not on new sockets");
    const uint64_t answers = receiver.status().delayResponses;
    CHECK(TestWait::waitUntil([&] { return receiver.status().delayResponses >= answers + 16; }, kStateTimeout) &&
              receiver.status().state == Servo::State::Locked && !isConfirmed(),
          "nor by what came on the old ones, if nothing that comes now fits");
    master.setAnswerError(0);
    CHECK(TestWait::waitUntil(isConfirmed, std::chrono::seconds(20)), "but once it does");

    receiver.stop();
    CHECK(receiver.start() && !isConfirmed(), "nor when it starts afresh");
    receiver.stop();
}

void testSleepEndsTheConfirmation() {
    std::cout << "After the Mac has slept the time has to be confirmed again" << std::endl;
    const SyncFeed::Path path{50000};
    CheckedFeed mac;
    mac.asleepNs = 7200ULL * 1000000000ULL;  // before PTP started
    mac.syncs(mac.first, 30, 0, path);
    CHECK(mac.isConfirmed(), "confirmed");
    mac.asleepNs += OwnMaster::kShortestSleepNs / 2;
    TimeReceiverTestAccess::checkTime(mac.feed.receiver, mac.feed.hostNs, mac.asleepNs);
    CHECK(mac.isConfirmed(), "the two clocks that tell the sleep can differ a little");
    // No packet has come since, and the servo doesn't know yet
    mac.asleepNs += 600ULL * 1000000000ULL;
    TimeReceiverTestAccess::checkTime(mac.feed.receiver, mac.feed.hostNs, mac.asleepNs);
    CHECK(mac.isLocked() && !mac.isConfirmed(), "asleep for 10 minutes: not confirmed at the first look");
    CheckedFeed awake;
    awake.syncs(awake.first, 30, 0, path);
    TimeReceiverTestAccess::checkTime(awake.feed.receiver, awake.feed.hostNs, 0);
    CHECK(awake.isConfirmed(), "without a sleep that look changes nothing");
}

void testTheServoGetsTheSameWithTheCheck() {
    std::cout << "The servo in a receiver, which checks its time, does the same as a servo alone" << std::endl;
    const SyncFeed::Path path{50000, 20000, 30000};
    CheckedFeed checked;
    Servo alone{TimeReceiver::Config{}.servo};  // no receiver, so nothing checks it
    const uint32_t begun = checked.feed.servo().generation() - alone.generation();
    const HostTimebase timebase = HostTimebase::current();
    int differences = 0;
    int doubts = 0;
    for (int i = 0; i < 960; ++i) {
        const int64_t offsetNs = i < 320 ? 0 : i < 640 ? -200000 : 150000;
        const bool wasConfirmed = checked.isConfirmed();
        const uint64_t hostNs = checked.feed.hostNs;
        const uint64_t masterNs = SyncFeed::kEpochNs + static_cast<uint64_t>(offsetNs) + hostNs;
        checked.syncs(checked.first, 0.125, offsetNs, path);
        // The same Sync and exchange. The receiver gets the Sync's time in ticks
        alone.setSyncInterval(-3);
        alone.onSync(timebase.ticksToNanos(timebase.nanosToTicks(hostNs)), masterNs - path.delayNs - path.syncQueueNs, 0.0);
        alone.onDelay(hostNs, masterNs + path.delayNs + path.delayQueueNs, 0.0);
        doubts += wasConfirmed && !checked.isConfirmed();
        const auto a = checked.feed.servo().estimate();
        const auto b = alone.estimate();
        const bool isSameLine = a.has_value() == b.has_value() &&
                                (!a || (a->hostAnchorNs == b->hostAnchorNs && a->masterAnchorNs == b->masterAnchorNs &&
                                        a->rate == b->rate));
        differences += !isSameLine || checked.feed.servo().state() != alone.state() ||
                       checked.feed.servo().generation() != alone.generation() + begun ||
                       checked.feed.servo().pathDelayNs() != alone.pathDelayNs();
    }
    CHECK(doubts > 0, "the check has doubted the time on the way (" << doubts << " times)");
    CHECK(differences == 0, "the same line, state, timeline and path delay (" << differences << " differ)");
}

// Two boundary clocks forward the same grandmaster. When the selected one
// gives way to the other, the line is kept only if the other's Syncs and
// exchanges show, whatever their queueing, that its time is within the lock
// threshold of the line's and its path delay within it of the held one
struct SameGrandmasterCase {
    std::string name;
    SyncFeed::Path first;
    SyncFeed::Path second;
    int64_t offsetNs;  // the second's time less the first's
    bool keeps;
};

void runSameGrandmasterCase(const SameGrandmasterCase& c) {
    SyncFeed feed;
    const PortIdentity first = SyncFeed::sender(0x01), second = SyncFeed::sender(0x02);
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.syncs(first, 12, 0, c.first);
    CHECK(feed.servo().state() == Servo::State::Locked, c.name << ": locked via the first");
    CHECK(std::fabs(feed.servo().pathDelayNs() - static_cast<double>(c.first.delayNs)) < 1000,
          c.name << ": its path delay measured (" << feed.servo().pathDelayNs() << " ns)");
    const uint32_t generation = feed.servo().generation();

    // One step nearer the grandmaster: better, so selected
    feed.announce(second, SyncFeed::grandmaster(1), 1);
    feed.announce(second, SyncFeed::grandmaster(1), 1);
    CHECK(feed.follows(second), c.name << ": the second is selected");
    feed.syncs(second, 0.25, c.offsetNs, c.second);  // fewer than the check needs
    CHECK(feed.servo().generation() == generation && feed.servo().state() == Servo::State::Locked,
          c.name << ": nothing decided before " << TimeReceiver::kPathCheckSyncs << " Syncs and "
                 << TimeReceiver::kPathCheckDelays << " exchanges");
    feed.syncs(second, 3, c.offsetNs, c.second);
    if (c.keeps) {
        CHECK(feed.servo().generation() == generation && feed.servo().state() == Servo::State::Locked,
              c.name << ": the line is kept, still locked (generation " << feed.servo().generation() << ", state "
                     << int(feed.servo().state()) << ")");
        CHECK(std::fabs(feed.phaseErrorNs(c.offsetNs)) < 30000,
              c.name << ": and on the second's time (" << feed.phaseErrorNs(c.offsetNs) << " ns)");
    } else {
        CHECK(feed.servo().generation() == generation + 1 && feed.servo().state() == Servo::State::Acquiring,
              c.name << ": a new timeline (generation " << feed.servo().generation() << ")");
    }
}

void testSameGrandmasterByAnotherSender() {
    std::cout << "#139: another sender of the same grandmaster keeps the line only if it is close enough" << std::endl;
    const SameGrandmasterCase cases[] = {
        {"in phase, a 40 us shorter path", {60000}, {20000}, 0, true},
        {"in phase, a 30 us longer path", {40000}, {70000}, 0, true},
        {"300 us out of phase", {60000}, {20000}, 300000, false},
        // The Syncs alone land 50 us below the line: a phase error hidden by
        // a shorter path. The exchanges show the phase is 140 us off
        {"140 us behind on a 90 us shorter path", {95000}, {5000}, -140000, false},
        {"250 us behind on a 200 us shorter path", {300000}, {100000}, -250000, false},
        // Every Sync from the second held 250 us: the least queued lands
        // 50 us above the line, though its time is 300 us ahead. The
        // exchanges, which queueing only raises, show it
        {"300 us ahead, every Sync queued 250 us", {50000}, {50000, 250000}, 300000, false},
    };
    for (const auto& c : cases) {
        runSameGrandmasterCase(c);
        SameGrandmasterCase repeated = c;
        repeated.name += ", each Sync sent 4 times";
        repeated.first.copies = repeated.second.copies = 4;
        runSameGrandmasterCase(repeated);
    }

    // The second never answers Delay_Req: there is no judging the line
    SyncFeed feed;
    const PortIdentity first = SyncFeed::sender(0x01), second = SyncFeed::sender(0x02);
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.syncs(first, 12, 0, SyncFeed::Path{50000});
    const uint32_t generation = feed.servo().generation();
    feed.announce(second, SyncFeed::grandmaster(1), 1);
    feed.announce(second, SyncFeed::grandmaster(1), 1);
    SyncFeed::Path silent{50000};
    silent.answers = false;
    feed.syncs(second, 4, 0, silent);
    CHECK(feed.servo().generation() == generation, "no Delay_Resp: still waiting after 32 Syncs");
    feed.syncs(second, 5, 0, silent);
    CHECK(feed.servo().generation() == generation + 1,
          "and a new timeline after " << TimeReceiver::kPathCheckMaxSyncs << " (generation "
                                      << feed.servo().generation() << ")");
}

// #358: the check counted each repeat of a Sync. One Sync sent 4 times was
// enough for it, and 16 used up the 64 it waits for the exchanges
void testRepeatedSyncsCountOnceInThePathCheck() {
    std::cout << "#358: the check of another sender counts a Sync sent 4 times once" << std::endl;
    const PortIdentity first = SyncFeed::sender(0x01), second = SyncFeed::sender(0x02);
    SyncFeed::Path path{50000};
    path.copies = 4;
    const auto changeSender = [&](SyncFeed& feed) {
        feed.announce(first, SyncFeed::grandmaster(1), 2);
        feed.announce(first, SyncFeed::grandmaster(1), 2);
        feed.syncs(first, 12, 0, path);
        CHECK(feed.servo().state() == Servo::State::Locked, "locked via the first");
        feed.announce(second, SyncFeed::grandmaster(1), 1);
        feed.announce(second, SyncFeed::grandmaster(1), 1);
        CHECK(TimeReceiverTestAccess::checkingPath(feed.receiver), "the second sender is being checked");
        return feed.servo().generation();
    };
    constexpr double kOneSync = 0.125;  // seconds

    // The network holds the first Sync and its repeats. The exchanges come
    // faster than the Syncs, so the check waits for the Syncs alone
    SyncFeed fast;
    uint32_t generation = changeSender(fast);
    SyncFeed::Path onTime = path;
    onTime.exchanges = 4;
    SyncFeed::Path held = onTime;
    held.syncQueueNs = 250000;
    fast.syncs(second, kOneSync, 0, held);
    fast.syncs(second, 2 * kOneSync, 0, onTime);
    CHECK(TimeReceiverTestAccess::checkingPath(fast.receiver), "3 Syncs: still checking");
    fast.syncs(second, kOneSync, 0, onTime);
    CHECK(!TimeReceiverTestAccess::checkingPath(fast.receiver), "the fourth Sync decides");
    CHECK(fast.servo().generation() == generation && fast.servo().state() == Servo::State::Locked,
          "one held Sync does not lose the line (generation " << fast.servo().generation() << ")");

    // One exchange a second: the fourth comes within 32 Syncs
    SyncFeed slow;
    generation = changeSender(slow);
    SyncFeed::Path rare = path;
    rare.exchangeEvery = 8;
    slow.syncs(second, 32 * kOneSync, 0, rare);
    CHECK(!TimeReceiverTestAccess::checkingPath(slow.receiver), "the fourth exchange decides");
    CHECK(slow.servo().generation() == generation && slow.servo().state() == Servo::State::Locked,
          "the line is kept (generation " << slow.servo().generation() << ")");
}

// The decision itself, on the bounds the measurements give
void testKeptPathDelay() {
    std::cout << "#139: the line is kept only when the bounds allow it" << std::endl;
    constexpr double kT = 100000;
    // In phase, held 60 us, new path 20 us: Sync +40, exchange +80
    const auto kept = TimeReceiver::keptPathDelay(40000, 80000, 60000, kT);
    CHECK(kept && *kept == 20000, "kept, carrying the new path's 20 us");
    CHECK(TimeReceiver::keptPathDelay(0, 150000, 60000, kT) == 60000.0,
          "exchanges that bound the new path at 75 us: the held 60 us is carried");
    CHECK(!TimeReceiver::keptPathDelay(-50000, 80000, 60000, kT), "the time may be 110 us behind: reset");
    CHECK(!TimeReceiver::keptPathDelay(40000, 170000, 60000, kT), "the time may be 110 us ahead: reset");
    CHECK(!TimeReceiver::keptPathDelay(100000, 200000, 120000, kT),
          "in phase, but a held path delay of 120 us: the new one may be 0, so reset");
    CHECK(!TimeReceiver::keptPathDelay(80000, 40000, 60000, kT), "an exchange below a Sync is not genuine: reset");
    // The servo's time moves with the carried path delay. Held 100 us, the
    // new sender 90 us ahead on a 10 us path: Sync +180, exchange +200.
    // Carrying 10 us would leave the time 190 us behind the new sender
    CHECK(!TimeReceiver::keptPathDelay(180000, 200000, 100000, kT),
          "90 us ahead on a 10 us path, held 100 us: the time after the change is 190 us off, reset");
    CHECK(!TimeReceiver::keptPathDelay(200000, 200000, 100000, kT),
          "100 us ahead on a 0 us path, held 100 us: the time after the change is 200 us off, reset");
}

// The Sync timeout follows the interval the Syncs carry (1/8 s here), not
// the window's average, which a gap in the Syncs inflates. A behaviour check
// at the receiver level: the regression test for the servo's timeout is
// testSyncTimeoutUsesTheAdvertisedInterval in TestPtpServo
void testSyncTimeoutFromTheSyncs() {
    std::cout << "#139: the receiver times Syncs out by the interval they carry" << std::endl;
    SyncFeed feed;
    const PortIdentity master = SyncFeed::sender(0x01);
    feed.announce(master, SyncFeed::grandmaster(1), 0);
    feed.announce(master, SyncFeed::grandmaster(1), 0);
    feed.syncs(master, 10, 0, SyncFeed::Path{50000});
    CHECK(feed.servo().state() == Servo::State::Locked, "locked");
    TimeReceiverTestAccess::tick(feed.receiver, feed.hostNs + 1000000000ULL);
    CHECK(feed.servo().state() == Servo::State::Holdover, "the Syncs stop: holdover");
    feed.hostNs += 45000000000ULL;
    feed.syncs(master, 3, 0, SyncFeed::Path{50000});
    CHECK(feed.servo().state() == Servo::State::Locked, "they return: locked");
    TimeReceiverTestAccess::tick(feed.receiver, feed.hostNs - SyncFeed::kIntervalNs + 1500000000ULL);
    CHECK(feed.servo().state() == Servo::State::Holdover,
          "1.5 s without Syncs at 8 per second: holdover (state " << int(feed.servo().state()) << ")");
}

void testDelayReqRoute() {
    std::cout << "#139: hybrid mode falls back to multicast after unanswered unicast Delay_Req" << std::endl;
    constexpr uint64_t kSecond = 1000000000ULL;
    DelayReqRoute route(4, 4 * kSecond);
    CHECK(!route.unanswered(1 * kSecond, 2 * kSecond) && !route.unanswered(2 * kSecond, 3 * kSecond) &&
              !route.unanswered(3 * kSecond, 4 * kSecond),
          "three unanswered: still unicast");
    route.answered();
    CHECK(!route.unanswered(10 * kSecond, 11 * kSecond) && !route.unanswered(11 * kSecond, 12 * kSecond) &&
              !route.unanswered(12 * kSecond, 13 * kSecond) && !route.fallenBack(),
          "an answer starts the count again");
    CHECK(route.unanswered(13 * kSecond, 14 * kSecond) && route.fallenBack(),
          "the fourth in a row, 4 s after the first: multicast");
    CHECK(!route.unanswered(14 * kSecond, 15 * kSecond) && route.fallenBack(), "reported once, and it stays");
    route.answered();
    CHECK(route.fallenBack(), "a multicast answer does not bring unicast back");
    route.reset();
    CHECK(!route.fallenBack(), "a new master: unicast again");

    // A fast Delay_Req rate (1/128 s) with answers that come too late for
    // each next request: many in a row, but not for long
    DelayReqRoute fast(4, 4 * kSecond);
    for (uint64_t i = 0; i < 100; ++i) fast.unanswered(i * kSecond / 128, (i + 1) * kSecond / 128);
    CHECK(!fast.fallenBack(), "100 in under a second: still unicast");

    DelayReqRoute never(0, 0);
    for (uint64_t i = 0; i < 100; ++i) never.unanswered(i * kSecond, (i + 1) * kSecond);
    CHECK(!never.fallenBack(), "a limit of 0 never falls back");

    // #406: the fallback line gives the send error, but not one from before an answer
    DelayReqRoute mixed(4, 4 * kSecond);
    mixed.unanswered(1 * kSecond, 1 * kSecond, EHOSTUNREACH);
    for (uint64_t i = 2; i < 5; ++i) mixed.unanswered(i * kSecond, (i + 1) * kSecond);
    CHECK(mixed.fallenBack() && mixed.sendError() == EHOSTUNREACH, "one not sent, three unanswered: the error is kept");
    DelayReqRoute answeredSince(4, 4 * kSecond);
    answeredSince.unanswered(1 * kSecond, 1 * kSecond, EHOSTUNREACH);
    answeredSince.answered();
    for (uint64_t i = 2; i < 6; ++i) answeredSince.unanswered(i * kSecond, (i + 1) * kSecond);
    CHECK(answeredSince.fallenBack() && answeredSince.sendError() == 0, "an answer since: no error");
}

// After the interface changes the master may be at another address: its
// next Announce pins the new one, and only that one counts from then on
void testForgottenAddressIsPinnedAgain() {
    std::cout << "#139: after the interface changes, the master's next Announce pins its address" << std::endl;
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const uint32_t oldAddress = inet_addr("192.168.1.10");
    const uint32_t newAddress = inet_addr("10.0.0.10");
    MasterAddresses addresses;
    addresses.onAnnounce(master, oldAddress);
    addresses.select(master);
    addresses.forgetAddresses();
    CHECK(!addresses.selectedAddress(), "no address until it announces again");
    CHECK(addresses.onAnnounce(master, newAddress) && addresses.selectedAddress() == newAddress,
          "its next Announce pins the new address");
    CHECK(!addresses.onAnnounce(master, oldAddress) && addresses.selectedAddress() == newAddress,
          "and one from elsewhere is dropped again");
}

// The master's unicast Delay_Resp goes elsewhere (another PTP stack on the
// same port takes it): after 4 unanswered the receiver asks by multicast
void testHybridModeFallsBackToMulticast() {
    std::cout << "#139: hybrid mode with unicast Delay_Req never answered: multicast, and the delay is measured"
              << std::endl;
    ScriptedMaster::Settings s;
    s.answerUnicast = false;
    ScriptedMaster master(s);
    TimeReceiver receiver(receiverConfig(true));
    CHECK(receiver.start(), "the receiver should start");
    TimeReceiver::Status status;
    CHECK(TestWait::waitUntil(
              [&] {
                  status = receiver.status();
                  return status.delayResponses > 0;
              },
              std::chrono::seconds(30)),
          "Delay_Resps come back");
    CHECK(status.multicastFallback, "having fallen back to multicast");
    CHECK(status.pathDelayReport.state == PathDelayMonitor::State::Measured ||
              status.pathDelayReport.state == PathDelayMonitor::State::Waiting,
          "without reporting a master that does not answer (state " << int(status.pathDelayReport.state) << ")");
    CHECK(master.unicastDelayRequests() >= 4 && master.multicastDelayRequests() > 0,
          "after unicast ones went unanswered (unicast " << master.unicastDelayRequests() << ", multicast "
                                                         << master.multicastDelayRequests() << ")");
    // #406: the master may be reachable by unicast from the interface as it is now
    const auto unicastBefore = master.unicastDelayRequests();
    CHECK(receiver.reopen() && !receiver.status().multicastFallback, "opening the sockets again ends the fallback");
    CHECK(TestWait::waitUntil([&] { return master.unicastDelayRequests() > unicastBefore; }, std::chrono::seconds(30)),
          "and unicast is tried again");
    receiver.stop();
}

// The interface changes (a new address, a link flap): only the sockets are
// opened again. The servo holds over and keeps its timeline
void testReopenKeepsLock() {
    std::cout << "#139: opening the sockets again keeps the servo, its lock and its timeline" << std::endl;
    ScriptedMaster master(ScriptedMaster::Settings{});
    TimeReceiver receiver(receiverConfig());
    CHECK(receiver.start(), "the receiver should start");
    const Result before = waitForLock(receiver, master, 20);
    CHECK(before.locked, "locks");
    CHECK(receiver.reopen(), "opens its sockets again");
    const TimeReceiver::Status at = receiver.status();
    CHECK(at.state != Servo::State::Acquiring && at.generation == before.status.generation && at.estimate,
          "holding the line meanwhile (state " << int(at.state) << ", generation " << at.generation << ")");
    CHECK(at.pathDelayReport.state == PathDelayMonitor::State::Measured, "and the path delay state");
    const uint64_t syncs = at.syncs;
    CHECK(TestWait::waitUntil([&] { return receiver.status().syncs > syncs + 16; }, kStateTimeout),
          "hears the master on the new sockets");
    const Result after = waitForLock(receiver, master, 20);
    CHECK(after.locked && after.status.generation == before.status.generation,
          "locked on the same timeline (generation " << after.status.generation << ")");
    CHECK(std::fabs(after.phaseErrorNs) < kPhaseLimitNs, "in phase (" << after.phaseErrorNs << " ns)");
    receiver.stop();
}

using DelayState = PathDelayMonitor::State;

bool reaches(const TimeReceiver& receiver, DelayState state, TimeReceiver::Status& status) {
    return TestWait::waitUntil(
        [&] {
            status = receiver.status();
            return status.pathDelayReport.state == state;
        },
        std::chrono::seconds(40));
}

// #173: the master sends Syncs but answers no Delay_Req
void testReportsAMasterThatNeverAnswers() {
    std::cout << "#173: a master that never answers Delay_Req is reported" << std::endl;
    ScriptedMaster::Settings s;
    s.answerMulticast = false;
    ScriptedMaster master(s);
    TimeReceiver receiver(receiverConfig());
    CHECK(receiver.start(), "the receiver should start");
    TimeReceiver::Status status;
    CHECK(reaches(receiver, DelayState::NeverAnswered, status),
          "never answered (state " << int(status.pathDelayReport.state) << ")");
    CHECK(status.pathDelayReport.requests >= 4 && !status.pathDelayReport.lastAnswerNs,
          "after " << status.pathDelayReport.requests << " Delay_Req");
    CHECK(status.pathDelayNs == 0.0, "with no path delay in use");
    receiver.stop();
}

// #173: it answers, stops, and answers again; then the Syncs stop as well
void testReportsAMasterThatStopsAnswering() {
    std::cout << "#173: a master that stops answering Delay_Req is reported, and so is its return" << std::endl;
    ScriptedMaster master(ScriptedMaster::Settings{});
    TimeReceiver receiver(receiverConfig());
    CHECK(receiver.start(), "the receiver should start");
    TimeReceiver::Status status;
    CHECK(reaches(receiver, DelayState::Measured, status), "measured first");
    master.setAnswering(false);
    CHECK(reaches(receiver, DelayState::NotAnswering, status),
          "stopped (state " << int(status.pathDelayReport.state) << ")");
    CHECK(status.pathDelayReport.lastAnswerNs && status.pathDelayNs > 0.0, "the last path delay stays in use");
    master.setAnswering(true);
    CHECK(reaches(receiver, DelayState::Measured, status), "measured again");

    master.stopSyncs();
    master.setAnswering(false);
    const uint64_t requests = receiver.status().pathDelayReport.requests;
    std::this_thread::sleep_for(std::chrono::seconds(7));
    status = receiver.status();
    CHECK(status.pathDelayReport.requests > requests && status.pathDelayReport.state == DelayState::Measured,
          "no Syncs either: not reported as a master that stopped answering (state "
              << int(status.pathDelayReport.state) << ")");
    receiver.stop();
}

// #173: refused answers are counted by reason; other receivers' are not
void testCountsRefusedDelayResps() {
    std::cout << "#173: refused Delay_Resps are counted by reason" << std::endl;
    using Refusal = PathDelayMonitor::Refusal;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity other{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x03}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const PortIdentity masterPort2{master.clock, 2};
    const uint32_t masterAddress = inet_addr("192.168.1.10");
    const uint32_t otherAddress = inet_addr("192.168.1.66");
    TimeReceiver receiver(TimeReceiver::Config{});
    TimeReceiverTestAccess::follow(receiver, self, inet_addr("192.168.1.20"), master, masterAddress);
    TimeReceiverTestAccess::sent(receiver, 7, 1000, 2000);
    const auto answer = [&](const PortIdentity& from, uint16_t sequence, const PortIdentity& to, uint32_t address) {
        TimeReceiverTestAccess::receive(receiver, buildDelayResp(from, 0, sequence, 0, Timestamp{100, 0}, to), 0,
                                        address);
    };
    answer(master, 7, other, masterAddress);  // to another receiver: not ours, not counted
    answer(master, 7, self, otherAddress);
    for (int i = 0; i < 2; ++i) answer(master, 6, self, masterAddress);
    for (int i = 0; i < 3; ++i) answer(masterPort2, 7, self, masterAddress);
    const auto& refused = TimeReceiverTestAccess::pathDelayReport(receiver).refused;
    const auto count = [&refused](Refusal r) { return refused[static_cast<std::size_t>(r)]; };
    CHECK(count(Refusal::WrongAddress) == 1, "1 from another address (" << count(Refusal::WrongAddress) << ")");
    CHECK(count(Refusal::WrongSequence) == 2, "2 to another request (" << count(Refusal::WrongSequence) << ")");
    CHECK(count(Refusal::OtherPort) == 3, "3 from another port (" << count(Refusal::OtherPort) << ")");
    CHECK(count(Refusal::ImplausibleDelay) == 0, "none the servo refused");
    CHECK(TimeReceiverTestAccess::counters(receiver).delayResponses == 0 &&
              TimeReceiverTestAccess::pendingT3(receiver).has_value(),
          "and the request still waits for its answer");
}

// #173: what is known about one master says nothing about the next
void testPathDelayReportStartsAgain() {
    std::cout << "#173: the path delay report starts again for another master or grandmaster" << std::endl;
    SyncFeed feed;
    const PortIdentity first = SyncFeed::sender(0x01), second = SyncFeed::sender(0x02);
    const SyncFeed::Path path{50000};
    const auto state = [&feed] { return TimeReceiverTestAccess::pathDelayReport(feed.receiver).state; };
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.syncs(first, 12, 0, path);
    CHECK(state() == DelayState::Measured, "measured (state " << int(state()) << ")");

    feed.announce(first, SyncFeed::grandmaster(2), 2);
    feed.announce(first, SyncFeed::grandmaster(2), 2);
    CHECK(state() == DelayState::Waiting, "another grandmaster: waiting (state " << int(state()) << ")");
    TimeReceiverTestAccess::forgetLastChange(feed.receiver);
    feed.syncs(first, 12, 0, path);
    CHECK(state() == DelayState::Measured, "then measured");

    feed.announce(second, SyncFeed::grandmaster(2), 1);
    feed.announce(second, SyncFeed::grandmaster(2), 1);
    CHECK(feed.follows(second) && state() == DelayState::Waiting, "another sender: waiting (state " << int(state()) << ")");
    TimeReceiverTestAccess::forgetLastChange(feed.receiver);
    feed.syncs(second, 0.25, 0, path);
    CHECK(state() == DelayState::Waiting, "answers that only judge the line are not a measurement yet");
    feed.syncs(second, 4, 0, path);
    CHECK(state() == DelayState::Measured, "measured once the servo takes them (state " << int(state()) << ")");
}

constexpr uint64_t kOneSecond = 1000000000ULL;

// #173: an answer the servo refuses is counted, and one changes nothing
void testCountsAnImplausibleDelayResp() {
    std::cout << "#173: a Delay_Resp with an impossible delay is counted as refused" << std::endl;
    SyncFeed feed;
    const PortIdentity master = SyncFeed::sender(0x01);
    feed.announce(master, SyncFeed::grandmaster(1), 1);
    feed.announce(master, SyncFeed::grandmaster(1), 1);
    feed.syncs(master, 12, 0, SyncFeed::Path{50000});
    const auto& report = TimeReceiverTestAccess::pathDelayReport(feed.receiver);
    CHECK(report.state == DelayState::Measured, "measured first");
    const uint64_t t3 = feed.hostNs;
    TimeReceiverTestAccess::sent(feed.receiver, feed.delaySequence, t3, t3);
    // Received a millisecond before it was sent
    const uint64_t t4 = SyncFeed::kEpochNs + t3 - 1000000;
    TimeReceiverTestAccess::receive(
        feed.receiver, buildDelayResp(master, 0, feed.delaySequence, -3, SyncFeed::timestampOf(t4), feed.self), 0,
        SyncFeed::addressOf(master));
    CHECK(report.refused[static_cast<std::size_t>(PathDelayMonitor::Refusal::ImplausibleDelay)] == 1, "counted");
    CHECK(report.state == DelayState::Measured, "one changes nothing");
}

// #173: while the line is checked against another sender, silence is not reported
void testSilenceDuringThePathCheck() {
    std::cout << "#173: silence while another sender is checked is reported only afterwards" << std::endl;
    SyncFeed feed;
    const PortIdentity first = SyncFeed::sender(0x01), second = SyncFeed::sender(0x02);
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.announce(first, SyncFeed::grandmaster(1), 2);
    feed.syncs(first, 12, 0, SyncFeed::Path{50000});
    feed.announce(second, SyncFeed::grandmaster(1), 1);
    feed.announce(second, SyncFeed::grandmaster(1), 1);
    CHECK(TimeReceiverTestAccess::checkingPath(feed.receiver), "the second sender is being checked");
    uint64_t now = hostNanos() + 10 * kOneSecond;
    const auto silent = [&](int count) {
        for (int i = 0; i < count; ++i, now += kOneSecond) {
            TimeReceiverTestAccess::unanswered(feed.receiver, now, now + kOneSecond);
        }
    };
    const auto& report = TimeReceiverTestAccess::pathDelayReport(feed.receiver);
    silent(10);
    CHECK(report.state == DelayState::Waiting, "nothing reported meanwhile (state " << int(report.state) << ")");
    SyncFeed::Path unanswered{50000};
    unanswered.answers = false;
    feed.syncs(second, 10, 0, unanswered);
    CHECK(!TimeReceiverTestAccess::checkingPath(feed.receiver), "the check gives up without answers");
    silent(5);
    CHECK(report.state == DelayState::NeverAnswered, "then it is reported (state " << int(report.state) << ")");
}

// #173: after the fallback the multicast requests get a count of their own
void testFallbackStartsTheCountAgain() {
    std::cout << "#173: falling back to multicast starts the count of unanswered requests again" << std::endl;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    TimeReceiver::Config config;
    config.unicastDelayRequests = true;
    TimeReceiver receiver(config);
    TimeReceiverTestAccess::follow(receiver, self, inet_addr("192.168.1.20"), master, inet_addr("192.168.1.10"));
    const auto& report = TimeReceiverTestAccess::pathDelayReport(receiver);
    uint64_t now = 100 * kOneSecond;
    for (int i = 0; i < 4; ++i, now += kOneSecond) {
        TimeReceiverTestAccess::unanswered(receiver, now, now + kOneSecond, true);
    }
    CHECK(TimeReceiverTestAccess::fallenBack(receiver) && report.state == DelayState::Waiting,
          "four unicast ones unanswered: multicast, and no line yet (state " << int(report.state) << ")");
    for (int i = 0; i < 3; ++i, now += kOneSecond) TimeReceiverTestAccess::unanswered(receiver, now, now + kOneSecond);
    CHECK(report.state == DelayState::Waiting, "nor after three multicast ones");
    TimeReceiverTestAccess::unanswered(receiver, now, now + kOneSecond);
    CHECK(report.state == DelayState::NeverAnswered, "the fourth: never answered");
}

// #173: sendto() keeps failing (here, the socket is not open)
void testReportsDelayReqsThatCannotBeSent() {
    std::cout << "#173: Delay_Reqs that cannot be sent are reported" << std::endl;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    TimeReceiver receiver(TimeReceiver::Config{});
    TimeReceiverTestAccess::follow(receiver, self, inet_addr("192.168.1.20"), master, inet_addr("192.168.1.10"));
    const auto& report = TimeReceiverTestAccess::pathDelayReport(receiver);
    for (uint64_t i = 0; i < 4; ++i) TimeReceiverTestAccess::sendDelayReq(receiver, (100 + i) * kOneSecond);
    CHECK(report.state == DelayState::Waiting, "not yet after 3 s");
    TimeReceiverTestAccess::sendDelayReq(receiver, 104 * kOneSecond);
    CHECK(report.state == DelayState::CannotSend && report.sendError == EBADF,
          "reported with the error (state " << int(report.state) << ", error " << report.sendError << ")");
    CHECK(TimeReceiverTestAccess::counters(receiver).delayRequests == 0 && report.requests == 0, "none counted as sent");
}

// #351: the unicast sends fail, as with no route to the master, and the
// multicast ones work. A real socket on lo0 refuses this address, as it is
// not allowed to broadcast
void testUnsentUnicastFallsBackToMulticast() {
    std::cout << "#351: hybrid mode falls back to multicast when unicast Delay_Req cannot be sent" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const PortIdentity other{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x03}}, 1};
    const uint32_t loopback = inet_addr("127.0.0.1");
    TimeReceiver receiver(receiverConfig(true));
    if (!Access::open(receiver, 100 * kOneSecond)) {
        CHECK(false, "opens its sockets");
        return;
    }
    Access::begin(receiver, self, loopback);
    Access::follow(receiver, self, loopback, master, INADDR_BROADCAST);
    const auto& counters = Access::counters(receiver);
    const auto& report = Access::pathDelayReport(receiver);

    for (uint64_t i = 0; i < 4; ++i) Access::sendDelayReq(receiver, (100 + i) * kOneSecond);
    CHECK(counters.delayRequests == 0, "the unicast ones cannot be sent (" << counters.delayRequests << " sent)");
    CHECK(!Access::fallenBack(receiver), "four in 3 s: still unicast");
    Access::sendDelayReq(receiver, 104 * kOneSecond);
    CHECK(Access::fallenBack(receiver), "4 s after the first: multicast");
    CHECK(report.state == DelayState::CannotSend && report.sendError != 0,
          "and the log says why (state " << int(report.state) << ", error " << report.sendError << ")");
    Access::sendDelayReq(receiver, 105 * kOneSecond);
    CHECK(counters.delayRequests == 1, "the next one is sent (" << counters.delayRequests << " sent)");

    AnnounceBody body;
    body.grandmasterIdentity = other.clock;
    for (uint16_t i = 0; i < 2; ++i) Access::receive(receiver, buildAnnounce(other, 0, i, 0, body), 0, loopback);
    CHECK(Access::master(receiver) == other && !Access::fallenBack(receiver), "a new master: unicast again");
}

// #406: some unicast requests go unanswered and some cannot be sent (here,
// the socket is not open), and then the multicast ones cannot be sent either
void testMixOfUnansweredAndUnsent() {
    std::cout << "#406: hybrid mode with some Delay_Req unanswered and some not sent" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    TimeReceiver::Config config;
    config.unicastDelayRequests = true;
    {
        TimeReceiver receiver(config);
        Access::follow(receiver, self, inet_addr("192.168.1.20"), master, inet_addr("192.168.1.10"));
        const auto& report = Access::pathDelayReport(receiver);
        for (uint64_t i = 100; i < 103; ++i) {
            Access::unanswered(receiver, i * kOneSecond, (i + 1) * kOneSecond, true);
        }
        Access::sendDelayReq(receiver, 103 * kOneSecond);
        CHECK(!Access::fallenBack(receiver), "three unanswered and one not sent in 3 s: still unicast");
        Access::sendDelayReq(receiver, 104 * kOneSecond);
        CHECK(Access::fallenBack(receiver), "a second one not sent, 4 s after the first: multicast");
        CHECK(report.state == DelayState::Waiting,
              "without reporting a master that does not answer (state " << int(report.state) << ")");
        CHECK(Access::fallbackSendError(receiver) == EBADF, "the send error is kept for the log");

        for (uint64_t i = 105; i < 109; ++i) Access::sendDelayReq(receiver, i * kOneSecond);
        CHECK(report.state == DelayState::Waiting, "four multicast ones not sent in 3 s: not reported yet");
        Access::sendDelayReq(receiver, 109 * kOneSecond);
        CHECK(report.state == DelayState::CannotSend && report.sendError == EBADF && report.runLength == 5 &&
                  report.runMatches == 5,
              "4 s after the first: reported, counting only the multicast ones (state "
                  << int(report.state) << ", " << report.runMatches << " of " << report.runLength << ")");
        CHECK(Access::fallenBack(receiver), "and it stays with multicast");
    }
    {
        TimeReceiver receiver(config);
        Access::follow(receiver, self, inet_addr("192.168.1.20"), master, inet_addr("192.168.1.10"));
        for (uint64_t i = 100; i < 102; ++i) Access::sendDelayReq(receiver, i * kOneSecond);
        for (uint64_t i = 102; i < 104; ++i) {
            Access::unanswered(receiver, i * kOneSecond, (i + 1) * kOneSecond, true);
        }
        CHECK(Access::fallenBack(receiver), "two not sent, then two unanswered: multicast");
        CHECK(Access::fallbackSendError(receiver) == EBADF, "with the send error, though the last one was sent");
        CHECK(Access::pathDelayReport(receiver).state == DelayState::Waiting, "and nothing else reported");
    }
}

// #197: PTP goes quiet, as when a switch stops forwarding the group. The
// receiver joins it again and keeps its line for the master's return
void testRejoinsAfterASilence() {
    std::cout << "#197: the master goes quiet: one rejoin, and the same timeline when it returns" << std::endl;
    ScriptedMaster::Settings s;
    auto master = std::make_unique<ScriptedMaster>(s);
    TimeReceiver::Config config = receiverConfig();
    config.rejoinAfterSeconds = 3.0;    // a loaded machine can hold the master up for a second
    config.rejoinEverySeconds = 300.0;  // one at most in this test
    config.rejoinGapSeconds = 0.2;
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    const Result before = waitForLock(receiver, *master, 20);
    CHECK(before.locked, "locks");
    CHECK(before.status.rejoins == 0, "no rejoin while PTP flows (" << before.status.rejoins << ")");
    master->stop();
    CHECK(TestWait::waitUntil([&] { return receiver.status().rejoins == 1; }, kStateTimeout), "one rejoin");
    const TimeReceiver::Status quiet = receiver.status();
    CHECK(quiet.state == Servo::State::Holdover && quiet.generation == before.status.generation,
          "the servo holds its line (state " << int(quiet.state) << ")");
    master = std::make_unique<ScriptedMaster>(s);
    const Result after = waitForLock(receiver, *master, 20);
    CHECK(after.locked && after.status.generation == before.status.generation,
          "hears the master and goes on with the same timeline (generation " << after.status.generation << ")");
    CHECK(after.status.rejoins == 1, "still one rejoin (" << after.status.rejoins << ")");
    receiver.stop();
}

// #197: our own packets come back by multicast loopback whatever the switch does
void testOurOwnPacketsDoNotHideASilence() {
    std::cout << "#197: the receiver's own looped-back Delay_Req does not count as PTP" << std::endl;
    TimeReceiver::Config config = receiverConfig();
    config.rejoinAfterSeconds = 1.0;
    config.rejoinEverySeconds = 300.0;
    config.rejoinGapSeconds = 0.2;
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    Socket sender;
    CHECK(sender.open(Socket::Options{0, "", "", if_nametoindex("lo0"), 0}), "opens a socket to send from");
    uint16_t sequence = 0;
    const bool rejoined = TestWait::waitUntil(
        [&] {
            const auto request = buildDelayReq(receiver.identity(), 0, sequence++, false);
            sender.sendTo(kGroup, config.eventPort, request.data(), request.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return receiver.status().rejoins == 1;
        },
        kStateTimeout);
    CHECK(rejoined, "a rejoin, although they come 50 times a second");
    receiver.stop();
}

void testWhatCountsAsHeard() {
    std::cout << "#197: what counts as PTP from the network" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity other{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x03}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const uint32_t here = inet_addr("192.168.1.20");
    const uint32_t elsewhere = inet_addr("192.168.1.10");
    TimeReceiver receiver(TimeReceiver::Config{});
    Access::begin(receiver, self, here);
    const std::vector<uint8_t> junk{1, 2, 3};

    CHECK(!Access::hears(receiver, buildDelayReq(self, 0, 1, false), here), "not our own Delay_Req");
    CHECK(!Access::hears(receiver, buildDelayReq(other, 0, 1, false), here), "nor another program's on this Mac");
    CHECK(!Access::hears(receiver, junk, here), "nor what else this Mac sends");
    CHECK(Access::hears(receiver, buildSync(master, 0, 1, 0, true, Timestamp{}), here), "a master on this Mac does");
    CHECK(Access::hears(receiver, buildSync(master, 0, 1, 0, true, Timestamp{}), elsewhere), "a master's Sync does");
    CHECK(Access::hears(receiver, buildSync(master, 5, 1, 0, true, Timestamp{}), elsewhere), "in any domain");
    CHECK(Access::hears(receiver, buildDelayReq(other, 0, 1, false), elsewhere), "another receiver's Delay_Req does");
    CHECK(Access::hears(receiver, junk, elsewhere), "and so does junk from the network");

    const auto answer = buildDelayResp(master, 0, 1, 0, Timestamp{100, 0}, self);
    CHECK(Access::hears(receiver, answer, elsewhere), "the answer to a multicast Delay_Req does");
    Access::setLastRequestUnicast(receiver, true);
    CHECK(!Access::hears(receiver, answer, elsewhere), "the answer to a unicast one does not");
    CHECK(Access::hears(receiver, buildDelayResp(master, 0, 1, 0, Timestamp{100, 0}, other), elsewhere),
          "another receiver's answer does");
}

// #197: with real sockets on lo0 in simulated time, as the receive thread runs it
void testLeavesThenJoins() {
    std::cout << "#197: both sockets leave, wait, and join; a failure is tried again" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver receiver(receiverConfig());  // the default 10 s, 30 s and 1 s
    const uint64_t start = 1000 * kOneSecond;
    const auto at = [&](double seconds) {
        Access::rejoinAfterSilence(receiver, start + static_cast<uint64_t>(seconds * 1e9));
    };
    const auto rejoins = [&] { return Access::counters(receiver).rejoins; };
    if (!Access::open(receiver, start)) {
        CHECK(false, "opens its sockets");
        return;
    }
    Socket& event = Access::event(receiver);
    Socket& general = Access::general(receiver);
    Socket sender;
    CHECK(sender.open(Socket::Options{0, "", "", if_nametoindex("lo0"), 0}), "opens a socket to send from");
    const auto arrives = [&](Socket& socket, uint16_t port, std::chrono::milliseconds timeout) {
        const uint8_t byte = 1;
        sender.sendTo(kGroup, port, &byte, 1);
        uint8_t buffer[16];
        uint64_t ticks = 0;
        uint32_t source = 0;
        return TestWait::waitUntil([&] { return socket.receive(buffer, sizeof(buffer), ticks, source) > 0; }, timeout);
    };
    const auto bothHear = [&] {
        return arrives(event, testEventPort(), kStateTimeout) && arrives(general, testGeneralPort(), kStateTimeout);
    };
    const std::chrono::milliseconds quiet{200};

    CHECK(event.inGroup() && general.inGroup() && bothHear(), "both start in the group");
    at(9.9);
    CHECK(event.inGroup() && general.inGroup(), "and stay for 10 s");
    at(10);
    CHECK(!event.inGroup() && !general.inGroup(), "then both leave");
    CHECK(!arrives(event, testEventPort(), quiet) && !arrives(general, testGeneralPort(), quiet), "really");
    at(10.9);
    CHECK(!event.inGroup() && !general.inGroup() && rejoins() == 0, "and wait a second");
    at(11);
    CHECK(event.inGroup() && general.inGroup() && rejoins() == 1, "before they join (" << rejoins() << ")");
    CHECK(bothHear(), "and hear the group again");
    at(40.9);
    CHECK(event.inGroup(), "no other rejoin within 30 s");

    // The event socket cannot join: an interface index that does not exist
    at(41);
    CHECK(!event.inGroup() && !general.inGroup(), "the next one");
    const unsigned lo0 = SocketTestAccess::options(event).groupInterfaceIndex;
    SocketTestAccess::options(event).groupInterfaceIndex = 0x7FFFFFFF;
    at(42);
    CHECK(!event.inGroup() && general.inGroup() && rejoins() == 1, "one cannot join: not counted");
    CHECK(Access::failureLogged(receiver), "and logged");
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    CHECK(Access::hears(receiver, buildFollowUp(master, 0, 1, 0, Timestamp{}), inet_addr("127.0.0.1")),
          "PTP comes in on the other");
    at(43);
    CHECK(!event.inGroup(), "still failing");
    SocketTestAccess::options(event).groupInterfaceIndex = lo0;
    at(43.5);
    CHECK(!event.inGroup(), "tried once a second");
    at(44);
    CHECK(event.inGroup() && general.inGroup() && rejoins() == 2, "joined at last (" << rejoins() << ")");
    CHECK(!Access::failureLogged(receiver), "so the next failure is logged");
    CHECK(bothHear(), "and both hear the group");
}

// #197: a socket that cannot leave stays in the group, and nothing is counted
void testALeaveThatFails() {
    std::cout << "#197: a leave that fails keeps both sockets in the group" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver receiver(receiverConfig());
    const uint64_t start = 1000 * kOneSecond;
    if (!Access::open(receiver, start)) {
        CHECK(false, "opens its sockets");
        return;
    }
    Socket& event = Access::event(receiver);
    Socket& general = Access::general(receiver);
    const std::string group = SocketTestAccess::options(event).group;
    SocketTestAccess::options(event).group = "1.2.3.4";  // not multicast: refused
    Access::rejoinAfterSilence(receiver, start + 10 * kOneSecond);
    CHECK(event.inGroup() && !general.inGroup(), "one leaves, one cannot");
    CHECK(Access::failureLogged(receiver), "which is logged");
    SocketTestAccess::options(event).group = group;
    Access::rejoinAfterSilence(receiver, start + 11 * kOneSecond);
    CHECK(event.inGroup() && general.inGroup(), "the other joins again");
    CHECK(Access::counters(receiver).rejoins == 0, "no rejoin counted");
    Access::rejoinAfterSilence(receiver, start + 41 * kOneSecond);
    Access::rejoinAfterSilence(receiver, start + 42 * kOneSecond);
    CHECK(event.inGroup() && general.inGroup() && Access::counters(receiver).rejoins == 1, "the next one works");
}

// #197: an interface that goes away and returns stops and starts the same
// receiver (PtpClockSource). The second run owes nothing to the first
void testStartForgetsTheLastSilence() {
    std::cout << "#197: stop and start: the silence starts from nothing" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = receiverConfig();
    config.rejoinAfterSeconds = 0.5;
    config.rejoinEverySeconds = 300.0;  // carried over, it would hold the second rejoin back
    config.rejoinGapSeconds = 0.1;
    TimeReceiver receiver(config);
    for (const char* run : {"first", "second"}) {
        CHECK(receiver.start(), "the receiver should start");
        CHECK(TestWait::waitUntil([&] { return receiver.status().rejoins == 1; }, kStateTimeout),
              "a rejoin in the " << run << " run");
        receiver.stop();
    }

    // Stopped between leaving and joining, with a failure logged
    TimeReceiver failing(receiverConfig());
    const uint64_t start = 1000 * kOneSecond;
    if (!Access::open(failing, start)) {
        CHECK(false, "opens its sockets");
        return;
    }
    Access::rejoinAfterSilence(failing, start + 10 * kOneSecond);
    SocketTestAccess::options(Access::event(failing)).groupInterfaceIndex = 0x7FFFFFFF;
    Access::rejoinAfterSilence(failing, start + 11 * kOneSecond);
    CHECK(Access::failureLogged(failing) && Access::joinPending(failing), "a join failed and is to be tried again");
    failing.stop();
    CHECK(failing.start(), "the receiver should start");
    failing.stop();
    CHECK(!Access::failureLogged(failing) && !Access::joinPending(failing), "neither is left after a start");
}

// #197: with no interface named, the group is left and joined on the one the
// kernel chose for the first join
void testRejoinsOnTheRoutedInterface() {
    std::cout << "#197: no interface named: rejoins stay on the one joined first" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = receiverConfig();
    config.networkInterface = "";
    const uint64_t start = 1000 * kOneSecond;

    // Whether the socket is in the group on that interface: joining there again is refused
    const auto isMemberOn = [](int fd, unsigned index) {
        group_req request{};
        request.gr_interface = index;
        auto* group = reinterpret_cast<sockaddr_in*>(&request.gr_group);
        group->sin_family = AF_INET;
        group->sin_len = sizeof(sockaddr_in);
        group->sin_addr.s_addr = inet_addr(kGroup);
        return setsockopt(fd, IPPROTO_IP, MCAST_JOIN_GROUP, &request, sizeof(request)) < 0 && errno == EADDRINUSE;
    };

    const auto routed = NetworkInterfaceDetection::routedInterface(kGroup);
    if (routed) {
        std::cout << "  the group is routed by " << routed->name << std::endl;
        Socket kernelsChoice;  // joined with no interface given
        CHECK(kernelsChoice.open(Socket::Options{0, "", kGroup, 0, 0}), "joins by the routing table");
        CHECK(isMemberOn(kernelsChoice.fd(), routed->index), "which is the interface we looked up");

        TimeReceiver receiver(config);
        CHECK(Access::open(receiver, start), "opens its sockets");
        Socket& event = Access::event(receiver);
        Socket& general = Access::general(receiver);
        CHECK(Access::groupInterface(receiver) == routed->index, "the receiver keeps its index");
        CHECK(Access::publishedInterface(receiver) == routed->name, "and its status has its name");
        CHECK(SocketTestAccess::options(event).groupInterfaceIndex == routed->index, "the event socket has it");
        CHECK(SocketTestAccess::options(general).groupInterfaceIndex == routed->index, "and the general socket");
        CHECK(SocketTestAccess::options(event).interfaceIndex == routed->index &&
                  SocketTestAccess::options(general).interfaceIndex == routed->index,
              "#119: and both send on it");
        CHECK(isMemberOn(event.fd(), routed->index) && isMemberOn(general.fd(), routed->index), "both joined there");
        Access::rejoinAfterSilence(receiver, start + 10 * kOneSecond);
        CHECK(!event.inGroup() && !general.inGroup(), "both leave");
        Access::rejoinAfterSilence(receiver, start + 11 * kOneSecond);
        CHECK(event.inGroup() && general.inGroup(), "both join again");
        CHECK(isMemberOn(event.fd(), routed->index) && isMemberOn(general.fd(), routed->index),
              "on the same interface");
        CHECK(Access::counters(receiver).rejoins == 1, "a rejoin");

        // The route still leads to the same interface, so the above cannot tell
        // a join by index from one by route. With another index in the socket it shows
        const unsigned lo0 = if_nametoindex("lo0");
        Access::rejoinAfterSilence(receiver, start + 41 * kOneSecond);
        CHECK(!event.inGroup(), "leaves again");
        SocketTestAccess::options(event).groupInterfaceIndex = lo0;
        Access::rejoinAfterSilence(receiver, start + 42 * kOneSecond);
        CHECK(isMemberOn(event.fd(), lo0), "joins by the socket's index, not by the route");
    } else {
        TestSkip::skip("no route to the group");
    }
}

// #197: no interface named, and the lookup finds none
void testNoRejoinWithoutAnInterface() {
    std::cout << "#197: the group's interface cannot be found: no rejoin and no line" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = receiverConfig();
    config.networkInterface = "";
    // kGroup in hexadecimal: the lookup (inet_pton) refuses it, the join (inet_addr) takes it
    char group[sizeof("0x00000000")];
    std::snprintf(group, sizeof(group), "0x%08x", static_cast<unsigned>(ntohl(inet_addr(kGroup))));
    config.group = group;
    CHECK(!NetworkInterfaceDetection::routedInterface(config.group), "the lookup finds nothing");

    const uint64_t start = 1000 * kOneSecond;
    TimeReceiver receiver(config);
    CHECK(Access::open(receiver, start), "opens its sockets");
    CHECK(Access::groupInterface(receiver) == 0, "with no interface known");
    CHECK(Access::publishedInterface(receiver).empty(), "and so none in the status");
    CHECK(Access::event(receiver).inGroup() && Access::general(receiver).inGroup(), "both joined by the kernel's choice");
    for (int second = 10; second <= 100; ++second) {
        const uint64_t now = start + static_cast<uint64_t>(second) * kOneSecond;
        Access::rejoinAfterSilence(receiver, now);
        CHECK(Access::event(receiver).inGroup() && Access::general(receiver).inGroup() && !Access::joinPending(receiver),
              "neither leaves after " << second << " s");
        CHECK(Access::rejoinDue(receiver, now), "the silence is not logged after " << second << " s");
    }
    CHECK(Access::counters(receiver).rejoins == 0 && !Access::failureLogged(receiver), "no rejoin, and no failure logged");
}

// #321: which Announces from other domains reach the hint
void testAnnouncesFromOtherDomains() {
    std::cout << "#321: Announces from another domain are noted, if a master on ours could send them" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const uint32_t here = inet_addr("192.168.1.20");
    const uint32_t elsewhere = inet_addr("192.168.1.10");
    AnnounceBody body;
    body.grandmasterIdentity = ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x09}};
    // The hint after two copies of one packet, in a receiver that has had no master for 11 s
    const auto hintAfter = [&](const std::vector<uint8_t>& bytes, uint32_t source) {
        TimeReceiver receiver(TimeReceiver::Config{});
        Access::begin(receiver, self, here);
        Access::beginOtherDomains(receiver, hostNanos() - 11000000000ULL);
        for (int i = 0; i < 2; ++i) Access::receive(receiver, bytes, 0, source);
        const auto hint = Access::otherDomain(receiver, hostNanos());
        CHECK(!Access::master(receiver) && Access::counters(receiver).announces == 0, "never a master of ours");
        return hint;
    };
    const auto good = buildAnnounce(master, 1, 1, 0, body);
    const auto hint = hintAfter(good, elsewhere);
    CHECK(hint && hint->domain == 1 && hint->grandmaster == body.grandmasterIdentity && hint->moreDomains == 0,
          "a good Announce on domain 1 gives the domain and its grandmaster, not the sender");
    CHECK(hintAfter(buildAnnounce(master, 255, 1, 0, body), elsewhere).has_value(), "also on the highest domain number");

    CHECK(!hintAfter(buildAnnounce(self, 1, 1, 0, body), here), "not our own clock's");
    CHECK(!hintAfter(buildSync(master, 1, 1, 0, true, Timestamp{}), elsewhere), "not a Sync");
    CHECK(!hintAfter(std::vector<uint8_t>(good.begin(), good.end() - 1), elsewhere), "not one cut short");
    auto shortLength = good;
    shortLength[3] = 44;
    CHECK(!hintAfter(shortLength, elsewhere), "not one whose length field is too short");
    auto versionOne = good;
    versionOne[1] = 1;
    CHECK(!hintAfter(versionOne, elsewhere), "not another PTP version");
    CHECK(!hintAfter(buildAnnounce(master, 1, 1, 5, body), elsewhere), "not with an interval over 16 s");
    CHECK(!hintAfter(buildAnnounce(master, 1, 1, -4, body), elsewhere), "not with one under 1/8 s");
    body.stepsRemoved = 255;
    CHECK(!hintAfter(buildAnnounce(master, 1, 1, 0, body), elsewhere), "not 255 steps removed");
}

// #623: status drops the hint on this line when no path delay line can come
void testOwnMasterEndsTheHint() {
    std::cout << "#623: a master on our domain is logged after a hint, only with peerDelay" << std::endl;
    using Access = TimeReceiverTestAccess;
    AnnounceBody body;
    body.grandmasterIdentity = SyncFeed::grandmaster(9);
    for (const bool peerDelay : {false, true}) {
        TimeReceiver::Config config;
        config.peerDelay = peerDelay;
        SyncFeed feed(config);
        const auto noticesOfOnePass = [&] {
            const int before = TestSupport::noticesLogged;
            Access::otherDomain(feed.receiver, hostNanos());
            return TestSupport::noticesLogged - before;
        };
        Access::beginOtherDomains(feed.receiver, hostNanos() - 11000000000ULL);
        const PortIdentity elsewhere = SyncFeed::sender(2);
        for (uint16_t i = 0; i < 2; ++i) {
            Access::receive(feed.receiver, buildAnnounce(elsewhere, 1, i, 0, body), 0, SyncFeed::addressOf(elsewhere));
        }
        CHECK(noticesOfOnePass() == 1, "the hint is logged");
        for (int i = 0; i < 2; ++i) feed.announce(SyncFeed::sender(1), SyncFeed::grandmaster(1), 1);
        CHECK(Access::master(feed.receiver).has_value(), "our domain has a master");
        const int lines = noticesOfOnePass();
        CHECK(lines == (peerDelay ? 1 : 0), "peerDelay " << peerDelay << ": " << lines << " lines about it");
        CHECK(noticesOfOnePass() == 0, "and none after that");
    }
}

void testNamesAnotherDomain() {
    std::cout << "#321: a master on domain 1 is named while domain 0 has none" << std::endl;
    TimeReceiver::Config config = receiverConfig();
    config.otherDomainAfterSeconds = 0.5;
    ScriptedMaster::Settings other;
    other.identityByte = 0x05;
    other.domain = 1;
    ScriptedMaster elsewhere(other);
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    TimeReceiver::Status status;
    CHECK(TestWait::waitUntil([&] { return (status = receiver.status()).otherDomain.has_value(); }, kStateTimeout),
          "the status names another domain");
    CHECK(status.otherDomain && status.otherDomain->domain == 1 &&
              status.otherDomain->grandmaster == elsewhere.identity().clock,
          "domain 1 and its grandmaster");
    CHECK(!status.master && status.syncs == 0, "and the receiver does not follow it");

    ScriptedMaster master(ScriptedMaster::Settings{});
    CHECK(TestWait::waitUntil(
              [&] {
                  status = receiver.status();
                  return status.master && !status.otherDomain;
              },
              kStateTimeout),
          "a master on domain 0 clears it");
    CHECK(follows(receiver, master), "and is the one followed");
    receiver.stop();
}

// #380: a Mac that may be the grandmaster, after half a second and with 4 Announces a second
TimeReceiver::Config grandmasterConfig(uint8_t identityByte) {
    TimeReceiver::Config c = receiverConfig();
    c.identity = ClockIdentity{{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x00, 0x00, identityByte}};
    c.grandmaster = true;
    c.grandmasterAfterSeconds = 0.5;
    c.logAnnounceInterval = -2;
    c.servo.holdoverLimitSeconds = 1.0;
    return c;
}

void testNamesAnotherDomainAsGrandmaster() {
    std::cout << "#602: a master on domain 1 is named while this Mac is the grandmaster of domain 0" << std::endl;
    TimeReceiver::Config config = grandmasterConfig(0x10);
    config.otherDomainAfterSeconds = 0.5;
    ScriptedMaster::Settings other;
    other.identityByte = 0x05;
    other.domain = 1;
    ScriptedMaster elsewhere(other);
    TimeReceiver ours(config);
    CHECK(ours.start(), "should start");
    TimeReceiver::Status status;
    CHECK(TestWait::waitUntil(
              [&] {
                  status = ours.status();
                  return status.isGrandmaster && status.otherDomain.has_value();
              },
              kStateTimeout),
          "the grandmaster, and the status names another domain");
    CHECK(status.otherDomain && status.otherDomain->domain == 1 &&
              status.otherDomain->grandmaster == elsewhere.identity().clock,
          "domain 1 and its grandmaster");
    ours.stop();
}

/// Another device in the PTP group on lo0, to see what a clock sends
struct Listener {
    Socket event, general;

    Listener() {
        const unsigned lo0 = if_nametoindex("lo0");
        event.open(Socket::Options{testEventPort(), "", kGroup, lo0, 0});
        general.open(Socket::Options{testGeneralPort(), "", kGroup, lo0, 0});
    }
    /// The messages from `clock` waiting on a socket
    static std::vector<Message> take(Socket& socket, const ClockIdentity& clock) {
        std::vector<Message> messages;
        uint8_t buffer[1500];
        uint64_t ticks = 0;
        uint32_t source = 0;
        long n;
        while ((n = socket.receive(buffer, sizeof(buffer), ticks, source)) > 0) {
            const auto m = parse(buffer, static_cast<size_t>(n));
            if (m && m->header.source.clock == clock) messages.push_back(*m);
        }
        return messages;
    }
};

void testNoGrandmasterUnlessAsked() {
    std::cout << "#380: without the setting nothing is sent when there is no master" << std::endl;
    TimeReceiver::Config config = grandmasterConfig(0x10);
    config.grandmaster = TimeReceiver::Config{}.grandmaster;
    CHECK(!config.grandmaster, "off by default");
    Listener listener;
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto status = receiver.status();
    CHECK(!status.isGrandmaster && !status.master && !status.estimate, "no master, and no time");
    CHECK(Listener::take(listener.event, config.identity.value()).empty() &&
              Listener::take(listener.general, config.identity.value()).empty(),
          "and nothing sent");
    receiver.stop();
}

void testAnotherReceiverLocksToOurs() {
    std::cout << "#380: no master: one Mac becomes the grandmaster and another locks to it" << std::endl;
    TimeReceiver ours(grandmasterConfig(0x10));
    TimeReceiver slave(receiverConfig());
    CHECK(ours.start() && slave.start(), "both should start");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout), "becomes the grandmaster");
    const auto own = ours.status();
    CHECK(own.state == Servo::State::Locked && own.estimate && own.master && own.master->sender == ours.identity() &&
              own.grandmaster == ours.identity().clock,
          "its status is its own time, as locked");
    const auto phaseNs = [&] {
        const uint64_t now = hostNanos();
        const auto status = slave.status();
        if (status.state != Servo::State::Locked || !status.estimate || status.delayResponses == 0) return 1e18;
        return static_cast<double>(static_cast<int64_t>(status.estimate->masterAt(now) - own.estimate->masterAt(now)));
    };
    double phase = 1e18;
    CHECK(TestWait::waitUntil([&] { return std::fabs(phase = phaseNs()) < kPhaseLimitNs; }, std::chrono::seconds(40)),
          "the other locks to its time, with answers to its Delay_Req, within " << kPhaseLimitNs / 1000 << " us ("
              << phase << " ns)");
    std::cout << "  phase " << phase / 1000 << " us" << std::endl;
    const auto followed = slave.status();
    CHECK(followed.master && followed.master->sender == ours.identity(), "and follows it");
    if (followed.master) {
        const AnnounceBody& body = followed.master->announce;
        CHECK(body.grandmasterPriority1 == 255 && body.grandmasterClockClass == 248 && body.stepsRemoved == 0,
              "announced with the lowest priority and class 248");
    }
    slave.stop();
    ours.stop();
}

void testAnswersDelayReqWithItsCorrection() {
    std::cout << "#380: a Delay_Resp has the time the Delay_Req came and its correction field" << std::endl;
    Listener listener;
    TimeReceiver ours(grandmasterConfig(0x10));
    CHECK(ours.start(), "should start");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout), "becomes the grandmaster");
    const PortIdentity asker{ClockIdentity{{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x00, 0x00, 0x77}}, 3};
    auto request = buildDelayReq(asker, 0, 0x1234, false);
    request[13] = 0x05;  // correctionField: 5 x 65536, so 5 ns
    const uint64_t before = hostNanos();
    CHECK(listener.event.sendTo(kGroup, testEventPort(), request.data(), request.size()), "asks");
    std::optional<Message> answer;
    TestWait::waitUntil(
        [&] {
            for (const Message& m : Listener::take(listener.general, ours.identity().clock)) {
                if (m.header.type == MessageType::DelayResp) answer = m;
            }
            return answer.has_value();
        },
        kStateTimeout);
    const uint64_t after = hostNanos();
    CHECK(answer.has_value(), "is answered");
    if (answer) {
        const auto clock = *ours.status().estimate;
        const uint64_t t4 = answer->timestamp.totalNanoseconds();
        CHECK(answer->requestingPort == asker && answer->header.sequenceId == 0x1234, "to the asker's request");
        CHECK(answer->header.correctionNanoseconds() == 5.0, "with the request's correction");
        CHECK(t4 >= clock.masterAt(before) && t4 <= clock.masterAt(after), "and the time it came");
    }
    ours.stop();
}

// #397: every field another device may act on, as sent
void testWireFieldsAsGrandmaster() {
    std::cout << "#397: the fields of the messages ours sends as the grandmaster" << std::endl;
    constexpr uint8_t kDomain = 5;
    constexpr int8_t kNoInterval = 0x7F;
    Listener listener;
    // Bound to the address, so it gets the unicast answers and not the socket of ours on the same port
    Socket asker;
    CHECK(asker.open(Socket::Options{testGeneralPort(), "127.0.0.1", "", if_nametoindex("lo0"), 0}), "opens a socket");
    TimeReceiver::Config config = grandmasterConfig(0x10);
    config.domain = kDomain;
    TimeReceiver ours(config);
    CHECK(ours.start(), "should start");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout), "becomes the grandmaster");
    const PortIdentity self = ours.identity();

    std::vector<Message> announces, syncs, followUps, groupAnswers, unicastAnswers;
    const auto collect = [&] {
        for (Socket* socket : {&listener.event, &listener.general, &asker}) {
            for (const Message& m : Listener::take(*socket, self.clock)) {
                switch (m.header.type) {
                    case MessageType::Announce: announces.push_back(m); break;
                    case MessageType::Sync: syncs.push_back(m); break;
                    case MessageType::FollowUp: followUps.push_back(m); break;
                    case MessageType::DelayResp: (socket == &asker ? unicastAnswers : groupAnswers).push_back(m); break;
                    default: break;
                }
            }
        }
    };
    const PortIdentity slave{ClockIdentity{{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x00, 0x00, 0x77}}, 3};
    for (const bool unicast : {false, true}) {
        // Both to the group: the flag alone says how to answer
        const auto request = buildDelayReq(slave, kDomain, unicast ? 2 : 1, unicast);
        CHECK(asker.sendTo(kGroup, testEventPort(), request.data(), request.size()), "asks");
    }
    CHECK(TestWait::waitUntil(
              [&] {
                  collect();
                  return announces.size() >= 2 && syncs.size() >= 2 && followUps.size() >= 2 &&
                         !groupAnswers.empty() && !unicastAnswers.empty();
              },
              kStateTimeout),
          "sends each kind (" << announces.size() << " Announce, " << syncs.size() << " Sync, " << followUps.size()
                              << " Follow_Up, " << groupAnswers.size() << " and " << unicastAnswers.size()
                              << " Delay_Resp)");
    const auto status = ours.status();
    const uint64_t latest = status.estimate ? status.estimate->masterAt(hostNanos()) : 0;
    ours.stop();

    const auto checkHeaders = [&](const char* name, const std::vector<Message>& messages, uint16_t length,
                                  uint16_t flags, uint8_t control, int8_t logInterval) {
        for (const Message& m : messages) {
            const Header& h = m.header;
            CHECK(h.version == 2 && h.transportSpecific == 0 && h.length == length && h.domain == kDomain &&
                      h.source == self && h.correction == 0,
                  name << ": version, length, domain, sender and correction");
            CHECK(h.flags == flags, name << ": flags " << h.flags);
            CHECK(h.control == control, name << ": control " << int(h.control));
            CHECK(h.logMessageInterval == logInterval, name << ": log interval " << int(h.logMessageInterval));
        }
    };
    checkHeaders("Announce", announces, 64, 0, 5, config.logAnnounceInterval);
    checkHeaders("Sync", syncs, 44, 0x0200, 0, -3);  // two-step
    checkHeaders("Follow_Up", followUps, 44, 0, 2, -3);
    checkHeaders("Delay_Resp to the group", groupAnswers, 54, 0, 3, 0);
    checkHeaders("unicast Delay_Resp", unicastAnswers, 54, 0x0400, 3, kNoInterval);

    for (const auto* messages : {&announces, &syncs}) {
        for (size_t i = 1; i < messages->size(); ++i) {
            const uint16_t next = static_cast<uint16_t>((*messages)[i - 1].header.sequenceId + 1);
            CHECK((*messages)[i].header.sequenceId == next, "each kind is numbered in order");
        }
    }
    for (const Message& m : announces) {
        const AnnounceBody& body = *m.announce;
        CHECK(body.grandmasterPriority1 == 255 && body.grandmasterClockClass == 248 &&
                  body.grandmasterClockAccuracy == 0xFE && body.grandmasterOffsetScaledLogVariance == 0xFFFF &&
                  body.grandmasterPriority2 == 255,
              "Announce: the worst values a grandmaster may have");
        CHECK(body.grandmasterIdentity == self.clock && body.stepsRemoved == 0 && body.currentUtcOffset == 0 &&
                  body.timeSource == 0xA0,
              "Announce: its own identity, 0 steps, no UTC offset, internal oscillator");
    }
    for (const Message& m : syncs) CHECK(m.timestamp.totalNanoseconds() == 0, "Sync: the time is in the Follow_Up");
    for (const Message& m : followUps) {
        const uint64_t time = m.timestamp.totalNanoseconds();
        CHECK(status.estimate && time >= status.estimate->masterAnchorNs && time <= latest, "Follow_Up: when its Sync went");
    }
    // A Sync that took too long to send has none (#602), but never two in a row
    int expected = syncs.empty() ? 0 : syncs[0].header.sequenceId;
    for (const Message& m : followUps) {
        const int skipped = m.header.sequenceId - expected;
        CHECK(skipped >= 0 && skipped <= SyncSendTime::kMostSkipped, "Follow_Up: the number of its Sync");
        expected = m.header.sequenceId + 1;
    }
    for (const auto* answers : {&groupAnswers, &unicastAnswers}) {
        const uint16_t sequence = answers == &unicastAnswers ? 2 : 1;
        for (const Message& m : *answers) {
            CHECK(m.requestingPort == slave && m.header.sequenceId == sequence, "Delay_Resp: whose request, and which");
        }
    }
}

// #397: the interface changes while ours is the grandmaster
void testReopenAsGrandmaster() {
    std::cout << "#397: ours stays the grandmaster when its sockets open again, but not when it stops" << std::endl;
    Listener listener;
    TimeReceiver ours(grandmasterConfig(0x10));
    CHECK(ours.start(), "should start");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout), "becomes the grandmaster");
    const auto before = ours.status();
    const auto sameTime = [&](const TimeReceiver::Status& now) {
        return now.isGrandmaster && now.state == Servo::State::Locked && now.generation == before.generation &&
               now.grandmaster == before.grandmaster && now.estimate && before.estimate &&
               now.estimate->hostAnchorNs == before.estimate->hostAnchorNs &&
               now.estimate->masterAnchorNs == before.estimate->masterAnchorNs;
    };
    CHECK(ours.reopen(), "opens its sockets again");
    CHECK(sameTime(ours.status()), "still the grandmaster, with the same time");
    Listener::take(listener.event, ours.identity().clock);
    Listener::take(listener.general, ours.identity().clock);
    size_t syncs = 0, announces = 0;
    CHECK(TestWait::waitUntil(
              [&] {
                  syncs += Listener::take(listener.event, ours.identity().clock).size();
                  for (const Message& m : Listener::take(listener.general, ours.identity().clock)) {
                      if (m.header.type == MessageType::Announce) ++announces;
                  }
                  return syncs >= 2 && announces >= 2;
              },
              kStateTimeout),
          "and sends on the new ones (" << syncs << " Sync, " << announces << " Announce)");
    CHECK(sameTime(ours.status()), "with the same time still");

    ours.stop();
    const auto stopped = ours.status();
    CHECK(!stopped.isGrandmaster && !stopped.master && !stopped.grandmaster && !stopped.estimate &&
              stopped.state == Servo::State::Acquiring,
          "stopped: no longer the grandmaster, and no time");
    CHECK(ours.start(), "starts again");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout), "and is the grandmaster again");
    CHECK(ours.status().generation != before.generation, "on a new timeline");
    // Fails if this machine sleeps during the test
    const auto again = ours.status();
    CHECK(again.estimate && before.estimate && again.estimate->hostAnchorNs == before.estimate->hostAnchorNs &&
              again.estimate->masterAnchorNs == before.estimate->masterAnchorNs,
          "which goes on with the time from before (#601)");
    ours.stop();
}

// #397: on a Mac with several interfaces, a unicast Delay_Resp must leave by PTP's
void testGrandmasterSocketsAreBoundToTheInterface() {
    std::cout << "#397: the sockets are bound to the interface when unicast may be sent" << std::endl;
    using Access = TimeReceiverTestAccess;
    const auto boundTo = [](const Socket& socket) {
        unsigned index = 0;
        socklen_t size = sizeof(index);
        CHECK(::getsockopt(socket.fd(), IPPROTO_IP, IP_BOUND_IF, &index, &size) == 0, "reads the option");
        return index;
    };
    const unsigned lo0 = if_nametoindex("lo0");
    const auto check = [&](const char* name, const TimeReceiver::Config& config, unsigned expected) {
        TimeReceiver receiver(config);
        CHECK(Access::open(receiver, hostNanos()), name << ": opens its sockets");
        CHECK(boundTo(Access::event(receiver)) == expected && boundTo(Access::general(receiver)) == expected,
              name << ": both bound to interface " << expected);
    };
    check("multicast only", receiverConfig(), 0);
    check("hybrid", receiverConfig(true), lo0);
    check("grandmaster", grandmasterConfig(0x10), lo0);
}

void testARealGrandmasterWins() {
    std::cout << "#380: a grandmaster appears: ours stops and follows it. It goes: ours is back" << std::endl;
    Listener listener;
    TimeReceiver ours(grandmasterConfig(0x10));
    CHECK(ours.start(), "should start");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout), "becomes the grandmaster");
    const auto before = ours.status();

    ScriptedMaster::Settings s;
    s.priority1 = 254;    // as low as any other can be set and still differ from ours
    s.identityByte = 0xEE;
    auto real = std::make_unique<ScriptedMaster>(s);
    CHECK(TestWait::waitUntil([&] { return follows(ours, *real); }, kStateTimeout), "follows the real one");
    const auto after = ours.status();
    CHECK(!after.isGrandmaster && after.generation != before.generation, "as a slave, on a new timeline");
    Listener::take(listener.event, ours.identity().clock);
    Listener::take(listener.general, ours.identity().clock);
    const Result locked = waitForLock(ours, *real, 20);
    CHECK(locked.locked && std::fabs(locked.phaseErrorNs) < kPhaseLimitNs,
          "locks to its time (" << locked.phaseErrorNs << " ns)");
    size_t asMaster = 0;
    for (Socket* socket : {&listener.event, &listener.general}) {
        for (const Message& m : Listener::take(*socket, ours.identity().clock)) {
            if (m.header.type != MessageType::DelayReq) ++asMaster;
        }
    }
    CHECK(asMaster == 0, "and sends nothing as a master meanwhile (" << asMaster << " messages)");

    const uint32_t generation = ours.status().generation;
    real->stop();
    CHECK(TestWait::waitUntil([&] { return ours.status().state == Servo::State::Holdover; }, kStateTimeout),
          "it goes: holdover first");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout),
          "then ours is the grandmaster again");
    CHECK(ours.status().generation != generation, "on a new timeline");
    ours.stop();
}

void testGoesOnWithAFollowedTime() {
    std::cout << "#601: a master that was followed for long goes: ours gives out its time, not the system clock's"
              << std::endl;
    TimeReceiver::Config config = grandmasterConfig(0x10);
    config.grandmasterAfterSeconds = 2.0;  // so that the master is heard first
    config.servo.windowSeconds = 10.0;     // so long must it have been locked
    ScriptedMaster real(ScriptedMaster::Settings{});
    TimeReceiver ours(config);
    CHECK(ours.start(), "should start");
    const uint64_t longEnoughNs = static_cast<uint64_t>((config.servo.windowSeconds + 2.0) * 1e9);
    uint64_t lockedSinceNs = 0;
    CHECK(TestWait::waitUntil(
              [&] {
                  const uint64_t now = hostNanos();
                  const auto status = ours.status();
                  if (status.isGrandmaster || status.state != Servo::State::Locked) lockedSinceNs = 0;
                  else if (lockedSinceNs == 0) lockedSinceNs = now;
                  return lockedSinceNs != 0 && now - lockedSinceNs >= longEnoughNs;
              },
              std::chrono::seconds(120)),
          "locked to it for longer than the window");
    real.stop();
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout),
          "it goes: ours is the grandmaster");
    const auto status = ours.status();
    const uint64_t now = hostNanos();
    const double errorNs = status.estimate
        ? static_cast<double>(static_cast<int64_t>(status.estimate->masterAt(now) - real.clockAt(now))) : 1e18;
    // Its rate is known within some ppm, and it has been gone for a few seconds
    CHECK(std::fabs(errorNs) < 1e6, "with its time, within 1 ms (" << errorNs << " ns)");
    ours.stop();
}

void testTheLowerIdentityStaysGrandmaster() {
    std::cout << "#380: while the grandmaster, only a better one's Announces make ours stop" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity self{*grandmasterConfig(0x20).identity, 1};
    // Two Announces from another Mac, which differs from ours only in its identity
    const auto staysAgainst = [&](uint8_t otherByte) {
        TimeReceiver ours(grandmasterConfig(0x20));
        Access::begin(ours, self, htonl(0x0A000002));
        Access::decideGrandmaster(ours, hostNanos());
        CHECK(Access::isGrandmaster(ours), "the grandmaster at first");
        const PortIdentity other{*grandmasterConfig(otherByte).identity, 1};
        const Candidate same = OwnMaster(-2).candidate(other);
        for (uint16_t sequence = 0; sequence < 2; ++sequence) {
            Access::receive(ours, buildAnnounce(other, 0, sequence, -2, same.announce), 0, htonl(0x0A000003));
        }
        Access::decideGrandmaster(ours, hostNanos());
        CHECK(Access::isGrandmaster(ours) == !Access::master(ours), "it follows the other only once it has stopped");
        return Access::isGrandmaster(ours);
    };
    CHECK(staysAgainst(0x30), "ours stays against a higher identity");
    CHECK(!staysAgainst(0x10), "and stops for a lower one");
}

// #563: host time stands still in sleep, and our time with it
void testSleepAsGrandmaster() {
    std::cout << "#563: the Mac slept while the grandmaster: its time moves on, on one new timeline" << std::endl;
    using Access = TimeReceiverTestAccess;
    constexpr uint64_t kSleepNs = 30000000000ULL;
    TimeReceiver ours(grandmasterConfig(0x20));
    Access::begin(ours, PortIdentity{*grandmasterConfig(0x20).identity, 1}, htonl(0x0A000002));
    const uint64_t asleepNs = hostTimeAsleepNanos();
    Access::decideGrandmaster(ours, hostNanos());
    const auto before = Access::published(ours);
    CHECK(before.isGrandmaster && before.estimate, "the grandmaster at first");
    Access::followSleep(ours, asleepNs);
    CHECK(Access::published(ours).generation == before.generation, "awake: the same timeline");
    Access::followSleep(ours, asleepNs + kSleepNs);
    Access::followSleep(ours, asleepNs + kSleepNs);
    const auto after = Access::published(ours);
    CHECK(after.isGrandmaster && after.state == Servo::State::Locked && after.grandmaster == before.grandmaster,
          "still the grandmaster, and locked");
    CHECK(after.generation == before.generation + 1, "one new timeline for one sleep");
    const uint64_t moved = after.estimate && before.estimate
        ? after.estimate->masterAnchorNs - before.estimate->masterAnchorNs : 0;
    CHECK(moved > kSleepNs - 1000000 && moved <= kSleepNs + 1000000, "moved on by the sleep (" << moved << " ns)");
}

void testOnlyOneOfTwoStaysGrandmaster() {
    std::cout << "#380: two Macs start together: one is the grandmaster and the other follows it" << std::endl;
    TimeReceiver a(grandmasterConfig(0x10));
    TimeReceiver b(grandmasterConfig(0x20));
    CHECK(a.start() && b.start(), "both should start");
    // Either: one that hears the other's Announces before its own wait is over follows it
    const auto leads = [](const TimeReceiver& master, const TimeReceiver& slave) {
        const auto status = slave.status();
        return master.status().isGrandmaster && !status.isGrandmaster && status.master &&
               status.master->sender == master.identity();
    };
    CHECK(TestWait::waitUntil([&] { return leads(a, b) || leads(b, a); }, kStateTimeout), "one follows the other");
    b.stop();
    a.stop();
}

// #346: the timers run between passes, so one pass must end during a flood
void testAPassHandlesALimitedNumberOfPackets() {
    std::cout << "#346: one pass handles a limited number of the packets that wait" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity self{ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x02}}, 1};
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const uint32_t loopback = inet_addr("127.0.0.1");
    constexpr size_t kLimit = Access::kMaxPacketsPerDrain;
    constexpr size_t kSent = kLimit + 40;
    TimeReceiver receiver(receiverConfig());
    // The witness gets a copy of each packet, so it tells when all have arrived
    const unsigned lo0 = if_nametoindex("lo0");
    Socket sender, witness;
    if (!Access::open(receiver, 100 * kOneSecond) || !sender.open(Socket::Options{0, "", "", lo0, 0}) ||
        !witness.open(Socket::Options{testEventPort(), "", kGroup, lo0, 0})) {
        CHECK(false, "opens its sockets");
        return;
    }
    Access::follow(receiver, self, loopback, master, loopback);
    size_t arrived = 0;
    const auto countArrived = [&] {
        uint8_t buffer[256];
        uint64_t ticks = 0;
        uint32_t source = 0;
        while (witness.receive(buffer, sizeof(buffer), ticks, source) > 0) ++arrived;
        return arrived >= kSent;
    };
    for (size_t i = 0; i < kSent; ++i) {
        const auto sync = buildSync(master, 0, static_cast<uint16_t>(i), -3, false, SyncFeed::timestampOf(hostNanos()));
        CHECK(sender.sendTo(kGroup, testEventPort(), sync.data(), sync.size()), "sends Sync " << i);
    }
    CHECK(TestWait::waitUntil(countArrived, std::chrono::seconds(10)), "all arrive (" << arrived << ")");

    const auto& counters = Access::counters(receiver);
    Access::drainEvent(receiver);
    CHECK(counters.syncs == kLimit, "the first pass handles " << kLimit << " (" << counters.syncs << ")");
    const auto rest = [&] {
        Access::drainEvent(receiver);
        return counters.syncs >= kSent;
    };
    CHECK(TestWait::waitUntil(rest, std::chrono::seconds(10)), "the rest are not lost (" << counters.syncs << ")");
}

// #604: a unicast Announce or Sync can come from another network the Mac is on
void testMasterMessagesToOurAddress() {
    std::cout << "#604: Announce, Sync and Follow_Up sent to our own address are not taken" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const uint32_t loopback = inet_addr("127.0.0.1");
    TimeReceiver receiver(receiverConfig());
    Socket sender;
    if (!Access::open(receiver, hostNanos()) ||
        !sender.open(Socket::Options{0, "", "", if_nametoindex("lo0"), 0})) {
        CHECK(false, "opens its sockets");
        return;
    }
    const PortIdentity self = receiver.identity();
    Access::begin(receiver, self, loopback);
    Access::follow(receiver, self, loopback, master, loopback);
    const auto send = [&](const char* destination, uint16_t port, const std::vector<uint8_t>& bytes) {
        CHECK(sender.sendTo(destination, port, bytes.data(), bytes.size()), "sends to " << destination);
    };
    AnnounceBody body;
    body.grandmasterIdentity = master.clock;
    const auto sendAsMaster = [&](const char* destination, uint16_t sequence) {
        const Timestamp now = SyncFeed::timestampOf(hostNanos());
        send(destination, testEventPort(), buildSync(master, 0, sequence, 0, true, Timestamp{}));
        send(destination, testGeneralPort(), buildAnnounce(master, 0, sequence, 0, body));
        send(destination, testGeneralPort(), buildFollowUp(master, 0, sequence, 0, now));
    };
    const auto& counters = Access::counters(receiver);

    // The Delay_Resp goes last, so when it is in, so are the others
    constexpr uint16_t kRequest = 7;
    const uint64_t sentNs = hostNanos();
    Access::sent(receiver, kRequest, sentNs, sentNs);
    sendAsMaster("127.0.0.1", 1);
    send("127.0.0.1", testGeneralPort(),
         buildDelayResp(master, 0, kRequest, 0, SyncFeed::timestampOf(hostNanos()), self, 0, true));
    const auto answered = [&] {
        Access::drainAll(receiver);
        return counters.delayResponses == 1;
    };
    CHECK(TestWait::waitUntil(answered, kStateTimeout), "a Delay_Resp to our address is taken, as hybrid mode needs");
    Access::drainAll(receiver);
    CHECK(counters.announces == 0 && counters.syncs == 0 && counters.followUps == 0,
          "the others are not (" << counters.announces << " Announce, " << counters.syncs << " Sync, "
                                 << counters.followUps << " Follow_Up)");

    sendAsMaster(kGroup, 2);
    const auto allTaken = [&] {
        Access::drainAll(receiver);
        return counters.announces == 1 && counters.syncs == 1 && counters.followUps == 1;
    };
    CHECK(TestWait::waitUntil(allTaken, kStateTimeout), "but to the group they are");

    // As when the kernel doesn't say where a packet was sent
    Socket::Options options = SocketTestAccess::options(Access::general(receiver));
    options.receiveDestination = false;
    CHECK(Access::general(receiver).open(options), "opens the general socket again");
    send("127.0.0.1", testGeneralPort(), buildAnnounce(master, 0, 3, 0, body));
    const auto takenAnyway = [&] {
        Access::drainAll(receiver);
        return counters.announces == 2;
    };
    CHECK(TestWait::waitUntil(takenAnyway, kStateTimeout), "with an unknown destination an Announce is taken");
}

// A master that also sends to our own address isn't logged as one whose Announces are dropped
void testStrayAnnounceOfATrackedMaster() {
    std::cout << "#604: a stray Announce is logged only for a master that isn't heard on the group" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity master{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x01}}, 1};
    const PortIdentity other{ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x02}}, 1};
    const uint32_t loopback = inet_addr("127.0.0.1");
    TimeReceiver receiver(receiverConfig());
    Socket sender;
    if (!Access::open(receiver, hostNanos()) ||
        !sender.open(Socket::Options{0, "", "", if_nametoindex("lo0"), 0})) {
        CHECK(false, "opens its sockets");
        return;
    }
    const PortIdentity self = receiver.identity();
    Access::begin(receiver, self, loopback);
    const auto announce = [&](const PortIdentity& from, const char* destination, uint16_t sequence) {
        AnnounceBody body;
        body.grandmasterIdentity = from.clock;
        const auto bytes = buildAnnounce(from, 0, sequence, 0, body);
        CHECK(sender.sendTo(destination, testGeneralPort(), bytes.data(), bytes.size()), "sends to " << destination);
    };
    const auto& counters = Access::counters(receiver);
    const auto taken = [&](uint64_t count) {
        return TestWait::waitUntil([&] {
            Access::drainAll(receiver);
            return counters.announces == count;
        }, kStateTimeout);
    };

    for (uint16_t sequence = 1; sequence <= 3; ++sequence) announce(master, kGroup, sequence);
    CHECK(taken(3), "its Announces to the group are taken (" << counters.announces << ")");
    const int before = TestSupport::noticesLogged;
    announce(master, "127.0.0.1", 4);
    announce(master, kGroup, 5);  // when this one is in, so is the stray one
    CHECK(taken(4), "the stray one isn't (" << counters.announces << ")");
    CHECK(TestSupport::noticesLogged == before, "nor is it logged");
    announce(other, "127.0.0.1", 1);
    const auto isLogged = [&] {
        Access::drainAll(receiver);
        return TestSupport::noticesLogged == before + 1;
    };
    CHECK(TestWait::waitUntil(isLogged, kStateTimeout), "that of a master heard nowhere else is");
}

// #150: a takeover is counted, and expectedGrandmasters prevents it
void testExpectedGrandmasters() {
    std::cout << "#150: only an expected grandmaster takes the clock" << std::endl;
    const PortIdentity real = SyncFeed::sender(0x02);
    const PortIdentity forger = SyncFeed::sender(0x01);  // the lower identity: the better master
    const auto takeover = [&](SyncFeed& feed) {
        for (int i = 0; i < 2; ++i) feed.announce(real, SyncFeed::grandmaster(2), 0);
        feed.syncs(real, 12, 0, SyncFeed::Path{50000});
        CHECK(feed.follows(real) && feed.servo().state() == Servo::State::Locked, "locked to the real one");
        for (int i = 0; i < 2; ++i) feed.announce(forger, SyncFeed::grandmaster(1), 0);
    };
    SyncFeed any;
    takeover(any);
    CHECK(any.follows(forger), "without the setting two Announces take the clock");
    CHECK(TimeReceiverTestAccess::counters(any.receiver).grandmasterChanges == 1, "and that counts as a change");

    TimeReceiver::Config config;
    config.bestMaster.expectedGrandmasters = {SyncFeed::grandmaster(2)};
    SyncFeed feed(config);
    takeover(feed);
    const uint32_t generation = feed.servo().generation();
    CHECK(feed.follows(real) && feed.servo().state() == Servo::State::Locked, "with it the real one is still followed");
    feed.announce(real, SyncFeed::grandmaster(1), 1);
    CHECK(!TimeReceiverTestAccess::master(feed.receiver) && feed.servo().state() == Servo::State::Holdover,
          "its sender names another grandmaster: holdover at once");
    feed.syncs(real, 1, 5000000, SyncFeed::Path{50000});
    for (int i = 0; i < 2; ++i) feed.announce(real, SyncFeed::grandmaster(2), 0);
    CHECK(feed.follows(real) && feed.servo().generation() == generation, "back on the same timeline when it is back");
    CHECK(TimeReceiverTestAccess::counters(feed.receiver).grandmasterChanges == 0, "and no change was made");
}

// #419: with "hybrid" on as well
void testExpectedGrandmastersInHybridMode() {
    std::cout << "#419: in hybrid mode, one that isn't expected changes nothing about Delay_Req" << std::endl;
    using Access = TimeReceiverTestAccess;
    const PortIdentity real = SyncFeed::sender(0x02);
    const PortIdentity other = SyncFeed::sender(0x01);  // the lower identity: the better master
    TimeReceiver::Config config;
    config.unicastDelayRequests = true;
    config.bestMaster.expectedGrandmasters = {SyncFeed::grandmaster(2)};
    SyncFeed feed(config);
    for (int i = 0; i < 2; ++i) feed.announce(real, SyncFeed::grandmaster(2), 0);
    feed.syncs(real, 12, 0, SyncFeed::Path{50000});
    CHECK(feed.follows(real) && feed.servo().state() == Servo::State::Locked, "locked to the expected one");
    for (int i = 0; i < 2; ++i) feed.announce(other, SyncFeed::grandmaster(1), 0);
    CHECK(feed.follows(real) && Access::masterAddress(feed.receiver) == SyncFeed::addressOf(real),
          "Delay_Req still goes to its address");

    uint64_t now = hostNanos();
    for (int i = 0; i < 4; ++i, now += 1000000000ULL) {
        Access::unanswered(feed.receiver, now, now + 1000000000ULL, true);
    }
    CHECK(Access::fallenBack(feed.receiver), "four unicast ones unanswered: multicast");
    for (int i = 0; i < 2; ++i) feed.announce(other, SyncFeed::grandmaster(1), 0);
    CHECK(feed.follows(real) && Access::fallenBack(feed.receiver), "and it stays so, as the master is the same");
}

// #150: with "grandmaster" on as well
void testExpectedGrandmastersWhileGrandmaster() {
    std::cout << "#150: only an expected grandmaster makes ours stop, but any keeps it from starting" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = grandmasterConfig(0x20);
    const PortIdentity self{*config.identity, 1};
    const PortIdentity expected = SyncFeed::sender(0x02);
    const PortIdentity other = SyncFeed::sender(0x01);
    config.bestMaster.expectedGrandmasters = {expected.clock};
    const auto announce = [](TimeReceiver& r, const PortIdentity& from) {
        AnnounceBody body;
        body.grandmasterIdentity = from.clock;
        for (uint16_t sequence = 0; sequence < 2; ++sequence) {
            Access::receive(r, buildAnnounce(from, 0, sequence, 0, body), 0, SyncFeed::addressOf(from));
        }
        Access::decideGrandmaster(r, hostNanos());
    };
    TimeReceiver ours(config);
    Access::begin(ours, self, htonl(0x0A000002));
    Access::decideGrandmaster(ours, hostNanos());
    CHECK(Access::isGrandmaster(ours), "the grandmaster at first");
    announce(ours, other);
    CHECK(Access::isGrandmaster(ours), "one that isn't expected does not make it stop");
    announce(ours, expected);
    CHECK(!Access::isGrandmaster(ours) && Access::master(ours) == expected, "an expected one does");

    TimeReceiver waiting(config);
    Access::begin(waiting, self, htonl(0x0A000002));
    announce(waiting, other);
    CHECK(!Access::isGrandmaster(waiting) && !Access::master(waiting), "while another announces it does not start");
    Access::decideGrandmaster(waiting, hostNanos() + 1000000000ULL);
    CHECK(Access::isGrandmaster(waiting), "it does once the domain has been quiet for long enough");
}

constexpr const char* kPeerGroup = "224.0.0.107";
const PortIdentity kNeighbour{ClockIdentity{{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x07}}, 12};

/// The switch port at the other end of the link, on lo0: it answers Pdelay_Req
struct PeerNeighbour {
    Socket event, general;
    std::atomic<bool> running{true};
    std::atomic<uint64_t> requests{0};
    std::thread thread;

    PeerNeighbour() {
        const unsigned lo0 = if_nametoindex("lo0");
        event.open(Socket::Options{testEventPort(), "", kPeerGroup, lo0, 0});
        general.open(Socket::Options{testGeneralPort(), "", kPeerGroup, lo0, 0});
        thread = std::thread([this] {
            while (running) {
                pollfd fd{event.fd(), POLLIN, 0};
                ::poll(&fd, 1, 5);
                answerRequests();
            }
        });
    }
    ~PeerNeighbour() {
        running = false;
        thread.join();
    }
    void answerRequests() {
        uint8_t buffer[256];
        uint64_t ticks = 0;
        uint32_t source = 0;
        long n;
        while ((n = event.receive(buffer, sizeof(buffer), ticks, source)) > 0) {
            const auto m = parse(buffer, static_cast<size_t>(n));
            if (!m) continue;
            const Header& h = m->header;
            const Timestamp stamp = SyncFeed::timestampOf(HostTimebase::current().ticksToNanos(ticks));
            if (h.type == MessageType::PdelayReq) {
                ++requests;
                const auto answer = buildPdelayResp(kNeighbour, h.domain, h.sequenceId, true, stamp, h.source);
                event.sendTo(kPeerGroup, testEventPort(), answer.data(), answer.size());
            } else if (h.type == MessageType::PdelayResp && h.source == kNeighbour && m->requestingPort) {
                // Its own answer looped back: the kernel's stamp is t3, as a switch's hardware gives it
                const auto followUp =
                    buildPdelayRespFollowUp(kNeighbour, h.domain, h.sequenceId, stamp, *m->requestingPort);
                general.sendTo(kPeerGroup, testGeneralPort(), followUp.data(), followUp.size());
            }
        }
    }
};

// #349: in simulated time. The transparent clocks on the way put their
// residence times and link delays in the Syncs' correction field
void testPeerDelayBehindTransparentClocks() {
    std::cout << "#349: the time behind peer-to-peer transparent clocks" << std::endl;
    using Access = TimeReceiverTestAccess;
    constexpr uint64_t kLastLinkNs = 20000;
    constexpr uint64_t kTurnaroundNs = 400000;
    const uint32_t neighbourAddress = inet_addr("192.168.1.2");
    TimeReceiver::Config config;
    config.peerDelay = true;
    config.kernelSendTimes = true;
    SyncFeed feed(config);
    const PortIdentity master = SyncFeed::sender(1);
    for (int i = 0; i < 2; ++i) feed.announce(master, SyncFeed::grandmaster(1), 1);
    const auto run = [&](const PortIdentity& from, int syncs) {
        for (int i = 0; i < syncs; ++i, feed.hostNs += SyncFeed::kIntervalNs) {
            const uint64_t t2 = feed.hostNs;
            const uint64_t correction = 300000 + 90000 * static_cast<uint64_t>(i % 5);
            const uint64_t t1 = SyncFeed::kEpochNs + t2 - kLastLinkNs - correction;
            Access::receive(feed.receiver,
                            buildSync(from, 0, feed.sequence++, -3, false, SyncFeed::timestampOf(t1),
                                      static_cast<int64_t>(correction) * 65536),
                            HostTimebase::current().nanosToTicks(t2), 0);
            Access::checkTime(feed.receiver, t2);
            if (i % 8 != 0) continue;
            // Sent 30 us after the time read before sendto(): only the kernel's stamp shows it
            const uint16_t sequence = feed.delaySequence++;
            Access::sentPeerRequest(feed.receiver, sequence, t2 - 30000, t2 + 30000);
            Access::receive(feed.receiver, buildPdelayReq(feed.self, 0, sequence),
                            HostTimebase::current().nanosToTicks(t2), inet_addr("192.168.1.20"));
            Access::receive(feed.receiver,
                            buildPdelayResp(kNeighbour, 0, sequence, false, Timestamp{}, feed.self,
                                            static_cast<int64_t>(kTurnaroundNs) * 65536),
                            HostTimebase::current().nanosToTicks(t2 + 2 * kLastLinkNs + kTurnaroundNs),
                            neighbourAddress);
        }
    };
    run(master, 12 * 8);
    const auto status = Access::published(feed.receiver);
    // Host ticks are up to 42 ns long
    CHECK(std::fabs(status.pathDelayNs - static_cast<double>(kLastLinkNs)) < 100,
          "the delay of the last link (" << status.pathDelayNs << " ns)");
    CHECK(status.state == Servo::State::Locked && status.estimate, "locked");
    if (status.estimate) {
        const auto error =
            static_cast<int64_t>(status.estimate->masterAt(feed.hostNs) - (SyncFeed::kEpochNs + feed.hostNs));
        CHECK(std::llabs(error) < 1000, "to the master's time (" << error << " ns)");
    }

    run(master, 10 * 8);
    CHECK(Access::published(feed.receiver).isTimeConfirmed && !Access::published(feed.receiver).largestErrorNs,
          "a measured link and Syncs on the line confirm the time, without saying how far off it can be");

    // The same grandmaster by another sender: no exchange with it can show that the line still holds
    const PortIdentity backup = SyncFeed::sender(2);
    for (int i = 0; i < 2; ++i) feed.announce(backup, SyncFeed::grandmaster(1), 0);
    CHECK(feed.follows(backup) && !Access::checkingPath(feed.receiver), "another sender is not checked");
    CHECK(feed.servo().generation() == status.generation + 1, "but starts a new timeline");
}

void testPeerDelayWithoutAnAnswer() {
    std::cout << "With peer delay the time isn't confirmed before the link is measured" << std::endl;
    TimeReceiver::Config config;
    config.peerDelay = true;
    CheckedFeed mac(config);
    SyncFeed::Path path{50000};
    path.answers = false;
    mac.syncs(mac.first, 30, 0, path);
    CHECK(mac.isLocked() && !mac.isConfirmed(), "locked, and no neighbour has answered");
}

void testPeerDelayOnTheWire() {
    std::cout << "#349: measures the link by Pdelay_Req, and sends no Delay_Req" << std::endl;
    ScriptedMaster master(ScriptedMaster::Settings{});
    PeerNeighbour neighbour;
    TimeReceiver::Config config = receiverConfig();
    config.peerDelay = true;
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    const Result r = waitForLock(receiver, master, 20);
    CHECK(r.locked && std::fabs(r.phaseErrorNs) < kPhaseLimitNs, "locks to the master (" << r.phaseErrorNs << " ns)");
    CHECK(TestWait::waitUntil([&] { return receiver.status().pathDelayNs > 0; }, kStateTimeout),
          "with a delay (" << neighbour.requests.load() << " Pdelay_Req seen)");
    CHECK(receiver.status().delayRequests == 0 && master.multicastDelayRequests() == 0 &&
              master.unicastDelayRequests() == 0,
          "and no Delay_Req");
    receiver.stop();
}

/// Hears the peer delay group on lo0. Bound to the group, so it takes nothing sent to 127.0.0.1
struct PeerListener {
    Socket event, general, sender;

    PeerListener() {
        const unsigned lo0 = if_nametoindex("lo0");
        CHECK(event.open(Socket::Options{testEventPort(), kPeerGroup, kPeerGroup, lo0, 0}), "hears the event port");
        CHECK(general.open(Socket::Options{testGeneralPort(), kPeerGroup, kPeerGroup, lo0, 0}), "and the general port");
        CHECK(sender.open(Socket::Options{0, "", "", lo0, 0}), "opens a socket to send from");
    }
};

/// Another port's Pdelay_Req to `destination`, and what `receiver` sends to the group until it is answered
struct PeerAnswer {
    std::optional<Message> response, followUp;
    uint64_t beforeNs{0};
    uint64_t afterNs{0};
    std::size_t sent{0};  // every message from the receiver

    PeerAnswer(const TimeReceiver& receiver, const PortIdentity& asker, uint8_t domain, const char* destination,
               std::chrono::milliseconds timeout) {
        PeerListener listener;
        auto request = buildPdelayReq(asker, domain, 0x1234);
        request[13] = 0x05;  // correctionField: 5 x 65536, so 5 ns
        beforeNs = hostNanos();
        CHECK(listener.sender.sendTo(destination, testEventPort(), request.data(), request.size()), "asks");
        TestWait::waitUntil(
            [&] {
                for (Socket* socket : {&listener.event, &listener.general}) {
                    for (const Message& m : Listener::take(*socket, receiver.identity().clock)) {
                        ++sent;
                        if (m.requestingPort != asker) continue;
                        if (socket == &listener.event && m.header.type == MessageType::PdelayResp) response = m;
                        if (socket == &listener.general && m.header.type == MessageType::PdelayRespFollowUp) followUp = m;
                    }
                }
                return response && followUp;
            },
            timeout);
        afterNs = hostNanos();
    }
};

void testAnswersPeerDelayRequests() {
    std::cout << "#349: answers the neighbour's Pdelay_Req" << std::endl;
    TimeReceiver::Config config = receiverConfig();
    config.peerDelay = true;
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    // In another domain than ours, as a transparent clock may
    const PeerAnswer answer(receiver, kNeighbour, 9, kPeerGroup, kStateTimeout);
    CHECK(answer.response && answer.followUp, "a Pdelay_Resp and its Follow_Up");
    if (answer.response && answer.followUp) {
        const Message& response = *answer.response;
        const Message& followUp = *answer.followUp;
        const uint64_t t2 = response.timestamp.totalNanoseconds();
        const uint64_t t3 = followUp.timestamp.totalNanoseconds();
        CHECK(response.header.twoStep() && response.header.sequenceId == 0x1234 && followUp.header.sequenceId == 0x1234,
              "two-step, to the same request");
        CHECK(response.header.domain == 9 && followUp.header.domain == 9, "in its domain");
        CHECK(response.header.correction == 0 && followUp.header.correctionNanoseconds() == 5.0,
              "the request's correction is in the Follow_Up only");
        CHECK(answer.beforeNs <= t2 && t2 <= t3 && t3 <= answer.afterNs, "when it came, then when it was answered");
    }
    const PeerAnswer unicast(receiver, kNeighbour, 0, "127.0.0.1", std::chrono::milliseconds(300));
    CHECK(!unicast.response && !unicast.followUp, "one sent to our address is not answered");
    receiver.stop();
}

// #349: a Pdelay_Resp too counts only from the peer delay group
void testPeerDelayAnswersToOurAddress() {
    std::cout << "#349: a Pdelay_Resp sent to our own address is not taken" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = receiverConfig();
    config.peerDelay = true;
    TimeReceiver receiver(config);
    CHECK(Access::open(receiver, hostNanos()), "opens its sockets");
    Socket sender;
    CHECK(sender.open(Socket::Options{0, "", "", if_nametoindex("lo0"), 0}), "opens a socket to send from");
    uint16_t sequence = 0;
    // One request after the other, each answered at once: an answer held up for over 0.5 ms is not used
    const auto answered = [&](const char* destination, std::chrono::milliseconds timeout) {
        return TestWait::waitUntil(
            [&] {
                Access::drainAll(receiver);
                if (Access::hasPeerNeighbour(receiver)) return true;
                const auto answer =
                    buildPdelayResp(kNeighbour, 0, ++sequence, false, Timestamp{}, receiver.identity());
                const uint64_t now = hostNanos();
                Access::sentPeerRequest(receiver, sequence, now, now);
                sender.sendTo(destination, testEventPort(), answer.data(), answer.size());
                return false;
            },
            timeout);
    };
    CHECK(!answered("127.0.0.1", std::chrono::milliseconds(300)), "not to our address");
    CHECK(answered(kPeerGroup, kStateTimeout), "but to the group");
}

void testPeerDelayAnswerLimit() {
    std::cout << "#349: a flood of Pdelay_Req is answered at a limited rate, and the neighbour still is" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = receiverConfig();
    config.peerDelay = true;
    TimeReceiver receiver(config);
    CHECK(Access::open(receiver, hostNanos()), "opens its sockets");
    PeerListener listener;
    const uint32_t neighbourAddress = inet_addr("192.168.1.2");
    const uint64_t t1 = hostNanos();
    Access::sentPeerRequest(receiver, 1, t1, t1);
    Access::receive(receiver, buildPdelayResp(kNeighbour, 0, 1, false, Timestamp{}, receiver.identity()),
                    HostTimebase::current().nanosToTicks(t1 + 40000), neighbourAddress);
    CHECK(Access::hasPeerNeighbour(receiver), "has a neighbour");

    const ClockIdentity flooder{{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x66}};
    const uint64_t before = hostNanos();
    for (uint16_t port = 1; port <= 2000; ++port) {
        Access::receive(receiver, buildPdelayReq(PortIdentity{flooder, port}, 0, 1), 0, inet_addr("192.168.1.66"));
    }
    const uint64_t most = PdelayAnswerLimit::kBurst + (hostNanos() - before) / PdelayAnswerLimit::kIntervalNs + 1;
    Access::receive(receiver, buildPdelayReq(kNeighbour, 0, 1), 0, neighbourAddress);
    uint64_t others = 0;
    bool neighbourAnswered = false;
    TestWait::waitUntil(
        [&] {
            for (const Message& m : Listener::take(listener.event, receiver.identity().clock)) {
                if (m.header.type != MessageType::PdelayResp) continue;
                if (m.requestingPort == kNeighbour) neighbourAnswered = true;
                else ++others;
            }
            return neighbourAnswered;  // sent last, so the others are here too
        },
        kStateTimeout);
    CHECK(neighbourAnswered, "the neighbour is answered");
    CHECK(others >= PdelayAnswerLimit::kBurst && others <= most,
          "of 2000 others " << others << " are, at most " << most);
}

void testDelayReqAnswerLimit() {
    std::cout << "#553: a flood of Delay_Req is answered at a limited rate, and another device still is" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = grandmasterConfig(0x10);
    config.grandmasterAfterSeconds = 0.0;
    TimeReceiver receiver(config);
    CHECK(Access::open(receiver, hostNanos()), "opens its sockets");
    Access::begin(receiver, receiver.identity(), htonl(0x0A000002));
    Access::decideGrandmaster(receiver, hostNanos());
    CHECK(Access::isGrandmaster(receiver), "is the grandmaster");
    Listener listener;

    using Share = DelayAnswerLimit::Share;
    const ClockIdentity flooder{{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x66}};
    const PortIdentity other{ClockIdentity{{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x67}}, 1};
    const uint64_t before = hostNanos();
    for (uint16_t port = 1; port <= 2000; ++port) {
        Access::receive(receiver, buildDelayReq(PortIdentity{flooder, port}, 0, 1, false), 0, htonl(0x0A000066));
    }
    const uint64_t most = Share::kBurst + (hostNanos() - before) / Share::kIntervalNs + 1;
    Access::receive(receiver, buildDelayReq(other, 0, 1, false), 0, htonl(0x0A000067));
    uint64_t flooded = 0;
    bool otherAnswered = false;
    TestWait::waitUntil(
        [&] {
            for (const Message& m : Listener::take(listener.general, receiver.identity().clock)) {
                if (m.header.type != MessageType::DelayResp) continue;
                if (m.requestingPort == other) otherAnswered = true;
                else ++flooded;
            }
            return otherAnswered;  // sent last, so the rest are here too
        },
        kStateTimeout);
    CHECK(otherAnswered, "the other device is answered");
    CHECK(flooded >= Share::kBurst && flooded <= most, "of 2000 others " << flooded << " are, at most " << most);
}

void testReopenWithPeerDelay() {
    std::cout << "#349: opening the sockets again keeps the link delay and goes on measuring" << std::endl;
    using Access = TimeReceiverTestAccess;
    PeerNeighbour neighbour;
    TimeReceiver::Config config = receiverConfig();
    config.peerDelay = true;
    TimeReceiver receiver(config);
    CHECK(receiver.start(), "the receiver should start");
    CHECK(TestWait::waitUntil([&] { return receiver.status().pathDelayNs > 0; }, std::chrono::seconds(20)),
          "measures the link");
    CHECK(receiver.reopen(), "opens its sockets again");
    CHECK(receiver.status().pathDelayNs > 0, "the delay is kept");
    const uint64_t requests = neighbour.requests;
    CHECK(TestWait::waitUntil([&] { return neighbour.requests >= requests + 2; }, kStateTimeout), "it asks again");
    const PeerAnswer answer(receiver, kNeighbour, 0, kPeerGroup, kStateTimeout);
    CHECK(answer.response && answer.followUp, "and answers on the new sockets");
    receiver.stop();
    CHECK(!Access::peerEvent(receiver).isOpen() && !Access::peerGeneral(receiver).isOpen(), "stop() closes them");
}

void testPeerDelayAsGrandmaster() {
    std::cout << "#349: as the grandmaster, the link delay does not change our own time" << std::endl;
    PeerNeighbour neighbour;
    TimeReceiver::Config config = grandmasterConfig(0x10);
    config.peerDelay = true;
    TimeReceiver ours(config);
    CHECK(ours.start(), "should start");
    CHECK(TestWait::waitUntil([&] { return ours.status().isGrandmaster; }, kStateTimeout), "becomes the grandmaster");
    const auto before = ours.status();
    const uint64_t requests = neighbour.requests;
    CHECK(TestWait::waitUntil([&] { return neighbour.requests >= requests + 4; }, kStateTimeout),
          "still measures the link");
    const auto after = ours.status();
    CHECK(after.isGrandmaster && after.state == Servo::State::Locked && after.pathDelayNs == 0.0, "with no path delay");
    CHECK(after.isTimeConfirmed && !after.largestErrorNs, "our own time needs no confirmation");
    CHECK(before.estimate && after.estimate && before.estimate->hostAnchorNs == after.estimate->hostAnchorNs &&
              before.estimate->masterAnchorNs == after.estimate->masterAnchorNs,
          "and the same time");
    const PeerAnswer answer(ours, kNeighbour, 0, kPeerGroup, kStateTimeout);
    CHECK(answer.response && answer.followUp, "a Pdelay_Req is answered");
    ours.stop();
}

void testNoPeerDelayUnlessAsked() {
    std::cout << "#349: without peerDelay nothing is sent to its group, not even an answer" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver receiver(receiverConfig());
    CHECK(receiver.start(), "the receiver should start");
    CHECK(!Access::peerEvent(receiver).isOpen() && !Access::peerGeneral(receiver).isOpen(), "no sockets for it");
    const PeerAnswer answer(receiver, kNeighbour, 0, kPeerGroup, std::chrono::milliseconds(1500));
    CHECK(answer.sent == 0, "nothing comes (" << answer.sent << ")");
    receiver.stop();
}

void testPeerGroupIsRejoinedToo() {
    std::cout << "#349: a rejoin after a silence includes the peer delay group" << std::endl;
    using Access = TimeReceiverTestAccess;
    TimeReceiver::Config config = receiverConfig();
    config.peerDelay = true;
    TimeReceiver receiver(config);
    const uint64_t start = 1000 * kOneSecond;
    if (!Access::open(receiver, start)) {
        CHECK(false, "opens its sockets");
        return;
    }
    Socket& peerEvent = Access::peerEvent(receiver);
    Socket& peerGeneral = Access::peerGeneral(receiver);
    CHECK(peerEvent.inGroup() && peerGeneral.inGroup(), "in the group from the start");
    const auto answer = buildPdelayResp(kNeighbour, 0, 1, false, Timestamp{}, kNeighbour);
    CHECK(!Access::hears(receiver, answer, inet_addr("192.168.1.2")), "its messages do not end a silence");
    CHECK(Access::open(receiver, start), "opened again");
    Access::rejoinAfterSilence(receiver, start + 10 * kOneSecond);
    CHECK(!peerEvent.inGroup() && !peerGeneral.inGroup() && !Access::event(receiver).inGroup(), "all leave");
    Access::rejoinAfterSilence(receiver, start + 11 * kOneSecond);
    CHECK(peerEvent.inGroup() && peerGeneral.inGroup() && Access::event(receiver).inGroup() &&
              Access::counters(receiver).rejoins == 1,
          "and join again");
}

int main(int argc, char** argv) {
    // Optional: run only the tests whose names contain argv[1]
    const std::string only = argc > 1 ? argv[1] : "";
    const std::pair<const char*, void (*)()> tests[] = {
        {"twoStep", testFollowsATwoStepMaster},
        {"hybrid", testHybridModeSendsUnicastDelayRequests},
        {"oneStep", testFollowsAOneStepMaster},
        {"worseMaster", testIgnoresAWorseMastersSyncs},
        {"betterMaster", testSwitchesToABetterMaster},
        {"holdover", testHoldoverWhenTheMasterGoes},
        {"syncsStop", testHoldoverWhenSyncsStop},
        {"kernelTime", testKernelReceiveTimeIsHostTime},
        {"socketOptions", testSaysWhichSocketOptionsFailed},
        {"dscp", testMarksPacketsWithDscp},
        {"loopbackT3", testLoopedBackDelayReqGivesT3},
        {"delayRespAddress", testDelayRespOnlyFromTheMastersAddress},
        {"forgedAnnounce", testForgedAnnounceDoesNotMoveTheMastersAddress},
        {"forgedReselect", testForgedAnnounceCannotReselectTheMaster},
        {"announceFlood", testAnnounceFloodKeepsMasterAddressesBounded},
        {"grandmasterChange", testGrandmasterChangeBehindTheSameSender},
        {"timeConfirmed", testTheStatusSaysWhetherTheTimeIsConfirmed},
        {"timeOtherSender", testAnotherSenderIsConfirmedAgain},
        {"timeSlowMaster", testASlowMasterIsJudgedOverMoreTime},
        {"timeNewSockets", testNewSocketsEndTheConfirmation},
        {"timeSleep", testSleepEndsTheConfirmation},
        {"timeServo", testTheServoGetsTheSameWithTheCheck},
        {"sameGrandmaster", testSameGrandmasterByAnotherSender},
        {"repeatedSyncsPathCheck", testRepeatedSyncsCountOnceInThePathCheck},
        {"keptPathDelay", testKeptPathDelay},
        {"syncTimeout", testSyncTimeoutFromTheSyncs},
        {"delayReqRoute", testDelayReqRoute},
        {"addressPinnedAgain", testForgottenAddressIsPinnedAgain},
        {"hybridFallback", testHybridModeFallsBackToMulticast},
        {"reopen", testReopenKeepsLock},
        {"delayNeverAnswered", testReportsAMasterThatNeverAnswers},
        {"delayStopsAnswering", testReportsAMasterThatStopsAnswering},
        {"delayRefused", testCountsRefusedDelayResps},
        {"delayReportReset", testPathDelayReportStartsAgain},
        {"delayImplausible", testCountsAnImplausibleDelayResp},
        {"delayPathCheck", testSilenceDuringThePathCheck},
        {"delayFallback", testFallbackStartsTheCountAgain},
        {"delayCannotSend", testReportsDelayReqsThatCannotBeSent},
        {"hybridUnsent", testUnsentUnicastFallsBackToMulticast},
        {"hybridMixed", testMixOfUnansweredAndUnsent},
        {"rejoinSilence", testRejoinsAfterASilence},
        {"rejoinOwnPackets", testOurOwnPacketsDoNotHideASilence},
        {"rejoinHeard", testWhatCountsAsHeard},
        {"rejoinLeaveJoin", testLeavesThenJoins},
        {"rejoinLeaveFails", testALeaveThatFails},
        {"rejoinStart", testStartForgetsTheLastSilence},
        {"rejoinRouted", testRejoinsOnTheRoutedInterface},
        {"rejoinNoInterface", testNoRejoinWithoutAnInterface},
        {"otherDomainAnnounces", testAnnouncesFromOtherDomains},
        {"otherDomainNamed", testNamesAnotherDomain},
        {"otherDomainOwnMaster", testOwnMasterEndsTheHint},
        {"otherDomainAsGrandmaster", testNamesAnotherDomainAsGrandmaster},
        {"grandmasterOff", testNoGrandmasterUnlessAsked},
        {"grandmasterFollowed", testAnotherReceiverLocksToOurs},
        {"grandmasterAnswers", testAnswersDelayReqWithItsCorrection},
        {"grandmasterWire", testWireFieldsAsGrandmaster},
        {"grandmasterAnswerLimit", testDelayReqAnswerLimit},
        {"grandmasterReopen", testReopenAsGrandmaster},
        {"grandmasterBound", testGrandmasterSocketsAreBoundToTheInterface},
        {"grandmasterYields", testARealGrandmasterWins},
        {"grandmasterKeepsTime", testGoesOnWithAFollowedTime},
        {"grandmasterIdentity", testTheLowerIdentityStaysGrandmaster},
        {"grandmasterSleep", testSleepAsGrandmaster},
        {"grandmasterPair", testOnlyOneOfTwoStaysGrandmaster},
        {"packetsPerPass", testAPassHandlesALimitedNumberOfPackets},
        {"masterToOurAddress", testMasterMessagesToOurAddress},
        {"strayOfTracked", testStrayAnnounceOfATrackedMaster},
        {"expectedGrandmasters", testExpectedGrandmasters},
        {"expectedHybrid", testExpectedGrandmastersInHybridMode},
        {"expectedWhileGrandmaster", testExpectedGrandmastersWhileGrandmaster},
        {"peerDelaySimulated", testPeerDelayBehindTransparentClocks},
        {"peerUnanswered", testPeerDelayWithoutAnAnswer},
        {"peerDelayWire", testPeerDelayOnTheWire},
        {"peerDelayAnswers", testAnswersPeerDelayRequests},
        {"peerDelayToOurAddress", testPeerDelayAnswersToOurAddress},
        {"peerDelayLimit", testPeerDelayAnswerLimit},
        {"peerDelayReopen", testReopenWithPeerDelay},
        {"peerDelayGrandmaster", testPeerDelayAsGrandmaster},
        {"peerDelayOff", testNoPeerDelayUnlessAsked},
        {"peerDelayRejoin", testPeerGroupIsRejoinedToo},
    };
    for (const auto& [name, test] : tests) {
        if (only.empty() || std::string(name).find(only) != std::string::npos) test();
    }

    std::cout << "\nPTP time receiver: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return TestSkip::exitCode(checksFailed);
}
