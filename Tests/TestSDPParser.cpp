//
// TestSDPParser.cpp
// AES67 macOS Driver - Build #4
// Unit tests for SDP Parser
//

#include "LongOriginSdp.h"
#include "../Driver/SDPParser.h"
#include <iostream>
#include <fstream>
#include <cassert>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// These tests check with assert(). Release builds define NDEBUG, which would
// compile every check away and let the suite pass without testing anything.
#ifdef NDEBUG
#error "TestSDPParser needs assert(): build tests without NDEBUG (see Tests/CMakeLists.txt)"
#endif
#include <sstream>
#include <cmath>

namespace AES67 {
namespace Tests {

void testBasicSDPParsing() {
    std::cout << "Test: Basic SDP Parsing... ";

    std::string sdp = R"(v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=Test Stream
i=8 Channel Test
t=0 0
m=audio 5004 RTP/AVP 96
c=IN IP4 239.69.83.171/32
a=rtpmap:96 L24/48000/8
a=ptime:1
a=framecount:48
)";

    auto session = SDPParser::parseString(sdp);
    assert(session.has_value());
    assert(session->sessionName == "Test Stream");
    assert(session->sessionInfo == "8 Channel Test");
    assert(session->connectionAddress == "239.69.83.171");
    assert(session->port == 5004);
    assert(session->sampleRate == 48000);
    assert(session->numChannels == 8);
    assert(session->encoding == "L24");
    assert(session->ptime == 1);
    assert(session->framecount == 48);

    std::cout << "✓ PASSED\n";
}

void testIntercomSDP() {
    std::cout << "Test: Intercom SDP Parsing... ";

    std::string sdp = R"(v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=Intercom test IFB
i=Intercom Feed Back 8 Channels
t=0 0
a=clock-domain:PTPv2 0
a=recvonly
m=audio 5004 RTP/AVP 96
c=IN IP4 239.69.83.171/32
a=rtpmap:96 L24/48000/8
a=ptime:1
a=framecount:48
a=source-filter: incl IN IP4 239.69.83.171 192.168.1.100
a=ts-refclk:ptp=IEEE1588-2008:00-1B-21-AC-B5-4F:domain-nmbr=0
a=mediaclk:direct=0
)";

    auto session = SDPParser::parseString(sdp);
    assert(session.has_value());
    assert(session->sessionName == "Intercom test IFB");
    assert(session->ptpDomain == 0);
    assert(session->ptpMasterMAC == "00-1B-21-AC-B5-4F");
    assert(session->sourceAddress == "192.168.1.100");

    std::cout << "✓ PASSED\n";
}

// #107: the receiver accepts packets only from sourceAddress, so it is set
// only when the SDP allows exactly one sender for the stream's address
void testSourceFilterForms() {
    std::cout << "Test: Source filters... ";

    const auto senderOf = [](const std::string& sessionLines, const std::string& mediaLines) {
        const auto session = SDPParser::parseString("v=0\r\no=- 1 0 IN IP4 10.0.0.5\r\ns=Filter\r\nt=0 0\r\n" + sessionLines +
                                                    "m=audio 5004 RTP/AVP 96\r\nc=IN IP4 239.1.2.3/32\r\n"
                                                    "a=rtpmap:96 L24/48000/2\r\n" + mediaLines);
        assert(session.has_value());
        return session->sourceAddress;
    };
    const std::string own = "a=source-filter: incl IN IP4 239.1.2.3 10.0.0.5\r\n";
    assert(senderOf("", "") == "");
    assert(senderOf("", own) == "10.0.0.5");
    assert(senderOf(own, "") == "10.0.0.5");
    assert(senderOf("", "a=source-filter:incl IN IP4 * 10.0.0.5\r\n") == "10.0.0.5");
    // The media section's replaces the session's
    assert(senderOf("a=source-filter: incl IN IP4 * 10.0.0.9\r\n", own) == "10.0.0.5");
    // Another group's does not apply
    assert(senderOf(own + "a=source-filter: incl IN IP4 239.9.9.9 10.0.0.9\r\n", "") == "10.0.0.5");
    assert(senderOf("a=source-filter: incl IN IP4 239.9.9.9 10.0.0.9\r\n", "") == "");
    // Several senders allowed, or one refused: any sender
    assert(senderOf("", "a=source-filter: incl IN IP4 239.1.2.3 10.0.0.5 10.0.0.6\r\n") == "");
    assert(senderOf("", own + "a=source-filter: incl IN IP4 239.1.2.3 10.0.0.6\r\n") == "");
    assert(senderOf("", "a=source-filter: excl IN IP4 239.1.2.3 10.0.0.9\r\n") == "");

    std::cout << "PASSED\n";
}

void testL16Encoding() {
    std::cout << "Test: L16 Encoding... ";

    std::string sdp = R"(v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=L16 Test
t=0 0
m=audio 5004 RTP/AVP 96
c=IN IP4 239.69.83.1/32
a=rtpmap:96 L16/48000/2
a=ptime:1
)";

    auto session = SDPParser::parseString(sdp);
    assert(session.has_value());
    assert(session->encoding == "L16");
    assert(session->numChannels == 2);

    std::cout << "✓ PASSED\n";
}

void testHighSampleRates() {
    std::cout << "Test: High Sample Rates (96kHz, 192kHz)... ";

    // Test 96kHz
    std::string sdp96 = R"(v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=96kHz Test
t=0 0
m=audio 5004 RTP/AVP 96
c=IN IP4 239.69.83.1/32
a=rtpmap:96 L24/96000/8
a=ptime:0.5
a=framecount:48
)";

    auto session96 = SDPParser::parseString(sdp96);
    assert(session96.has_value());
    assert(session96->sampleRate == 96000);

    // Test 192kHz
    std::string sdp192 = R"(v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=192kHz Test
t=0 0
m=audio 5004 RTP/AVP 96
c=IN IP4 239.69.83.1/32
a=rtpmap:96 L24/192000/8
a=ptime:0.25
a=framecount:48
)";

    auto session192 = SDPParser::parseString(sdp192);
    assert(session192.has_value());
    assert(session192->sampleRate == 192000);

    std::cout << "✓ PASSED\n";
}

void testMultiChannelConfigurations() {
    std::cout << "Test: Multi-Channel Configurations... ";

    // Test 64 channels
    std::string sdp64 = R"(v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=64 Channel Test
t=0 0
m=audio 5004 RTP/AVP 96
c=IN IP4 239.69.83.1/32
a=rtpmap:96 L24/48000/64
a=ptime:1
)";

    auto session64 = SDPParser::parseString(sdp64);
    assert(session64.has_value());
    assert(session64->numChannels == 64);

    std::cout << "✓ PASSED\n";
}

void testSDPGeneration() {
    std::cout << "Test: SDP Generation... ";

    SDPSession session;
    session.sessionName = "Generated Stream";
    session.sessionInfo = "Test Description";
    session.originAddress = "192.168.1.200";
    session.connectionAddress = "239.69.100.1";
    session.port = 5008;
    session.sampleRate = 48000;
    session.numChannels = 8;
    session.encoding = "L24";
    session.ptime = 1;
    session.framecount = 48;
    session.ptpDomain = 0;

    std::string generated = SDPParser::generate(session);
    assert(!generated.empty());

    // Verify it can be parsed back
    auto reparsed = SDPParser::parseString(generated);
    assert(reparsed.has_value());
    assert(reparsed->sessionName == session.sessionName);
    assert(reparsed->connectionAddress == session.connectionAddress);
    assert(reparsed->port == session.port);

    // RFC 4566 5: every line ends in CRLF (receivers such as Dante may be strict)
    size_t lines = 0;
    for (size_t at = generated.find('\n'); at != std::string::npos; at = generated.find('\n', at + 1)) {
        assert(at > 0 && generated[at - 1] == '\r');
        ++lines;
    }
    assert(lines >= 7 && generated.size() >= 2 && generated.compare(generated.size() - 2, 2, "\r\n") == 0);

    std::cout << "✓ PASSED\n";
}

