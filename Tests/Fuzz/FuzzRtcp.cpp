// Fuzzes Rtcp::parse with RTCP datagrams from the network, then hands them to a
// send stream's and a receive stream's session. Whatever the parser accepts must
// keep to the format's limits, and a session must still build a valid report.

#include "../../NetworkEngine/RTP/RtcpPacket.h"
#include "../../NetworkEngine/RTP/RtcpSession.h"
#include "FuzzCheck.h"

#include <cstddef>
#include <cstdint>

using namespace AES67;

namespace {

void checkSession(RtcpSession::Role role, const uint8_t* data, size_t size) {
    // The SSRC the corpus reports on
    RtcpSession session(0x11223344, "fuzz", 328000.0, 0.0, [] { return 0.5; }, role);
    RtcpSession::SenderState state;
    state.packets = 1;
    if (role == RtcpSession::Role::Receiver) state.reception = RtpReception{0x55667788, 1, 0, 9, 8, 1};
    session.onPacket(data, size, 1, 1.0, state.reception);
    FUZZ_CHECK(session.status().members <= RtcpSession::kMaxMembers, "too many members");
    for (int i = 0; i < 10; ++i) {
        if (const auto report = session.onTimer(session.due(), state)) {
            FUZZ_CHECK(Rtcp::parse(report->data(), report->size()).has_value(), "built a report it can't parse");
            return;
        }
    }
    FUZZ_CHECK(false, "one packet kept the report from being sent");
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (const auto compound = Rtcp::parse(data, size)) {
        FUZZ_CHECK(!compound->reports.empty(), "accepted a packet without a report");
        for (const auto& report : compound->reports) {
            FUZZ_CHECK(report.blocks.size() <= Rtcp::kMaxReportBlocks, "too many blocks");
        }
        for (const auto& name : compound->names) {
            FUZZ_CHECK(name.cname.size() <= Rtcp::kMaxCnameBytes, "a name is too long");
        }
    }
    checkSession(RtcpSession::Role::Sender, data, size);
    checkSession(RtcpSession::Role::Receiver, data, size);
    return 0;
}
