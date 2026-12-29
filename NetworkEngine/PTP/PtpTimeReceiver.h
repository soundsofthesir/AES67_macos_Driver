/// @file PtpTimeReceiver.h
/// @brief A PTP time receiver on real sockets, which can be the grandmaster if there is none.

#pragma once

#include "PtpAnswerLimit.h"
#include "PtpBestMaster.h"
#include "PtpDelayReqTimes.h"
#include "PtpGrandmasterWatch.h"
#include "PtpMessages.h"
#include "PtpOtherDomains.h"
#include "PtpOwnMaster.h"
#include "PtpOwnSends.h"
#include "PtpPathDelayMonitor.h"
#include "PtpPeerDelay.h"
#include "PtpServo.h"
#include "PtpSilence.h"
#include "PtpSocket.h"
#include "PtpSyncPairer.h"
#include "PtpTimeCheck.h"
#include "PtpTimeToKeep.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>

namespace AES67 {
namespace Ptp {

/// The address each master announces from, and the one the selected master's
/// Delay_Resps must come from. That one is fixed when the master is selected:
/// anyone can copy a master's identity into an Announce, so a later Announce
/// with it from another address does not move it. Only selecting a master
/// again does (#149). Such an Announce is dropped before it reaches
/// BestMaster too: a short announce interval in it would otherwise time the
/// real master out, and the forger's next Announces would select it again at
/// the forger's address (#313). A master that really moves stops announcing
/// from its old address, times out and is selected again at the new one.
/// A filter, not authentication: it does not stop a host that sends from the
/// master's own address. It keeps addresses only for masters BestMaster
/// tracks (forgetUntracked), so it is bounded by maxForeignMasters: Announces
/// with many new identities cannot grow it.
class MasterAddresses {
public:
    /// @return false if the Announce must be dropped: the selected master's
    /// identity from an address other than the one it is held to.
    bool onAnnounce(const PortIdentity& sender, uint32_t address) {
        if (selected_ && *selected_ == sender) {
            // Selected with no address known (TimeReceiver::reopen() cleared
            // it): its next Announce pins one, as selection does
            if (!address_) address_ = address;
            return *address_ == address;
        }
        latest_[sender] = address;
        return true;
    }
    /// Call on every change of the selected master; the same master again changes nothing.
    void select(const std::optional<PortIdentity>& master) {
        if (master && selected_ && *master == *selected_) return;
        selected_ = master;
        address_.reset();
        if (!master) return;
        const auto found = latest_.find(*master);
        if (found != latest_.end()) address_ = found->second;
    }
    /// Drop the addresses of masters BestMaster no longer tracks, or never
    /// took. Call after every BestMaster onAnnounce and tick. The selected
    /// master's pinned address is kept apart and is not affected.
    void forgetUntracked(const BestMaster& bestMaster) {
        for (auto it = latest_.begin(); it != latest_.end();) {
            it = bestMaster.tracks(it->first) ? std::next(it) : latest_.erase(it);
        }
    }
    /// How many masters' addresses are held
    std::size_t size() const { return latest_.size(); }
    /// The selected master's address (network byte order), if it has one
    std::optional<uint32_t> selectedAddress() const { return address_; }
    void clear() { *this = MasterAddresses{}; }
    /// Forget every address but keep the selected master, whose next
    /// Announce pins its address again: after the interface changed, the
    /// master may be reached at another address
    void forgetAddresses() {
        latest_.clear();
        address_.reset();
    }

private:
    std::map<PortIdentity, uint32_t> latest_;  // each master's IPv4 address, from its Announces
    std::optional<PortIdentity> selected_;
    std::optional<uint32_t> address_;
};

/// Where hybrid mode sends Delay_Req. Unicast to the master until that
/// many in a row go unanswered, over at least minSilenceNs from the first
/// of them, then multicast until the master changes. A request counts as
/// unanswered when the next one is sent before its answer came, or at once
/// if it could not be sent, as with no route to the master (#351); the time
/// keeps a master that answers a little late, or a fast Delay_Req rate, from
/// tripping it. With another PTP stack on the same port (both sockets bind
/// 319/320 with SO_REUSEPORT), the kernel hands a unicast Delay_Resp to only
/// one of them, so it may never reach us; a multicast one reaches every socket.
class DelayReqRoute {
public:
    /// @param unansweredLimit 0 never falls back.
    DelayReqRoute(std::size_t unansweredLimit, uint64_t minSilenceNs)
        : limit_(unansweredLimit), minSilenceNs_(minSilenceNs) {}
    bool fallenBack() const { return fallenBack_; }
    /// A unicast Delay_Req sent at sentNs went unanswered, or could not be sent then.
    /// @param sendError Why it could not be sent (errno); 0 if it was sent.
    /// @return true if this one makes the fallback.
    bool unanswered(uint64_t sentNs, uint64_t nowNs, int sendError = 0) {
        if (fallenBack_ || limit_ == 0) return false;
        if (unanswered_++ == 0) {
            firstSentNs_ = sentNs;
            sendError_ = 0;
        }
        if (sendError != 0) sendError_ = sendError;
        if (unanswered_ < limit_ || nowNs - firstSentNs_ < minSilenceNs_) return false;
        fallenBack_ = true;
        return true;
    }
    /// The latest send error among the requests that made the fallback; 0 if all were sent
    int sendError() const { return sendError_; }
    void answered() { unanswered_ = 0; }
    /// A new master, or a new grandmaster or interface: try unicast again
    void reset() {
        unanswered_ = 0;
        fallenBack_ = false;
    }

private:
    std::size_t limit_;
    uint64_t minSilenceNs_;
    std::size_t unanswered_{0};
    uint64_t firstSentNs_{0};
    int sendError_{0};
    bool fallenBack_{false};
};

/// What the TimeReceiver has measured of another sender of the same grandmaster,
/// to decide whether the line can be kept for it (TimeReceiver::keptPathDelay()).
/// Not nested in TimeReceiver: clang with libstdc++ can't make a std::optional's
/// value there, as the default member values aren't known until the class ends.
struct PathCheck {
    std::size_t syncs{0};
    std::size_t delays{0};
    Servo::SyncTimes lastSync;   // the last one counted
    double syncErrors[2]{};      // the two highest, highest first
    double delayResiduals[2]{};  // the two lowest, lowest first
    void onSync(double error);
    void onDelay(double residual);
};

/// Listens for a PTP master on one interface and models its clock in host
/// time. Announces pick the master (BestMaster); Sync and Follow_Up give
/// t1 and t2, Delay_Req and Delay_Resp give t3 and t4 (end-to-end); the
/// Servo turns them into a line. Delay_Req goes to the PTP group, or to the
/// master's own address in hybrid mode. A Delay_Resp counts only from the
/// address the master announced from when it was selected (MasterAddresses).
///
/// The servo's timeline belongs to a grandmaster, not to the sender of the
/// Syncs. A new grandmaster identity from another sender, or in two
/// Announces in a row from the same sender, resets the servo and starts a
/// new generation. Another sender of the same grandmaster (a redundant
/// boundary clock) is checked first: its Syncs and Delay_Req exchanges are
/// measured against the locked line without being used, and the line is
/// kept only if keptPathDelay() finds that, whatever the queueing, the new
/// sender's time is within the lock threshold of the line's time and its
/// path delay within the lock threshold of the held one. Otherwise the
/// servo resets as for a new grandmaster.
///
/// Receive times are kernel timestamps. macOS has no transmit timestamps, so
/// t3 is the time read just before sendto(). An early t3 only makes a delay
/// look longer, which the servo's minimum filter discards. With
/// Config::kernelSendTimes on, t3 is instead the kernel receive stamp on our
/// own multicast Delay_Req looped back from our own address, when it falls
/// within the sendto() call (DelayReqTimes). That stamp is taken on the
/// kernel's input thread, so it may be later than the real send time: a
/// late t3 makes the delay look shorter, and the minimum filter keeps such
/// values. It stays off by default until it is measured on hardware (#143).
///
/// When nothing has come from the network for a while, the thread leaves the
/// PTP group and joins it again, in case a switch has stopped forwarding it
/// (SilenceWatch, #197). The servo, the master and the sockets stay, so the
/// timeline goes on if the same master comes back while the servo holds over.
///
/// Messages from other domains are not used, but their Announces are
/// remembered: when our domain has had no master for a while, the log and the
/// status name a domain that has one (OtherDomains, #321), also while this Mac
/// is the grandmaster (#602). The receiver never changes domain itself.
///
/// With Config::grandmaster on, the Mac becomes the grandmaster itself when our
/// domain has had no Announce for grandmasterAfterSeconds and any holdover is
/// over (OwnMaster, #380). It then sends Announce and Sync and answers
/// Delay_Req, and the status gives its own time, as locked. It still listens:
/// once BestMaster selects a master that is better than the Mac, which every
/// other grandmaster is, it stops sending and follows that one on a new timeline.
/// A Sync's time (t1) is read just before sendto(), as t3 is: too early only
/// looks like a delay on the way. If sendto() took too long, the Sync gets no
/// Follow_Up (SyncSendTime, #602). It does not start while any grandmaster
/// announces on our domain, also one that Config::bestMaster does not expect,
/// but once it has started only an expected one makes it stop (#150). After the
/// Mac has slept it goes on at once, with its time moved on by the sleep (#563).
/// When it starts, its time goes on from the one it gave out before or from the
/// master it followed, and it waits for less long if it was the grandmaster a
/// moment ago (TimeToKeep, #601).
///
/// With Config::peerDelay on, the delay is measured peer to peer instead
/// (PeerDelay, #349): to the neighbouring port and not to the master. No
/// Delay_Req goes out. The transparent clocks on the way add their own link
/// delays to the Syncs' correction fields, so only the last link is left. The
/// servo then runs without a path delay, and publish() adds the link delay to
/// its time. We also answer the neighbour's Pdelay_Req, always. These messages
/// have a multicast group of their own, on two more sockets that open, leave,
/// join and close with the others. The line is never kept for another sender
/// of the same grandmaster: without a Delay_Req nothing shows how far its time
/// can be above the line.
///
/// Beside the servo's state the status says whether the last packets confirm its
/// time (TimeCheck). That gets the same packets as the servo and changes nothing
/// in it. While another sender's time is still being measured, after the Mac has
/// slept, and after the sockets were opened again, the time isn't confirmed.
///
/// One thread does all the work; status() may be called from any thread.
class TimeReceiver {
public:
    struct Config {
        std::string networkInterface;      // as streams store it: "en0", an address, or "" (auto)
        uint8_t domain{0};
        std::string group{"224.0.1.129"};
        uint16_t eventPort{319};
        uint16_t generalPort{320};
        bool unicastDelayRequests{false};  // hybrid mode
        std::size_t unicastFallbackAfter{4};  // unanswered or unsent unicast Delay_Reqs before multicast; 0 never
        double unicastFallbackSeconds{4.0};   // and for at least this long
        bool peerDelay{false};             // peer-to-peer delay, not end to end; unicastDelayRequests has no effect
        std::string peerGroup{"224.0.0.107"};  // link-local: no router forwards it
        bool kernelSendTimes{false};       // t3 from our looped-back Delay_Req's kernel stamp (#122)
        double rejoinAfterSeconds{10.0};   // nothing heard for this long: leave the group and join it again
        double rejoinEverySeconds{30.0};   // at least this long from joining again to the next leave
        double rejoinGapSeconds{1.0};      // from leaving to joining, and between tries while joining fails
        double otherDomainAfterSeconds{10.0};  // no master for this long: name another domain that has one
        bool grandmaster{false};           // be the grandmaster when our domain has none (#380)
        // No Announce on our domain for this long first. Longer than the slowest
        // Announce interval (16 s), and than rejoinAfterSeconds and the gap, so a
        // master that a switch stopped forwarding has a chance to be heard again
        double grandmasterAfterSeconds{20.0};
        int8_t logAnnounceInterval{1};     // of our own Announces: one every 2 s
        uint8_t ttl{1};
        uint8_t dscp{kDscpPtp};            // on both sockets' packets
        std::optional<ClockIdentity> identity;  // default: from the interface's MAC address
        Servo::Config servo;
        TimeCheck::Config timeCheck;
        BestMaster::Config bestMaster;     // domain and self are set from the fields above
    };