void testInvalidSDP() {
    std::cout << "Test: Invalid SDP Handling... ";

    // Empty SDP
    auto empty = SDPParser::parseString("");
    assert(!empty.has_value());

    // Missing required fields
    std::string incomplete = R"(v=0
s=Incomplete
)";
    auto inc = SDPParser::parseString(incomplete);
    assert(!inc.has_value());

    std::cout << "✓ PASSED\n";
}

void testFileOperations() {
    std::cout << "Test: File Operations... ";

    // Create test SDP file
    std::string testPath = "/tmp/test_aes67.sdp";
    std::string sdp = R"(v=0
o=- 1729346400 0 IN IP4 192.168.1.100
s=File Test
t=0 0
m=audio 5004 RTP/AVP 96
c=IN IP4 239.69.83.1/32
a=rtpmap:96 L24/48000/8
)";

    // Write test file
    std::ofstream out(testPath);
    out << sdp;
    out.close();

    // Parse from file
    auto session = SDPParser::parseFile(testPath);
    assert(session.has_value());
    assert(session->sessionName == "File Test");

    // Exactly the size limit is read, one byte more is not (#160)
    std::string padded = sdp + "#";
    padded.append(SDPParser::kMaxFileBytes - padded.size(), 'x');
    std::ofstream(testPath) << padded;
    assert(SDPParser::parseFile(testPath).has_value());
    std::ofstream(testPath) << padded << 'x';
    assert(!SDPParser::parseFile(testPath).has_value());

    // Cleanup
    std::remove(testPath.c_str());

    std::cout << "✓ PASSED\n";
}

// The o= line is "<user> <id> <version> <nettype> <addrtype> <address>", with
// nettype IN and addrtype IP4 (RFC 4566). A session built from defaults, as
// runtime-created TX streams are, must not swap them.
void testOriginLineFromDefaults() {
    std::cout << "Test: o= line from default session fields... ";

    SDPSession session;
    session.sessionName = "Defaults";
    session.originAddress = "10.0.0.5";
    session.connectionAddress = "239.69.100.2";
    session.port = 5004;

    const std::string generated = SDPParser::generate(session);
    const size_t origin = generated.find("o=");
    assert(origin != std::string::npos);
    const std::string line = generated.substr(origin, generated.find("\r\n", origin) - origin);
    const std::string expectedEnd = " IN IP4 10.0.0.5";
    assert(line.size() > expectedEnd.size() &&
           line.compare(line.size() - expectedEnd.size(), expectedEnd.size(), expectedEnd) == 0);

    auto reparsed = SDPParser::parseString(generated);
    assert(reparsed.has_value());
    assert(reparsed->originNetworkType == "IN");
    assert(reparsed->originAddressType == "IP4");

    std::cout << "PASSED\n";
}

std::string sdpWithRefclk(const std::string& refclk) {
    // The form a Behringer WING (Dante) announces; its real ts-refclk line
    // writes the PTP domain as a bare trailing number
    return "v=0\n"
           "o=- 1 1 IN IP4 10.46.70.20\n"
           "s=WING\n"
           "c=IN IP4 239.69.218.192/32\n"
           "t=0 0\n"
           "a=recvonly\n"
           "m=audio 5004 RTP/AVP 103\n"
           "a=rtpmap:103 L24/48000/8\n"
           "a=ptime:1\n" +
           refclk +
           "a=mediaclk:direct=0\n";
}

// RFC 7273 first spelled the domain "domain-nmbr=0" (some intercom systems do);
// Dante devices write a bare ":0", and some senders give no domain or a non-PTP
// reference.
// None of these may reject an otherwise valid stream.
void testTsRefclkForms() {
    std::cout << "Test: ts-refclk forms seen in the wild... ";

    auto wing = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:0\n"));
    assert(wing.has_value());
    assert(wing->encoding == "L24" && wing->sampleRate == 48000 && wing->numChannels == 8);
    assert(wing->connectionAddress == "239.69.218.192" && wing->port == 5004 && wing->payloadType == 103);
    assert(wing->ptpMasterMAC == "00-1D-C1-FF-FE-D1-7B-F3");
    assert(wing->ptpDomain == 0);

    auto bareDomain = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:5\n"));
    assert(bareDomain.has_value() && bareDomain->ptpDomain == 5);

    auto rfc = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:domain-nmbr=7\n"));
    assert(rfc.has_value() && rfc->ptpDomain == 7 && rfc->ptpMasterMAC == "00-1D-C1-FF-FE-D1-7B-F3");

    auto noDomain = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3\n"));
    assert(noDomain.has_value() && noDomain->ptpDomain == 0 && noDomain->ptpMasterMAC == "00-1D-C1-FF-FE-D1-7B-F3");

    auto localMac = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:localmac=00-1D-C1-D1-7B-F3\n"));
    assert(localMac.has_value() && localMac->ptpDomain == -1 && localMac->ptpMasterMAC.empty());

    auto traceable = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:ptp=IEEE1588-2008:traceable\n"));
    assert(traceable.has_value() && traceable->ptpDomain == -1);

    // RFC 7273 allows several references; an unrecognised one must not erase
    // a PTP reference already found
    auto both = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:0\n"
                                                     "a=ts-refclk:localmac=00-1D-C1-D1-7B-F3\n"));
    assert(both.has_value() && both->ptpDomain == 0 && both->ptpMasterMAC == "00-1D-C1-FF-FE-D1-7B-F3");

    // We write AES67's form (as Dante and RAVENNA do), which reads back the same
    SDPSession ours = *wing;
    ours.ptpDomain = 3;
    const std::string generated = SDPParser::generate(ours);
    assert(generated.find("a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:3\r\n") != std::string::npos);
    assert(generated.find("domain-nmbr") == std::string::npos);
    auto reread = SDPParser::parseString(generated);
    assert(reread.has_value() && reread->ptpDomain == 3 && reread->ptpMasterMAC == "00-1D-C1-FF-FE-D1-7B-F3");

    std::cout << "PASSED\n";
}

// AES67 packet times include 125, 250 and 333 microseconds (#22)
void testFractionalPtime() {
    std::cout << "Test: fractional a=ptime... ";

    const double values[] = {0.125, 0.25, 0.333, 1.0, 4.0};
    for (double ptime : values) {
        std::ostringstream text;
        text << ptime;
        auto session = SDPParser::parseString(sdpWithRefclk("a=ptime:" + text.str() + "\n"));
        assert(session.has_value());
        assert(std::abs(session->ptime - ptime) < 1e-9);

        // And it survives generating and parsing again
        const std::string generated = SDPParser::generate(*session);
        assert(generated.find("a=ptime:" + text.str() + "\r\n") != std::string::npos);
        auto reparsed = SDPParser::parseString(generated);
        assert(reparsed.has_value() && std::abs(reparsed->ptime - ptime) < 1e-9);
    }

    // Nonsense is rejected rather than read as 0
    assert(!SDPParser::parseString(sdpWithRefclk("a=ptime:fast\n")).has_value());
    assert(!SDPParser::parseString(sdpWithRefclk("a=ptime:0\n")).has_value());

    std::cout << "PASSED\n";
}

// RFC 3551: an rtpmap without a channel count means one channel (#24)
void testRtpmapWithoutChannelCount() {
    std::cout << "Test: rtpmap without a channel count... ";

    auto mono = SDPParser::parseString(R"(v=0
o=- 1 1 IN IP4 10.0.0.5
s=Mono
c=IN IP4 239.69.1.1/32
t=0 0
m=audio 5004 RTP/AVP 96
a=rtpmap:96 L24/48000
)");
    assert(mono.has_value());
    assert(mono->numChannels == 1);

    std::cout << "PASSED\n";
}

