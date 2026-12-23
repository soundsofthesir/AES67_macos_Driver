// Fuzzes what the PTP TimeReceiver does with messages after Ptp::parse:
// choosing a master, the address it is held to, pairing Syncs with their
// Follow_Ups, both kinds of path delay, other domains, being the grandmaster,
// and the servo (#556).
//
// The input is a configuration and then a series of steps. A step switches a
// master on or off, lets time pass, or adds one message that is not what a
// good master would send. The masters that are on send Announces, Syncs and
// Follow_Ups on time and answer Delay_Req and Pdelay_Req. Between steps the
// receiver's own loop, TimeReceiver::run(), makes one pass at a time.
//
// Whatever came before, a steady master that is better than the others must be
// selected while the others go on sending. If it is one the receiver hasn't
// heard before, the servo starts afresh, so it must also lock and give that
// master's time. Meanwhile Announces, Syncs and Follow_Ups to this Mac's own
// address must change nothing (#604).
//
// Host time comes from the input. Only the time that the receiver gives out as
// the grandmaster starts at the real system clock's, and no check uses it.
// There is no socket and no thread. The sockets are replaced at the end of this
// file, and the host clock and poll() just below.

#include "../../NetworkEngine/Clock/HostTime.h"
#include "../../NetworkEngine/NetworkInterfaceDetection.h"
#include "../../NetworkEngine/PTP/PtpTimeReceiver.h"
#include "../../NetworkEngine/ThreadGuard.h"
#include "FuzzCheck.h"

#include <arpa/inet.h>
#include <poll.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

uint64_t nowNs = 0;                          // host time
std::atomic<bool>* keepRunning = nullptr;    // the receiver's own flag

uint64_t fuzzHostTime() { return AES67::HostTimebase::current().nanosToTicks(nowNs); }

/// The input has no sleep. The machine's own must not change a run
uint64_t fuzzHostTimeAsleep() { return 0; }

/// Each pass of the loop starts with poll(): this one is the last
int fuzzPoll(pollfd*, nfds_t, int) {
    *keepRunning = false;
    return 0;
}

/// Lets an exception out, so that the fuzzer reports it
template <typename Body>
bool fuzzGuarded(const char*, Body&& body) {
    body();
    return true;
}

} // namespace

// Its host clock is a function of its own file, so the file is included here
// with four calls renamed: the host clock, how long the machine has slept, poll()
// and the guard around a pass.
// It still reads the system clock, once each time it becomes the grandmaster
#define hostTimeNow fuzzHostTime
#define hostTimeAsleepNanos fuzzHostTimeAsleep
#define poll fuzzPoll
#define runGuarded fuzzGuarded
#include "../../NetworkEngine/PTP/PtpTimeReceiver.cpp"
#undef hostTimeNow
#undef hostTimeAsleepNanos
#undef poll
#undef runGuarded

namespace AES67 {
namespace Ptp {

struct TimeReceiverTestAccess {
    /// What start() does for a new receiver, but for the thread
    static void begin(TimeReceiver& r, uint64_t seed) {
        FUZZ_CHECK(r.openSockets(), "the receiver has no sockets");
        BestMaster::Config bestMaster = r.config_.bestMaster;
        bestMaster.domain = r.config_.domain;
        bestMaster.self = r.self_.clock;
        r.bestMaster_.emplace(bestMaster);
        r.servo_.emplace(r.config_.servo);
        r.random_.seed(seed);
        r.publish();
    }
    static void pass(TimeReceiver& r) {
        keepRunning = &r.running_;
        r.running_ = true;
        r.run();
    }
    static size_t masters(const TimeReceiver& r) { return r.bestMaster_->masterCount(); }
    static size_t addresses(const TimeReceiver& r) { return r.addresses_.size(); }
    static std::optional<uint32_t> masterAddress(const TimeReceiver& r) { return r.addresses_.selectedAddress(); }
};

} // namespace Ptp
} // namespace AES67