    struct Status {
        Servo::State state{Servo::State::Acquiring};
        uint32_t generation{0};
        std::optional<Servo::Estimate> estimate;
        std::optional<Candidate> master;
        // The master's grandmaster once confirmed: a new one behind the same
        // sender counts after two Announces in a row, when the servo resets
        std::optional<ClockIdentity> grandmaster;
        bool isGrandmaster{false};  // this Mac is the grandmaster: master, grandmaster and estimate are its own
        double pathDelayNs{0.0};  // with peerDelay, that of the link to the neighbour
        bool isTimeConfirmed{false};  // TimeCheck::isConfirmed(), only while Locked. This Mac's own time always is
        std::optional<double> largestErrorNs;  // TimeCheck::largestErrorNs()
        uint64_t syncs{0};
        uint64_t followUps{0};
        uint64_t delayRequests{0};
        uint64_t kernelSendTimes{0};  // Delay_Resps answered with a t3 from the looped-back kernel stamp
        uint64_t delayResponses{0};
        uint64_t announces{0};
        uint64_t grandmasterChanges{0};  // from one followed to another, not counting this Mac (#150)
        uint64_t rejoins{0};  // times both sockets left the PTP group after a silence and joined it again
        PathDelayMonitor::Report pathDelayReport;  // since the driver started on this master and grandmaster
        bool multicastFallback{false};  // hybrid mode gave up on unicast Delay_Req for this master
        // The time this Mac gives out, or gave out last, as the grandmaster: for OwnTimeFile (#601)
        std::optional<OwnTime> ownTime;
        // Another domain with Announces, while ours has had no master but this Mac for otherDomainAfterSeconds
        std::optional<OtherDomain> otherDomain;
        std::optional<std::string> ignoredGrandmaster;  // GrandmasterWatch::ignoredNow()
        std::string networkInterface;  // the name of the one the sockets are on; empty if the kernel chose it
    };