// Packet timing is validated however a session was made (#75): a session read
// from streams.json never went through the a=ptime parser
void testPacketTimingValidation() {
    std::cout << "Test: packet timing validation... ";

    auto session = [](double ptime, uint32_t sampleRate, uint32_t framecount) {
        SDPSession s;
        s.sessionName = "Timing";
        s.connectionAddress = "239.69.1.1";
        s.encoding = "L24";
        s.sampleRate = sampleRate;
        s.ptime = ptime;
        s.framecount = framecount;
        return s;
    };

    // The AES67 packet times, at the rates we run
    assert(session(0.125, 48000, 6).isValid());
    assert(session(0.333, 48000, 16).isValid());
    assert(session(1.0, 96000, 96).isValid());
    assert(session(4.0, 48000, 192).isValid());
    assert(session(1.0, 192000, 192).isValid());
    assert(session(1.0, 48000, 0).isValid());  // no a=framecount
    assert(session(10.0, 48000, 480).isValid());

    // Not a packet time
    assert(!session(0.0, 48000, 0).isValid());
    assert(!session(-1.0, 48000, 0).isValid());
    assert(!session(std::nan(""), 48000, 0).isValid());
    assert(!session(INFINITY, 48000, 0).isValid());
    assert(!session(1e300, 48000, 0).isValid());

    // More frames per packet than the receiver takes
    assert(!session(20.0, 48000, 0).isValid());       // 960 frames
    assert(!session(4.0, 192000, 0).isValid());       // 768 frames
    assert(!session(1.0, 48000, 513).isValid());
    assert(!session(1.0, 48000, 4000000000u).isValid());

    const auto errors = session(0.0, 48000, 0).getValidationErrors();
    assert(errors.size() == 1 && errors[0].find("ptime") != std::string::npos);

    std::cout << "PASSED\n";
}

// AES67's "1 millisecond" packet at 44.1 kHz holds 48 frames, and its a=ptime
// is 1.09 (#509). Senders that write 1 may mean 44, 45 or 48 frames. The other
// packet times have the frame counts of 48 kHz too (#522).
void testPacketsAt44100() {
    std::cout << "Test: packets at 44.1 kHz... ";

    auto accepted = [](double ptime, uint32_t sampleRate) {
        SDPSession s;
        s.sampleRate = sampleRate;
        s.ptime = ptime;
        std::vector<size_t> counts;
        for (size_t frames = 0; frames <= kMaxFramesPerPacket; ++frames) {
            if (acceptsPacketFrames(s, frames)) counts.push_back(frames);
        }
        return counts;
    };
    using Counts = std::vector<size_t>;
    assert((accepted(1.0, 44100) == Counts{44, 45, 48}));
    assert((accepted(1.088, 44100) == Counts{48}));
    assert((accepted(1.09, 44100) == Counts{48, 49}));
    assert((accepted(0.125, 44100) == Counts{5, 6}));
    assert((accepted(0.25, 44100) == Counts{11, 12}));
    for (const double third : {0.33, 0.333, 0.3333, 1.0 / 3.0}) {
        assert((accepted(third, 44100) == Counts{14, 15, 16}));
    }
    assert((accepted(4.0, 44100) == Counts{176, 177, 192}));
    // Not the name of a packet time: only the calculated counts
    assert((accepted(0.75, 44100) == Counts{33, 34}));
    assert((accepted(2.0, 44100) == Counts{88, 89}));
    assert((accepted(0.272, 44100) == Counts{12}));
    assert((accepted(4.35, 44100) == Counts{191, 192}));
    // Nothing changes at other rates
    assert((accepted(0.25, 48000) == Counts{12}));
    assert((accepted(0.333, 48000) == Counts{16}));
    assert((accepted(4.0, 48000) == Counts{192}));
    assert((accepted(0.5, 88200) == Counts{44, 45}));
    assert((accepted(4.0, 88200) == Counts{352, 353}));
    assert((accepted(1.0, 48000) == Counts{48}));
    assert((accepted(1.0, 88200) == Counts{88, 89}));

    // A new send stream has the standard's packet, and says so
    const SDPSession cd = SDPParser::createDefaultTxSession("CD", "10.0.0.5", "239.69.1.1", 5004, 2, 44100);
    assert(cd.framecount == 48 && framesPerPacket(cd) == 48);
    assert(SDPParser::generate(cd).find("a=ptime:1.09\r\n") != std::string::npos);
    const SDPSession studio = SDPParser::createDefaultTxSession("48k", "10.0.0.5", "239.69.1.1", 5004, 2, 48000);
    assert(studio.framecount == 48 && SDPParser::generate(studio).find("a=ptime:1\r\n") != std::string::npos);

    std::cout << "PASSED\n";
}

// Only encodings the RTP path implements, and dynamic payload types (the RTP
// header field is 7 bits; 96-127 are the dynamic range) are accepted (#117)
void testEncodingAndPayloadTypeValidation() {
    std::cout << "Test: encoding and payload type validation... ";

    auto session = [](const char* encoding, uint8_t payloadType) {
        SDPSession s;
        s.sessionName = "Encoding";
        s.connectionAddress = "239.69.1.1";
        s.encoding = encoding;
        s.payloadType = payloadType;
        s.sampleRate = 48000;
        s.ptime = 1.0;
        s.framecount = 0;
        return s;
    };

    assert(session("L16", 96).isValid());
    assert(session("L24", 127).isValid());
    assert(!session("AM824", 96).isValid());
    assert(!session("L24", 95).isValid());
    assert(!session("L24", 128).isValid());
    assert(!session("L24", 224).isValid());

    // Nor a session without a port, a rate or channels
    for (const auto& clear : {+[](SDPSession& s) { s.port = 0; }, +[](SDPSession& s) { s.sampleRate = 0; },
                              +[](SDPSession& s) { s.numChannels = 0; }}) {
        SDPSession incomplete = session("L24", 96);
        clear(incomplete);
        assert(!incomplete.isValid());
    }

    std::cout << "PASSED\n";
}

