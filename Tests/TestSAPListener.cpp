//
// TestSAPListener.cpp
// AES67 macOS Driver
// SAP packet parsing (RFC 2974) and the session list the listener keeps:
// announcements, changes, deletions and timeouts. The listener on a socket
// is tested with the announcer in TestSAPAnnouncer.
//

#include "LongOriginSdp.h"
#include "../NetworkEngine/Discovery/SAPListener.h"
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using namespace AES67;

namespace {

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

using Clock = SAPSessionTable::Clock;
using Change = SAPSessionTable::Change;

std::string sdpFor(const std::string& name, uint64_t version, const std::string& group = "239.69.218.192",
                   const std::string& origin = "o=- 1 ") {
    return "v=0\r\n" + origin + std::to_string(version) +
           " IN IP4 10.46.70.20\r\n"
           "s=" + name + "\r\n"
           "c=IN IP4 " + group + "/32\r\n"
           "t=0 0\r\n"
           "m=audio 5004 RTP/AVP 103\r\n"
           "a=rtpmap:103 L24/48000/8\r\n";
}

const std::string kSdp = sdpFor("WING", 1);

struct PacketOptions {
    bool ipv6Origin{false};
    bool deletion{false};
    uint16_t hash{0x1234};
    std::string payloadType{"application/sdp"};
};

// SAP header: V=1, A (IPv6 origin), T (deletion), no auth, then the
// originating source 10.11.12.13, an optional payload type and the payload
std::vector<char> sapPacket(const std::string& payload, const PacketOptions& options = {}) {
    std::vector<char> packet;
    packet.push_back(static_cast<char>((1 << 5) | (options.ipv6Origin ? 0x10 : 0x00) | (options.deletion ? 0x04 : 0x00)));
    packet.push_back(0);  // auth length
    packet.push_back(static_cast<char>(options.hash >> 8));
    packet.push_back(static_cast<char>(options.hash & 0xFF));
    const size_t originBytes = options.ipv6Origin ? 16 : 4;
    for (size_t i = 0; i < originBytes; ++i) packet.push_back(static_cast<char>(10 + i));
    if (!options.payloadType.empty()) {
        packet.insert(packet.end(), options.payloadType.begin(), options.payloadType.end());
        packet.push_back('\0');
    }
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

SAPAnnouncement parse(const std::vector<char>& packet, const std::string& from = "10.46.70.20") {
    return SAPListener::parseAnnouncement(packet.data(), packet.size(), from);
}

// --- Packet parsing ---------------------------------------------------------

void testPayloadTypeIsNotPartOfTheSdp() {
    std::cout << "SAP payload type is stripped from the SDP" << std::endl;
    const SAPAnnouncement a = parse(sapPacket(kSdp));
    CHECK(a.sessionDescription == kSdp, "the SDP should start at v=0, without the payload type (got "
                                            << a.sessionDescription.size() << " bytes)");
    CHECK(!a.deletion && a.messageIdHash == 0x1234, "an announcement with its hash");
    CHECK(a.originatingSource == "10.11.12.13" && a.sourceAddress == "10.46.70.20",
          "the originating source comes from the header, the sender from the socket");
}

void testPayloadTypeIsOptional() {
    std::cout << "SAP payload type is optional" << std::endl;
    PacketOptions options;
    options.payloadType = "";
    CHECK(parse(sapPacket(kSdp, options)).sessionDescription == kSdp, "an SDP straight after the header is accepted");
}

void testIpv6Origin() {
    std::cout << "SAP with an IPv6 originating source" << std::endl;
    PacketOptions options;
    options.ipv6Origin = true;
    const SAPAnnouncement a = parse(sapPacket(kSdp, options));
    CHECK(a.sessionDescription == kSdp, "a 16-byte origin is not read as SDP");
    CHECK(a.originatingSource.empty(), "an IPv6 origin is left empty");
}

void testOtherPayloadTypesIgnored() {
    std::cout << "SAP payloads other than SDP are ignored" << std::endl;
    PacketOptions options;
    options.payloadType = "application/x-not-sdp";
    CHECK(parse(sapPacket(kSdp, options)).sessionDescription.empty(), "a non-SDP payload type is rejected");
}

void testDeletions() {
    std::cout << "SAP deletions are read, with the whole SDP or only its o= line" << std::endl;
    PacketOptions options;
    options.deletion = true;
    const SAPAnnouncement whole = parse(sapPacket(kSdp, options));
    CHECK(whole.deletion && whole.sessionDescription == kSdp, "a deletion carrying the SDP");

    const std::string originOnly = "o=- 1 1 IN IP4 10.46.70.20\r\n";
    CHECK(parse(sapPacket(originOnly, options)).sessionDescription == originOnly, "a deletion with only o=");
    options.payloadType = "";
    CHECK(parse(sapPacket(originOnly, options)).deletion, "and without a payload type");

    CHECK(parse(sapPacket(originOnly)).sessionDescription.empty(), "an announcement must carry a whole SDP");
}

void testSessionIdentity() {
    std::cout << "A session's identity is its o= line without the version" << std::endl;
    CHECK(sapSessionIdentity(sdpFor("A", 1)) == sapSessionIdentity(sdpFor("B", 7)),
          "a new version or name is the same session");
    CHECK(sapSessionIdentity(sdpFor("A", 1)) != sapSessionIdentity(sdpFor("A", 1, "239.69.1.1", "o=- 2 ")),
          "another session ID is another session");
    CHECK(sapSessionIdentity("v=0\r\ns=No origin\r\n").empty(), "no o= line, no identity");
    CHECK(sapSessionIdentity("v=0\no=- 1 1 IN IP4\n").empty(), "an o= line missing a field is not read");
}

// --- Session table ----------------------------------------------------------

SAPAnnouncement announcement(const std::string& sdp, uint16_t hash, bool deletion = false,
                             const std::string& origin = "10.46.70.20") {
    SAPAnnouncement a;
    a.sessionDescription = sdp;
    a.sourceAddress = "10.46.70.20";
    a.originatingSource = origin;
    a.messageIdHash = hash;
    a.deletion = deletion;
    return a;
}

void testAddRefreshAndChange() {
    std::cout << "Table: a session is added once, refreshed, and replaced when it changes" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    auto result = table.apply(announcement(sdpFor("Stage", 1), 1), t0);
    CHECK(result.change == Change::Added && result.session && result.session->sdp.sessionName == "Stage",
          "first heard: added");
    CHECK(result.session->sdp.numChannels == 8 && result.session->sourceAddress == "10.46.70.20",
          "with the parsed SDP and the sender");

    result = table.apply(announcement(sdpFor("Stage", 1), 1), t0 + std::chrono::seconds(30));
    CHECK(result.change == Change::None && !result.session, "the same announcement again changes nothing");
    CHECK(table.sessions().size() == 1 && table.sessions()[0].lastHeard == t0 + std::chrono::seconds(30),
          "but it is heard later");

    result = table.apply(announcement(sdpFor("Stage renamed", 2, "239.69.218.193"), 2), t0 + std::chrono::seconds(60));
    CHECK(result.change == Change::Changed, "a new version of the session changes it");
    const auto sessions = table.sessions();
    CHECK(sessions.size() == 1 && sessions[0].sdp.sessionName == "Stage renamed" &&
              sessions[0].sdp.connectionAddress == "239.69.218.193",
          "and replaces the old SDP rather than adding a second session");
}

void testLongOriginNumbers() {
    std::cout << "Table: session IDs and versions above 64 bits are told apart to the digit" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    TestSupport::LongOriginStream stream;
    stream.id = "1357913579135791357900000000000000000";
    auto result = table.apply(announcement(TestSupport::longOriginSdp(stream), 1), t0);
    CHECK(result.change == Change::Added && result.problem.empty(), "added: " << result.problem);

    TestSupport::LongOriginStream other = stream;
    other.id = "2357913579135791357900000000000000000";  // differs in the first digit only
    CHECK(table.apply(announcement(TestSupport::longOriginSdp(other), 2), t0).change == Change::Added &&
              table.apply(announcement(TestSupport::longOriginSdp(stream), 1), t0).change == Change::None,
          "another ID on the same group is another stream");
    CHECK(table.sessions().size() == 2, "both are listed");

    // Its version goes up by one as it moves to another group
    TestSupport::LongOriginStream moved = stream;
    moved.version = "246802468024680246802468024680246802469";
    moved.group = "239.192.144.72";
    CHECK(table.apply(announcement(TestSupport::longOriginSdp(moved), 3), t0).change == Change::Changed,
          "a higher version changes the stream");
    const auto sessions = table.sessions();
    CHECK(sessions.size() == 2, "and replaces its old description");
    for (const auto& session : sessions) {
        const bool isMoved = session.sdp.sessionIDText == stream.id;
        CHECK(session.sdp.connectionAddress == (isMoved ? moved.group : other.group), "and only its own");
    }
    // An older version, on the first group again, must not take its place
    table.apply(announcement(TestSupport::longOriginSdp(stream), 1), t0);
    CHECK(table.sessions().size() == 3, "a lower version replaces nothing");
}

void testDeletionRemoves() {
    std::cout << "Table: deletions remove the session" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    table.apply(announcement(sdpFor("A", 1), 1), t0);
    table.apply(announcement(sdpFor("B", 1, "239.69.1.1", "o=- 2 "), 2), t0);
    CHECK(table.sessions().size() == 2, "two sessions");

    auto result = table.apply(announcement("o=- 1 1 IN IP4 10.46.70.20\r\n", 1, true), t0);
    CHECK(result.change == Change::Removed && table.sessions().size() == 1 && table.sessions()[0].sdp.sessionName == "B",
          "a deletion with only o= removes its session");

    // A deletion whose o= line doesn't match falls back to the hash
    result = table.apply(announcement("o=- 999 1 IN IP4 10.0.0.1\r\n", 2, true), t0);
    CHECK(result.change == Change::Removed && table.sessions().empty(), "a deletion is matched by origin and hash");

    result = table.apply(announcement(sdpFor("C", 1), 3, true), t0);
    CHECK(result.change == Change::None, "deleting a session never heard changes nothing");
}

void testStreamsSharingAnOriginLine() {
    std::cout << "Table: streams that share an o= line are kept apart by address" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    const std::string a = sdpFor("Out 1-8", 1, "239.69.1.1");
    const std::string b = sdpFor("Out 9-16", 1, "239.69.1.2");
    CHECK(table.apply(announcement(a, 1), t0).change == Change::Added, "the first stream");
    CHECK(table.apply(announcement(b, 2), t0).change == Change::Added, "the second, with the same o= line");
    CHECK(table.apply(announcement(a, 1), t0).change == Change::None &&
              table.apply(announcement(b, 2), t0).change == Change::None,
          "announced again, neither replaces the other");
    CHECK(table.sessions().size() == 2, "both listed");
    CHECK(table.apply(announcement(b, 2, true), t0).change == Change::Removed, "a deletion carrying the SDP");
    const auto left = table.sessions();
    CHECK(left.size() == 1 && left[0].sdp.sessionName == "Out 1-8", "removes only the stream it names");
}

void testAnotherSender() {
    std::cout << "Table: another host can't change or delete a stream (#580)" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    table.apply(announcement(kSdp, 1), t0);
    SAPAnnouncement copy = announcement(sdpFor("WING", 2), 1);
    copy.sourceAddress = "10.46.70.99";  // with the first one's originating source and o= line
    CHECK(table.apply(copy, t0).change == Change::Added, "a newer version from another host is another stream");
    CHECK(table.sessions().size() == 2 && table.sessions()[0].sdpText == kSdp, "and the first one stays");
    table.apply(announcement(sdpFor("WING", 3), 1), t0);
    CHECK(table.sessions().size() == 2, "the first host's newer version replaces only its own");
    copy.deletion = true;
    table.apply(copy, t0);
    table.apply(copy, t0);
    CHECK(table.sessions().size() == 1 && table.sessions()[0].sourceAddress == "10.46.70.20",
          "a deletion removes only the sender's own");
}

void testSameSdpUnderANewHash() {
    std::cout << "Table: the same SDP under another hash is no change" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    table.apply(announcement(kSdp, 1), t0);
    CHECK(table.apply(announcement(kSdp, 9), t0).change == Change::None, "not reported again");
    CHECK(table.apply(announcement("v=0\r\ns=Gone\r\n", 9, true), t0).change == Change::Removed,
          "and a deletion with the new hash finds it");
}

void testDeletionWithoutOrigin() {
    std::cout << "Table: a deletion with no o= line is matched by its hash" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    CHECK(table.apply(announcement(kSdp, 5), t0).change == Change::Added, "added");
    CHECK(table.apply(announcement("v=0\r\ns=Gone\r\n", 5, true), t0).change == Change::Removed,
          "deleted by origin and hash");
}

void testExpiry() {
    std::cout << "Table: a session not heard for the timeout goes" << std::endl;
    SAPSessionTable table(std::chrono::seconds(300));
    const auto t0 = Clock::now();
    table.apply(announcement(sdpFor("A", 1), 1), t0);
    table.apply(announcement(sdpFor("B", 1, "239.69.1.1", "o=- 2 "), 2), t0 + std::chrono::seconds(200));
    table.expire(t0 + std::chrono::seconds(299));
    CHECK(table.sessions().size() == 2, "both kept before the timeout");
    table.expire(t0 + std::chrono::seconds(300));
    CHECK(table.sessions().size() == 1 && table.sessions()[0].sdp.sessionName == "B", "the one not heard goes");
}

void testCapacity() {
    std::cout << "Table: a full table drops the session heard least recently" << std::endl;
    SAPSessionTable table(SAPSessionTable::kDefaultTimeout, 3);
    const auto t0 = Clock::now();
    for (int i = 0; i < 4; ++i) {
        CHECK(!table.overflowed(), "a full table has dropped none yet");
        table.apply(announcement(sdpFor("S" + std::to_string(i), 1, "239.69.1." + std::to_string(i),
                                         "o=- " + std::to_string(100 + i) + " "),
                                  static_cast<uint16_t>(i + 1)),
                    t0 + std::chrono::seconds(i));
    }
    const auto sessions = table.sessions();
    CHECK(sessions.size() == 3 && sessions.front().sdp.sessionName == "S1", "S0 is dropped for S3");
    CHECK(table.overflowed(), "and the table says so (#580)");
}

void testUnreadableAndZeroOrigin() {
    std::cout << "Table: unreadable SDP is ignored; origin 0.0.0.0 uses the sender" << std::endl;
    SAPSessionTable table;
    const auto t0 = Clock::now();
    CHECK(table.apply(announcement("v=0\r\nthis is not SDP\r\n", 1), t0).change == Change::None,
          "an SDP the parser refuses is not listed");
    std::string sdp = kSdp;
    sdp.replace(sdp.find("L24"), 3, "AM824");
    const auto refused = table.apply(announcement(sdp, 1), t0);
    CHECK(refused.change == Change::None && !refused.session && table.sessions().empty() &&
              refused.problem.find("AM824") != std::string::npos,
          "but why is said (#579): " << refused.problem);
    CHECK(table.apply(announcement(sdp, 1, true), t0).problem.empty(), "though not for a deletion");
    sdp.replace(sdp.find("m=audio"), 7, "m=video");
    CHECK(table.apply(announcement(sdp, 1), t0).problem.empty(), "nor for a session without audio");
    CHECK(table.apply(announcement(kSdp, 1, false, "0.0.0.0"), t0).change == Change::Added, "added");
    CHECK(table.apply(announcement("o=- 1 1 IN IP4 10.46.70.20\r\n", 1, true, "0.0.0.0"), t0).change == Change::Removed,
          "and deleted by the same sender");
}

} // namespace

int main() {
    testPayloadTypeIsNotPartOfTheSdp();
    testPayloadTypeIsOptional();
    testIpv6Origin();
    testOtherPayloadTypesIgnored();
    testDeletions();
    testSessionIdentity();
    testAddRefreshAndChange();
    testLongOriginNumbers();
    testDeletionRemoves();
    testDeletionWithoutOrigin();
    testStreamsSharingAnOriginLine();
    testAnotherSender();
    testSameSdpUnderANewHash();
    testExpiry();
    testCapacity();
    testUnreadableAndZeroOrigin();

    std::cout << "\nSAP listener: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
