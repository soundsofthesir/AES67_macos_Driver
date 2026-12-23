//
// TestSAPAnnouncer.cpp
// AES67 macOS Driver
// SAP announcements (RFC 2974) for TX streams. Live tests use a test port and
// TTL 0, so nothing reaches the network or a SAP listener on port 9875.
//

#include "../NetworkEngine/Discovery/SAPAnnouncer.h"
#include "../NetworkEngine/Discovery/SAPListener.h"
#include "../NetworkEngine/NetworkInterfaceDetection.h"
#include "SapTestSupport.h"
#include "TestSkip.h"
#include "TestWait.h"
#include <arpa/inet.h>
#include <algorithm>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;
using namespace AES67::TestSupport;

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

const uint16_t kTestPort = testSapPort();

const std::string kSdp =
    "v=0\n"
    "o=- 1234 1 IN IP4 10.0.0.5\n"
    "s=Announced\n"
    "c=IN IP4 239.69.99.50/0\n"
    "t=0 0\n"
    "m=audio 5004 RTP/AVP 97\n"
    "a=rtpmap:97 L24/48000/2\n"
    "a=recvonly\n";

uint16_t hashOf(const std::vector<uint8_t>& packet) {
    return static_cast<uint16_t>((packet[2] << 8) | packet[3]);
}

void testPacketFormat() {
    std::cout << "SAP announcement packet format" << std::endl;
    const uint32_t origin = inet_addr("10.0.0.5");
    const auto packet = SAPAnnouncer::buildPacket(kSdp, origin, false);

    CHECK(packet.size() > 8 && (packet[0] >> 5) == 1, "version 1");
    CHECK((packet[0] & 0x04) == 0, "the T bit is clear for an announcement");
    CHECK((packet[0] & 0x10) == 0, "the A bit is clear for an IPv4 origin");
    CHECK(packet[1] == 0, "no authentication data");
    CHECK(hashOf(packet) != 0, "the message ID hash is never 0");
    uint32_t carriedOrigin = 0;
    std::memcpy(&carriedOrigin, packet.data() + 4, 4);
    CHECK(carriedOrigin == origin, "the originating source is the announcing address");

    const SAPAnnouncement parsed = SAPListener::parseAnnouncement(
        reinterpret_cast<const char*>(packet.data()), packet.size(), "10.0.0.5");
    CHECK(parsed.sessionDescription == kSdp, "our own listener reads back the exact SDP");
    CHECK(!parsed.deletion && parsed.originatingSource == "10.0.0.5", "an announcement from its origin");
}

void testDeletionPacket() {
    std::cout << "SAP deletion packet" << std::endl;
    const uint32_t origin = inet_addr("10.0.0.5");
    const auto announce = SAPAnnouncer::buildPacket(kSdp, origin, false);
    const auto deletion = SAPAnnouncer::buildPacket(kSdp, origin, true);
    CHECK((deletion[0] & 0x04) != 0, "the T bit marks a deletion");
    CHECK(hashOf(deletion) == hashOf(announce), "a deletion carries the announcement's message ID hash");
    CHECK(SAPListener::parseAnnouncement(reinterpret_cast<const char*>(deletion.data()), deletion.size(), "").deletion,
          "a listener does not mistake a deletion for an announcement");
}

void testHashFollowsContent() {
    std::cout << "SAP message ID hash follows the SDP" << std::endl;
    std::string changed = kSdp;
    changed.replace(changed.find("s=Announced"), 11, "s=Changed!!");
    CHECK(SAPAnnouncer::messageIdHash(kSdp) == SAPAnnouncer::messageIdHash(kSdp), "the same SDP hashes the same");
    CHECK(SAPAnnouncer::messageIdHash(kSdp) != SAPAnnouncer::messageIdHash(changed),
          "a changed SDP gets a new hash (RFC 2974)");
}