// Which ts-refclk values name a grandmaster that can be compared (#311), and
// that no other value refuses a stream
void testTsRefclkVersions() {
    std::cout << "Test: ts-refclk versions and odd forms... ";

    struct Read { const char* value; const char* version; const char* identity; int domain; };
    const Read read[] = {
        {"ptp=IEEE1588-2008:39-A7-94-FF-FE-07-CB-D0:0", "IEEE1588-2008", "39-A7-94-FF-FE-07-CB-D0", 0},
        {"ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0:0", "IEEE1588-2019", "39-A7-94-FF-FE-07-CB-D0", 0},
        {"ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0:domain-nmbr=127", "IEEE1588-2019", "39-A7-94-FF-FE-07-CB-D0", 127},
        {"ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0", "IEEE1588-2019", "39-A7-94-FF-FE-07-CB-D0", 0},
        {"PTP=ieee1588-2019:39-a7-94-ff-fe-07-cb-d0:DOMAIN-NMBR=3 ", "IEEE1588-2019", "39-a7-94-ff-fe-07-cb-d0", 3},
        {"ptp=IEEE1588-2019:39:A7:94:FF:FE:07:CB:D0", "IEEE1588-2019", "39-A7-94-FF-FE-07-CB-D0", 0},
        {"ptp=IEEE1588-2019:39:A7:94:FF:FE:07:CB:D0:12", "IEEE1588-2019", "39-A7-94-FF-FE-07-CB-D0", 12},
        {"ptp=IEEE1588-2019:39-A7-94-07-CB-D0:12", "IEEE1588-2019", "39-A7-94-07-CB-D0", 12},
        {"ptp=IEEE1588-2019:39:A7:94:07:CB:D0", "IEEE1588-2019", "39-A7-94-07-CB-D0", 0},
        {"ptp=IEEE1588-2019:39:A7:94:07:CB:D0:5", "IEEE1588-2019", "39-A7-94-07-CB-D0", 5},
        {"ptp=IEEE1588-2019:39:A7:94:07:CB:D0:12", "IEEE1588-2019", "39-A7-94-07-CB-D0", 12},
        {"ptp=IEEE1588-2019:39:A7:94:07:CB:D0:120", "IEEE1588-2019", "39-A7-94-07-CB-D0", 120},
    };
    int wrong = 0;
    for (const auto& c : read) {
        const auto session = SDPParser::parseString(sdpWithRefclk(std::string("a=ts-refclk:") + c.value + "\n"));
        if (!session || session->ptpVersion != c.version || session->ptpMasterMAC != c.identity ||
            session->ptpDomain != c.domain || !session->otherRefClocks.empty()) {
            std::cerr << "\n  misread " << c.value;
            ++wrong;
            continue;
        }
        const auto again = SDPParser::parseString(SDPParser::generate(*session));
        if (!again || again->ptpVersion != c.version || again->ptpMasterMAC != c.identity || again->ptpDomain != c.domain) {
            std::cerr << "\n  changed in a round trip: " << c.value;
            ++wrong;
        }
    }

    // Accepted, kept as written, and no grandmaster read from them
    const std::string unread[] = {
        "ptp=IEEE802.1AS-2011:39-A7-94-FF-FE-07-CB-D0",
        "ptp=IEEE802.1AS-2011:39-A7-94-FF-FE-07-CB-D0:0",
        "ptp=IEEE1588-2002:39-A7-94-FF-FE-07-CB-D0:_DFLT",
        "ptp=IEEE1588-2002:39-A7-94-FF-FE-07-CB-D0:domain-name=_DFLT",
        "ptp=IEEE1588-2002:39-A7-94-FF-FE-07-CB-D0:0",
        "ptp=IEEE1588-2008:traceable",
        "ptp=IEEE1588-2019:traceable",
        "ntp=/traceable/",
        "ntp=203.0.113.10",
        "gps",
        "local",
        "private:traceable",
        "localmac=39-A7-94-07-CB-D0",
        "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0:999",
        "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0:256",
        "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0:-1",
        "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0:",
        "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB:0",
        "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D0-11:0",
        "ptp=IEEE1588-2019:39-A7:94-FF:FE-07:CB-D0:0",
        "ptp=IEEE1588-2019:39A794FFFE07CBD0:0",
        "ptp=IEEE1588-2019:",
        "ptp=IEEE1588-2019",
        "ptp=IEEE1588-2020:39-A7-94-FF-FE-07-CB-D0:0",
        "ptp=IEEE1588-2008:39:A7:94:FF:FE:07:CB:D0:999",
        "ptp=IEEE1588-2008:39-A7-94-FF-FE-07-CB-D0:1000",
        "ptp=",
        "",
        "x" + std::string(100000, '-'),
        "ptp=IEEE1588-2019:" + std::string(100000, 'A'),
    };
    for (const auto& value : unread) {
        const auto session = SDPParser::parseString(sdpWithRefclk("a=ts-refclk:" + value + "\n"));
        const std::vector<std::string> kept = {value};
        if (!session || !session->ptpMasterMAC.empty() || session->ptpDomain != -1 || session->otherRefClocks != kept) {
            std::cerr << "\n  refused or misread " << value.substr(0, 80);
            ++wrong;
            continue;
        }
        const auto again = SDPParser::parseString(SDPParser::generate(*session));
        if (!again || again->ptpDomain != -1 || again->otherRefClocks != kept) {
            std::cerr << "\n  changed in a round trip: " << value.substr(0, 80);
            ++wrong;
        }
    }
    if (wrong) std::cerr << "\n";
    assert(wrong == 0);

    std::cout << "PASSED\n";
}

// Several ts-refclk lines (RFC 7273 4.8): those of one level are all kept, up
// to a limit, and the media section's replace the session's
void testTsRefclkLevelsAndRepeats() {
    std::cout << "Test: repeated ts-refclk lines, and session against media level... ";

    const std::string a = "a=ts-refclk:ptp=IEEE1588-2008:39-A7-94-FF-FE-07-CB-D0:0\n";
    const std::string b = "a=ts-refclk:ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D1:0\n";
    const std::string mac = "a=ts-refclk:localmac=39-A7-94-07-CB-D0\n";

    const auto two = SDPParser::parseString(sdpWithRefclk(
        mac + a + b + b + a + "a=ts-refclk:ptp=IEEE1588-2008:39-a7-94-ff-fe-07-cb-d0:domain-nmbr=0\n"));
    assert(two && two->ptpMasterMAC == "39-A7-94-FF-FE-07-CB-D0" && two->ptpDomain == 0);
    assert((two->otherRefClocks == std::vector<std::string>{"localmac=39-A7-94-07-CB-D0",
                                                            "ptp=IEEE1588-2019:39-A7-94-FF-FE-07-CB-D1:0"}));
    const auto again = SDPParser::parseString(SDPParser::generate(*two));
    assert(again && again->ptpMasterMAC == two->ptpMasterMAC && again->otherRefClocks == two->otherRefClocks);

    std::string many = a;
    for (int i = 0; i < 1000; ++i) many += "a=ts-refclk:ntp=server" + std::to_string(i) + "\n";
    const auto capped = SDPParser::parseString(sdpWithRefclk(many));
    assert(capped && capped->ptpMasterMAC == "39-A7-94-FF-FE-07-CB-D0");
    assert(capped->otherRefClocks.size() == kMaxOtherRefClocks);

    const auto levels = [](const std::string& session, const std::string& media) {
        std::string text = sdpWithRefclk(media);
        return SDPParser::parseString(text.insert(text.find("m=audio"), session));
    };
    const auto sessionOnly = levels(b, "");
    assert(sessionOnly && sessionOnly->ptpMasterMAC == "39-A7-94-FF-FE-07-CB-D1" &&
           sessionOnly->ptpVersion == "IEEE1588-2019");
    const auto mediaWins = levels(b + mac, a);
    assert(mediaWins && mediaWins->ptpMasterMAC == "39-A7-94-FF-FE-07-CB-D0" &&
           mediaWins->ptpVersion == "IEEE1588-2008" && mediaWins->otherRefClocks.empty());
    const auto mediaLocal = levels(b, mac);
    assert(mediaLocal && mediaLocal->ptpMasterMAC.empty() && mediaLocal->ptpDomain == -1 &&
           mediaLocal->otherRefClocks.size() == 1);

    std::cout << "PASSED\n";
}