    explicit TimeReceiver(Config config);
    ~TimeReceiver();
    TimeReceiver(const TimeReceiver&) = delete;
    TimeReceiver& operator=(const TimeReceiver&) = delete;

    /// Open the sockets and start the thread.
    /// @return false if the interface does not exist or a socket cannot be opened.
    bool start();
    /// If this Mac becomes the grandmaster as `identity`, it goes on with this
    /// time, from before a restart of Core Audio (#601). Call before start().
    void resume(const std::string& identity, const OwnTime& time) { timeToKeep_.resume(identity, time); }
    /// Close the sockets and end the thread. If this Mac was the grandmaster, it no longer is.
    void stop();

    /// Open the sockets again on the interface as it is now (a new index or
    /// address), keeping the servo, which holds over meanwhile, and the
    /// master. If this Mac is the grandmaster, it stays it, with the same
    /// time. Starts afresh if not running.
    /// @return false, stopped, if the sockets cannot be opened.
    bool reopen();

    /// Why the last start() failed, e.g. "bind port 319: Address already in use"; empty if none
    const std::string& startFailure() const { return startFailure_; }

    Status status() const;
    PortIdentity identity() const { return self_; }

    /// How a Delay_Resp relates to the Delay_Req we have outstanding.
    enum class DelayRespCheck {
        Answers,       // from the master we follow, for our port and sequence number
        NotOurs,       // another master's, another receiver's, or a stale one
        WrongAddress,  // ours by its fields, but not from the address the master announces from
    };
    /// @param masterAddress The address the master announced from when selected (network byte order).
    static DelayRespCheck checkDelayResp(const Message& message, uint32_t sourceAddress, const PortIdentity& master,
                                         std::optional<uint32_t> masterAddress, const PortIdentity& self,
                                         uint16_t sequenceId);