namespace {

using AES67::Ptp::AnnounceBody;
using AES67::Ptp::ClockIdentity;
using AES67::Ptp::MessageType;
using AES67::Ptp::PortIdentity;
using AES67::Ptp::Servo;
using AES67::Ptp::TimeReceiver;
using AES67::Ptp::TimeReceiverTestAccess;
using AES67::Ptp::Timestamp;

constexpr uint64_t kNanosPerSecond = 1000000000;
constexpr uint64_t kStartNs = 1000 * kNanosPerSecond;
constexpr uint64_t kSlotNs = kNanosPerSecond / 8;  // between two Syncs of a master
constexpr unsigned kSlotsPerSecond = 8;
constexpr uint64_t kPathNs = 50000;  // from any master to us, and back
constexpr int kMaxPasses = 400;      // from the input, so that every run is short
constexpr int kMaxPackets = 4000;    // the same

// Masters the input can use: more than the 16 that BestMaster tracks, so the
// list can be full, which must not hide a new master (#553)
constexpr size_t kInputMasters = 24;
constexpr size_t kNewMaster = kInputMasters;  // sends nothing before the end

constexpr const char* kGroup = "224.0.1.129";
constexpr const char* kPeerGroup = "224.0.0.107";
constexpr const char* kOurAddress = "192.0.2.1";
constexpr uint16_t kEventPort = 319;
constexpr uint16_t kGeneralPort = 320;

/// Reads the input, then zeros.
class Input {
public:
    Input(const uint8_t* data, size_t size) : data_(data), size_(size) {}
    bool done() const { return at_ >= size_; }
    uint8_t u8() { return done() ? uint8_t{0} : data_[at_++]; }
    int8_t i8() { return static_cast<int8_t>(u8()); }
    uint16_t u16() {
        const uint32_t high = u8();
        return static_cast<uint16_t>(high << 8 | u8());
    }
    uint32_t u32() {
        const uint32_t high = u16();
        return high << 16 | u16();
    }
    int32_t i32() { return static_cast<int32_t>(u32()); }
    int64_t i64() {
        const uint64_t high = u32();
        return static_cast<int64_t>(high << 32 | u32());
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t at_{0};
};

struct Datagram {
    std::vector<uint8_t> bytes;
    uint32_t source;  // addresses in network byte order
    uint32_t destination;
    uint64_t arrivalNs;
};

/// What the receiver's sockets read from and send to.
struct Network {
    std::deque<Datagram> event;
    std::deque<Datagram> general;
    std::deque<Datagram> peerEvent;
    std::deque<Datagram> peerGeneral;
    bool sendFails{false};
    // The last event message read, which the receiver's answers are to
    uint32_t handledSource{0};
    uint64_t handledArrivalNs{0};
    std::function<void(const std::vector<uint8_t>&, uint32_t destination)> sent;
};
Network* network = nullptr;

ClockIdentity identityOf(size_t master) {
    return ClockIdentity{{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, static_cast<uint8_t>(master + 1)}};
}

uint32_t addressOf(size_t host) { return htonl(0x0A000001u + static_cast<uint32_t>(host)); }

Timestamp toTimestamp(uint64_t ns) {
    return Timestamp{ns / kNanosPerSecond, static_cast<uint32_t>(ns % kNanosPerSecond)};
}

struct Master {
    PortIdentity id;
    uint32_t address{0};
    uint64_t epochNs{0};
    double skewPpm{0.0};
    AnnounceBody body;
    uint16_t announceSequence{0};
    uint16_t syncSequence{0};
    uint64_t syncSentNs{0};  // the last Sync, by its own clock

