/// @file PtpTimeReceiver.cpp

#include "PtpTimeReceiver.h"
#include "../Clock/HostTime.h"
#include "../NetworkInterfaceDetection.h"
#include "../ThreadGuard.h"
#include <arpa/inet.h>
#include <poll.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace AES67 {
namespace Ptp {

namespace {

constexpr int kPollMilliseconds = 20;     // how often silent masters are checked for
constexpr int8_t kMinLogDelayInterval = -7;
constexpr int8_t kMaxLogDelayInterval = 6;
constexpr int8_t kUnspecifiedLogInterval = 0x7F;
constexpr uint64_t kIgnoredLogIntervalNs = 10000000000ULL;  // a flood of bad Delay_Resp: one line per 10 s

uint64_t nowNanos() { return HostTimebase::current().ticksToNanos(hostTimeNow()); }

double seconds(uint64_t nanos) { return static_cast<double>(nanos) / 1e9; }

} // namespace

TimeReceiver::TimeReceiver(Config config) : config_(std::move(config)), random_(std::random_device{}()) {}

TimeReceiver::~TimeReceiver() { stop(); }

ClockIdentity TimeReceiver::identityFor(const std::string& interfaceName) {
    // EUI-48 to EUI-64: FF-FE in the middle (IEEE 1588-2008 7.5.2.2.2)
    const std::string mac = NetworkInterfaceDetection::getInterfaceMACAddress(interfaceName);
    unsigned b[6];
    ClockIdentity identity;
    if (std::sscanf(mac.c_str(), "%2X-%2X-%2X-%2X-%2X-%2X", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
        identity.bytes = {static_cast<uint8_t>(b[0]), static_cast<uint8_t>(b[1]), static_cast<uint8_t>(b[2]), 0xFF,
                          0xFE, static_cast<uint8_t>(b[3]), static_cast<uint8_t>(b[4]), static_cast<uint8_t>(b[5])};
        return identity;
    }
    // No hardware address: a random one, marked locally administered
    std::random_device device;
    for (auto& byte : identity.bytes) byte = static_cast<uint8_t>(device());
    identity.bytes[0] = static_cast<uint8_t>((identity.bytes[0] | 0x02) & 0xFE);
    return identity;
}

bool TimeReceiver::start() {
    if (running_) {
        return true;
    }
    unsigned index = 0;
    std::string description;
    if (!NetworkInterfaceDetection::socketInterfaceIndex(config_.networkInterface, index, description)) {
        return false;
    }
    std::string interfaceName = description;
    if (const auto state = NetworkInterfaceDetection::currentState(config_.networkInterface)) {
        interfaceName = state->name;
    }
    self_ = PortIdentity{config_.identity ? *config_.identity : identityFor(interfaceName), 1};
    selfAddress_ = 0;
    if (const auto address = NetworkInterfaceDetection::getInterfaceIPAddress(interfaceName); !address.empty()) {
        in_addr parsed{};
        if (::inet_pton(AF_INET, address.c_str(), &parsed) == 1) selfAddress_ = parsed.s_addr;
    }

    std::string failure;
    if (!event_.open(Socket::Options{config_.eventPort, "", config_.group, index, config_.ttl, config_.dscp}, &failure) ||
        !general_.open(Socket::Options{config_.generalPort, "", config_.group, index, config_.ttl, config_.dscp}, &failure)) {
        event_.close();
        general_.close();
        startFailure_ = failure;
        return false;
    }
    startFailure_.clear();
    if (const std::string& markFailure = !event_.markFailure().empty() ? event_.markFailure() : general_.markFailure();
        !markFailure.empty()) {
        AES67_LOGF("PTP: sending unmarked: cannot set DSCP %u (%s)", static_cast<unsigned>(config_.dscp),
                   markFailure.c_str());
    }

    BestMaster::Config bestMaster = config_.bestMaster;
    bestMaster.domain = config_.domain;
    bestMaster.self = self_.clock;
    bestMaster_.emplace(bestMaster);
    if (servo_) {
        generationBase_ += servo_->generation();
    }
    servo_.emplace(config_.servo);
    master_.reset();
    servoMaster_.reset();
    addresses_.clear();
    pairer_.reset();
    delayTimes_.clear();
    logDelayInterval_ = 0;
    ignoredDelayResps_ = 0;
    ignoredDelayRespLogNs_ = 0;
    counters_ = Status{};
    publish();

    // run() exits at once unless running_ is already set. If the thread
    // cannot be created, nothing is left claiming to run (#113).
    running_ = true;
    try {
        thread_ = std::thread([this] { run(); });
    } catch (const std::exception& e) {
        AES67_LOGF("PTP: cannot start the receive thread (%s)", e.what());
        running_ = false;
        event_.close();
        general_.close();
        return false;
    }
    return true;
}

void TimeReceiver::stop() {
    running_ = false;
    if (thread_.joinable()) {
        thread_.join();
    }
    event_.close();
    general_.close();
}

TimeReceiver::Status TimeReceiver::status() const {
    std::lock_guard<std::mutex> lock(statusMutex_);
    return status_;
}

void TimeReceiver::publish() {
    Status s = counters_;
    if (servo_) {
        s.state = servo_->state();
        s.generation = generationBase_ + servo_->generation();
        s.estimate = servo_->estimate();
        s.pathDelayNs = servo_->pathDelayNs();
    }
    if (bestMaster_) {
        s.master = bestMaster_->selected();
    }
    std::lock_guard<std::mutex> lock(statusMutex_);
    status_ = s;
}

void TimeReceiver::run() {
    while (running_) {
        // A pass that throws backs off and tries again (#113)
        const bool passed = runGuarded("PTP receiver", [this] {
            pollfd fds[2] = {{event_.fd(), POLLIN, 0}, {general_.fd(), POLLIN, 0}};
            ::poll(fds, 2, kPollMilliseconds);
            // Event first: a Sync is handled before its Follow_Up where both wait
            drain(event_);
            drain(general_);
            const uint64_t now = nowNanos();
            const bool changed = bestMaster_->tick(seconds(now));
            addresses_.forgetUntracked(*bestMaster_);
            if (changed) {
                masterChanged();
            }
            servo_->tick(now);
            sendDelayRequestIfDue(now);
            publish();
        });
        if (!passed) {
            std::this_thread::sleep_for(kThreadFaultBackoff);
        }
    }
}

void TimeReceiver::drain(Socket& socket) {
    uint8_t buffer[1500];  // an Ethernet frame: Announces may carry TLVs
    uint64_t ticks = 0;
    uint32_t source = 0;
    long received;
    while ((received = socket.receive(buffer, sizeof(buffer), ticks, source)) > 0) {
        receive(buffer, static_cast<size_t>(received), ticks, source);
    }
}

void TimeReceiver::receive(const uint8_t* data, size_t size, uint64_t hostTicks, uint32_t sourceAddress) {
    const auto message = parse(data, size);
    if (!message) return;
    if (message->header.type == MessageType::DelayReq && message->header.source == self_) {
        // Our own Delay_Req looped back: its kernel stamp may give t3 (#122).
        // Only from our own address: another host could copy our identity.
        if (hostTicks != 0 && sourceAddress != 0 && sourceAddress == selfAddress_) {
            onOwnDelayReq(*message, HostTimebase::current().ticksToNanos(hostTicks));
        }
        return;
    }
    const uint64_t receiveNs = hostTicks != 0 ? HostTimebase::current().ticksToNanos(hostTicks) : nowNanos();
    handle(*message, receiveNs, sourceAddress);
}

void TimeReceiver::handle(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress) {
    if (message.header.domain != config_.domain || message.header.source.clock == self_.clock) {
        return;  // another domain, or a message from our own clock
    }
    switch (message.header.type) {
        case MessageType::Announce: onAnnounce(message, sourceAddress); break;
        case MessageType::Sync: onSync(message, hostReceiveNs); break;
        case MessageType::FollowUp: onFollowUp(message); break;
        case MessageType::DelayResp: onDelayResp(message, sourceAddress); break;
        default: break;
    }
}

void TimeReceiver::onAnnounce(const Message& message, uint32_t sourceAddress) {
    if (!addresses_.onAnnounce(message.header.source, sourceAddress)) return;  // the master's identity from elsewhere
    ++counters_.announces;
    const bool changed = bestMaster_->onAnnounce(message, seconds(nowNanos()));
    addresses_.forgetUntracked(*bestMaster_);
    if (changed) {
        masterChanged();
    }
}

void TimeReceiver::masterChanged() {
    const auto selected = bestMaster_->selected();
    master_ = selected ? std::optional<PortIdentity>(selected->sender) : std::nullopt;
    addresses_.select(master_);
    pairer_.reset();
    delayTimes_.clear();
    if (!master_) {
        servo_->holdover(nowNanos());  // keep the line until a master returns
        return;
    }
    if (servoMaster_ && *servoMaster_ != *master_) {
        servo_->reset();  // a different master's time: a new timeline
        servoMaster_.reset();
    }
    logDelayInterval_ = 0;
    scheduleDelayRequest(nowNanos());
}

bool TimeReceiver::fromSelectedMaster(const Message& message) const {
    return master_ && message.header.source == *master_;
}

void TimeReceiver::onSync(const Message& message, uint64_t hostReceiveNs) {
    if (!fromSelectedMaster(message)) return;
    ++counters_.syncs;
    const double correction = message.header.correctionNanoseconds();
    if (!message.header.twoStep()) {
        servo_->onSync(hostReceiveNs, message.timestamp.totalNanoseconds(), correction);
        servoMaster_ = master_;
        return;
    }
    if (const auto sample = pairer_.onSync(message.header.sequenceId, hostReceiveNs, correction)) {
        servo_->onSync(sample->hostReceiveNs, sample->preciseOriginNs, sample->correctionNs);
        servoMaster_ = master_;
    }
}

void TimeReceiver::onFollowUp(const Message& message) {
    if (!fromSelectedMaster(message)) return;
    ++counters_.followUps;
    const uint64_t precise = message.timestamp.totalNanoseconds();
    const double correction = message.header.correctionNanoseconds();
    if (const auto sample = pairer_.onFollowUp(message.header.sequenceId, precise, correction)) {
        servo_->onSync(sample->hostReceiveNs, sample->preciseOriginNs, sample->correctionNs);
        servoMaster_ = master_;
    }
}

TimeReceiver::DelayRespCheck TimeReceiver::checkDelayResp(const Message& message, uint32_t sourceAddress,
                                                         const PortIdentity& master,
                                                         std::optional<uint32_t> masterAddress,
                                                         const PortIdentity& self, uint16_t sequenceId) {
    if (message.header.source != master || !message.requestingPort || *message.requestingPort != self ||
        message.header.sequenceId != sequenceId) {
        return DelayRespCheck::NotOurs;
    }
    // Anyone on the LAN can copy the master's identity; the address it was
    // selected at takes sending from that address (#149)
    return masterAddress && *masterAddress == sourceAddress ? DelayRespCheck::Answers : DelayRespCheck::WrongAddress;
}

void TimeReceiver::onOwnDelayReq(const Message& message, uint64_t kernelReceiveNs) {
    if (!config_.kernelSendTimes || message.header.domain != config_.domain) return;
    delayTimes_.onLoopback(message.header.sequenceId, kernelReceiveNs);
}

void TimeReceiver::onDelayResp(const Message& message, uint32_t sourceAddress) {
    const auto sequenceId = delayTimes_.sequenceId();
    if (!master_ || !sequenceId) return;
    const auto check = checkDelayResp(message, sourceAddress, *master_, addresses_.selectedAddress(), self_,
                                      *sequenceId);
    if (check == DelayRespCheck::NotOurs) return;
    if (check == DelayRespCheck::WrongAddress) {
        ignoreDelayResp("not from the master's address");  // the real answer may still come
        return;
    }
    ++counters_.delayResponses;
    if (delayTimes_.fromKernel()) ++counters_.kernelSendTimes;
    if (!servo_->onDelay(*delayTimes_.t3(), message.timestamp.totalNanoseconds(), message.header.correctionNanoseconds())) {
        ignoreDelayResp("implausible path delay");
    }
    delayTimes_.clear();
    // The master says how often it wants Delay_Req (logMinDelayReqInterval)
    const int8_t log = message.header.logMessageInterval;
    if (log != kUnspecifiedLogInterval) {
        logDelayInterval_ = std::clamp(log, kMinLogDelayInterval, kMaxLogDelayInterval);
    }
}

void TimeReceiver::ignoreDelayResp(const char* reason) {
    ++ignoredDelayResps_;
    const uint64_t now = nowNanos();
    if (ignoredDelayRespLogNs_ != 0 && now - ignoredDelayRespLogNs_ < kIgnoredLogIntervalNs) return;
    AES67_LOGF("PTP: ignored %llu Delay_Resp since the last report (latest: %s)",
               static_cast<unsigned long long>(ignoredDelayResps_), reason);
    ignoredDelayResps_ = 0;
    ignoredDelayRespLogNs_ = now;
}

void TimeReceiver::scheduleDelayRequest(uint64_t fromNs) {
    // Spread around the interval so many receivers do not send in step
    std::uniform_real_distribution<double> spread(0.5, 1.5);
    nextDelayNs_ = fromNs + static_cast<uint64_t>(std::ldexp(1e9, logDelayInterval_) * spread(random_));
}

void TimeReceiver::sendDelayRequestIfDue(uint64_t nowNs) {
    if (!master_ || !servoMaster_ || nowNs < nextDelayNs_) {
        return;  // no point measuring the delay before there is a line to measure it against
    }
    const auto masterAddress = addresses_.selectedAddress();
    const bool unicast = config_.unicastDelayRequests && masterAddress.has_value();
    const auto request = buildDelayReq(self_, config_.domain, delaySequence_, unicast);
    const uint64_t beforeNs = nowNanos();
    const bool sent = unicast
        ? event_.sendTo(*masterAddress, config_.eventPort, request.data(), request.size())
        : event_.sendTo(config_.group, config_.eventPort, request.data(), request.size());
    const uint64_t afterNs = nowNanos();
    if (sent) {
        delayTimes_.sent(delaySequence_, beforeNs, afterNs);
        ++counters_.delayRequests;
    } else {
        delayTimes_.clear();
    }
    ++delaySequence_;
    scheduleDelayRequest(nowNs);
}

} // namespace Ptp
} // namespace AES67
