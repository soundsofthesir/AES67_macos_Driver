/// @file PtpTimeReceiver.cpp

#include "PtpTimeReceiver.h"
#include "../Clock/HostTime.h"
#include "../NetworkInterfaceDetection.h"
#include "../ThreadGuard.h"
#include <arpa/inet.h>
#include <poll.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <tuple>

namespace AES67 {
namespace Ptp {

namespace {

constexpr int kPollMilliseconds = 20;     // how often silent masters are checked for
constexpr int8_t kMinLogDelayInterval = -7;
constexpr int8_t kMaxLogDelayInterval = 6;
constexpr int8_t kUnspecifiedLogInterval = 0x7F;
constexpr uint64_t kIgnoredLogIntervalNs = 10000000000ULL;  // a flood of bad Delay_Resp: one line per 10 s

uint64_t nowNanos() { return HostTimebase::current().ticksToNanos(hostTimeNow()); }

uint64_t systemClockNanos() {
    const auto sinceEpoch = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(sinceEpoch).count());
}

std::string ipv4Text(uint32_t networkOrder) {
    char text[INET_ADDRSTRLEN] = "";
    ::inet_ntop(AF_INET, &networkOrder, text, sizeof(text));
    return text;
}

Timestamp timestampOf(uint64_t nanos) {
    constexpr uint64_t kPerSecond = 1000000000ULL;
    return Timestamp{nanos / kPerSecond, static_cast<uint32_t>(nanos % kPerSecond)};
}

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

bool TimeReceiver::openSockets() {
    // Looked up once, so that joining, sending, our identity and our address
    // are all of the same interface, the one PtpClockSource's monitor watches
    const std::string& setting = config_.networkInterface;
    const auto state = NetworkInterfaceDetection::currentState(setting, config_.group);
    if (!state && !NetworkInterfaceDetection::isAuto(setting)) {
        return false;
    }
    const unsigned index = state ? state->index : 0;  // 0: the kernel chooses
    interfaceName_ = state ? state->name : "default route";
    self_ = PortIdentity{config_.identity ? *config_.identity : identityFor(interfaceName_), 1};
    in_addr address{};
    selfAddress_ = state && ::inet_pton(AF_INET, state->ipv4.c_str(), &address) == 1 ? address.s_addr : 0;
    groupInterface_ = index;
    groupAddress_ = selfAddress_;

    // In hybrid mode Delay_Req goes unicast, and so do a grandmaster's answers
    // to slaves in hybrid mode: pinned to the interface, so they cannot leave
    // by another route on a multi-homed Mac
    Socket::Options event{config_.eventPort, "", config_.group, index, config_.ttl, config_.dscp};
    event.boundToInterface = config_.unicastDelayRequests || config_.grandmaster;
    event.groupInterfaceIndex = groupInterface_;
    event.receiveDestination = true;  // for isStray()
    Socket::Options general = event;
    general.port = config_.generalPort;
    std::string failure;
    bool opened = event_.open(event, &failure) && general_.open(general, &failure);
    if (opened && config_.peerDelay) {
        event.group = config_.peerGroup;
        general.group = config_.peerGroup;
        opened = peerEvent_.open(event, &failure) && peerGeneral_.open(general, &failure);
    }
    if (!opened) {
        closeOpenSockets();
        startFailure_ = failure;
        return false;
    }
    startFailure_.clear();
    timeToKeep_.listenAs(self_.clock.toString());
    // Opening them joined the group: nothing is left of an earlier rejoin
    joinDueNs_.reset();
    leftGroup_ = false;
    rejoinFailureLogged_ = false;
    silence_.begin(nowNanos());
    otherDomains_.begin(nowNanos(), self_.clock);
    lastAnnounceNs_ = nowNanos();
    if (const std::string& markFailure = !event_.markFailure().empty() ? event_.markFailure() : general_.markFailure();
        !markFailure.empty()) {
        AES67_LOGF("PTP: sending unmarked: cannot set DSCP %u (%s)", static_cast<unsigned>(config_.dscp),
                   markFailure.c_str());
    }
    // Without peerDelay the last two are closed, and have nothing to report
    const char* const peer = " for peer-to-peer delay";
    for (const auto& [socket, port, use] :
         {std::tuple(&event_, config_.eventPort, ""), std::tuple(&general_, config_.generalPort, ""),
          std::tuple(&peerEvent_, config_.eventPort, peer), std::tuple(&peerGeneral_, config_.generalPort, peer)}) {
        if (!socket->timestampFailure().empty()) {
            AES67_NOTICEF("PTP: no kernel receive times on port %u%s (%s): using the time the thread wakes, which can be "
                          "tens of milliseconds late", static_cast<unsigned>(port), use, socket->timestampFailure().c_str());
        }
        if (!socket->optionFailures().empty()) {
            AES67_NOTICEF("PTP: cannot set socket options on port %u%s (%s)", static_cast<unsigned>(port), use,
                          socket->optionFailures().c_str());
        }
    }
    return true;
}

bool TimeReceiver::start() {
    if (running_) {
        return true;
    }
    silence_.reset();
    if (!openSockets()) {
        return false;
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
    grandmaster_.reset();
    pendingGrandmaster_.reset();
    servoMaster_.reset();
    servoGrandmaster_.reset();
    pathCheck_.reset();
    route_.reset();
    lastRequestUnicast_ = false;
    addresses_.clear();
    grandmasterWatch_.forget();
    pairer_.reset();
    delayTimes_.clear();
    logDelayInterval_ = 0;
    pathDelayMonitor_.reset();
    peerDelay_ = PeerDelay{};
    nextPeerRequestNs_ = 0;
    loggedPeerState_ = PeerDelay::State::Waiting;
    loggedNeighbour_.reset();
    otherPeerLogged_ = false;
    ignoredDelayResps_ = 0;
    ignoredDelayRespLogNs_ = 0;
    ownMaster_.end();
    timeCheck_.forget();
    counters_ = Status{};
    publish();
    return startThread();
}

bool TimeReceiver::reopen() {
    if (!running_ || !servo_ || !bestMaster_) {
        stop();
        return start();
    }
    closeSockets();  // not stop(): if this Mac is the grandmaster, it stays it
    if (!openSockets()) {
        stop();
        return false;
    }
    // Called only from the thread that calls start() and stop(), never from
    // the receive thread (stop() would join itself). Messages in flight on
    // the old sockets are gone: nothing half-paired,
    // nothing outstanding. The master and the servo's line stay; the servo
    // holds over (if locked) until Syncs come in on the new sockets
    pairer_.reset();
    delayTimes_.clear();
    pathDelayMonitor_.restartRun();
    peerDelay_.restart();
    nextPeerRequestNs_ = 0;
    lastRequestUnicast_ = false;
    // The master may now be reached at another address (another subnet
    // after a replug): its next Announce pins the address again, and
    // hybrid mode tries unicast to it afresh. The first Announce with the
    // master's identity pins it from whatever source address it comes;
    // Announces are not authenticated, so a forger on the link can win
    // that race once per interface change
    addresses_.forgetAddresses();
    route_.reset();
    servo_->holdover(nowNanos());
    timeCheck_.forget();
    scheduleDelayRequest(nowNanos());
    publish();
    if (!startThread()) {
        stop();
        return false;
    }
    return true;
}

bool TimeReceiver::startThread() {
    // run() exits at once unless running_ is already set. If the thread
    // cannot be created, nothing is left claiming to run (#113).
    running_ = true;
    try {
        thread_ = std::thread([this] { run(); });
    } catch (const std::exception& e) {
        AES67_LOGF("PTP: cannot start the receive thread (%s)", e.what());
        running_ = false;
        closeOpenSockets();
        return false;
    }
    return true;
}

void TimeReceiver::stop() {
    closeSockets();
    if (ownMaster_.active()) {
        ownMaster_.end();
        publish();  // no longer the grandmaster, and no time of its own
    }
}

void TimeReceiver::closeSockets() {
    running_ = false;
    if (thread_.joinable()) {
        thread_.join();
    }
    closeOpenSockets();
}

void TimeReceiver::closeOpenSockets() {
    event_.close();
    general_.close();
    peerEvent_.close();
    peerGeneral_.close();
}

TimeReceiver::Status TimeReceiver::status() const {
    std::lock_guard<std::mutex> lock(statusMutex_);
    return status_;
}

std::optional<Servo::Estimate> TimeReceiver::followedTime() const {
    auto time = servo_->estimate();
    // With peerDelay the servo has no path delay of its own: its time is late by the last link's
    if (time && config_.peerDelay) {
        time->masterAnchorNs += static_cast<uint64_t>(std::llround(peerDelay_.delayNs().value_or(0.0)));
    }
    return time;
}

void TimeReceiver::publish() {
    Status s = counters_;
    if (servo_) {
        s.state = servo_->state();
        s.generation = generationBase_ + servo_->generation();
        s.estimate = followedTime();
        s.pathDelayNs = servo_->pathDelayNs();
        s.isTimeConfirmed = timeCheck_.isConfirmed();
        s.largestErrorNs = timeCheck_.largestErrorNs();
    }
    if (config_.peerDelay && !ownMaster_.active()) {
        s.pathDelayNs = peerDelay_.delayNs().value_or(0.0);
    }
    if (bestMaster_) {
        s.master = bestMaster_->selected();
    }
    s.grandmaster = grandmaster_;
    s.multicastFallback = route_.fallenBack();
    s.pathDelayReport = pathDelayMonitor_.report();
    s.otherDomain = otherDomains_.hint();
    s.ignoredGrandmaster = grandmasterWatch_.ignoredNow(nowNanos());
    s.ownTime = timeToKeep_.own();
    if (groupInterface_ != 0) s.networkInterface = interfaceName_;
    s.isGrandmaster = ownMaster_.active();
    if (s.isGrandmaster) {
        s.state = Servo::State::Locked;
        s.isTimeConfirmed = true;
        s.estimate = ownMaster_.clock();
        s.master = ownMaster_.candidate(self_);
        s.grandmaster = self_.clock;
    }
    std::lock_guard<std::mutex> lock(statusMutex_);
    status_ = s;
}

void TimeReceiver::run() {
    while (running_) {
        // A pass that throws backs off and tries again (#113)
        const bool passed = runGuarded("PTP receiver", [this] {
            pollfd fds[4] = {{event_.fd(), POLLIN, 0}, {general_.fd(), POLLIN, 0},
                             {peerEvent_.fd(), POLLIN, 0}, {peerGeneral_.fd(), POLLIN, 0}};
            ::poll(fds, config_.peerDelay ? 4 : 2, kPollMilliseconds);
            // Before a Delay_Req is answered with our time
            if (ownMaster_.active()) followSleep(hostTimeAsleepNanos());
            // Event first: a Sync is handled before its Follow_Up where both wait
            drain(event_);
            drain(general_);
            if (config_.peerDelay) {
                drain(peerEvent_);
                drain(peerGeneral_);
            }
            const uint64_t now = nowNanos();
            const bool changed = bestMaster_->tick(seconds(now));
            addresses_.forgetUntracked(*bestMaster_);
            if (changed) {
                masterChanged();
            }
            servo_->tick(now);
            decideGrandmaster(now);
            const uint64_t asleep = hostTimeAsleepNanos();
            keepTime(now, asleep);
            checkTime(now, asleep);
            sendAsGrandmaster(now);
            sendDelayRequestIfDue(now);
            sendPeerDelayRequestIfDue(now);
            rejoinAfterSilence(now);
            lookAtOtherDomains(now);
            if (const auto line = grandmasterWatch_.changeToLog(now)) AES67_NOTICEF("PTP: %s", line->c_str());
            if (const auto dropped = delayAnswers_.droppedToLog(now)) {
                AES67_NOTICEF("PTP: Delay_Req left unanswered since the last such line: %llu over the limit of %llu a "
                              "second for one address, %llu over the limit of %llu a second in all",
                              static_cast<unsigned long long>(dropped->overShare),
                              static_cast<unsigned long long>(DelayAnswerLimit::Share::kPerSecond),
                              static_cast<unsigned long long>(dropped->overTotal),
                              static_cast<unsigned long long>(DelayAnswerLimit::Total::kPerSecond));
            }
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
    const uint32_t group = ::inet_addr(config_.group.c_str());
    const uint32_t peerGroup = config_.peerDelay ? ::inet_addr(config_.peerGroup.c_str()) : 0;
    for (size_t handled = 0; handled < kMaxPacketsPerDrain; ++handled) {
        const long received = socket.receive(buffer, sizeof(buffer), ticks, source);
        if (received <= 0) return;
        // Any of our sockets may get a packet sent to this Mac's own address.
        // openSockets() has logged it if the kernel can't tell where they went
        if (isStray(static_cast<MessageType>(buffer[0] & 0x0F), socket.destination(), group, peerGroup)) {
            logStray(buffer, static_cast<size_t>(received), source, socket.destination());
            continue;
        }
        receive(buffer, static_cast<size_t>(received), ticks, source);
    }
}

void TimeReceiver::logStray(const uint8_t* data, size_t size, uint32_t sourceAddress, uint32_t destination) {
    const auto message = parse(data, size);
    if (!message || message->header.domain != config_.domain || !BestMaster::usable(*message) ||
        message->header.source.clock == self_.clock) {
        return;
    }
    // It sends to the group as well, and those Announces are used
    if (bestMaster_->tracks(message->header.source)) return;
    const auto line = grandmasterWatch_.dropped(*message->announce, ipv4Text(sourceAddress), ipv4Text(destination),
                                                config_.group, nowNanos());
    if (line) AES67_NOTICEF("PTP: %s", line->c_str());
}

void TimeReceiver::receive(const uint8_t* data, size_t size, uint64_t hostTicks, uint32_t sourceAddress) {
    const auto message = parse(data, size);
    if (isFromNetwork(message, sourceAddress)) {
        std::optional<int8_t> logInterval;
        if (message && (message->header.type == MessageType::Announce || message->header.type == MessageType::Sync)) {
            logInterval = message->header.logMessageInterval;
        }
        silence_.heard(nowNanos(), logInterval);
    }
    if (!message) return;
    if ((message->header.type == MessageType::DelayReq || message->header.type == MessageType::PdelayReq) &&
        message->header.source == self_) {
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

bool TimeReceiver::isFromNetwork(const std::optional<Message>& message, uint32_t sourceAddress) const {
    // Whether a packet ends a silence. Any does, in any domain and even if it
    // is not PTP, except those that say nothing about the PTP group:
    if (message) {
        const Header& header = message->header;
        // our own Delay_Req looped back,
        if (header.source.clock == self_.clock) return false;
        // peer-to-peer delay messages, which have another group,
        if (config_.peerDelay && isPeerDelay(header.type)) return false;
        // the answer to a unicast Delay_Req, which a switch forwards to us
        // whether or not it forwards the group,
        if (header.type == MessageType::DelayResp && lastRequestUnicast_ && message->requestingPort == self_) {
            return false;
        }
        const bool fromAMaster = header.type == MessageType::Announce || header.type == MessageType::Sync ||
                                 header.type == MessageType::FollowUp || header.type == MessageType::DelayResp;
        if (fromAMaster) return true;
    }
    // and what another program on this Mac sends, unless it is a master
    return groupAddress_ == 0 || sourceAddress != groupAddress_;
}

void TimeReceiver::rejoinAfterSilence(uint64_t nowNs) {
    if (groupInterface_ == 0) return;  // unknown: joining again could land on another one
    if (joinDueNs_) {
        // Also when PTP is heard again meanwhile: a socket may still be out of the group
        if (nowNs >= *joinDueNs_) joinGroupAgain(nowNs);
    } else if (silence_.rejoinDue(nowNs)) {
        leaveGroup(nowNs);
    }
}

void TimeReceiver::leaveGroup(uint64_t nowNs) {
    const double quiet = seconds(nowNs - silence_.lastHeardNs());
    if (silence_.rejoining(nowNs)) {
        AES67_NOTICEF("PTP: no PTP multicast from the network on '%s' for %.0f s: joining %s again, at most every "
                      "%.0f s until some comes. If this repeats, run aes67ctl doctor --interface %s",
                      interfaceName_.c_str(), quiet, config_.group.c_str(), config_.rejoinEverySeconds,
                      interfaceName_.c_str());
    }
    // Both leave before either joins: the kernel reports nothing while one of
    // them is in the group. joinGroupAgain() follows on a later pass, not
    // here: a join straight after a leave can cancel it (Socket::joinGroup)
    joinDueNs_ = nowNs + nanos(config_.rejoinGapSeconds);
    std::string failure;
    const bool eventLeft = event_.leaveGroup(&failure);
    const bool generalLeft = general_.leaveGroup(&failure);
    // The peer delay group goes with it. Without peerDelay these two are closed, and this does nothing
    const bool peerEventLeft = peerEvent_.leaveGroup(&failure);
    const bool peerGeneralLeft = peerGeneral_.leaveGroup(&failure);
    leftGroup_ = eventLeft && generalLeft && peerEventLeft && peerGeneralLeft;
    if (!leftGroup_) logRejoinFailure(failure);
}

void TimeReceiver::joinGroupAgain(uint64_t nowNs) {
    std::string failure;
    const bool eventJoined = event_.joinGroup(&failure);
    const bool generalJoined = general_.joinGroup(&failure);
    const bool peerEventJoined = peerEvent_.joinGroup(&failure);
    const bool peerGeneralJoined = peerGeneral_.joinGroup(&failure);
    if (!eventJoined || !generalJoined || !peerEventJoined || !peerGeneralJoined) {
        joinDueNs_ = nowNs + nanos(config_.rejoinGapSeconds);
        logRejoinFailure(failure);
        return;
    }
    joinDueNs_.reset();
    silence_.rejoined(nowNs);
    if (!leftGroup_) return;  // one never left, so nothing was reported: the next rejoin tries again
    ++counters_.rejoins;
    rejoinFailureLogged_ = false;
}

void TimeReceiver::logRejoinFailure(const std::string& failure) {
    if (rejoinFailureLogged_) return;
    rejoinFailureLogged_ = true;
    AES67_NOTICEF("PTP: cannot %s (on '%s'), retrying", failure.c_str(), interfaceName_.c_str());
}

void TimeReceiver::lookAtOtherDomains(uint64_t nowNs) {
    // Also while this Mac is the grandmaster: devices on the other domain don't follow it (#602)
    if (otherDomains_.update(nowNs, master_.has_value())) {
        AES67_NOTICEF("PTP: %s", describe(otherDomains_.hint(), config_.domain, ownMaster_.active()).c_str());
    }
    // Without peerDelay the next path delay line says so. With it there is none, and no new
    // "locked" line either if the servo still holds the lock (#623)
    if (config_.peerDelay && master_ && otherDomains_.ownMasterToLog()) {
        AES67_NOTICEF("PTP: %s", describeOwnMaster(config_.domain).c_str());
    }
}

void TimeReceiver::handle(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress) {
    if (message.header.source.clock == self_.clock) return;  // from our own clock
    if (config_.peerDelay && message.header.type == MessageType::PdelayReq) {
        // In any domain: a link's delay is the same in all of them, and a
        // transparent clock may ask in another than its masters use
        answerPeerDelayReq(message, hostReceiveNs, sourceAddress);
        return;
    }
    if (message.header.domain != config_.domain) {
        if (BestMaster::usable(message)) {
            otherDomains_.heard(message.header.domain, message.announce->grandmasterIdentity,
                                message.header.logMessageInterval, nowNanos());
        }
        return;
    }
    switch (message.header.type) {
        case MessageType::Announce: onAnnounce(message, sourceAddress); break;
        case MessageType::Sync: onSync(message, hostReceiveNs); break;
        case MessageType::FollowUp: onFollowUp(message); break;
        case MessageType::DelayResp: onDelayResp(message, sourceAddress); break;
        case MessageType::DelayReq: answerDelayReq(message, hostReceiveNs, sourceAddress); break;
        case MessageType::PdelayResp:
        case MessageType::PdelayRespFollowUp: onPeerDelayAnswer(message, hostReceiveNs, sourceAddress); break;
        default: break;
    }
}

void TimeReceiver::onAnnounce(const Message& message, uint32_t sourceAddress) {
    // Even one BestMaster can't use: its sender is a master all the same
    lastAnnounceNs_ = nowNanos();
    timeToKeep_.announceHeard();
    if (!addresses_.onAnnounce(message.header.source, sourceAddress)) return;  // the master's identity from elsewhere
    ++counters_.announces;
    const uint64_t now = nowNanos();
    if (BestMaster::usable(message) && !bestMaster_->expects(message.announce->grandmasterIdentity)) {
        const auto line = grandmasterWatch_.ignored(*message.announce, ipv4Text(sourceAddress), now);
        if (line) AES67_NOTICEF("PTP: %s", line->c_str());
    }
    const bool wasFull = bestMaster_->wasFull();
    const bool changed = bestMaster_->onAnnounce(message, seconds(now));
    if (!wasFull && bestMaster_->wasFull()) {  // once from start to stop
        AES67_NOTICEF("PTP: the list of masters is full: over %zu announce on domain %u. If the network has fewer, a "
                      "device sends false Announces",
                      config_.bestMaster.maxForeignMasters, static_cast<unsigned>(config_.domain));
    }
    addresses_.forgetUntracked(*bestMaster_);
    if (changed) {
        masterChanged();
    } else if (master_ && message.header.source == *master_) {
        grandmasterChanged();
    }
    if (fromSelectedMaster(message)) silence_.masterHeard();
}

void TimeReceiver::masterChanged() {
    if (ownMaster_.active()) return;  // decideGrandmaster() calls again if we are to follow it
    const auto selected = bestMaster_->selected();
    master_ = selected ? std::optional<PortIdentity>(selected->sender) : std::nullopt;
    grandmaster_ = selected ? std::optional<ClockIdentity>(selected->announce.grandmasterIdentity) : std::nullopt;
    pendingGrandmaster_.reset();
    addresses_.select(master_);
    pairer_.reset();
    delayTimes_.clear();
    pathCheck_.reset();
    route_.reset();
    pathDelayMonitor_.reset();
    if (!master_) {
        servo_->holdover(nowNanos());  // keep the line until a master returns
        return;
    }
    noteGrandmaster();
    if (servoMaster_ && servoGrandmaster_ != grandmaster_) {
        AES67_LOGF("PTP: new grandmaster %s: new timeline", grandmaster_->toString().c_str());
        newTimeline();  // a different grandmaster's time
    } else if (servoMaster_ && *servoMaster_ != *master_) {
        // The same grandmaster by another sender: two boundary clocks are
        // separate clocks, so the line is kept only if this sender's Syncs
        // and Delay_Req exchanges show it is close enough (keptPathDelay).
        // Only a locked line is worth keeping, and with peerDelay there are no such exchanges
        if (servo_->state() != Servo::State::Acquiring && !config_.peerDelay) {
            pathCheck_.emplace();
        } else {
            newTimeline();
        }
    }
    logDelayInterval_ = 0;
    scheduleDelayRequest(nowNanos());
}

void TimeReceiver::grandmasterChanged() {
    // The selected sender's Announces name another grandmaster: a boundary
    // clock that now forwards another grandmaster's time. BestMaster sees
    // no change, as it keys on the sender. Two Announces in a row must name
    // it, as two qualify a new master, so one stray or forged Announce does
    // not throw the timeline away. A forger sending from the master's own
    // address can still keep doing so: Announces are not authenticated
    const auto selected = bestMaster_->selected();
    if (!selected) return;
    const ClockIdentity named = selected->announce.grandmasterIdentity;
    if (named == grandmaster_) {
        pendingGrandmaster_.reset();
        return;
    }
    if (pendingGrandmaster_ != named) {
        pendingGrandmaster_ = named;
        return;
    }
    pendingGrandmaster_.reset();
    grandmaster_ = named;
    noteGrandmaster();
    pairer_.reset();
    delayTimes_.clear();
    pathCheck_.reset();
    route_.reset();
    pathDelayMonitor_.reset();
    if (servoMaster_) {
        AES67_LOGF("PTP: %s now forwards grandmaster %s: new timeline", master_->clock.toString().c_str(),
                   grandmaster_->toString().c_str());
        newTimeline();
    }
    logDelayInterval_ = 0;
    scheduleDelayRequest(nowNanos());
}

void TimeReceiver::noteGrandmaster() {
    const auto& previous = grandmasterWatch_.followed();
    const bool stillAnnounced = previous && bestMaster_->announced(*previous, seconds(nowNanos()));
    if (grandmasterWatch_.following(*bestMaster_->selected(), stillAnnounced)) ++counters_.grandmasterChanges;
}

void TimeReceiver::newTimeline() {
    servo_->reset();
    servoMaster_.reset();
    servoGrandmaster_.reset();
    pathDelayMonitor_.reset();
}

void TimeReceiver::useSync(const SyncSample& sample) {
    if (pathCheck_) {
        checkPath(sample);
        return;
    }
    servo_->onSync(sample.hostReceiveNs, sample.preciseOriginNs, sample.correctionNs);
    timeCheck_.onSync(sample.hostReceiveNs, sample.preciseOriginNs, sample.correctionNs);
    servoMaster_ = master_;
    servoGrandmaster_ = grandmaster_;
}

void PathCheck::onSync(double error) {
    if (syncs == 0 || error > syncErrors[0]) {
        syncErrors[1] = syncs == 0 ? error : syncErrors[0];
        syncErrors[0] = error;
    } else if (syncs == 1 || error > syncErrors[1]) {
        syncErrors[1] = error;
    }
    ++syncs;
}

void PathCheck::onDelay(double residual) {
    if (delays == 0 || residual < delayResiduals[0]) {
        delayResiduals[1] = delays == 0 ? residual : delayResiduals[0];
        delayResiduals[0] = residual;
    } else if (delays == 1 || residual < delayResiduals[1]) {
        delayResiduals[1] = residual;
    }
    ++delays;
}

std::optional<double> TimeReceiver::keptPathDelay(double syncError, double delayResidual, double heldPathDelayNs,
                                                  double thresholdNs) {
    // An exchange below a Sync is impossible for genuine messages (it would
    // need a negative path delay): forged or broken, so keep nothing
    if (!(delayResidual >= syncError)) return std::nullopt;
    // phase lies in [syncError - held, delayResidual - held]
    if (syncError - heldPathDelayNs < -thresholdNs || delayResidual - heldPathDelayNs > thresholdNs) {
        return std::nullopt;
    }
    // pathB lies in [0, (delayResidual - syncError) / 2]: within the
    // threshold of the held path delay at both ends
    // held > threshold: a pathB of 0 is always possible, and the steady
    // state on the new path would then be more than the threshold off
    const double pathBMax = (delayResidual - syncError) / 2.0;
    if (heldPathDelayNs > thresholdNs || pathBMax - heldPathDelayNs > thresholdNs) {
        return std::nullopt;
    }
    // The servo's time moves by carried - held with the change, so the
    // error just after it lies in [carried - delayResidual,
    // carried - syncError]: that range must lie within the threshold too
    const double carried = std::min(heldPathDelayNs, pathBMax);
    if (carried - syncError > thresholdNs || carried - delayResidual < -thresholdNs) {
        return std::nullopt;
    }
    return carried;
}

void TimeReceiver::checkPath(const SyncSample& sample) {
    const auto error = servo_->lockedLineError(sample.hostReceiveNs, sample.preciseOriginNs, sample.correctionNs);
    if (!error) {
        decidePath(std::nullopt);  // the line was lost meanwhile (holdover ran out): nothing to keep
        useSync(sample);
        return;
    }
    PathCheck& check = *pathCheck_;
    // The master repeating a Sync says nothing new: counted, one Sync sent 4
    // times would do for the check, and the repeats would use up the Syncs it
    // may wait for the exchanges (#358)
    const Servo::SyncTimes times{
        sample.hostReceiveNs, sample.preciseOriginNs + static_cast<uint64_t>(std::llround(sample.correctionNs))};
    if (check.syncs > 0 && servo_->repeats(times, check.lastSync)) return;
    check.lastSync = times;
    check.onSync(*error);
    if (check.syncs >= kPathCheckSyncs && check.delays >= kPathCheckDelays) {
        // Copied first: decidePath() resets pathCheck_
        const double syncError = check.syncErrors[1];
        const double delayResidual = check.delayResiduals[1];
        decidePath(keptPathDelay(syncError, delayResidual, servo_->pathDelayNs(), servo_->lockThresholdNs()));
        useSync(sample);
    } else if (check.syncs >= kPathCheckMaxSyncs) {
        decidePath(std::nullopt);  // the new sender does not answer Delay_Req: no way to judge the line
        useSync(sample);
    }
    // Otherwise the Sync is judged only: the servo does not take it
}

void TimeReceiver::checkPathDelay(uint64_t t3, uint64_t t4, double correctionNs) {
    const auto residual = servo_->lockedLineDelayResidual(t3, t4, correctionNs);
    if (!residual) {
        decidePath(std::nullopt);
        return;
    }
    PathCheck& check = *pathCheck_;
    check.onDelay(*residual);
    if (check.syncs >= kPathCheckSyncs && check.delays >= kPathCheckDelays) {
        // Copied first: decidePath() resets pathCheck_
        const double syncError = check.syncErrors[1];
        const double delayResidual = check.delayResiduals[1];
        decidePath(keptPathDelay(syncError, delayResidual, servo_->pathDelayNs(), servo_->lockThresholdNs()));
    }
}

void TimeReceiver::decidePath(std::optional<double> carriedPathDelay) {
    pathCheck_.reset();
    if (carriedPathDelay) {
        AES67_LOGF("PTP: grandmaster %s via %s: the line still holds, kept (path delay %.1f us)",
                   grandmaster_->toString().c_str(), master_->clock.toString().c_str(), *carriedPathDelay / 1000.0);
        // This can lower the path delay by up to held - carried (at most
        // the lock threshold) at once, past the capped fall. Meant: it is
        // another path, not the old one getting shorter
        servo_->changePath(*carriedPathDelay);
        servoMaster_ = master_;
        servoGrandmaster_ = grandmaster_;
    } else {
        AES67_LOGF("PTP: grandmaster %s via %s: the line cannot be kept, new timeline",
                   grandmaster_->toString().c_str(), master_->clock.toString().c_str());
        newTimeline();
    }
}

bool TimeReceiver::fromSelectedMaster(const Message& message) const {
    return master_ && message.header.source == *master_;
}

void TimeReceiver::onSync(const Message& message, uint64_t hostReceiveNs) {
    if (!fromSelectedMaster(message)) return;
    ++counters_.syncs;
    silence_.masterHeard();
    pathDelayMonitor_.syncReceived(nowNanos());
    servo_->setSyncInterval(message.header.logMessageInterval);
    const double correction = message.header.correctionNanoseconds();
    if (!message.header.twoStep()) {
        useSync(SyncSample{hostReceiveNs, message.timestamp.totalNanoseconds(), correction});
        return;
    }
    if (const auto sample = pairer_.onSync(message.header.sequenceId, hostReceiveNs, correction)) {
        useSync(*sample);
    }
}

void TimeReceiver::onFollowUp(const Message& message) {
    if (!fromSelectedMaster(message)) return;
    ++counters_.followUps;
    const uint64_t precise = message.timestamp.totalNanoseconds();
    const double correction = message.header.correctionNanoseconds();
    if (const auto sample = pairer_.onFollowUp(message.header.sequenceId, precise, correction)) {
        useSync(*sample);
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
    if (message.header.type == MessageType::PdelayReq) {
        peerDelay_.onLoopback(message.header.sequenceId, kernelReceiveNs);
    } else {
        delayTimes_.onLoopback(message.header.sequenceId, kernelReceiveNs);
    }
}

void TimeReceiver::onDelayResp(const Message& message, uint32_t sourceAddress) {
    const auto sequenceId = delayTimes_.sequenceId();
    if (!master_) return;
    const auto masterAddress = addresses_.selectedAddress();
    if (message.header.source == *master_ && message.requestingPort == self_ &&
        (!masterAddress || *masterAddress == sourceAddress)) {
        pathDelayMonitor_.masterAnswered(nowNanos());
    }
    if (!sequenceId) return;
    const auto check = checkDelayResp(message, sourceAddress, *master_, masterAddress, self_, *sequenceId);
    if (check != DelayRespCheck::Answers) noteRefusedDelayResp(message, sourceAddress);
    if (check == DelayRespCheck::NotOurs) return;
    if (check == DelayRespCheck::WrongAddress) {
        ignoreDelayResp("not from the master's address");  // the real answer may still come
        return;
    }
    ++counters_.delayResponses;
    route_.answered();
    if (delayTimes_.fromKernel()) ++counters_.kernelSendTimes;
    const uint64_t now = nowNanos();
    const uint64_t t3 = *delayTimes_.t3();
    const uint64_t t4 = message.timestamp.totalNanoseconds();
    const double correctionNs = message.header.correctionNanoseconds();
    timeCheck_.onDelay(t3, t4, correctionNs);
    if (pathCheck_) {
        // Only judges whether the line can be kept: not a measurement yet
        checkPathDelay(t3, t4, correctionNs);
        pathDelayMonitor_.restartRun();
    } else if (!servo_->onDelay(t3, t4, correctionNs)) {
        ignoreDelayResp("implausible path delay");
        if (pathDelayMonitor_.implausible(now)) logPathDelay(now);
    } else if (!servo_->estimate() || servo_->pathDelayNs() <= 0.0) {
        pathDelayMonitor_.restartRun();  // kept until there is a line to measure it against
    } else if (pathDelayMonitor_.used(now)) {
        logPathDelay(now);
    }
    delayTimes_.clear();
    // The master says how often it wants Delay_Req (logMinDelayReqInterval)
    const int8_t log = message.header.logMessageInterval;
    if (log != kUnspecifiedLogInterval) {
        logDelayInterval_ = std::clamp(log, kMinLogDelayInterval, kMaxLogDelayInterval);
    }
}

void TimeReceiver::noteRefusedDelayResp(const Message& message, uint32_t sourceAddress) {
    // Multicast answers to other receivers are not refusals. Nor can any be
    // judged while the master's address is unknown, just after reopen()
    const auto masterAddress = addresses_.selectedAddress();
    if (!message.requestingPort || *message.requestingPort != self_ || !masterAddress) return;
    using Refusal = PathDelayMonitor::Refusal;
    const Refusal reason = message.header.source != *master_ ? Refusal::OtherPort
        : sourceAddress != *masterAddress                    ? Refusal::WrongAddress
                                                             : Refusal::WrongSequence;
    pathDelayMonitor_.refused(reason);
}

void TimeReceiver::fellBackToMulticast() {
    const int error = route_.sendError();
    const std::string lastError = error == 0 ? "" : std::string(" (last send error: ") + std::strerror(error) + ")";
    AES67_NOTICEF("PTP: %zu unicast Delay_Req to %s unanswered or not sent over %.0f s%s: sending them multicast",
                  config_.unicastFallbackAfter, master_->clock.toString().c_str(), config_.unicastFallbackSeconds,
                  lastError.c_str());
    pathDelayMonitor_.restartRun();  // the multicast ones get their own chance to be answered
}

void TimeReceiver::judgeLastDelayReq(uint64_t nowNs) {
    if (lastRequestUnicast_ && delayTimes_.sequenceId() && route_.unanswered(*delayTimes_.t3(), nowNs)) {
        fellBackToMulticast();
        return;
    }
    if (pathCheck_ || !addresses_.selectedAddress()) {
        // The servo takes no answer during the check, and none counts
        // without the master's address: silence means nothing in either
        pathDelayMonitor_.restartRun();
        return;
    }
    if (pathDelayMonitor_.nextRequestDue(nowNs)) logPathDelay(nowNs);
}

void TimeReceiver::logPathDelay(uint64_t nowNs) {
    // aes67ctl status shows the last of these lines
    AES67_NOTICEF("PTP: path delay: %s", describe(pathDelayMonitor_.report(), master_->clock.toString(),
                                                  servo_->pathDelayNs(), nowNs).c_str());
}

void TimeReceiver::ignoreDelayResp(const char* reason) {
    ++ignoredDelayResps_;
    const uint64_t now = nowNanos();
    if (ignoredDelayRespLogNs_ != 0 && now - ignoredDelayRespLogNs_ < kIgnoredLogIntervalNs) return;
    // With peerDelay no Delay_Req goes out, so all of them are of the other kind
    AES67_LOGF("PTP: ignored %llu %s since the last report (latest: %s)",
               static_cast<unsigned long long>(ignoredDelayResps_), config_.peerDelay ? "Pdelay_Resp" : "Delay_Resp",
               reason);
    ignoredDelayResps_ = 0;
    ignoredDelayRespLogNs_ = now;
}

void TimeReceiver::scheduleDelayRequest(uint64_t fromNs) {
    // Spread around the interval so many receivers do not send in step
    std::uniform_real_distribution<double> spread(0.5, 1.5);
    nextDelayNs_ = fromNs + static_cast<uint64_t>(std::ldexp(1e9, logDelayInterval_) * spread(random_));
}

void TimeReceiver::sendDelayRequestIfDue(uint64_t nowNs) {
    // No point measuring the delay before there is a line to measure it
    // against: the servo follows this master, or is checking whether its
    // line can be kept for it
    if (config_.peerDelay || !master_ || (servoMaster_ != master_ && !pathCheck_) || nowNs < nextDelayNs_) {
        return;
    }
    judgeLastDelayReq(nowNs);
    const auto masterAddress = addresses_.selectedAddress();
    const bool unicast = config_.unicastDelayRequests && masterAddress.has_value() && !route_.fallenBack();
    const auto request = buildDelayReq(self_, config_.domain, delaySequence_, unicast);
    const uint64_t beforeNs = nowNanos();
    const bool sent = unicast
        ? event_.sendTo(*masterAddress, config_.eventPort, request.data(), request.size())
        : event_.sendTo(config_.group, config_.eventPort, request.data(), request.size());
    const uint64_t afterNs = nowNanos();
    const int sendError = sent ? 0 : errno;  // nowNanos() makes no system call that could change it
    if (sent) {
        delayTimes_.sent(delaySequence_, beforeNs, afterNs);
        ++counters_.delayRequests;
        pathDelayMonitor_.sent(afterNs);
    } else {
        delayTimes_.clear();
        const bool fallsBack = unicast && route_.unanswered(nowNs, nowNs, sendError);  // no answer can come (#351)
        if (pathDelayMonitor_.sendFailed(sendError, nowNs, fallsBack)) logPathDelay(nowNs);
        if (fallsBack) fellBackToMulticast();
    }
    lastRequestUnicast_ = sent && unicast;
    ++delaySequence_;
    scheduleDelayRequest(nowNs);
}

void TimeReceiver::sendPeerDelayRequestIfDue(uint64_t nowNs) {
    // With or without a master, so that the delay is known when one comes
    if (!config_.peerDelay || nowNs < nextPeerRequestNs_) return;
    nextPeerRequestNs_ = nowNs + kPeerRequestIntervalNs;
    peerDelay_.nextRequestDue(nowNs);
    const uint16_t sequence = peerSequence_++;
    const auto request = buildPdelayReq(self_, config_.domain, sequence);
    const uint64_t beforeNs = nowNanos();
    if (event_.sendTo(config_.peerGroup, config_.eventPort, request.data(), request.size())) {
        peerDelay_.sent(sequence, beforeNs, nowNanos());
    } else {
        peerDelay_.sendFailed(errno, nowNs);
    }
    logPeerDelay();
}

void TimeReceiver::answerPeerDelayReq(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress) {
    PdelayAnswerLimit& limit =
        peerDelay_.isNeighbour(message.header.source, sourceAddress) ? neighbourAnswers_ : otherPeerAnswers_;
    if (!limit.allow(nowNanos())) return;
    // Two-step, with both times from our host clock, and the request's
    // correction field in the Follow_Up (11.4.3). The send time is read just
    // before sendto(), as t3 of a Delay_Req is: too early only makes the link
    // look longer to the neighbour
    const uint8_t domain = message.header.domain;
    const uint16_t sequence = message.header.sequenceId;
    const auto answer =
        buildPdelayResp(self_, domain, sequence, true, timestampOf(hostReceiveNs), message.header.source);
    const uint64_t sentNs = nowNanos();
    // Unanswered if it can't be sent: the neighbour asks again
    if (!event_.sendTo(config_.peerGroup, config_.eventPort, answer.data(), answer.size())) return;
    const auto followUp = buildPdelayRespFollowUp(self_, domain, sequence, timestampOf(sentNs), message.header.source,
                                                  message.header.correction);
    general_.sendTo(config_.peerGroup, config_.generalPort, followUp.data(), followUp.size());
}

void TimeReceiver::onPeerDelayAnswer(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress) {
    if (!config_.peerDelay) return;
    const auto outcome = message.header.type == MessageType::PdelayResp
        ? peerDelay_.onResponse(message, self_, sourceAddress, hostReceiveNs)
        : peerDelay_.onFollowUp(message, self_, sourceAddress);
    logPeerDelay();
    if (outcome == PeerDelay::Outcome::TooLong) ignoreDelayResp("over 0.5 ms, too long for one link");
    if (outcome == PeerDelay::Outcome::Implausible) ignoreDelayResp("implausible path delay or turnaround");
    if (outcome == PeerDelay::Outcome::OtherPort && !otherPeerLogged_) {
        otherPeerLogged_ = true;
        AES67_NOTICEF("PTP: peer delay: more than one port answers Pdelay_Req, the latest %s at %s: a device on the "
                      "way does not support peer-to-peer delay, or an answer is forged",
                      message.header.source.clock.toString().c_str(), ipv4Text(sourceAddress).c_str());
    }
}

void TimeReceiver::logPeerDelay() {
    const auto state = peerDelay_.state();
    const auto& neighbour = peerDelay_.neighbour();
    if (state == loggedPeerState_ && neighbour == loggedNeighbour_) return;
    if (neighbour != loggedNeighbour_) otherPeerLogged_ = false;
    loggedPeerState_ = state;
    loggedNeighbour_ = neighbour;
    if (state == PeerDelay::State::Measured) {
        AES67_NOTICEF("PTP: peer delay: being measured, %s at %s answers Pdelay_Req",
                      neighbour->port.clock.toString().c_str(), ipv4Text(neighbour->address).c_str());
        return;
    }
    const auto delay = peerDelay_.delayNs();
    char meanwhile[64] = "without a path delay";
    if (delay) std::snprintf(meanwhile, sizeof(meanwhile), "with the last path delay, %.1f us", *delay / 1000.0);
    const int error = peerDelay_.sendError();
    AES67_NOTICEF("PTP: peer delay: %s%s; carrying on %s",
                  error == 0 ? "no usable answer to Pdelay_Req" : "cannot send Pdelay_Req: ",
                  error == 0 ? "" : std::strerror(error), meanwhile);
}

void TimeReceiver::decideGrandmaster(uint64_t nowNs) {
    if (!config_.grandmaster) return;
    const auto selected = bestMaster_->selected();
    if (ownMaster_.active()) {
        // Another Mac doing the same may be the worse one: then it stops, not we
        if (!selected || BestMaster::compare(*selected, ownMaster_.candidate(self_)) >= 0) return;
        AES67_NOTICEF("PTP: grandmaster %s is on domain %u: this Mac stops being the grandmaster",
                      selected->announce.grandmasterIdentity.toString().c_str(),
                      static_cast<unsigned>(config_.domain));
        ownMaster_.end();
        ++generationBase_;  // its time, not ours: a new timeline
        masterChanged();
        return;
    }
    // Not during holdover, which keeps the last master's time in case it returns
    const uint64_t asleepNs = hostTimeAsleepNanos();
    const uint64_t waitNs =
        timeToKeep_.waitNs(nanos(config_.grandmasterAfterSeconds), config_.logAnnounceInterval, nowNs, asleepNs);
    if (selected || servo_->state() != Servo::State::Acquiring || nowNs < lastAnnounceNs_ + waitNs) return;
    newTimeline();
    grandmasterWatch_.forget();
    groupSendFailures_.begin();
    if (timeToKeep_.beginWith(ownMaster_, nowNs, asleepNs)) {
        AES67_NOTICEF("PTP: this Mac goes on with %s",
                      timeToKeep_.own() ? "the time it gave out before" : "the time of the grandmaster it followed");
    } else {
        ownMaster_.begin(nowNs, systemClockNanos(), asleepNs);
    }
}

void TimeReceiver::keepTime(uint64_t nowNs, uint64_t asleepNs) {
    if (!config_.grandmaster) return;
    if (ownMaster_.active()) {
        timeToKeep_.asMaster(ownMaster_, nowNs, asleepNs);
    } else {
        timeToKeep_.asReceiver(servo_->state(), generationBase_ + servo_->generation(), followedTime(), nowNs,
                               asleepNs);
    }
}

void TimeReceiver::checkTime(uint64_t nowNs, uint64_t asleepNs) {
    // Host time stands still in sleep and the master's goes on: the packets from before it no longer fit
    const bool hasSlept = asleepNs >= checkedAsleepNs_ + OwnMaster::kShortestSleepNs;
    if (hasSlept) checkedAsleepNs_ = asleepNs;
    // The servo has the time of master_. While pathCheck_ is set it still has another sender's
    const bool isFollowing = master_ && servoMaster_ == master_;
    if (hasSlept || !isFollowing) timeCheck_.forget();
    if (!isFollowing) return;
    TimeCheck::Following following;
    following.state = servo_->state();
    following.generation = servo_->generation();
    following.time = servo_->estimate();
    following.pathDelayNs = servo_->pathDelayNs();
    following.usesPeerDelay = config_.peerDelay;
    following.isLinkMeasured = peerDelay_.state() == PeerDelay::State::Measured && peerDelay_.delayNs();
    following.logDelayReqInterval = logDelayInterval_;
    timeCheck_.update(nowNs, following);
}

void TimeReceiver::followSleep(uint64_t asleepNs) {
    const uint64_t sleptNs = ownMaster_.addSleep(asleepNs);
    if (sleptNs == 0) return;
    // For this Mac's streams it is a new timeline: published with the new time,
    // so the offset is picked again once. On the network nothing starts again.
    // We don't listen for another master first: any real grandmaster wins after
    // two Announces, and followers that hold over are waiting for our Syncs
    ++generationBase_;
    AES67_NOTICEF("PTP: this Mac slept for %.1f s: its time as the grandmaster moves on by that", seconds(sleptNs));
}

void TimeReceiver::sendAsGrandmaster(uint64_t nowNs) {
    if (!ownMaster_.active()) return;
    if (ownMaster_.announceDue(nowNs)) {
        const Candidate own = ownMaster_.candidate(self_);
        sendToGroup(general_, config_.generalPort,
                    buildAnnounce(self_, config_.domain, announceSequence_++, own.logAnnounceInterval, own.announce),
                    SendFailures::Kind::Announce);
    }
    if (ownMaster_.syncDue(nowNs)) {
        const uint16_t sequence = syncSequence_++;
        const auto sync =
            buildSync(self_, config_.domain, sequence, OwnMaster::kLogSyncInterval, true, Timestamp{});
        const uint64_t t1 = nowNanos();
        const bool isSent = sendToGroup(event_, config_.eventPort, sync);
        const uint64_t afterNs = nowNanos();
        if (!isSent || !syncSendTime_.isGoodEnough(t1, afterNs)) return;
        sendToGroup(general_, config_.generalPort,
                    buildFollowUp(self_, config_.domain, sequence, OwnMaster::kLogSyncInterval,
                                  ownMaster_.timeAt(t1)));
    }
}

bool TimeReceiver::sendToGroup(Socket& socket, uint16_t port, const std::vector<uint8_t>& bytes,
                               SendFailures::Kind kind) {
    const bool isSent = socket.sendTo(config_.group, port, bytes.data(), bytes.size());
    const int error = isSent ? 0 : errno;
    if (const auto change = groupSendFailures_.sent(kind, isSent, nowNanos())) {
        AES67_NOTICEF("PTP: %s", describe(*change, interfaceName_, std::strerror(error)).c_str());
    }
    return isSent;
}

void TimeReceiver::answerDelayReq(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress) {
    if (!ownMaster_.active() || !delayAnswers_.allow(sourceAddress, hostReceiveNs, nowNanos())) return;
    // The way it came: unicast to a slave in hybrid mode, else to the group.
    // The answer carries the request's correction field (IEEE 1588-2008 11.3).
    // Only one to the group gives an interval (13.3.2.11, table 24)
    const bool unicast = message.header.unicast();
    const int8_t logInterval = unicast ? kUnspecifiedLogInterval : OwnMaster::kLogDelayReqInterval;
    const auto answer = buildDelayResp(self_, config_.domain, message.header.sequenceId,
                                       logInterval, ownMaster_.timeAt(hostReceiveNs),
                                       message.header.source, message.header.correction, unicast);
    if (unicast) {
        // Unanswered if it can't be sent: the slave asks again
        general_.sendTo(sourceAddress, config_.generalPort, answer.data(), answer.size());
    } else {
        sendToGroup(general_, config_.generalPort, answer);
    }
}

} // namespace Ptp
} // namespace AES67