    static Master number(size_t index) {
        Master m;
        m.id = PortIdentity{identityOf(index), 1};
        m.address = addressOf(index);
        // As TAI, or since a console was switched on
        m.epochNs = ((index % 2 == 0 ? 1790000000 : 261432) + index * 1000) * kNanosPerSecond;
        m.skewPpm = static_cast<double>(index) * 7.0 - 40.0;
        // The new one is better than master 0, which is better than the rest
        m.body.grandmasterPriority1 = index == kNewMaster ? 1 : index == 0 ? 10 : 128;
        m.body.grandmasterIdentity = m.id.clock;
        return m;
    }
    uint64_t at(uint64_t hostNs) const {
        return epochNs + hostNs +
               static_cast<uint64_t>(std::llround(static_cast<double>(hostNs) * skewPpm * 1e-6));
    }
};

TimeReceiver::Config configFrom(Input& input) {
    const uint8_t kind = input.u8();
    TimeReceiver::Config config;
    config.identity = ClockIdentity{{0x02, 0, 0, 0xFF, 0xFE, 0, 0, 0x01}};
    config.peerDelay = (kind & 1) != 0;
    config.unicastDelayRequests = (kind & 2) != 0 && !config.peerDelay;
    config.kernelSendTimes = (kind & 4) != 0;
    config.grandmaster = (kind & 8) != 0;
    if ((kind & 16) != 0) config.bestMaster.expectedGrandmasters = {identityOf(0), identityOf(kNewMaster)};
    return config;
}

class Bench {
public:
    explicit Bench(Input& input) : config_(configFrom(input)), receiver_(config_) {
        nowNs = kStartNs;
        network = &network_;
        network_.sent = [this](const std::vector<uint8_t>& bytes, uint32_t to) { onSent(bytes, to); };
        for (size_t i = 0; i < masters_.size(); ++i) masters_[i] = Master::number(i);
        steady_ = (input.u8() & 1) != 0 ? 0 : kNewMaster;
        TimeReceiverTestAccess::begin(receiver_, input.u8());
    }
    ~Bench() { network_.sent = nullptr; }
    Bench(const Bench&) = delete;
    Bench& operator=(const Bench&) = delete;

    void run(Input& input) {
        while (!input.done() && passes_ < kMaxPasses && packets_ < kMaxPackets) {
            const uint8_t step = input.u8();
            const size_t who = (step >> 3) % kInputMasters;
            switch (step & 7) {
                case 0:  // a master is switched on or off, and time passes
                    on_[who] = !on_[who];
                    for (int left = input.u8() % 64; left > 0 && passes_ < kMaxPasses; --left) slot();
                    break;
                case 1:  // nobody sends for a while
                    pass((1 + uint64_t{input.u8()}) * 50000000);
                    break;
                case 2: oddAnnounce(input, masters_[who]); break;
                case 3: oddSync(input, masters_[who]); break;
                case 4: oddFollowUp(input, masters_[who]); break;
                case 5: oddDelayResp(input, masters_[who]); break;
                case 6: oddPeerDelay(input, masters_[who]); break;
                default: other(input, masters_[who]); break;
            }
        }
        checkSteadyMaster();
    }

private:
    struct Request {
        uint16_t sequence{0};
        uint64_t sentNs{0};
    };

    // Time and the masters that are on

    void slot() {
        const uint64_t due = nowNs + kSlotNs;
        for (size_t i = 0; i < masters_.size(); ++i) {
            if (!on_[i]) continue;
            Master& m = masters_[i];
            if (slots_ % kSlotsPerSecond == 0) {
                deliver(AES67::Ptp::buildAnnounce(m.id, 0, m.announceSequence++, 0, m.body), m.address, due);
            }
            m.syncSentNs = m.at(due - kPathNs);
            deliver(AES67::Ptp::buildSync(m.id, 0, ++m.syncSequence, -3, true, Timestamp{}), m.address, due);
            deliver(AES67::Ptp::buildFollowUp(m.id, 0, m.syncSequence, -3, toTimestamp(m.syncSentNs)), m.address, due);
        }
        if (sendsStrays_) strays(due);
        ++slots_;
        pass(kSlotNs);
    }