    /// The DSCP on the event and general sockets' packets, as the kernel
    /// reports it; -1 while not started.
    int eventDscp() const { return event_.isOpen() ? dscpOf(event_.fd()) : -1; }
    int generalDscp() const { return general_.isOpen() ? dscpOf(general_.fd()) : -1; }

    /// Another sender of the same grandmaster: Syncs and Delay_Req
    /// exchanges measured before the line can be kept, and the most Syncs
    /// to wait for the exchanges before giving up and resetting. A Sync and
    /// its repeats count once (#358)
    static constexpr std::size_t kPathCheckSyncs = 4;
    static constexpr std::size_t kPathCheckDelays = 4;
    static constexpr std::size_t kPathCheckMaxSyncs = 64;

    /// Whether a locked line may be kept for another sender of the same
    /// grandmaster, and the path delay to carry over if so.
    ///
    /// Against the kept line E (the old path's time less its path delay
    /// heldPathDelayNs), a Sync from the new sender lands at
    /// phase - pathB + heldPathDelay - queueing, and an exchange at
    /// phase + pathB + heldPathDelay + queueing, where phase is the new
    /// sender's time less the kept time and pathB its path delay. Queueing
    /// and pathB are never negative, so phase lies between
    /// syncError - heldPathDelay and delayResidual - heldPathDelay, and
    /// pathB between 0 and (delayResidual - syncError) / 2, whatever the
    /// queueing. Both ranges must lie within thresholdNs (pathB as a
    /// difference from heldPathDelay), or the line is not kept. A held
    /// path delay over thresholdNs is never kept, since pathB may be 0.
    /// The servo's time moves with the carried path delay, so the error
    /// just after the change, between carried - delayResidual and
    /// carried - syncError, must also lie within thresholdNs.
    ///
    /// @param syncError The second highest Sync error, and
    /// @param delayResidual the second lowest exchange residual: the least
    /// queued but one, so a single forged packet cannot decide.
    /// @return the path delay to carry over: the held one, or the upper
    /// bound on pathB if lower. Empty if the line must not be kept.
    static std::optional<double> keptPathDelay(double syncError, double delayResidual, double heldPathDelayNs,
                                               double thresholdNs);

private:
    bool openSockets();
    void closeSockets();  // and end the thread
    void closeOpenSockets();
    bool startThread();
    void run();
    // Handles the packets that wait, at most kMaxPacketsPerDrain. The rest wait
    // for the next pass of the thread, which follows at once: a flood can't
    // hold up the timers (#346)
    static constexpr size_t kMaxPacketsPerDrain = 256;
    void drain(Socket& socket);
    /// Logs a master of our domain whose Announces are dropped because of where it sends them (isStray())
    void logStray(const uint8_t* data, size_t size, uint32_t sourceAddress, uint32_t destination);
    void receive(const uint8_t* data, size_t size, uint64_t hostTicks, uint32_t sourceAddress);
    void handle(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress);
    void onAnnounce(const Message& message, uint32_t sourceAddress);
    void onSync(const Message& message, uint64_t hostReceiveNs);
    void onFollowUp(const Message& message);
    void onDelayResp(const Message& message, uint32_t sourceAddress);
    void onOwnDelayReq(const Message& message, uint64_t kernelReceiveNs);
    void ignoreDelayResp(const char* reason);
    void noteRefusedDelayResp(const Message& message, uint32_t sourceAddress);
    void fellBackToMulticast();
    void judgeLastDelayReq(uint64_t nowNs);
    void logPathDelay(uint64_t nowNs);
    void masterChanged();
    void grandmasterChanged();
    void noteGrandmaster();
    void newTimeline();
    void useSync(const SyncSample& sample);
    void checkPath(const SyncSample& sample);
    void checkPathDelay(uint64_t t3, uint64_t t4, double correctionNs);
    void decidePath(std::optional<double> carriedPathDelay);
    void sendDelayRequestIfDue(uint64_t nowNs);
    void decideGrandmaster(uint64_t nowNs);
    void followSleep(uint64_t asleepNs);
    void keepTime(uint64_t nowNs, uint64_t asleepNs);
    void checkTime(uint64_t nowNs, uint64_t asleepNs);
    std::optional<Servo::Estimate> followedTime() const;
    void sendAsGrandmaster(uint64_t nowNs);
    bool sendToGroup(Socket& socket, uint16_t port, const std::vector<uint8_t>& bytes,
                     SendFailures::Kind kind = SendFailures::Kind::Other);
    void answerDelayReq(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress);
    void scheduleDelayRequest(uint64_t fromNs);
    void sendPeerDelayRequestIfDue(uint64_t nowNs);
    void answerPeerDelayReq(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress);
    void onPeerDelayAnswer(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress);
    void logPeerDelay();  // if its state or the neighbour changed
    bool fromSelectedMaster(const Message& message) const;
    void publish();
    bool isFromNetwork(const std::optional<Message>& message, uint32_t sourceAddress) const;
    void rejoinAfterSilence(uint64_t nowNs);
    void lookAtOtherDomains(uint64_t nowNs);
    void leaveGroup(uint64_t nowNs);
    void joinGroupAgain(uint64_t nowNs);
    void logRejoinFailure(const std::string& failure);