void testOversizedSdpIsNotAnnounced() {
    std::cout << "#160: an SDP that doesn't fit in one network packet is refused" << std::endl;
    SAPAnnouncer::Config config;
    config.port = kTestPort;
    SAPAnnouncer announcer(config);
    const StreamID id = StreamID::generate();
    std::string largest = kSdp + "a=x-info:";
    largest.append(SAPAnnouncer::kMaxSdpBytes - largest.size(), 'x');
    CHECK(SAPAnnouncer::buildPacket(largest, 0, false).size() == 1472, "the largest fills a 1500-byte IPv4 packet");
    CHECK(announcer.announce(id, largest, "127.0.0.1", 0) && announcer.sessionCount() == 1, "the largest is announced");
    CHECK(!announcer.announce(id, largest + "x", "127.0.0.1", 0), "one byte more is refused");
    CHECK(announcer.sessionCount() == 0, "and the session as it was before is withdrawn");
}

std::string localAddress() {
    return NetworkInterfaceDetection::getInterfaceIPAddress(NetworkInterfaceDetection::getPrimaryEthernetInterface());
}

void testAnnounceRepeatAndWithdraw() {
    std::cout << "SAP announces at once, repeats with jitter, and withdraws" << std::endl;
    const std::string address = localAddress();
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SAPAnnouncer::Config config;
    config.port = kTestPort;
    config.interval = std::chrono::milliseconds(300);
    SapCapture capture(config.group, config.port, address);
    SAPAnnouncer announcer(config);

    const auto start = std::chrono::steady_clock::now();
    const StreamID id = StreamID::generate();
    announcer.announce(id, kSdp, address, 0);
    CHECK(announcer.sessionCount() == 1, "one session announced");
    // The first at once, then six intervals
    constexpr size_t kAnnouncements = 7;
    CHECK(TestWait::waitUntil([&] { return capture.packets().size() >= kAnnouncements; }),
          "the session is announced again and again");
    announcer.withdraw(id);
    CHECK(TestWait::waitUntil([&] {
              const auto seen = capture.packets();
              return std::any_of(seen.begin(), seen.end(), isDeletion);
          }),
          "the deletion arrives");
    // Two more intervals, in which nothing may be announced
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    const auto packets = capture.packets();

    size_t announcements = 0;
    size_t deletions = 0;
    size_t afterWithdrawal = 0;
    bool sameHash = true;
    // Judged by arrival order, not by the capture thread's clock: that thread
    // stamps a packet when it reads it, so on a loaded machine an announcement
    // sent before withdraw() can be stamped after it. The announcer sends
    // under one lock and loopback delivers in order, so any announcement
    // after the deletion was sent after it.
    for (const auto& p : packets) {
        sameHash = sameHash && hashOf(p.bytes) == hashOf(packets.front().bytes);
        if (isDeletion(p)) {
            ++deletions;
        } else {
            ++announcements;
            if (deletions > 0) ++afterWithdrawal;
        }
    }
    CHECK(!packets.empty() && packets.front().at - start < std::chrono::milliseconds(100),
          "the first announcement goes out at once");
    // Nominal 300 ms, jittered to 200-400 ms: six intervals take 1.2 to 2.4 s.
    // Each wake of the announcer adds its lateness: a few ms here, 60 to
    // 100 ms on a CI runner, which is why the relaxed limit cannot be tight
    // enough to tell 1.5 times the interval from a slow machine. Twice the
    // interval takes 2.4 to 4.8 s.
    const auto sixIntervals = std::chrono::duration_cast<std::chrono::milliseconds>(
        packets.size() >= kAnnouncements ? packets[kAnnouncements - 1].at - packets.front().at
                                         : std::chrono::steady_clock::duration::zero());
    const auto slowest = TestWait::timingLimit(std::chrono::milliseconds(2600), std::chrono::milliseconds(3200));
    std::cout << "  six intervals in " << sixIntervals.count() << " ms" << std::endl;
    CHECK(announcements >= kAnnouncements && sixIntervals >= std::chrono::milliseconds(1100) && sixIntervals <= slowest,
          "re-announced every interval, with jitter (" << announcements << " announcements, six intervals in "
                                                       << sixIntervals.count() << " ms)");
    CHECK(deletions == 1, "withdrawing sends one deletion (got " << deletions << ")");
    CHECK(afterWithdrawal == 0, "nothing is announced after withdrawal");
    CHECK(sameHash, "announcements and the deletion share the session's message ID hash");
    CHECK(announcer.sessionCount() == 0, "no sessions left");

    // Intervals must vary (RFC 2974 randomises them)
    std::vector<long long> gaps;
    std::chrono::steady_clock::time_point previous{};
    for (const auto& p : packets) {
        if (isDeletion(p)) continue;
        if (previous.time_since_epoch().count() != 0) {
            gaps.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(p.at - previous).count());
        }
        previous = p.at;
    }
    bool varied = false;
    for (size_t i = 1; i < gaps.size(); ++i) varied = varied || std::llabs(gaps[i] - gaps[0]) > 15;
    CHECK(varied, "re-announcement intervals should be jittered");
}