    /// To our own address, so none of it may count: a better master, and a
    /// wrong time in the name of the steady one
    void strays(uint64_t due) {
        const uint32_t to = inet_addr(kOurAddress);
        Master better = masters_[0];
        better.body.grandmasterPriority1 = 0;
        const Master& steady = masters_[steady_];
        const uint16_t sequence = static_cast<uint16_t>(steady.syncSequence + 1);
        const Timestamp wrong = toTimestamp(steady.at(due) + 3600 * kNanosPerSecond);
        deliver(AES67::Ptp::buildAnnounce(better.id, 0, 0, 0, better.body), better.address, due, to);
        deliver(AES67::Ptp::buildSync(steady.id, 0, sequence, -3, false, wrong), steady.address, due, to);
        deliver(AES67::Ptp::buildFollowUp(steady.id, 0, steady.syncSequence, -3, wrong), steady.address, due, to);
    }

    /// Where an Announce, Sync or Follow_Up goes
    static uint32_t groupOrUs(bool isStray) { return inet_addr(isStray ? kOurAddress : kGroup); }

    void pass(uint64_t afterNs) {
        ++passes_;
        nowNs += afterNs;
        TimeReceiverTestAccess::pass(receiver_);
        checkStatus();
    }

    void deliver(std::vector<uint8_t> bytes, uint32_t source, uint64_t arrivalNs,
                 uint32_t destination = inet_addr(kGroup)) {
        ++packets_;
        const bool general = !bytes.empty() && (bytes[0] & 0x0F) >= static_cast<uint8_t>(MessageType::FollowUp);
        const bool peer = destination == inet_addr(kPeerGroup);
        auto& queue = peer ? (general ? network_.peerGeneral : network_.peerEvent)
                           : (general ? network_.general : network_.event);
        queue.push_back(Datagram{std::move(bytes), source, destination, arrivalNs});
    }

    /// The receiver sent something. Masters answer what is for them.
    void onSent(const std::vector<uint8_t>& bytes, uint32_t destination) {
        const auto message = AES67::Ptp::parse(bytes.data(), bytes.size());
        FUZZ_CHECK(message && message->header.source == receiver_.identity(), "the receiver sent a bad message");
        const bool toGroup = destination == inet_addr(kGroup);
        const bool toPeers = destination == inet_addr(kPeerGroup);
        // The kernel loops back what goes to a group
        if (toGroup || toPeers) deliver(bytes, inet_addr(kOurAddress), nowNs, destination);
        const uint16_t sequence = message->header.sequenceId;
        if (message->header.type == MessageType::DelayReq) {
            delayReq_ = Request{sequence, nowNs};
            for (size_t i = 0; i < masters_.size(); ++i) {
                const Master& m = masters_[i];
                if (!on_[i] || (!toGroup && destination != m.address)) continue;
                deliver(AES67::Ptp::buildDelayResp(m.id, 0, sequence, 0, toTimestamp(m.at(nowNs + kPathNs)),
                                                   receiver_.identity()),
                        m.address, nowNs + 2 * kPathNs);
            }
        } else if (message->header.type == MessageType::PdelayReq) {
            FUZZ_CHECK(toPeers, "a Pdelay_Req left the link's group");
            pdelayReq_ = Request{sequence, nowNs};
            for (size_t i = 0; i < masters_.size(); ++i) {
                const Master& m = masters_[i];
                if (!on_[i]) continue;
                // One-step, answered at once
                deliver(AES67::Ptp::buildPdelayResp(m.id, 0, sequence, false, Timestamp{}, receiver_.identity()),
                        m.address, nowNs + 2 * kPathNs, destination);
            }
        } else if (message->header.type == MessageType::DelayResp) {
            checkAnswerLimit();
        }
    }

    // One message with something wrong. It waits in the socket until time passes