// Numbers out of their field's range are refused, not wrapped into it (#73):
// port 65541 used to read as 5, 65664 channels as 128, TTL -1 as 255
void testNumericRanges() {
    std::cout << "Test: numeric fields are range checked... ";

    const std::string base = "v=0\n"
                             "o=- 1311768467 1 IN IP4 10.0.0.5\n"
                             "s=Ranges\n"
                             "c=IN IP4 239.69.1.1/32\n"
                             "t=0 0\n"
                             "m=audio 5004 RTP/AVP 97\n"
                             "a=rtpmap:97 L24/48000/8\n"
                             "a=ptime:1\n"
                             "a=framecount:48\n"
                             "a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-D1-7B-F3:domain-nmbr=0\n";
    const auto with = [&](const std::string& from, const std::string& to) {
        std::string text = base;
        const size_t at = text.find(from);
        assert(at != std::string::npos);
        return text.replace(at, from.size(), to);
    };

    struct Refused { const char* what; std::string sdp; };
    const std::vector<Refused> refused = {
        {"port 65541", with("audio 5004 ", "audio 65541 ")},
        {"port -1", with("audio 5004 ", "audio -1 ")},
        {"port 5004x", with("audio 5004 ", "audio 5004x ")},
        {"channels 65664", with("48000/8", "48000/65664")},
        {"channels -1", with("48000/8", "48000/-1")},
        {"ttl 300", with("1.1/32", "1.1/300")},
        {"ttl -1", with("1.1/32", "1.1/-1")},
        {"ttl abc", with("1.1/32", "1.1/abc")},
        {"payload type 353", with("RTP/AVP 97", "RTP/AVP 353")},
        {"payload type 128", with("RTP/AVP 97", "RTP/AVP 128")},
        {"payload type -1", with("RTP/AVP 97", "RTP/AVP -1")},
        {"rate 4294967297", with("L24/48000", "L24/4294967297")},
        {"rate -48000", with("L24/48000", "L24/-48000")},
        {"framecount 4294967297", with("framecount:48", "framecount:4294967297")},
        {"framecount -1", with("framecount:48", "framecount:-1")},
        {"PTP domain 999", with("domain-nmbr=0", "domain-nmbr=999")},
        {"PTP domain 256", with("domain-nmbr=0", "domain-nmbr=256")},
        {"session ID -1", with("- 1311768467 1 ", "- -1 1 ")},
        {"session ID 2^64 and a letter", with("- 1311768467 1 ", "- 18446744073709551616a 1 ")},
        {"session version -5", with("- 1311768467 1 ", "- 1311768467 -5 ")},
        {"start time -1", with("t=0 0", "t=-1 0")},
        {"only a start time, -1", with("t=0 0", "t=-1")},
        {"no times", with("t=0 0", "t=")},
        {"stop time x", with("t=0 0", "t=0 x")},
        {"framecount 513", with("framecount:48", "framecount:513")},
        {"ptime 1e7", with("ptime:1", "ptime:1e7")},
    };
    int wronglyAccepted = 0;
    for (const auto& c : refused) {
        if (SDPParser::parseString(c.sdp).has_value()) {
            std::cerr << "\n  accepted " << c.what;
            ++wronglyAccepted;
        }
    }

    // The largest values that fit, and the forms that carry a second number
    struct Accepted { const char* what; std::string sdp; bool (*holds)(const SDPSession&); };
    const std::vector<Accepted> accepted = {
        {"port 65535", with("audio 5004 ", "audio 65535 "), [](const SDPSession& s) { return s.port == 65535; }},
        {"port with a count", with("audio 5004 ", "audio 5004/2 "), [](const SDPSession& s) { return s.port == 5004; }},
        {"payload type 127", with("RTP/AVP 97\na=rtpmap:97", "RTP/AVP 127\na=rtpmap:127"), [](const SDPSession& s) { return s.payloadType == 127; }},
        {"ttl 255", with("1.1/32", "1.1/255"), [](const SDPSession& s) { return s.ttl == 255; }},
        {"ttl with an address count", with("1.1/32", "1.1/32/3"), [](const SDPSession& s) { return s.ttl == 32; }},
        {"128 channels", with("48000/8", "48000/128"), [](const SDPSession& s) { return s.numChannels == 128; }},
        {"PTP domain 255", with("domain-nmbr=0", "domain-nmbr=255"), [](const SDPSession& s) { return s.ptpDomain == 255; }},
        {"session ID 2^64-1", with("- 1311768467 1 ", "- 18446744073709551615 1 "),
         [](const SDPSession& s) { return s.sessionID == UINT64_MAX && s.sessionIDText.empty(); }},
        {"session ID 2^64", with("- 1311768467 1 ", "- 18446744073709551616 1 "),
         [](const SDPSession& s) { return s.sessionID == 0 && s.sessionIDText == "18446744073709551616"; }},
    };
    int wronglyRefused = 0;
    for (const auto& c : accepted) {
        const auto session = SDPParser::parseString(c.sdp);
        if (!session || !c.holds(*session)) {
            std::cerr << "\n  refused or misread " << c.what;
            ++wronglyRefused;
        }
    }
    if (wronglyAccepted || wronglyRefused) std::cerr << "\n";
    assert(wronglyAccepted == 0 && wronglyRefused == 0);

    std::cout << "PASSED\n";
}

// Some intercom systems write a session ID and version of up to 128 bits. RFC
// 8866 sets no limit, so the description is read and both are kept to the digit
void testLongOriginDescription() {
    std::cout << "Test: a description with an o= line above 64 bits... ";

    const auto read = SDPParser::parseString(TestSupport::longOriginSdp());
    assert(read && read->isValid());
    assert(read->originUsername == "TEST_AES67" && read->originAddress == "192.0.2.120");
    assert(read->sessionIDText == TestSupport::kLongID && read->sessionID == 0);
    assert(read->sessionVersionText == TestSupport::kLongVersion && read->sessionVersion == 0);
    assert(read->sessionName == "Test stream 1");
    assert(read->connectionAddress == "239.192.144.71" && read->ttl == 10 && read->port == 5004);
    assert(read->payloadType == 96 && read->encoding == "L24" && read->sampleRate == 48000);
    assert(read->numChannels == 8 && read->ptime == 1.0 && read->framecount == 48);
    assert(read->sourceAddress == "192.0.2.120" && read->direction == "recvonly");
    assert(read->ptpMasterMAC == "02-00-5E-FF-FE-10-20-30" && read->ptpDomain == 0);
    assert(read->ptpVersion == "IEEE1588-2008" && read->mediaClockType == "direct=0");
    assert(read->otherRefClocks.empty() && read->customAttributes.empty());

    const std::string written = SDPParser::generate(*read);
    assert(written.find("o=TEST_AES67 " + TestSupport::kLongID + " " + TestSupport::kLongVersion +
                        " IN IP4 192.0.2.120\r\n") != std::string::npos);

    const auto newer = [](const std::string& a, const std::string& b) {
        const auto digits = [](const std::string& version) {
            TestSupport::LongOriginStream stream;
            stream.version = version;
            const auto session = SDPParser::parseString(TestSupport::longOriginSdp(stream));
            assert(session);
            return sessionVersionDigits(*session);
        };
        return isNewerSessionVersion(digits(a), digits(b));
    };
    assert(newer("246802468024680246802468024680246802469", TestSupport::kLongVersion));
    assert(!newer(TestSupport::kLongVersion, TestSupport::kLongVersion));
    assert(newer("18446744073709551616", "18446744073709551615") && !newer("18446744073709551615", "18446744073709551616"));
    assert(newer("10", "9") && newer("100000000000000000000", "99999999999999999999"));
    assert(!newer("0000000000000000000000000000018446744073709551616", "18446744073709551616"));

    // streams.json can hold any text there
    SDPSession edited = *read;
    edited.sessionVersionText = "1 IN IP4";
    assert(!edited.isValid());

    std::cout << "PASSED\n";
}

// The defaults (port 5004, L24/48000/2) must not stand in for an m= line or
// an rtpmap the SDP never gave (#116)
void testMediaAndRtpmapRequired() {
    std::cout << "Test: m= and a matching rtpmap are required... ";

    const std::string head = "v=0\n"
                             "o=- 1 1 IN IP4 10.0.0.5\n"
                             "s=Required\n"
                             "c=IN IP4 239.69.1.1/32\n"
                             "t=0 0\n";

    // No m= at all
    assert(!SDPParser::parseString(head + "a=rtpmap:96 L24/48000/2\n").has_value());

    // Static PT 11 (L16/44100/1) with no rtpmap: we would play it as L24/48k/2
    assert(!SDPParser::parseString(head + "m=audio 5004 RTP/AVP 11\n").has_value());

    // An rtpmap for another PT does not describe this stream
    assert(!SDPParser::parseString(head + "m=audio 5004 RTP/AVP 96\n"
                                          "a=rtpmap:97 L16/48000/2\n").has_value());

    // Only the rtpmap for the m= PT sets the format, wherever it comes
    auto matched = SDPParser::parseString(head + "m=audio 5004 RTP/AVP 96\n"
                                                 "a=rtpmap:97 L16/44100/1\n"
                                                 "a=rtpmap:96 L24/48000/8\n"
                                                 "a=rtpmap:98 L16/96000/2\n");
    assert(matched.has_value());
    assert(matched->payloadType == 96);
    assert(matched->encoding == "L24" && matched->sampleRate == 48000 && matched->numChannels == 8);

    std::cout << "PASSED\n";
}

void testOriginRequired() {
    std::cout << "Test: o= is required, so a generated SDP parses back... ";

    const std::string body = "s=No origin\n"
                             "c=IN IP4 239.69.1.1/32\n"
                             "t=0 0\n"
                             "m=audio 5004 RTP/AVP 96\n"
                             "a=rtpmap:96 L24/48000/2\n";

    // Found by Tests/Fuzz/FuzzSdpParser: without o= the session has no origin
    // address, and generate() wrote "o=- <id> 0 IN IP4 " that does not parse
    assert(!SDPParser::parseString("v=0\n" + body).has_value());

    auto withOrigin = SDPParser::parseString("v=0\no=- 7 1 IN IP4 10.0.0.5\n" + body);
    assert(withOrigin.has_value());
    assert(SDPParser::parseString(SDPParser::generate(*withOrigin)).has_value());

    std::cout << "PASSED\n";
}

