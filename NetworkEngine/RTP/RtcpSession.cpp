/// @file RtcpSession.cpp

#include "RtcpSession.h"
#include <algorithm>
#include <iterator>
#include <utility>

namespace AES67 {

namespace {

constexpr double kIpUdpHeaderBytes = 28.0;  // RFC 3550 6.2 counts them

double wireBytes(size_t packetBytes) {
    return static_cast<double>(packetBytes) + kIpUdpHeaderBytes;
}

/// A report of the size the first one will have.
Rtcp::Report sampleReport(RtcpSession::Role role) {
    Rtcp::Report report;
    if (role == RtcpSession::Role::Sender) {
        report.sender = Rtcp::SenderInfo{};
    } else {
        report.blocks.emplace_back();
    }
    return report;
}

} // namespace

RtcpSession::RtcpSession(uint32_t ssrc, std::string cname, double rtpBytesPerSecond, double now,
                         std::function<double()> random, Role role)
    : ssrc_(ssrc)
    , cname_(std::move(cname))
    , role_(role)
    , isSending_(role == Role::Sender)
    , schedule_(rtpBytesPerSecond, wireBytes(Rtcp::build(sampleReport(role), cname_).size()), now,
                RtcpSchedule::Group{1, isSending_ ? size_t{1} : size_t{0}, isSending_}, std::move(random)) {}

std::optional<std::vector<uint8_t>> RtcpSession::onTimer(double now, const SenderState& state) {
    // A sender is one that has sent RTP since its report before last
    isSending_ = state.packets > reports_.packets[1];
    // RFC 3550 6.4: a block only for a sender heard since our last report. Its
    // RTP makes it a member and a sender, whether it reports or not (6.3.3)
    const bool hasNews = state.reception && heard(state.reception) != heard(reports_.reception);
    if (hasNews) {
        if (Member* source = memberFor(state.reception->ssrc, now)) source->lastSent = now;
    }
    forgetSilentMembers(now);
    if (!schedule_.expired(now, group(now))) {
        return std::nullopt;
    }
    Rtcp::Report report = reportFor(state, isSending_);
    if (hasNews) {
        report.blocks.push_back(blockFor(*state.reception, now));
    }
    auto packet = Rtcp::build(report, cname_);
    reportsBefore_ = reports_;
    reports_ = {reportsBefore_.sent + 1, {state.packets, reportsBefore_.packets[0]},
                hasNews ? state.reception : reportsBefore_.reception};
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

Rtcp::ReportBlock RtcpSession::blockFor(const RtpReception& reception, double now) const {
    const auto expected = [](const RtpReception& r) {
        return static_cast<int64_t>(r.highestSequence - r.firstSequence) + 1;
    };
    // RFC 3550 A.3. Duplicates can make either loss negative
    int64_t expectedSince = expected(reception);
    int64_t receivedSince = static_cast<int64_t>(reception.received);
    const int64_t lost = expectedSince - receivedSince;
    const auto& reported = reports_.reception;
    if (reported && reported->restarts == reception.restarts) {
        expectedSince -= expected(*reported);
        receivedSince -= static_cast<int64_t>(reported->received);
    }
    const int64_t lostSince = expectedSince - receivedSince;

    Rtcp::ReportBlock block;
    block.ssrc = reception.ssrc;
    if (lostSince > 0) {
        block.fractionLost = static_cast<uint8_t>(std::min<int64_t>(lostSince * 256 / expectedSince, 255));
    }
    block.cumulativeLost = static_cast<int32_t>(std::clamp<int64_t>(lost, -0x800000, 0x7FFFFF));  // 24 bits
    block.highestSequence = static_cast<uint32_t>(reception.highestSequence);
    block.jitter = reception.jitter;

    const auto source = members_.find(reception.ssrc);
    if (source != members_.end() && source->second.senderReport) {
        // One so old that the delay doesn't fit its field counts as none
        const double delay = std::max(0.0, now - source->second.senderReport->arrived);
        if (delay < 65536.0) {
            block.lastSenderReport = source->second.senderReport->ntpMiddle;
            block.delaySinceLastSenderReport = static_cast<uint32_t>(delay * 65536.0);
        }
    }
    return block;
}

RtcpSession::Heard RtcpSession::heard(const std::optional<RtpReception>& reception) {
    return reception ? Heard{reception->restarts, reception->received} : Heard{};
}

void RtcpSession::onPacket(const uint8_t* data, size_t size, uint32_t address, double now,
                           const std::optional<RtpReception>& reception, uint16_t port) {
    const auto compound = Rtcp::parse(data, size);
    // Our own reports come back to us from the group
    if (!compound || compound->reports.front().ssrc == ssrc_) {
        return;
    }
    schedule_.received(wireBytes(size));
    for (const auto& report : compound->reports) {
        onReport(report, address, now, reception);
        if (report.sender && reception && report.ssrc == reception->ssrc && address == reception->address) {
            answer_ = Answer{report.ssrc, {address, port}, now};
        }
    }
    for (const auto& name : compound->names) {
        memberFor(name.ssrc, now);
    }
    for (const uint32_t ssrc : compound->byes) {
        const auto member = members_.find(ssrc);
        if (member != members_.end()) forget(member);
    }
    schedule_.membersLeft(now, members_.size() + 1);
}

std::optional<RtcpSession::Endpoint> RtcpSession::answerTo(double now,
                                                           const std::optional<RtpReception>& reception) const {
    if (!answer_ || !reception || answer_->ssrc != reception->ssrc || answer_->to.address != reception->address ||
        now - answer_->heard > timeout(now)) {
        return std::nullopt;
    }
    return answer_->to;
}

void RtcpSession::onReport(const Rtcp::Report& report, uint32_t address, double now,
                           const std::optional<RtpReception>& reception) {
    Member* member = memberFor(report.ssrc, now);
    if (member == nullptr) {
        return;
    }
    member->address = address;
    if (report.sender) {
        onSenderReport(report.ssrc, *member, *report.sender, now, reception);
    }
    for (const auto& block : report.blocks) {
        if (role_ != Role::Sender || block.ssrc != ssrc_) continue;
        if (!member->aboutUs) ++receiversHeard_;
        if (block.fractionLost > 0) ++lossReports_;
        member->aboutUs = block;
    }
}

void RtcpSession::onSenderReport(uint32_t ssrc, Member& member, const Rtcp::SenderInfo& info, double now,
                                 const std::optional<RtpReception>& reception) {
    const Heard heardNow = heard(reception);
    if (role_ == Role::Receiver) {
        const auto& before = member.senderReport;
        const bool isUnheard = before && info.packets != before->packets && heardNow == before->heard;
        if (isUnheard) ++unheardReports_;
        // Also one we can't hear: it may be the stream's sender, restarted
        if (isUnheard || (reception && reception->ssrc == ssrc)) sender_ = ssrc;
    }
    member.lastSent = now;
    member.senderReport = SenderReport{now, static_cast<uint32_t>(info.ntpTimestamp >> 16), info.packets, heardNow};
}

RtcpSession::Member* RtcpSession::memberFor(uint32_t ssrc, double now) {
    if (ssrc == ssrc_) {
        return nullptr;
    }
    auto it = members_.find(ssrc);
    if (it == members_.end()) {
        if (members_.size() + 1 >= kMaxMembers) return nullptr;
        it = members_.emplace(ssrc, Member{}).first;
    }
    it->second.lastHeard = now;
    return &it->second;
}

std::map<uint32_t, RtcpSession::Member>::iterator RtcpSession::forget(std::map<uint32_t, Member>::iterator member) {
    if (member->second.aboutUs) ++receiversLeft_;
    if (answer_ && answer_->ssrc == member->first) answer_.reset();
    return members_.erase(member);
}

void RtcpSession::forgetSilentMembers(double now) {
    const double longest = timeout(now);
    for (auto it = members_.begin(); it != members_.end();) {
        it = now - it->second.lastHeard > longest ? forget(it) : std::next(it);
    }
}

double RtcpSession::timeout(double now) const {
    return kTimeoutIntervals * schedule_.interval(group(now));
}

RtcpSchedule::Group RtcpSession::group(double now) const {
    // Two intervals, as for ourselves. The shortest interval is enough here:
    // it only decides how the RTCP bandwidth is shared
    constexpr double kSenderTimeout = 2 * RtcpSchedule::kMinInterval;
    RtcpSchedule::Group group{members_.size() + 1, isSending_ ? size_t{1} : size_t{0}, isSending_};
    for (const auto& [ssrc, member] : members_) {
        if (member.lastSent && now - *member.lastSent <= kSenderTimeout) ++group.senders;
    }
    return group;
}

std::optional<std::vector<uint8_t>> RtcpSession::leave(const SenderState& state) const {
    if (reports_.sent == 0 || members_.size() + 1 > kMaxMembersForBye) {
        return std::nullopt;
    }
    return Rtcp::build(reportFor(state, isSending_), cname_, true);
}

RtcpSession::Status RtcpSession::status() const {
    Status status;
    status.reportsSent = reports_.sent;
    status.receiversHeard = receiversHeard_;
    status.receiversLeft = receiversLeft_;
    status.lossReports = lossReports_;
    status.members = members_.size() + 1;
    status.unheardReports = unheardReports_;
    if (const auto sender = sender_ ? members_.find(*sender_) : members_.end();
        sender != members_.end() && sender->second.senderReport) {
        status.sender = Sender{*sender_, sender->second.address, sender->second.senderReport->packets};
    }
    for (const auto& [ssrc, member] : members_) {
        if (member.aboutUs) status.receivers.push_back({ssrc, member.address, *member.aboutUs});
    }
    return status;
}

} // namespace AES67