    uint8_t domainFrom(Input& input, bool isOdd) { return isOdd ? input.u8() : uint8_t{0}; }

    void oddAnnounce(Input& input, Master& m) {
        const uint8_t what = input.u8();
        AnnounceBody body = m.body;
        if ((what & 1) != 0) {
            body.grandmasterPriority1 = input.u8();
            body.grandmasterClockClass = input.u8();
        }
        if ((what & 2) != 0) body.stepsRemoved = input.u16();
        const int8_t logInterval = (what & 4) != 0 ? input.i8() : int8_t{0};
        if ((what & 8) != 0) body.grandmasterIdentity = identityOf(input.u8() % kInputMasters);
        const uint32_t address = (what & 16) != 0 ? addressOf(input.u8()) : m.address;
        const uint8_t domain = domainFrom(input, (what & 32) != 0);
        deliver(AES67::Ptp::buildAnnounce(m.id, domain, m.announceSequence++, logInterval, body), address, nowNs,
                groupOrUs((what & 64) != 0));
    }

    void oddSync(Input& input, Master& m) {
        const uint8_t what = input.u8();
        if ((what & 1) == 0) ++m.syncSequence;  // else the last one again
        if ((what & 2) != 0) m.syncSequence = input.u16();
        const int64_t offNs = (what & 4) != 0 ? int64_t{input.i32()} * 1000 : 0;
        const int64_t correction = (what & 8) != 0 ? input.i64() : 0;
        const bool twoStep = (what & 16) == 0;
        const uint8_t domain = domainFrom(input, (what & 32) != 0);
        // Its kernel stamp is older than its turn in the socket
        const uint64_t arrivalNs = nowNs - ((what & 64) != 0 ? uint64_t{input.u16()} * 10000 : 0);
        const int8_t logInterval = (what & 128) != 0 ? input.i8() : int8_t{-3};
        m.syncSentNs = m.at(arrivalNs - kPathNs) + static_cast<uint64_t>(offNs);
        deliver(AES67::Ptp::buildSync(m.id, domain, m.syncSequence, logInterval, twoStep,
                                      twoStep ? Timestamp{} : toTimestamp(m.syncSentNs), correction),
                m.address, arrivalNs);
    }

    void oddFollowUp(Input& input, Master& m) {
        const uint8_t what = input.u8();
        const uint16_t sequence = static_cast<uint16_t>(m.syncSequence + ((what & 1) != 0 ? input.i8() : 0));
        const int64_t offNs = (what & 2) != 0 ? int64_t{input.i32()} * 1000 : 0;
        const int64_t correction = (what & 4) != 0 ? input.i64() : 0;
        const uint64_t sentNs = (m.syncSentNs != 0 ? m.syncSentNs : m.at(nowNs)) + static_cast<uint64_t>(offNs);
        deliver(AES67::Ptp::buildFollowUp(m.id, domainFrom(input, (what & 8) != 0), sequence, -3, toTimestamp(sentNs),
                                          correction),
                m.address, nowNs, groupOrUs((what & 16) != 0));
    }

    void oddDelayResp(Input& input, const Master& m) {
        const uint8_t what = input.u8();
        const uint16_t sequence = static_cast<uint16_t>(delayReq_.sequence + ((what & 1) != 0 ? input.i8() : 0));
        const int64_t offNs = (what & 2) != 0 ? int64_t{input.i32()} : 0;
        const int64_t correction = (what & 4) != 0 ? input.i64() : 0;
        const PortIdentity port = (what & 8) != 0 ? masters_[0].id : receiver_.identity();
        const uint32_t address = (what & 16) != 0 ? addressOf(input.u8()) : m.address;
        const int8_t logInterval = (what & 32) != 0 ? input.i8() : int8_t{0};
        // From when the request was sent, or kStartNs if none was
        const uint64_t t4 = m.at(std::max(delayReq_.sentNs, kStartNs) + kPathNs) + static_cast<uint64_t>(offNs);
        deliver(AES67::Ptp::buildDelayResp(m.id, 0, sequence, logInterval, toTimestamp(t4), port, correction), address,
                nowNs);
    }