// #517: RFC 4566 5.3 has a sender write "s= " when the session has no name
void testBlankSessionName() {
    std::cout << "Test: a blank session name is read as -, a missing s= line is refused... ";

    const std::string head = "v=0\r\no=- 1 1 IN IP4 10.0.0.5\r\n";
    const std::string tail = "c=IN IP4 239.69.1.1/32\r\n"
                             "t=0 0\r\n"
                             "m=audio 5004 RTP/AVP 96\r\n"
                             "a=rtpmap:96 L24/48000/2\r\n";

    for (const char* line : {"s= \r\n", "s=\r\n", "s= \t \n"}) {
        const auto session = SDPParser::parseString(head + line + tail);
        assert(session.has_value());
        assert(session->sessionName == "-");
        const auto again = SDPParser::parseString(SDPParser::generate(*session));
        assert(again.has_value() && again->sessionName == "-");
    }
    assert(!SDPParser::parseString(head + tail).has_value());

    std::cout << "PASSED\n";
}

void testControlCharactersRejected() {
    std::cout << "Test: NUL and bare CR inside a line are rejected... ";

    const std::string head = "v=0\n"
                             "o=- 1 1 IN IP4 10.0.0.5\n";
    const std::string tail = "c=IN IP4 239.69.1.1/32\n"
                             "t=0 0\n"
                             "m=audio 5004 RTP/AVP 96\n"
                             "a=rtpmap:96 L24/48000/2\n";

    // Found by Tests/Fuzz/FuzzSdpParser: a CR or NUL in a field was written
    // back by generate(), so the SDP announced over SAP did not parse
    assert(!SDPParser::parseString(head + "s=Bad\rname\n" + tail).has_value());
    const char nulName[] = "s=Bad\0name\n";
    assert(!SDPParser::parseString(head + std::string(nulName, sizeof(nulName) - 1) + tail).has_value());
    assert(!SDPParser::parseString(head + "s=Fine\n" + tail + "a=x-vendor:a\rc=IN IP4 239.1.1.1\n").has_value());

    // A field of only whitespace is no field: an o= line whose username is
    // a form feed has five fields, not six (also found by fuzzing)
    assert(!SDPParser::parseString("v=0\no=\f 1 1 IN IP4 10.0.0.5\ns=Fine\n" + tail).has_value());

    // CRLF line endings are still fine
    assert(SDPParser::parseString("v=0\r\no=- 1 1 IN IP4 10.0.0.5\r\ns=Fine\r\nc=IN IP4 239.69.1.1/32\r\n"
                                  "t=0 0\r\nm=audio 5004 RTP/AVP 96\r\na=rtpmap:96 L24/48000/2\r\n")
               .has_value());

    std::cout << "PASSED\n";
}

// RAVENNA equipment gives the range of frame counts it supports, and may leave
// out the stop time (#579)
void testFrameCountRange() {
    std::cout << "Test: a framecount range and t=0 are read... ";

    // Merging, "Configure Merging and AES67 Devices", page 4, without the
    // guide's remarks after ';'
    const auto merging = SDPParser::parseString(R"(v=0
o=- 1 0 IN IP4 169.254.89.126
s=Test1
t=0
a=clock-domain:PTPv2 0
m=audio 5678 RTP/AVP 98
c=IN IP4 239.1.40.64
a=rtpmap:98 L24/48000/8
a=sync-time:0
a=framecount:1-48
a=ptime 1.0
a=mediaclk:direct=0
a=ts-refclk:ptp=IEEE1588-2008:00-0B-2F-FF-FE-01-38-83:0
a=recvonly
a=maxptime 1.0
)");
    assert(merging.has_value());
    assert(merging->connectionAddress == "239.1.40.64" && merging->port == 5678 && merging->payloadType == 98);
    assert(merging->encoding == "L24" && merging->sampleRate == 48000 && merging->numChannels == 8);
    assert(merging->ptime == 1.0 && merging->framecount == 48);
    assert(merging->timeStart == 0 && merging->timeStop == 0);
    assert(merging->ptpMasterMAC == "00-0B-2F-FF-FE-01-38-83");

    // gstreamer-devel, December 2015, message 055659
    const std::string gstreamer = R"(v=0
o=- 1 0 IN IP4 169.254.19.237
s=Session Test Name
t=0 0
a=clock-domain:PTPv2 0
m=audio 5004 RTP/AVP 98
c=IN IP4 232.249.178.198/1
a=rtpmap:98 L24/44100/8
a=sync-time:0
a=framecount:32-64
a=ptime:1.4512471
a=mediaclk:direct=0
a=maxptime:1.4512471
a=udp-src:8554
a=rtcp:5005
)";
    const auto described = SDPParser::parseString(gstreamer);
    assert(described.has_value());
    assert(described->sampleRate == 44100 && described->numChannels == 8 && described->ttl == 1);
    assert(described->ptime == 1.4512471 && framesPerPacket(*described) == 64);
    assert(described->framecount == 64);  // from the packet time, not from the range
    const auto again = SDPParser::parseString(SDPParser::generate(*described));
    assert(again && again->framecount == 64);

    // One number is still held to the limit, and the refusal is explained
    std::string tooMany = gstreamer;
    tooMany.replace(tooMany.find("32-64"), 5, "513");
    std::string problem;
    assert(!SDPParser::parseString(tooMany, &problem).has_value());
    assert(problem == "Frame count must be at most 512");

    std::cout << "PASSED\n";
}

void testPacketTimeWithRange() {
    std::cout << "Test: a=ptime with a space, and a framecount range without a packet time... ";

    const auto describe = [](const std::string& rate, const std::string& attributes) {
        return "v=0\no=- 1 1 IN IP4 10.0.0.5\ns=Range\nc=IN IP4 239.69.1.1/32\nt=0 0\nm=audio 5004 RTP/AVP 96\n"
               "a=rtpmap:96 L24/" + rate + "/2\n" + attributes;
    };
    struct Case {
        std::string rate;
        std::string attributes;
        double ptime;  // 0: refused
        uint32_t framecount;
    };
    const std::vector<Case> cases = {
        {"48000", "a=ptime 1.0\n", 1.0, 48},
        {"48000", "a=ptime 0.33\na=framecount:1-48\n", 0.33, 16},
        {"48000", "a=framecount:1-12\na=ptime\t0.125\n", 0.125, 6},
        {"48000", "a=ptime 0.25:\na=framecount:1-12\n", 0.25, 12},
        // No packet time: 1 ms if the range has it
        {"48000", "a=framecount:1-48\n", 1.0, 48},
        {"48000", "a=framecount: 48 - 192\n", 1.0, 48},
        {"48000", "a=framecount:48-1\n", 1.0, 48},
        {"48000", "a=framecount:1-12\n", 0, 0},
        {"48000", "a=framecount:64-128\n", 0, 0},
        {"96000", "a=framecount:1-48\n", 0, 0},
        {"96000", "a=framecount:1-96\n", 1.0, 96},
        // 1 ms at 44.1 kHz is 44 or 45 frames, or the 48 that AES67 calls 1 ms
        {"44100", "a=framecount:1-44\n", 1.0, 44},
        {"44100", "a=framecount:48-64\n", 1.0, 44},
        {"44100", "a=framecount:1-16\n", 0, 0},
        // "fast" is no packet time
        {"48000", "a=ptime fast\na=framecount:1-48\n", 1.0, 48},
        {"48000", "a=ptime fast\na=framecount:1-12\n", 0, 0},
        // The last of several counts
        {"48000", "a=framecount:1-12\na=framecount:1-48\n", 1.0, 48},
        {"48000", "a=framecount:1-48\na=framecount:1-12\n", 0, 0},
        {"48000", "a=framecount:1-12\na=framecount:48\n", 1.0, 48},
        {"48000", "a=framecount:48\na=framecount:1-12\n", 0, 0},
        {"48000", "a=framecount:48\na=framecount:1-12\na=ptime:0.125\n", 0.125, 6},
    };
    int wrong = 0;
    for (const auto& c : cases) {
        std::string problem;
        const auto session = SDPParser::parseString(describe(c.rate, c.attributes), &problem);
        const bool isRight =
            c.ptime > 0 ? session && session->ptime == c.ptime && session->framecount == c.framecount
                        : !session && problem == "it has no readable a=ptime line, and 1 ms is outside its a=framecount range";
        if (!isRight) {
            std::cerr << "\n  wrong at " << c.rate << ": " << c.attributes << "  " << problem << "\n";
            ++wrong;
        }
        if (!session) continue;
        const auto again = SDPParser::parseString(SDPParser::generate(*session));
        assert(again && again->ptime == session->ptime && again->framecount == session->framecount);
    }
    assert(wrong == 0);

    std::cout << "PASSED\n";
}

