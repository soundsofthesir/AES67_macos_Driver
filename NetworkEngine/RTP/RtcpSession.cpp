/// @file RtcpSession.cpp

#include "RtcpSession.h"
#include <iterator>
#include <utility>

namespace AES67 {

namespace {

constexpr double kIpUdpHeaderBytes = 28.0;  // RFC 3550 6.2 counts them

double wireBytes(size_t packetBytes) {
    return static_cast<double>(packetBytes) + kIpUdpHeaderBytes;
}

} // namespace

RtcpSession::RtcpSession(uint32_t ssrc, std::string cname, double rtpBytesPerSecond, double now,
                         std::function<double()> random)
    : ssrc_(ssrc)
    , cname_(std::move(cname))
    , schedule_(rtpBytesPerSecond, wireBytes(Rtcp::build({ssrc, Rtcp::SenderInfo{}, {}}, cname_).size()), now,
                RtcpSchedule::Group{1, 1, true}, std::move(random)) {}

std::optional<std::vector<uint8_t>> RtcpSession::onTimer(double now, const SenderState& state) {
    // A sender is one that has sent RTP since its report before last
    isSending_ = state.packets > packetsAtReports_[1];
    forgetSilentMembers(now);
    if (!schedule_.expired(now, group(now))) {
        return std::nullopt;
    }
    auto packet = Rtcp::build(reportFor(state, isSending_), cname_);
    packetsAtReports_[1] = packetsAtReports_[0];
    packetsAtReports_[0] = state.packets;
    ++reportsSent_;
    schedule_.sent(now, wireBytes(packet.size()), group(now));
    return packet;
}

Rtcp::Report RtcpSession::reportFor(const SenderState& state, bool isSending) const {
    Rtcp::Report report;
    report.ssrc = ssrc_;
    // Without the stream's RTP time a sender report would mislead receivers
    // that line streams up by it: an empty receiver report says we are here
    if (isSending && state.rtpTimestamp) {
        report.sender = Rtcp::SenderInfo{state.ntpTimestamp, *state.rtpTimestamp, static_cast<uint32_t>(state.packets),
                                         static_cast<uint32_t>(state.octets)};
    }
    return report;
}

void RtcpSession::onPacket(const uint8_t* data, size_t size, uint32_t address, double now) {
    const auto compound = Rtcp::parse(data, size);
    // Our own reports come back to us from the group
    if (!compound || compound->reports.front().ssrc == ssrc_) {
        return;
    }
    schedule_.received(wireBytes(size));
    for (const auto& report : compound->reports) {
        onReport(report, address, now);
    }
    for (const auto& name : compound->names) {
        memberFor(name.ssrc, address, now);
    }
    for (const uint32_t ssrc : compound->byes) {
        const auto member = members_.find(ssrc);
        if (member != members_.end()) forget(member);
    }
    schedule_.membersLeft(now, members_.size() + 1);
}

void RtcpSession::onReport(const Rtcp::Report& report, uint32_t address, double now) {
    Member* member = memberFor(report.ssrc, address, now);
    if (member == nullptr) {
        return;
    }
    if (report.sender) {
        member->lastSenderReport = now;
    }
    for (const auto& block : report.blocks) {
        if (block.ssrc != ssrc_) continue;
        if (!member->aboutUs) ++receiversHeard_;
        if (block.fractionLost > 0) ++lossReports_;
        member->aboutUs = block;
    }
}

RtcpSession::Member* RtcpSession::memberFor(uint32_t ssrc, uint32_t address, double now) {
    if (ssrc == ssrc_) {
        return nullptr;
    }
    auto it = members_.find(ssrc);
    if (it == members_.end()) {
        if (members_.size() + 1 >= kMaxMembers) return nullptr;
        it = members_.emplace(ssrc, Member{}).first;
    }
    it->second.address = address;
    it->second.lastHeard = now;
    return &it->second;
}

std::map<uint32_t, RtcpSession::Member>::iterator RtcpSession::forget(std::map<uint32_t, Member>::iterator member) {
    if (member->second.aboutUs) ++receiversLeft_;
    return members_.erase(member);
}

void RtcpSession::forgetSilentMembers(double now) {
    const double timeout = kTimeoutIntervals * schedule_.interval(group(now));
    for (auto it = members_.begin(); it != members_.end();) {
        it = now - it->second.lastHeard > timeout ? forget(it) : std::next(it);
    }
}

RtcpSchedule::Group RtcpSession::group(double now) const {
    // Two intervals, as for ourselves. The shortest interval is enough here:
    // it only decides how the RTCP bandwidth is shared
    constexpr double kSenderTimeout = 2 * RtcpSchedule::kMinInterval;
    RtcpSchedule::Group group{members_.size() + 1, isSending_ ? size_t{1} : size_t{0}, isSending_};
    for (const auto& [ssrc, member] : members_) {
        if (member.lastSenderReport && now - *member.lastSenderReport <= kSenderTimeout) ++group.senders;
    }
    return group;
}

std::optional<std::vector<uint8_t>> RtcpSession::leave(const SenderState& state) const {
    if (reportsSent_ == 0 || members_.size() + 1 > kMaxMembersForBye) {
        return std::nullopt;
    }
    return Rtcp::build(reportFor(state, isSending_), cname_, true);
}

RtcpSession::Status RtcpSession::status() const {
    Status status;
    status.reportsSent = reportsSent_;
    status.receiversHeard = receiversHeard_;
    status.receiversLeft = receiversLeft_;
    status.lossReports = lossReports_;
    status.members = members_.size() + 1;
    for (const auto& [ssrc, member] : members_) {
        if (member.aboutUs) status.receivers.push_back({ssrc, member.address, *member.aboutUs});
    }
    return status;
}

} // namespace AES67
