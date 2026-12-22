/// @file RtcpSchedule.h
/// @brief When to send the next RTCP report (RFC 3550 sections 6.2, 6.3 and A.7).

#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <utility>

namespace AES67 {

/// All members of a session together may use 5% of its bandwidth for RTCP, so
/// the more there are, the less often each one reports. Never more often than
/// every 5 s on average (half that for the first report), and at random, so
/// that members don't report in step.
///
/// Times are seconds on any steady clock. No sockets, no thread.
class RtcpSchedule {
public:
    /// How many take part, ourselves included.
    struct Group {
        size_t members{1};
        size_t senders{0};
        bool weSend{false};
    };

    static constexpr double kMinInterval = 5.0;
    static constexpr double kBandwidthShare = 0.05;

    /// @param rtpBytesPerSecond the stream's rate on the wire
    /// @param firstPacketBytes the size our first report will have, as counted
    ///        by sent() and received(): IP and UDP headers included
    /// @param random gives numbers from 0 up to 1
    RtcpSchedule(double rtpBytesPerSecond, double firstPacketBytes, double now, const Group& group,
                 std::function<double()> random)
        : bandwidth_(std::max(1.0, rtpBytesPerSecond * kBandwidthShare))
        , averageBytes_(firstPacketBytes)
        , random_(std::move(random))
        , last_(now)
        , due_(now + randomInterval(group)) {}

    /// When to call expired() next.
    double due() const { return due_; }

    /// Call once due() is reached. True if the report should go out now. If
    /// others joined since due() was set, it may move further off instead.
    bool expired(double now, const Group& group) {
        const double next = last_ + randomInterval(group);
        membersAtDue_ = group.members;
        if (next <= now) return true;
        due_ = next;
        return false;
    }

    /// Our report went out.
    void sent(double now, double bytes, const Group& group) {
        received(bytes);
        last_ = now;
        isFirst_ = false;
        due_ = now + randomInterval(group);
    }

    /// An RTCP packet arrived.
    void received(double bytes) { averageBytes_ += (bytes - averageBytes_) / 16.0; }

    /// Members left: the next report comes sooner, in proportion. Otherwise
    /// the ones who stay would be silent for as long as the larger group had
    /// to be, and time each other out.
    void membersLeft(double now, size_t members) {
        if (members >= membersAtDue_) return;
        const double ratio = static_cast<double>(members) / static_cast<double>(membersAtDue_);
        due_ = now + ratio * (due_ - now);
        last_ = now - ratio * (now - last_);
        membersAtDue_ = members;
    }

    /// The interval before it is made random. Members are timed out by it.
    double interval(const Group& group) const { return std::max(kMinInterval, bandwidthInterval(group)); }

private:
    double bandwidthInterval(const Group& group) const {
        // While at most a quarter of the members send, senders share a quarter
        // of the bandwidth and the rest share the rest
        double bandwidth = bandwidth_;
        size_t sharing = group.members;
        if (group.senders * 4 <= group.members) {
            bandwidth *= group.weSend ? 0.25 : 0.75;
            sharing = group.weSend ? group.senders : group.members - group.senders;
        }
        return averageBytes_ * static_cast<double>(sharing) / bandwidth;
    }

    double randomInterval(const Group& group) {
        // e - 3/2: makes up for expired() putting reports off
        constexpr double kCompensation = 2.71828 - 1.5;
        const double minimum = isFirst_ ? kMinInterval / 2 : kMinInterval;
        return std::max(minimum, bandwidthInterval(group)) * (random_() + 0.5) / kCompensation;
    }

    const double bandwidth_;  // bytes per second for all RTCP
    double averageBytes_;
    std::function<double()> random_;
    bool isFirst_{true};
    size_t membersAtDue_{1};
    double last_;
    double due_;  // set last: randomInterval() uses the members above
};

} // namespace AES67