    void oddPeerDelay(Input& input, const Master& m) {
        const uint8_t what = input.u8();
        const uint32_t to = (what & 4) != 0 ? inet_addr(kOurAddress) : inet_addr(kPeerGroup);
        const uint16_t sequence = static_cast<uint16_t>(pdelayReq_.sequence + ((what & 8) != 0 ? input.i8() : 0));
        const uint64_t timeNs = m.at(nowNs) + ((what & 16) != 0 ? input.u32() : 0);
        const int64_t correction = (what & 32) != 0 ? input.i64() : 0;
        const uint64_t heldNs = (what & 64) != 0 ? input.u32() : 0;
        const uint64_t arrivalNs = std::min(nowNs, pdelayReq_.sentNs + 2 * kPathNs + heldNs);
        const PortIdentity self = receiver_.identity();
        switch (what & 3) {
            case 0: deliver(AES67::Ptp::buildPdelayReq(m.id, input.u8(), sequence), m.address, nowNs, to); break;
            case 1:
                deliver(AES67::Ptp::buildPdelayResp(m.id, 0, sequence, false, Timestamp{}, self, correction), m.address,
                        arrivalNs, to);
                break;
            case 2:
                deliver(AES67::Ptp::buildPdelayResp(m.id, 0, sequence, true, toTimestamp(timeNs), self, correction),
                        m.address, arrivalNs, to);
                break;
            default:
                deliver(AES67::Ptp::buildPdelayRespFollowUp(m.id, 0, sequence, toTimestamp(timeNs), self, correction),
                        m.address, arrivalNs, to);
                break;
        }
    }

    /// Whether a message names the new master, which the input can't use.
    static bool namesNewMaster(const std::vector<uint8_t>& bytes) {
        const auto message = AES67::Ptp::parse(bytes.data(), bytes.size());
        if (!message) return false;
        return message->header.source.clock == identityOf(kNewMaster) ||
               (message->announce && message->announce->grandmasterIdentity == identityOf(kNewMaster));
    }

    void other(Input& input, const Master& m) {
        const uint8_t what = input.u8();
        switch (what & 3) {
            case 0:
                if ((what & 4) != 0) {  // a Sync to us: oddSync() has no bit left for it
                    deliver(AES67::Ptp::buildSync(m.id, 0, input.u16(), -3, (what & 8) != 0, toTimestamp(m.at(nowNs))),
                            m.address, nowNs, groupOrUs(true));
                } else {
                    network_.sendFails = !network_.sendFails;
                }
                break;
            case 1: {  // any bytes at all
                std::vector<uint8_t> bytes(input.u8() % 100);
                for (auto& byte : bytes) byte = input.u8();
                if (!namesNewMaster(bytes)) deliver(std::move(bytes), addressOf(what >> 2), nowNs);
                break;
            }
            case 2: {  // another receiver asks, which matters if we are the grandmaster
                const bool unicast = (what & 4) != 0;
                deliver(AES67::Ptp::buildDelayReq(m.id, 0, input.u16(), unicast), m.address, nowNs,
                        unicast ? inet_addr(kOurAddress) : inet_addr(kGroup));
                break;
            }
            default: {  // more than one pass takes
                for (int left = input.u8() * 2; left > 0 && packets_ < kMaxPackets; --left) {
                    deliver(AES67::Ptp::buildAnnounce(m.id, static_cast<uint8_t>(what >> 2), 0, 0, m.body), m.address,
                            nowNs);
                }
                break;
            }
        }
    }

    // Checks