void testProblemGiven() {
    std::cout << "Test: a refused description comes with the reason... ";

    const std::string head = "v=0\no=- 1 1 IN IP4 10.0.0.5\ns=Why\nt=0 0\n";
    const std::string media = "c=IN IP4 239.69.1.1/32\nm=audio 5004 RTP/AVP 96\n";
    const std::string rtpmap = "a=rtpmap:96 L24/48000/2\n";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"v=0\ns=Why\n" + media + rtpmap, "it has no o= line"},
        {head, "it has no m=audio line"},
        {head + media, "it has no a=rtpmap line for its payload type"},
        {head + media + rtpmap + "a=ptime:fast\n", "its line a=ptime:fast"},
        {head + media + rtpmap + "a=source-filter: incl\n", "its a=source-filter line is incomplete"},
        {head + media + "a=rtpmap:96 AM824/48000/2\n", "Unsupported encoding: AM824 (must be L16 or L24)"},
        {head + "i=a\rb\n" + media + rtpmap, "a line holds a CR or NUL character"},
    };
    for (const auto& [sdp, expected] : cases) {
        std::string problem;
        const bool isRead = SDPParser::parseString(sdp, &problem).has_value();
        if (isRead || problem != expected) std::cerr << "\n  expected " << expected << ", got " << problem << "\n";
        assert(!isRead && problem == expected);
    }

    std::cout << "PASSED\n";
}

// ST 2022-7 senders describe the same stream twice, on two networks. We
// receive the first section; the second's c= and port must not replace it.
void testOnlyFirstAudioSection() {
    std::cout << "Test: only the first audio section is used... ";

    auto redundant = SDPParser::parseString(R"(v=0
o=- 1 1 IN IP4 10.0.0.5
s=2022-7
t=0 0
a=group:DUP primary secondary
m=audio 5004 RTP/AVP 98
c=IN IP4 239.69.1.1/32
a=rtpmap:98 L24/48000/8
a=ptime:1
a=mid:primary
m=audio 5006 RTP/AVP 99
c=IN IP4 239.70.1.1/16
a=rtpmap:99 L16/96000/2
a=ptime:0.125
a=mid:secondary
)");
    assert(redundant.has_value());
    assert(redundant->connectionAddress == "239.69.1.1" && redundant->ttl == 32);
    assert(redundant->port == 5004 && redundant->payloadType == 98);
    assert(redundant->encoding == "L24" && redundant->sampleRate == 48000 && redundant->numChannels == 8);
    assert(redundant->ptime == 1);
    assert(redundant->customAttributes["mid"] == "primary");

    // A session-level c= applies to the section; a media-level one overrides it
    const std::string head = "v=0\n"
                             "o=- 1 1 IN IP4 10.0.0.5\n"
                             "s=Levels\n"
                             "c=IN IP4 239.69.1.1/32\n"
                             "t=0 0\n";
    auto sessionLevel = SDPParser::parseString(head + "m=audio 5004 RTP/AVP 96\n"
                                                      "a=rtpmap:96 L24/48000/2\n"
                                                      "m=audio 5006 RTP/AVP 96\n"
                                                      "c=IN IP4 239.70.1.1/32\n"
                                                      "a=rtpmap:96 L24/48000/2\n");
    assert(sessionLevel.has_value() && sessionLevel->connectionAddress == "239.69.1.1");
    auto mediaLevel = SDPParser::parseString(head + "m=audio 5004 RTP/AVP 96\n"
                                                    "c=IN IP4 239.71.1.1/32\n"
                                                    "a=rtpmap:96 L24/48000/2\n");
    assert(mediaLevel.has_value() && mediaLevel->connectionAddress == "239.71.1.1");

    // A non-audio section before the audio one is skipped, with its c= and rtpmap
    auto videoFirst = SDPParser::parseString(head + "m=video 5010 RTP/AVP 96\n"
                                                    "c=IN IP4 239.72.1.1/32\n"
                                                    "a=rtpmap:96 raw/90000\n"
                                                    "m=audio 5004 RTP/AVP 96\n"
                                                    "a=rtpmap:96 L24/48000/2\n");
    assert(videoFirst.has_value());
    assert(videoFirst->connectionAddress == "239.69.1.1" && videoFirst->port == 5004);
    assert(videoFirst->mediaType == "audio" && videoFirst->encoding == "L24");

    std::cout << "PASSED\n";
}

// Some senders put two spaces between fields; that is not a reason to drop
// the stream (#116)
void testRepeatedSpaces() {
    std::cout << "Test: repeated spaces between fields... ";

    auto session = SDPParser::parseString("v=0\n"
                                          "o=-  1729346400 0  IN IP4  192.168.1.100\n"
                                          "s=Spaces\n"
                                          "c=IN  IP4 239.69.1.1/32\n"
                                          "t=0  0\n"
                                          "m=audio  5004 RTP/AVP  96\n"
                                          "a=rtpmap:96  L24/48000/8\n");
    assert(session.has_value());
    assert(session->sessionID == 1729346400 && session->originAddress == "192.168.1.100");
    assert(session->connectionAddress == "239.69.1.1");
    assert(session->port == 5004 && session->transport == "RTP/AVP" && session->payloadType == 96);
    assert(session->encoding == "L24" && session->numChannels == 8);

    // Empty fields between slashes are still an error
    assert(!SDPParser::parseString("v=0\n"
                                   "o=- 1 1 IN IP4 10.0.0.5\n"
                                   "s=Slashes\n"
                                   "c=IN IP4 239.69.1.1/32\n"
                                   "t=0 0\n"
                                   "m=audio 5004 RTP/AVP 96\n"
                                   "a=rtpmap:96 L24//8\n").has_value());

    std::cout << "PASSED\n";
}

// Found by Tests/Fuzz/FuzzSdpParser (#190): "c=IN IP4 addr\t/0" kept the
// tab in the address, generate() wrote it at the end of the line (TTL 0 has
// no "/ttl"), and the next parse trimmed it off
void testConnectionAddressToken() {
    std::cout << "Test: connection address must be a printable token... ";

    const std::string head = "v=0\n"
                             "o=- 1 1 IN IP4 10.0.0.5\n"
                             "s=Address\n";
    const std::string tail = "t=0 0\n"
                             "m=audio 5004 RTP/AVP 96\n"
                             "a=rtpmap:96 L24/48000/2\n";
    auto parse = [&](const std::string& address) {
        return SDPParser::parseString(head + "c=IN IP4 " + address + "\n" + tail);
    };

    assert(!parse("239.69.1.1\t/0").has_value());
    assert(!parse("239.69.1.1\x01/32").has_value());
    assert(!parse("239.69.1.1\x0b/32").has_value());
    assert(!parse("239.69\t.1.1/32").has_value());
    assert(!parse("239.69.1.1\xd9\xff/32").has_value());
    assert(!parse("239.69.1.1\x7f/32").has_value());
    assert(!parse("/32").has_value());

    auto good = parse("239.69.1.1/32");
    assert(good.has_value() && good->connectionAddress == "239.69.1.1");
    auto noTtl = parse("239.69.1.1");
    assert(noTtl.has_value() && noTtl->connectionAddress == "239.69.1.1");

    // The fuzzer's input, as it was found but for the session name
    const std::string crash =
        "v=0\r\no=- 1 1 IN IP4 10.0.0L16/90\ns=Intercom t0 0\n"
        "m=audio 5004 RTP\tAVP 96\na=rtpmap:96 L24/49000/8\n"
        "c=IN IP4 2inac\xd9\xff" "01\x01\t/0/2";
    assert(!SDPParser::parseString(crash).has_value());

    std::cout << "PASSED\n";
}

