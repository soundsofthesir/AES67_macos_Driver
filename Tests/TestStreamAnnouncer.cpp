/// @file TestStreamAnnouncer.cpp
/// @brief What a send stream announces, with which version, and when it is withdrawn (#141).
///
/// setsockopt(), bind() and sendto() here take the place of the system's and
/// only record the call, and FakeInterfaces.h gives this machine its
/// addresses. So nothing is sent and the test needs no network.

#include "../NetworkEngine/StreamAnnouncer.h"
#include "FakeInterfaces.h"
#include "TestReport.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace {

struct Sent {
    bool deletion;
    std::string text;  // the description
};

// The announcer's thread sends nothing within the interval set below, so only
// the test's own thread uses these
std::vector<Sent> sent;
int socketsOpened = 0;           // each sets its interface once
int ttlSet = -1;                 // on the last socket opened
std::vector<in_addr_t> boundTo;  // the addresses sockets were bound to

constexpr size_t kSapHeaderBytes = 8 + sizeof("application/sdp");

} // namespace

extern "C" int setsockopt(int /*fd*/, int level, int option, const void* value, socklen_t /*length*/) {
    if (level == IPPROTO_IP && option == IP_MULTICAST_IF) ++socketsOpened;
    if (level == IPPROTO_IP && option == IP_MULTICAST_TTL) ttlSet = *static_cast<const uint8_t*>(value);
    return 0;
}

extern "C" int bind(int /*fd*/, const struct sockaddr* address, socklen_t /*length*/) {
    boundTo.push_back(reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr);
    return 0;
}

extern "C" ssize_t sendto(int /*fd*/, const void* data, size_t size, int /*flags*/, const struct sockaddr* /*to*/,
                          socklen_t /*length*/) {
    const auto* const bytes = static_cast<const char*>(data);
    sent.push_back({(bytes[0] & 0x04) != 0, std::string(bytes + kSapHeaderBytes, size - kSapHeaderBytes)});
    return static_cast<ssize_t>(size);
}

using namespace AES67;
using TestSupport::FakeAddresses;

namespace {

const std::string kAddress = "10.0.0.5";
const std::string kNewAddress = "10.0.0.6";
constexpr FakeAddresses::Mac kMac{0x00, 0x1D, 0xC1, 0x12, 0x34, 0x56};
const SdpPtpClock kGrandmaster{SDPSession{}.ptpVersion, "00-1D-C1-FF-FE-12-34-56", 3};
constexpr uint64_t kNow = 3974000000ull;  // NTP seconds in 2026

void check(bool holds, const std::string& description) {
    if (!holds) TestReport::problem(description);
}

SDPSession sendStream() {
    SDPSession sdp;
    sdp.sessionName = "Announced";
    sdp.connectionAddress = "239.69.1.2";
    sdp.port = 5004;
    sdp.ttl = 7;
    sdp.encoding = "L24";
    sdp.payloadType = 97;
    sdp.sampleRate = 48000;
    sdp.numChannels = 2;
    sdp.ptime = 1;
    sdp.framecount = 48;
    sdp.direction = "sendonly";
    sdp.sessionID = 4242;
    sdp.sessionVersion = 1;
    sdp.sourceAddress = "192.0.2.77";  // as saved, long out of date
    return sdp;
}

/// One stream on an interface given by name, and the announcer for it
struct Announced {
    uint64_t now{kNow};
    StreamID id{StreamID::generate()};
    SDPSession sdp{sendStream()};
    std::string networkInterface{if_nametoindex("lo0") != 0 ? "lo0" : "lo"};  // the one FakeAddresses fills
    std::optional<SdpPtpClock> grandmaster;
    StreamAnnouncer announcer{quietConfig()};

    Announced() {
        announcer.setNtpSecondsForTesting([this] { return now; });
    }