    /// The receiver, as the grandmaster, answers a Delay_Req. Those that came
    /// from one address at one moment get no more than its burst (#553). The
    /// burst for all addresses together is more than one pass takes.
    void checkAnswerLimit() {
        const auto moment = std::make_pair(nowNs, network_.handledArrivalNs);
        if (moment != answeredAt_) answered_.clear();
        answeredAt_ = moment;
        FUZZ_CHECK(++answered_[network_.handledSource] <= AES67::Ptp::DelayAnswerLimit::Share::kBurst,
                   "more Delay_Req from one address answered than its share");
    }

    void checkStatus() const {
        const auto s = receiver_.status();
        const auto& expected = config_.bestMaster.expectedGrandmasters;
        FUZZ_CHECK(TimeReceiverTestAccess::masters(receiver_) <= config_.bestMaster.maxForeignMasters,
                   "more masters than the list may hold");
        FUZZ_CHECK(TimeReceiverTestAccess::addresses(receiver_) <= config_.bestMaster.maxForeignMasters,
                   "more addresses than masters");
        FUZZ_CHECK(!s.isGrandmaster || config_.grandmaster, "the grandmaster without being asked to be");
        FUZZ_CHECK(std::isfinite(s.pathDelayNs) && s.pathDelayNs >= 0.0, "a path delay that can't be");
        FUZZ_CHECK(!s.estimate || std::isfinite(s.estimate->rate), "a rate that is no number");
        if (s.state == Servo::State::Locked) {
            FUZZ_CHECK(s.estimate.has_value(), "locked without a time");
            FUZZ_CHECK(std::fabs(s.estimate->rate - 1.0) <= config_.servo.maxRateErrorPpm * 1e-6,
                       "locked at a rate no clock has");
        }
        if (s.master && !s.isGrandmaster) {
            FUZZ_CHECK(s.master->sender.clock != receiver_.identity().clock, "we follow ourselves");
            FUZZ_CHECK(expected.empty() || std::find(expected.begin(), expected.end(),
                                                     s.master->announce.grandmasterIdentity) != expected.end(),
                       "we follow a grandmaster that isn't expected");
        }
    }

    bool followsSteady() const {
        const auto s = receiver_.status();
        return !s.isGrandmaster && s.master && s.master->sender == masters_[steady_].id &&
               TimeReceiverTestAccess::masterAddress(receiver_) == masters_[steady_].address;
    }

    /// The steady master sends, and so do the ones that are on, and two more.
    void checkSteadyMaster() {
        network_.sendFails = false;
        on_[steady_] = on_[1] = on_[2] = true;
        sendsStrays_ = true;

        // What the input announced may still wait in a socket, and then holds
        // for three intervals of at most 16 s: a better master, or the steady
        // one's identity at another address or with a short interval. Until
        // then the steady one may be selected and lost again. After that it
        // needs two Announces
        constexpr unsigned kMostSlots = 60 * kSlotsPerSecond;
        for (unsigned sent = 0; sent < kMostSlots; ++sent) slot();
        FUZZ_CHECK(followsSteady(), "the best master, sending steadily, is not selected at its address");

        // Another master's identity gives the servo no Syncs to start from, so
        // only then is it known how long a lock takes: over 8 s
        const bool isNew = steady_ == kNewMaster;
        for (unsigned sent = 0; isNew && receiver_.status().state != Servo::State::Locked; ++sent) {
            FUZZ_CHECK(sent < kMostSlots, "no lock to a steady master");
            slot();
            FUZZ_CHECK(followsSteady(), "a steady master was given up before the lock");
        }
        for (unsigned sent = 0; sent < 10 * kSlotsPerSecond; ++sent) {
            slot();
            FUZZ_CHECK(followsSteady(), "a steady master was given up");
            FUZZ_CHECK(!isNew || receiver_.status().state == Servo::State::Locked, "a steady master's lock was lost");
        }
        if (!isNew) return;

        // The link's delay is kept from one master to the next, so what the
        // input made of it can still be in use: it is under 0.5 ms
        const double most = 20000.0 + (config_.peerDelay ? AES67::Ptp::PeerDelay::kMaxDelayNs : 0.0);
        const auto s = receiver_.status();
        const auto errorNs = static_cast<int64_t>(s.estimate->masterAt(nowNs) - masters_[steady_].at(nowNs));
        FUZZ_CHECK(std::fabs(static_cast<double>(errorNs)) <= most, "locked, but not to the master's time");
    }