// generate() left out "/0", and a c= line without a TTL parses as 32, so a
// host-only TTL 0 stream exported and imported again would reach the network
void testTtlRoundTrip() {
    std::cout << "Test: c= TTL survives generate and parse... ";

    auto roundTrip = [](const SDPSession& session) {
        const std::string text = SDPParser::generate(session);
        auto reparsed = SDPParser::parseString(text);
        assert(reparsed.has_value());
        return std::make_pair(text, *reparsed);
    };

    SDPSession session = SDPParser::createDefaultTxSession("Host only", "10.0.0.5", "239.69.1.1", 5004, 2, 48000);
    for (const int ttl : {0, 1, 32, 255}) {
        session.ttl = static_cast<uint8_t>(ttl);
        const auto [text, reparsed] = roundTrip(session);
        assert(text.find("c=IN IP4 239.69.1.1/" + std::to_string(ttl) + "\r\n") != std::string::npos);
        assert(reparsed.ttl == ttl);
    }

    // The ends of the multicast range
    session.ttl = 0;
    session.connectionAddress = "224.0.0.1";
    assert(roundTrip(session).second.ttl == 0);
    session.connectionAddress = "239.255.255.255";
    assert(roundTrip(session).second.ttl == 0);

    // A unicast address has no TTL (RFC 4566 5.7)
    for (const char* unicast : {"10.0.0.9", "223.255.255.255", "240.0.0.1"}) {
        session.connectionAddress = unicast;
        session.ttl = 0;
        const auto [text, reparsed] = roundTrip(session);
        assert(text.find("c=IN IP4 " + std::string(unicast) + "\r\n") != std::string::npos);
        assert(reparsed.connectionAddress == unicast);
    }

    std::cout << "PASSED\n";
}

// #118: generate() writes fields as they are, so a line break in one from
// streams.json would add lines (a second c=, say) to the SDP sent over SAP
void testLineBreakInFieldInvalid() {
    std::cout << "Test: CR, LF and NUL in a field make a session invalid... ";

    const SDPSession good = SDPParser::createDefaultTxSession("Stream", "10.0.0.5", "239.69.1.1", 5004, 2, 48000);
    assert(good.isValid());
    assert(fieldWithLineBreak(good) == nullptr);

    for (const std::string& bad : {std::string("a\r\nc=IN IP4 10.9.9.9/32"), std::string("a\nb"),
                                  std::string("a\rb"), std::string("a\0b", 3)}) {
        SDPSession named = good;
        named.sessionName = bad;
        assert(!named.isValid());
        assert(std::string(fieldWithLineBreak(named)) == "sessionName");

        SDPSession info = good;
        info.sessionInfo = bad;
        assert(!info.isValid());
        assert(std::string(fieldWithLineBreak(info)) == "sessionInfo");

        SDPSession id = good;
        id.sessionIDText = bad;
        assert(!id.isValid() && std::string(fieldWithLineBreak(id)) == "sessionIDText");

        SDPSession version = good;
        version.sessionVersionText = bad;
        assert(!version.isValid() && std::string(fieldWithLineBreak(version)) == "sessionVersionText");

        SDPSession address = good;
        address.connectionAddress = bad;
        assert(!address.isValid());

        SDPSession custom = good;
        custom.customAttributes["x-note"] = bad;
        assert(!custom.isValid());
        assert(std::string(fieldWithLineBreak(custom)) == "customAttributes");
    }

    std::cout << "PASSED\n";
}

// #472: what older versions of the Manager app exported
void testManagerExport() {
    std::cout << "Test: an SDP exported by the Manager app... ";

    const auto session = SDPParser::parseString(
        "v=0\r\n"
        "o=- 1729346400 1 IN IP4 127.0.0.1\r\n"
        "s=Studio A\r\n"
        "i=Main mix\r\n"
        "c=IN IP4 239.69.83.171/15\r\n"
        "t=0 0\r\n"
        "a=clock-domain:PTPv2 3\r\n"
        "m=audio 5006 RTP/AVP 98\r\n"
        "a=rtpmap:98 L16/96000/6\r\n"
        "a=ptime:0.25\r\n"
        "a=recvonly\r\n");
    assert(session.has_value());
    assert(session->sessionName == "Studio A");
    assert(session->sessionInfo == "Main mix");
    assert(session->connectionAddress == "239.69.83.171");
    assert(session->ttl == 15);
    assert(session->port == 5006);
    assert(session->payloadType == 98);
    assert(session->encoding == "L16");
    assert(session->sampleRate == 96000);
    assert(session->numChannels == 6);
    assert(session->ptime == 0.25);

    // A unicast stream, which has no TTL (#615)
    const auto unicast = SDPParser::parseString(
        "v=0\r\n"
        "o=- 1729346400 1 IN IP4 127.0.0.1\r\n"
        "s=Studio A\r\n"
        "c=IN IP4 192.168.1.20\r\n"
        "t=0 0\r\n"
        "a=clock-domain:PTPv2 0\r\n"
        "m=audio 5004 RTP/AVP 97\r\n"
        "a=rtpmap:97 L24/48000/2\r\n"
        "a=ptime:1\r\n"
        "a=recvonly\r\n");
    assert(unicast.has_value());
    assert(unicast->connectionAddress == "192.168.1.20");

    std::cout << "PASSED\n";
}

// #540: how many channels fit depends on the packet time, and the message for
// a send stream that is too wide names one that carries them
void testShorterPacketsCarryMoreChannels() {
    std::cout << "Test: Shorter packets carry more channels... ";
    const auto problem = [](uint32_t rate, uint16_t channels, double ptime) {
        SDPSession session =
            SDPParser::createDefaultTxSession("Wide", "10.0.0.5", "239.69.1.1", 5004, channels, rate);
        session.ptime = ptime;
        session.framecount = framesPerPacket(session);
        return packetSizeProblem(session);
    };
    const auto contains = [](const std::string& text, const char* part) {
        return text.find(part) != std::string::npos;
    };
    assert(problem(192000, 8, 0.25).empty());
    assert(problem(384000, 8, 0.125).empty());
    assert(problem(192000, 8, 1.0) ==
           "8 channels don't fit in one packet at 192 kHz. The most is 2. Use two or more send streams, "
           "or packets of 0.25 ms (\"ptime\": 0.25).");
    assert(contains(problem(384000, 8, 1.0), "or packets of 0.125 ms"));
    assert(contains(problem(384000, 8, 0.25), "or packets of 0.125 ms"));
    assert(contains(problem(48000, 8, 4.0), "or packets of 1 ms"));
    // Shorter packets don't help over the 8 channels a send stream may carry
    assert(!contains(problem(48000, 16, 1.0), "ptime"));
    std::cout << "PASSED\n";
}

void runAllTests() {
    std::cout << "\n=== AES67 SDP Parser Test Suite ===\n\n";

    testBasicSDPParsing();
    testIntercomSDP();
    testSourceFilterForms();
    testL16Encoding();
    testHighSampleRates();
    testMultiChannelConfigurations();
    testSDPGeneration();
    testOriginLineFromDefaults();
    testTsRefclkForms();
    testTsRefclkVersions();
    testTsRefclkLevelsAndRepeats();
    testFractionalPtime();
    testRtpmapWithoutChannelCount();
    testPacketTimingValidation();
    testPacketsAt44100();
    testShorterPacketsCarryMoreChannels();
    testNumericRanges();
    testLongOriginDescription();
    testFrameCountRange();
    testPacketTimeWithRange();
    testProblemGiven();
    testEncodingAndPayloadTypeValidation();
    testMediaAndRtpmapRequired();
    testOriginRequired();
    testBlankSessionName();
    testControlCharactersRejected();
    testOnlyFirstAudioSection();
    testRepeatedSpaces();
    testConnectionAddressToken();
    testTtlRoundTrip();
    testLineBreakInFieldInvalid();
    testManagerExport();
    testInvalidSDP();
    testFileOperations();

    std::cout << "\n✅ All SDP Parser tests passed!\n\n";
}

} // namespace Tests
} // namespace AES67

int main() {
    try {
        AES67::Tests::runAllTests();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "❌ Test failed with exception: " << e.what() << "\n";
        return 1;
    }
}