void testDestructionWithdrawsEverything() {
    std::cout << "Destroying the announcer withdraws every session" << std::endl;
    const std::string address = localAddress();
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SAPAnnouncer::Config config;
    config.port = kTestPort;
    SapCapture capture(config.group, config.port, address);
    {
        SAPAnnouncer announcer(config);
        announcer.announce(StreamID::generate(), kSdp, address, 0);
        std::string second = kSdp;
        second.replace(second.find("s=Announced"), 11, "s=Second!!!");
        announcer.announce(StreamID::generate(), second, address, 0);
        CHECK(TestWait::waitUntil([&] { return capture.packets().size() >= 2; }), "both sessions are announced");
    }
    const auto countDeletions = [&] {
        size_t count = 0;
        for (const auto& p : capture.packets()) count += isDeletion(p) ? 1 : 0;
        return count;
    };
    TestWait::waitUntil([&] { return countDeletions() >= 2; });
    const size_t deletions = countDeletions();
    CHECK(deletions == 2, "both sessions should be deleted (got " << deletions << ")");
}

// Descriptors open in this process, counted without opening one.
int openDescriptorCount() {
    int count = 0;
    for (int fd = 0; fd < getdtablesize(); ++fd) {
        if (fcntl(fd, F_GETFD) != -1) ++count;
    }
    return count;
}

// #72: a session that moves to a new address (DHCP renewal, Wi-Fi roam) used
// to leave its old socket open, one more for every address it had been on.
void testSocketsCloseWhenNoSessionUsesThem() {
    std::cout << "#72: SAP sockets close once no session uses them" << std::endl;
    const std::string address = localAddress();
    if (address.empty() || address == "127.0.0.1") {
        TestSkip::skip("no second interface address");
        return;
    }
    SAPAnnouncer::Config config;
    config.port = kTestPort;
    config.interval = std::chrono::hours(1);  // only the announcements made here
    SAPAnnouncer announcer(config);
    const int before = openDescriptorCount();

    const StreamID moving = StreamID::generate();
    const auto sdpOn = [](const std::string& origin) {
        std::string sdp = kSdp;
        sdp.replace(sdp.find("10.0.0.5"), 8, origin);
        return sdp;
    };
    announcer.announce(moving, sdpOn("127.0.0.1"), "127.0.0.1", 0);
    CHECK(openDescriptorCount() == before + 1, "one socket for the session");
    announcer.announce(moving, sdpOn(address), address, 0);
    CHECK(openDescriptorCount() == before + 1,
          "moving to " << address << " closes the old socket (open: " << openDescriptorCount() - before << ")");
    announcer.announce(moving, sdpOn("127.0.0.1"), "127.0.0.1", 0);
    CHECK(openDescriptorCount() == before + 1,
          "and moving back too (open: " << openDescriptorCount() - before << ")");

    const StreamID sharing = StreamID::generate();
    std::string second = sdpOn("127.0.0.1");
    second.replace(second.find("s=Announced"), 11, "s=Second!!!");
    announcer.announce(sharing, second, "127.0.0.1", 0);
    CHECK(openDescriptorCount() == before + 1, "sessions on the same address and TTL share a socket");
    announcer.withdraw(moving);
    CHECK(openDescriptorCount() == before + 1, "withdrawing one keeps the socket the other uses");
    announcer.withdraw(sharing);
    CHECK(openDescriptorCount() == before, "withdrawing the last closes it");
}