    const TimeReceiver::Config config_;
    Network network_;
    TimeReceiver receiver_;
    std::array<Master, kInputMasters + 1> masters_;
    std::array<bool, kInputMasters + 1> on_{};
    size_t steady_{kNewMaster};
    Request delayReq_;   // the receiver's last ones
    Request pdelayReq_;
    std::pair<uint64_t, uint64_t> answeredAt_{0, 0};  // the pass, and when the requests came
    std::map<uint32_t, uint64_t> answered_;           // Delay_Req answered then, by address
    bool sendsStrays_{false};
    unsigned slots_{0};
    int passes_{0};
    int packets_{0};
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    Input input(data, size);
    Bench bench(input);
    bench.run(input);
    return 0;
}

// The sockets and the interface. Packets still arrive while the receiver is out
// of the group.
namespace AES67 {

namespace Ptp {

Socket::~Socket() = default;

bool Socket::open(const Options& options, std::string*) {
    options_ = options;
    fd_ = 0;  // never used: fuzzPoll() and these functions take the place of the kernel
    inGroup_ = true;
    return true;
}

void Socket::close() {
    fd_ = -1;
    inGroup_ = false;
}

bool Socket::leaveGroup(std::string*) {
    inGroup_ = false;
    return true;
}

bool Socket::joinGroup(std::string*) {
    inGroup_ = true;
    return true;
}

long Socket::receive(uint8_t* buffer, size_t size, uint64_t& hostTicks, uint32_t& sourceAddress) {
    const bool general = options_.port == kGeneralPort;
    auto& queue = options_.group == kPeerGroup ? (general ? network->peerGeneral : network->peerEvent)
                                               : (general ? network->general : network->event);
    // An empty datagram reads as 0 bytes, which ends a pass over the socket
    if (!isOpen() || queue.empty()) return 0;
    const Datagram datagram = std::move(queue.front());
    queue.pop_front();
    if (!general) {
        network->handledSource = datagram.source;
        network->handledArrivalNs = datagram.arrivalNs;
    }
    const size_t bytes = std::min(size, datagram.bytes.size());
    std::copy_n(datagram.bytes.begin(), bytes, buffer);
    hostTicks = HostTimebase::current().nanosToTicks(datagram.arrivalNs);
    sourceAddress = datagram.source;
    destination_ = options_.receiveDestination ? datagram.destination : 0;
    return static_cast<long>(bytes);
}

bool Socket::sendTo(uint32_t address, uint16_t port, const uint8_t* data, size_t size) {
    FUZZ_CHECK(isOpen() && (port == kEventPort || port == kGeneralPort), "sent on a closed socket or to a wrong port");
    if (network->sendFails) {
        errno = ENETUNREACH;
        return false;
    }
    network->sent(std::vector<uint8_t>(data, data + size), address);
    return true;
}

bool Socket::sendTo(const std::string& address, uint16_t port, const uint8_t* data, size_t size) {
    return sendTo(inet_addr(address.c_str()), port, data, size);
}

} // namespace Ptp

std::optional<NetworkInterfaceDetection::InterfaceState> NetworkInterfaceDetection::currentState(const std::string&,
                                                                                                const std::string&) {
    return InterfaceState{"fuzz0", 1, kOurAddress, true};
}

std::string NetworkInterfaceDetection::getInterfaceMACAddress(const std::string&) { return {}; }

} // namespace AES67