    /// What is sent when the stream is announced as it is now
    std::vector<Sent> announce(bool interfaceChanged = false) {
        return sentBy([&] { announcer.announce(id, sdp, networkInterface, grandmaster, interfaceChanged); });
    }
    std::vector<Sent> withdraw() {
        return sentBy([&] { announcer.withdraw(id); });
    }
    std::vector<Sent> remove() {
        return sentBy([&] { announcer.remove(id); });
    }

private:
    static SAPAnnouncer::Config quietConfig() {
        SAPAnnouncer::Config config;
        config.interval = std::chrono::hours(1);  // only the announcements made here
        return config;
    }
    template <typename Call>
    static std::vector<Sent> sentBy(Call call) {
        sent.clear();
        socketsOpened = 0;
        boundTo.clear();
        call();
        return sent;
    }
};

bool isAnnouncement(const std::vector<Sent>& packets) { return packets.size() == 1 && !packets[0].deletion; }
bool isDeletion(const std::vector<Sent>& packets) { return packets.size() == 1 && packets[0].deletion; }
/// The old description withdrawn, then the new one announced
bool isReplacement(const std::vector<Sent>& packets) {
    return packets.size() == 2 && packets[0].deletion && !packets[1].deletion;
}

bool names(const std::vector<Sent>& packets, const std::string& text) {
    return !packets.empty() && packets.back().text.find(text) != std::string::npos;
}

/// The o= line of the last packet has this version and address
bool hasOrigin(const std::vector<Sent>& packets, uint64_t version, const std::string& address) {
    return names(packets, "o=- 4242 " + std::to_string(version) + " IN IP4 " + address + "\r\n");
}

void testDescription() {
    const FakeAddresses addresses({kAddress}, nullptr, &kMac);
    Announced stream;
    const auto packets = stream.announce();
    check(isAnnouncement(packets), "a new stream is announced once");
    check(hasOrigin(packets, kNow, kAddress), "from its interface's address, with the time as the version");
    check(names(packets, "a=recvonly\r\n"), "receivers are told to receive");
    check(names(packets, "a=source-filter: incl IN IP4 239.69.1.2 " + kAddress + "\r\n"),
          "the source is the address now, not the saved one");
    check(names(packets, "a=ts-refclk:localmac=00-1D-C1-12-34-56\r\n") && !names(packets, "ts-refclk:ptp"),
          "the clock is this Mac's own without PTP");
    check(!names(packets, "a=mediaclk"), "and has no offset");
    check(ttlSet == 7, "announced as far as the stream is sent");
    check(stream.sdp.sessionVersion == kNow, "the version is stored with the stream");
    check(stream.sdp.direction == "sendonly" && stream.sdp.sourceAddress == "192.0.2.77",
          "and nothing else in it changes");
}

void testDescriptionNow() {
    Announced stream;
    const auto now = [&] { return stream.announcer.description(stream.id); };
    const auto isLastSent = [&] { return !sent.empty() && !sent.back().deletion && now() == sent.back().text; };
    check(!now(), "a stream never announced has no description");
    {
        const FakeAddresses addresses({kAddress});
        stream.announce();
        check(isLastSent(), "an announced one has the text that was sent");
        stream.grandmaster = kGrandmaster;
        stream.announce();
        check(isLastSent() && now()->find("ts-refclk:ptp") != std::string::npos, "also after a change");
        stream.withdraw();
        check(!now(), "a withdrawn one has none");
        stream.announce();
        check(isLastSent(), "until it is announced again");
        stream.sdp.sessionInfo = std::string(SAPAnnouncer::kMaxSdpBytes, 'x');
        stream.announce();
        check(!now(), "one that is too long isn't announced");
        stream.sdp.sessionInfo.clear();
        stream.announce();
    }
    const FakeAddresses none(std::vector<std::string>{});
    check(now().has_value(), "still announced");
    stream.announce(true);
    check(!now(), "nor is one without an address");
}

void testUnicastIsNotAnnounced() {
    const FakeAddresses addresses({kAddress});
    Announced stream;
    stream.sdp.connectionAddress = "10.0.0.9";
    check(stream.announce().empty(), "a unicast stream isn't announced");
    check(stream.sdp.sessionVersion == 1, "and keeps its version");
    check(!stream.announcer.description(stream.id), "and has no description");
    check(stream.withdraw().empty() && stream.remove().empty(), "so there is nothing to withdraw");
}

void testVersions() {
    const FakeAddresses addresses({kAddress});
    Announced stream;
    stream.announce();
    stream.now = kNow + 5;
    auto packets = stream.announce();
    check(isAnnouncement(packets) && hasOrigin(packets, kNow, kAddress), "unchanged: the same version, no deletion");

    stream.sdp.sessionInfo = "Changed";
    packets = stream.announce();
    check(isReplacement(packets) && hasOrigin(packets, kNow + 5, kAddress),
          "changed: the old one is withdrawn first, and the version is the time");

    stream.sdp.sessionInfo = "Changed in the same second";
    check(hasOrigin(stream.announce(), kNow + 6, kAddress), "the version is higher all the same");

    // A clock that was set back, or a version edited in streams.json
    Announced ahead;
    ahead.sdp.sessionVersion = kNow + 1000;
    check(hasOrigin(ahead.announce(), kNow + 1001, kAddress), "a saved version above the time still goes up");
}

void testWithdrawAndRemove() {
    const FakeAddresses addresses({kAddress});
    Announced stream;
    check(stream.withdraw().empty(), "a stream never announced isn't withdrawn");
    stream.announce();
    stream.now = kNow + 5;
    check(isDeletion(stream.withdraw()), "one that stops is");
    check(stream.withdraw().empty(), "once");
    auto packets = stream.announce();
    check(isAnnouncement(packets) && hasOrigin(packets, kNow, kAddress), "started again unchanged: the same version");

    check(isDeletion(stream.remove()), "a removed stream is withdrawn");
    packets = stream.announce();
    check(isAnnouncement(packets) && hasOrigin(packets, kNow + 5, kAddress),
          "and gets a new version if it is loaded again");
}

void testAddressChanges() {
    Announced stream;
    {
        const FakeAddresses addresses({kAddress});
        stream.announce();
        check(isAnnouncement(stream.announce()) && socketsOpened == 0, "the socket is kept");
        check(isAnnouncement(stream.announce(true)) && socketsOpened == 1,
              "after an interface change it is a new one, also with the same address");
    }
    {
        const FakeAddresses none(std::vector<std::string>{});
        check(isDeletion(stream.announce(true)), "without an address the stream is withdrawn");
        check(stream.announce().empty(), "once");
    }
    stream.now = kNow + 5;
    {
        const FakeAddresses addresses({kAddress});
        check(hasOrigin(stream.announce(true), kNow, kAddress), "the same address again: the same version");
    }
    const FakeAddresses addresses({kNewAddress});
    const auto packets = stream.announce(true);
    check(isReplacement(packets) && hasOrigin(packets, kNow + 5, kNewAddress), "a new address: a new version");
}

void testChosenAddressIsSentFrom() {
    const FakeAddresses addresses({kAddress, kNewAddress});
    Announced byName;
    byName.announce();
    check(boundTo.empty(), "for an interface name the kernel picks the address");
    Announced byAddress;
    byAddress.networkInterface = kNewAddress;
    check(hasOrigin(byAddress.announce(), kNow, kNewAddress), "a stream set to an address names it");
    check(boundTo == std::vector<in_addr_t>{inet_addr(kNewAddress.c_str())}, "and is announced from it");
}

void testGrandmaster() {
    const FakeAddresses addresses({kAddress}, nullptr, &kMac);
    Announced stream;
    stream.announce();
    stream.grandmaster = kGrandmaster;
    auto packets = stream.announce();
    check(isReplacement(packets) && hasOrigin(packets, kNow + 1, kAddress), "a grandmaster gives a new version");
    check(names(packets, "a=ts-refclk:ptp=IEEE1588-2008:00-1D-C1-FF-FE-12-34-56:3\r\n") && !names(packets, "localmac"),
          "that names it in place of this Mac");
    check(names(packets, "a=mediaclk:direct=0"), "with the offset of the RTP timestamps");
    check(isAnnouncement(stream.announce()), "the same one changes nothing");
    stream.grandmaster.reset();
    packets = stream.announce();
    check(isReplacement(packets) && hasOrigin(packets, kNow + 2, kAddress) && names(packets, "localmac"),
          "and without it the clock is this Mac's own again");
}

void testTooLongIsWithdrawn() {
    const FakeAddresses addresses({kAddress});
    Announced stream;
    stream.announce();
    stream.sdp.sessionInfo = std::string(SAPAnnouncer::kMaxSdpBytes, 'x');
    check(isDeletion(stream.announce()), "a description that got too long is withdrawn, not announced");
    check(stream.announce().empty(), "and stays so");
    stream.sdp.sessionInfo = "Short again";
    check(isAnnouncement(stream.announce()), "a shorter one is announced");
}

void testStreamsAreApart() {
    const FakeAddresses addresses({kAddress});
    Announced stream;
    stream.announce();
    const StreamID other = StreamID::generate();
    SDPSession sdp = sendStream();
    sdp.sessionName = "Other";
    stream.announcer.announce(other, sdp, stream.networkInterface, std::nullopt);
    stream.now = kNow + 5;
    stream.announcer.remove(other);
    check(sent.size() == 3 && names(sent, "s=Other\r\n") && sent.back().deletion, "only the stream removed is withdrawn");
    const auto packets = stream.announce();
    check(isAnnouncement(packets) && hasOrigin(packets, kNow, kAddress), "the other keeps its version");
}

} // namespace

int main() {
    testDescription();
    testDescriptionNow();
    testUnicastIsNotAnnounced();
    testVersions();
    testWithdrawAndRemove();
    testAddressChanges();
    testChosenAddressIsSentFrom();
    testGrandmaster();
    testTooLongIsWithdrawn();
    testStreamsAreApart();
    return TestReport::finish();
}