    static uint64_t nanos(double seconds) { return static_cast<uint64_t>(seconds * 1e9); }
    static ClockIdentity identityFor(const std::string& interfaceName);

    friend struct TimeReceiverTestAccess;  // Tests/TestPtpTimeReceiver.cpp, Tests/TestCriticalPathRegressions.cpp

    const Config config_;
    PortIdentity self_;
    uint32_t selfAddress_{0};  // our interface's IPv4 address (network byte order), 0 if it has none
    Socket event_;
    Socket general_;
    Socket peerEvent_;    // the same ports in Config::peerGroup, open only with peerDelay. They only
    Socket peerGeneral_;  // receive: event_ and general_ send to that group too
    // The interface the PTP group is joined on. With none named in the
    // configuration it is looked up once, when the sockets open: a rejoin that
    // left it to the routing table could move to another, such as a VPN's
    unsigned groupInterface_{0};  // its index, 0 if it could not be found: then there are no rejoins
    uint32_t groupAddress_{0};    // our IPv4 address on it (network byte order), 0 if none
    std::string interfaceName_;   // for logs
    std::string startFailure_;  // set by start() on the calling thread

    // Thread-owned state
    std::optional<BestMaster> bestMaster_;
    std::optional<Servo> servo_;
    uint32_t generationBase_{0};  // timelines of earlier runs, so numbers keep rising across restarts
    // Master state, from master_ and servoMaster_:
    // - no master: master_ empty (none selected yet, or the master was lost).
    //   At start-up the servo is Acquiring and servoMaster_ is empty. After a
    //   loss, servoMaster_ still names the lost master, so the servo carries
    //   on if that master returns; it is in Holdover only if it was Locked.
    //   Also while this Mac is the grandmaster (ownMaster_ active).
    // - waiting: master_ set, servoMaster_ empty (first master, or a different
    //   one, which resets the servo). No Delay_Req goes out until its first Sync.
    // - following: master_ == servoMaster_. With master_ set, servoMaster_ is
    //   a different port only while checking.
    // - checking: master_ is another sender of servoGrandmaster_ and
    //   pathCheck_ is set; servoMaster_ still names the old sender. The
    //   servo takes no Syncs or Delay_Resps until the check decides: keep
    //   the line (changePath) or reset it. Delay_Req goes to the new sender
    //   for the check. A check that waits longer than the Sync timeout
    //   leaves the servo in holdover meanwhile.
    // delayTimes_ holds a request only while a Delay_Req awaits its
    // Delay_Resp; a master change clears it.
    std::optional<PortIdentity> master_;       // the selected master
    std::optional<ClockIdentity> grandmaster_;  // its grandmaster, from its latest Announce
    std::optional<ClockIdentity> pendingGrandmaster_;  // another one, named in one Announce so far
    std::optional<PortIdentity> servoMaster_;  // whose Syncs the servo holds
    std::optional<ClockIdentity> servoGrandmaster_;  // and whose grandmaster's time
    std::optional<PathCheck> pathCheck_;
    DelayReqRoute route_{config_.unicastFallbackAfter,
                         static_cast<uint64_t>(config_.unicastFallbackSeconds * 1e9)};
    bool lastRequestUnicast_{false};
    MasterAddresses addresses_;
    GrandmasterWatch grandmasterWatch_;
    SyncPairer pairer_;
    uint16_t delaySequence_{0};
    DelayReqTimes delayTimes_;             // t3 of the outstanding Delay_Req
    PathDelayMonitor pathDelayMonitor_;    // whether the path delay is being measured, for the log (#173)
    uint64_t ignoredDelayResps_{0};        // or Pdelay_Resp, since the last log line about them
    uint64_t ignoredDelayRespLogNs_{0};    // when that line was written
    static constexpr uint64_t kPeerRequestIntervalNs = 1000000000;
    PeerDelay peerDelay_;
    PdelayAnswerLimit neighbourAnswers_;  // its own, so that a flood from others doesn't use it up
    PdelayAnswerLimit otherPeerAnswers_;
    uint16_t peerSequence_{0};
    uint64_t nextPeerRequestNs_{0};
    PeerDelay::State loggedPeerState_{PeerDelay::State::Waiting};
    std::optional<PeerDelay::Neighbour> loggedNeighbour_;
    bool otherPeerLogged_{false};  // for this neighbour
    int8_t logDelayInterval_{0};
    uint64_t nextDelayNs_{0};
    SilenceWatch silence_{nanos(config_.rejoinAfterSeconds), nanos(config_.rejoinEverySeconds)};
    OtherDomains otherDomains_{nanos(config_.otherDomainAfterSeconds)};
    OwnMaster ownMaster_{config_.logAnnounceInterval};
    TimeToKeep timeToKeep_{nanos(config_.servo.windowSeconds)};
    TimeCheck timeCheck_{config_.timeCheck};
    uint64_t checkedAsleepNs_{0};  // the Mac's sleep that timeCheck_ knows of
    uint64_t lastAnnounceNs_{0};  // the last one on our domain, or when the sockets were opened
    uint16_t announceSequence_{0};
    uint16_t syncSequence_{0};
    DelayAnswerLimit delayAnswers_;
    SyncSendTime syncSendTime_;
    SendFailures groupSendFailures_;
    std::optional<uint64_t> joinDueNs_;  // set from leaving the group until both sockets are in it again
    bool leftGroup_{false};              // both sockets left it, so joining makes a rejoin
    bool rejoinFailureLogged_{false};    // since the last rejoin that worked, or the sockets were opened
    std::mt19937_64 random_;
    Status counters_;

    mutable std::mutex statusMutex_;
    Status status_;

    std::atomic<bool> running_{false};
    std::thread thread_;
};

} // namespace Ptp
} // namespace AES67
