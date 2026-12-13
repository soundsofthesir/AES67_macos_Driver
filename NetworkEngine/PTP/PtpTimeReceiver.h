/// @file PtpTimeReceiver.h
/// @brief A PTP time receiver (slave-only ordinary clock) on real sockets.

#pragma once

#include "PtpBestMaster.h"
#include "PtpDelayReqTimes.h"
#include "PtpMessages.h"
#include "PtpServo.h"
#include "PtpSocket.h"
#include "PtpSyncPairer.h"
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
        if (selected_ && *selected_ == sender) return !address_ || *address_ == address;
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

private:
    std::map<PortIdentity, uint32_t> latest_;  // each master's IPv4 address, from its Announces
    std::optional<PortIdentity> selected_;
    std::optional<uint32_t> address_;
};

/// Listens for a PTP master on one interface and models its clock in host
/// time. Announces pick the master (BestMaster); Sync and Follow_Up give
/// t1 and t2, Delay_Req and Delay_Resp give t3 and t4 (end-to-end); the
/// Servo turns them into a line. Delay_Req goes to the PTP group, or to the
/// master's own address in hybrid mode. A Delay_Resp counts only from the
/// address the master announced from when it was selected (MasterAddresses).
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
        bool kernelSendTimes{false};       // t3 from our looped-back Delay_Req's kernel stamp (#122)
        uint8_t ttl{1};
        uint8_t dscp{kDscpPtp};            // on both sockets' packets
        std::optional<ClockIdentity> identity;  // default: from the interface's MAC address
        Servo::Config servo;
        BestMaster::Config bestMaster;     // domain and self are set from the fields above
    };

    struct Status {
        Servo::State state{Servo::State::Acquiring};
        uint32_t generation{0};
        std::optional<Servo::Estimate> estimate;
        std::optional<Candidate> master;
        double pathDelayNs{0.0};
        uint64_t syncs{0};
        uint64_t followUps{0};
        uint64_t delayRequests{0};
        uint64_t kernelSendTimes{0};  // Delay_Resps answered with a t3 from the looped-back kernel stamp
        uint64_t delayResponses{0};
        uint64_t announces{0};
    };

    explicit TimeReceiver(Config config);
    ~TimeReceiver();
    TimeReceiver(const TimeReceiver&) = delete;
    TimeReceiver& operator=(const TimeReceiver&) = delete;

    /// Open the sockets and start the thread.
    /// @return false if the interface does not exist or a socket cannot be opened.
    bool start();
    void stop();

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

private:
    void run();
    void drain(Socket& socket);
    void receive(const uint8_t* data, size_t size, uint64_t hostTicks, uint32_t sourceAddress);
    void handle(const Message& message, uint64_t hostReceiveNs, uint32_t sourceAddress);
    void onAnnounce(const Message& message, uint32_t sourceAddress);
    void onSync(const Message& message, uint64_t hostReceiveNs);
    void onFollowUp(const Message& message);
    void onDelayResp(const Message& message, uint32_t sourceAddress);
    void onOwnDelayReq(const Message& message, uint64_t kernelReceiveNs);
    void ignoreDelayResp(const char* reason);
    void masterChanged();
    void sendDelayRequestIfDue(uint64_t nowNs);
    void scheduleDelayRequest(uint64_t fromNs);
    bool fromSelectedMaster(const Message& message) const;
    void publish();

    static ClockIdentity identityFor(const std::string& interfaceName);

    friend struct TimeReceiverTestAccess;  // Tests/TestPtpTimeReceiver.cpp

    const Config config_;
    PortIdentity self_;
    uint32_t selfAddress_{0};  // our interface's IPv4 address (network byte order), 0 if it has none
    Socket event_;
    Socket general_;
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
    // - waiting: master_ set, servoMaster_ empty (first master, or a different
    //   one, which resets the servo). No Delay_Req goes out until its first Sync.
    // - following: master_ == servoMaster_. With master_ set, servoMaster_ is
    //   never a different port.
    // delayTimes_ holds a request only while a Delay_Req awaits its
    // Delay_Resp; a master change clears it.
    std::optional<PortIdentity> master_;       // the selected master
    std::optional<PortIdentity> servoMaster_;  // whose Syncs the servo holds
    MasterAddresses addresses_;
    SyncPairer pairer_;
    uint16_t delaySequence_{0};
    DelayReqTimes delayTimes_;             // t3 of the outstanding Delay_Req
    uint64_t ignoredDelayResps_{0};        // since the last log line about them
    uint64_t ignoredDelayRespLogNs_{0};    // when that line was written
    int8_t logDelayInterval_{0};
    uint64_t nextDelayNs_{0};
    std::mt19937_64 random_;
    Status counters_;

    mutable std::mutex statusMutex_;
    Status status_;

    std::atomic<bool> running_{false};
    std::thread thread_;
};

} // namespace Ptp
} // namespace AES67