// Our listener against our announcer, on the test port: the session appears,
// a change replaces it, and a withdrawal removes it (#125, #376)
void testListenerHearsTheAnnouncer() {
    std::cout << "SAP listener lists what the announcer sends, and drops it on withdrawal" << std::endl;
    const std::string address = localAddress();
    if (address.empty()) {
        TestSkip::skip("no network interface");
        return;
    }
    SAPAnnouncer::Config announcerConfig;
    announcerConfig.port = kTestPort;
    announcerConfig.interval = std::chrono::milliseconds(300);
    SAPListener::Config listenerConfig;
    listenerConfig.groups = {announcerConfig.group};
    listenerConfig.port = kTestPort;
    listenerConfig.interfaceAddress = address;
    SAPListener listener(listenerConfig);
    std::atomic<int> heard{0};
    listener.registerSessionCallback([&](const DiscoveredSession&) {
        // Calling back into the listener from a callback must not deadlock
        (void)listener.discoveredSessions();
        heard.fetch_add(1);
    });
    std::atomic<int> unreadable{0};
    listener.registerUnreadableCallback([&](const SAPAnnouncement& packet, const std::string& problem) {
        if (packet.sourceAddress == address && !problem.empty()) unreadable.fetch_add(1);
    });
    std::string error;
    CHECK(listener.start(&error), "the listener starts: " << error);

    SAPAnnouncer announcer(announcerConfig);
    const StreamID id = StreamID::generate();
    announcer.announce(id, kSdp, address, 0);
    const auto named = [&](const std::string& name) {
        const auto sessions = listener.discoveredSessions();
        return sessions.size() == 1 && sessions[0].sdp.sessionName == name;
    };
    CHECK(TestWait::waitUntil([&] { return named("Announced"); }), "the session is listed once");
    // The listener lists a session just before it calls back
    CHECK(TestWait::waitUntil([&] { return heard.load() >= 1; }), "the callback runs");

    std::string changed = kSdp;
    changed.replace(changed.find("o=- 1234 1 "), 11, "o=- 1234 2 ");
    changed.replace(changed.find("s=Announced"), 11, "s=Renamed");
    announcer.announce(id, changed, address, 0);
    CHECK(TestWait::waitUntil([&] { return named("Renamed"); }), "a changed SDP replaces it");

    announcer.withdraw(id);
    CHECK(TestWait::waitUntil([&] { return listener.discoveredSessions().empty(); }), "a withdrawal removes it");

    CHECK(unreadable.load() == 0, "all of those could be read");
    std::string refused = kSdp;
    refused.replace(refused.find("t=0 0"), 5, "t=now");
    announcer.announce(StreamID::generate(), refused, address, 0);
    CHECK(TestWait::waitUntil([&] { return unreadable.load() >= 1; }), "an SDP that can't be read is reported (#579)");
    CHECK(listener.discoveredSessions().empty(), "and not listed");

    const auto stopping = std::chrono::steady_clock::now();
    listener.stop();
    CHECK(std::chrono::steady_clock::now() - stopping < std::chrono::seconds(1),
          "stop() returns without waiting for a packet");
}

} // namespace

int main() {
    testPacketFormat();
    testDeletionPacket();
    testHashFollowsContent();
    testOversizedSdpIsNotAnnounced();
    testAnnounceRepeatAndWithdraw();
    testDestructionWithdrawsEverything();
    testSocketsCloseWhenNoSessionUsesThem();
    testListenerHearsTheAnnouncer();

    std::cout << "\nSAP announcer: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return TestSkip::exitCode(checksFailed);
}
