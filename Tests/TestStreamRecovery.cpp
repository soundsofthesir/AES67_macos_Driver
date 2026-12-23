//
// TestStreamRecovery.cpp
// AES67 macOS Driver
// Streams whose socket the system has cut off from the network without a
// change that NetworkMonitor can see (#562): a receive socket that is no
// longer in its group, and a send socket whose every send fails. Also the DSCP
// mark on the sockets that send RTCP reports, and the address that audio and
// reports are sent from.
//

#include "../NetworkEngine/Clock/HostTime.h"
#include "../NetworkEngine/Clock/MediaClock.h"
#include "../NetworkEngine/Dscp.h"
#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/RTP/RtcpPacket.h"
#include "../NetworkEngine/RTP/RtcpReporter.h"
#include "../NetworkEngine/RTP/SendFailureWatch.h"
#include "../NetworkEngine/RTP/SimpleRTP.h"
#include "TestPorts.h"
#include "TestWait.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace {

std::atomic<int> lastJoined{-1};  // the last socket that joined a group
std::atomic<int> lastWithTtl{-1};  // the last socket given a TTL, as only those that send are
std::atomic<bool> refusesDscp{false};

// What the transmitter tried to send. Every send fails
std::mutex triedMutex;
std::vector<AES67::RTP::RTPHeader> tried;

} // namespace

// These take the place of the system's
extern "C" int setsockopt(int fd, int level, int option, const void* value, socklen_t length) {
    if (option < 0) return 0;  // one that Linux doesn't have (Tests/Linux/run-portable-tests.sh)
    if (refusesDscp && level == IPPROTO_IP && option == IP_TOS) {
        errno = EPERM;
        return -1;
    }
    static const auto real =
        reinterpret_cast<int (*)(int, int, int, const void*, socklen_t)>(dlsym(RTLD_NEXT, "setsockopt"));
    const int result = real(fd, level, option, value, length);
    if (result == 0 && level == IPPROTO_IP && (option == MCAST_JOIN_GROUP || option == MCAST_JOIN_SOURCE_GROUP)) {
        lastJoined = fd;
    }
    if (result == 0 && level == IPPROTO_IP && (option == IP_MULTICAST_TTL || option == IP_TTL)) lastWithTtl = fd;
    return result;
}

extern "C" ssize_t sendmsg(int /*fd*/, const struct msghdr* message, int /*flags*/) {
    AES67::RTP::RTPHeader header;
    std::memcpy(&header, message->msg_iov[0].iov_base, sizeof(header));
    header.toHostOrder();
    {
        std::lock_guard<std::mutex> lock(triedMutex);
        tried.push_back(header);
    }
    errno = ENXIO;
    return -1;
}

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

constexpr std::chrono::milliseconds kQuiet{300};  // long enough to see that nothing comes

uint16_t testPort(int lane0Port) { return rowPort(kStreamRecoveryRtpRow, lane0Port); }

const char* loopbackName() { return if_nametoindex("lo0") != 0 ? "lo0" : "lo"; }

void sendToGroup(const char* group, uint16_t port, const std::vector<uint8_t>& data) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    in_addr loopback{};
    loopback.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &loopback, sizeof(loopback)) == 0, "a sender on loopback");
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    inet_pton(AF_INET, group, &to.sin_addr);
    CHECK(sendto(fd, data.data(), data.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) ==
              static_cast<ssize_t>(data.size()),
          "a packet to the group should be sent");
    close(fd);
}

sockaddr_storage storageFor(in_addr value) {
    sockaddr_storage storage{};
    auto* address = reinterpret_cast<sockaddr_in*>(&storage);
#ifdef __APPLE__
    address->sin_len = sizeof(sockaddr_in);
#endif
    address->sin_family = AF_INET;
    address->sin_addr = value;
    return storage;
}

in_addr addressOf(const char* text) {
    in_addr address{};
    inet_pton(AF_INET, text, &address);
    return address;
}

/// These two take a socket out of its group, or put it in, without its owner
/// knowing. macOS packs the requests to 4 bytes, too few for a reference to
/// their sockaddr_storage fields, so each address is copied in
bool loseMembership(int fd, const char* group) {
    group_req request{};
    request.gr_interface = if_nametoindex(loopbackName());
    const sockaddr_storage groupAddress = storageFor(addressOf(group));
    std::memcpy(&request.gr_group, &groupAddress, sizeof(groupAddress));
    return setsockopt(fd, IPPROTO_IP, MCAST_LEAVE_GROUP, &request, sizeof(request)) == 0;
}

bool regainMembership(int fd, const char* group, in_addr sender) {
    const sockaddr_storage groupAddress = storageFor(addressOf(group));
    if (sender.s_addr == 0) {
        group_req request{};
        request.gr_interface = if_nametoindex(loopbackName());
        std::memcpy(&request.gr_group, &groupAddress, sizeof(groupAddress));
        return setsockopt(fd, IPPROTO_IP, MCAST_JOIN_GROUP, &request, sizeof(request)) == 0;
    }
    group_source_req request{};
    request.gsr_interface = if_nametoindex(loopbackName());
    std::memcpy(&request.gsr_group, &groupAddress, sizeof(groupAddress));
    const sockaddr_storage senderAddress = storageFor(sender);
    std::memcpy(&request.gsr_source, &senderAddress, sizeof(senderAddress));
    return setsockopt(fd, IPPROTO_IP, MCAST_JOIN_SOURCE_GROUP, &request, sizeof(request)) == 0;
}

/// @param sender The only host to accept packets from; 0.0.0.0 accepts any
void testReceiverJoinsAgainAfterALostMembership(const char* group, uint16_t port, in_addr sender) {
    std::cout << "A receive socket" << (sender.s_addr != 0 ? " for one sender" : "")
              << " that lost its membership joins its group again" << std::endl;
    RTP::RTPSocket receiver;
    CHECK(receiver.openReceiver(group, port, if_nametoindex(loopbackName()), sender), "the receiver should open");

    std::vector<uint8_t> packet(sizeof(RTP::RTPHeader) + 6);
    packet[0] = 0x80;  // RTP version 2
    const auto hears = [&](std::chrono::milliseconds timeout = TestWait::kDefaultTimeout) {
        sendToGroup(group, port, packet);
        uint8_t buffer[64];
        RTP::RTPPacket received;
        return TestWait::waitUntil([&] { return receiver.receive(received, buffer, sizeof(buffer)) > 0; }, timeout);
    };
    CHECK(hears(), "it hears its group");
    CHECK(loseMembership(receiver.getFd(), group), "the membership should go");
    CHECK(!hears(kQuiet), "then it hears nothing");
    CHECK(receiver.leaveGroup() && !receiver.inGroup(), "leaving a group it is no longer in works");
    CHECK(receiver.lostMembership(), "and it can tell");
    CHECK(receiver.joinGroup() && receiver.inGroup(), "and so does joining it");
    CHECK(hears(), "it hears its group again");

    // As after a leave that failed because the interface was gone
    CHECK(receiver.leaveGroup() && !receiver.lostMembership(), "a normal leave lost nothing");
    CHECK(regainMembership(receiver.getFd(), group, sender), "the membership should be there without its knowledge");
    CHECK(receiver.joinGroup() && receiver.inGroup(), "joining a group it is already in works too");
    CHECK(hears(), "and it hears its group");
}

void testRtcpSocketJoinsAgainAfterALostMembership(const char* group, uint16_t port, in_addr sender) {
    std::cout << "An RTCP socket" << (sender.s_addr != 0 ? " for one sender" : "")
              << " that lost its membership joins its group again" << std::endl;
    constexpr uint32_t kSsrc = 0x562;
    const in_addr groupAddress = addressOf(group);
    const unsigned interfaceIndex = if_nametoindex(loopbackName());

    RtcpReporter reporter;
    const StreamID id = StreamID::generate();
    RtcpReporter::Stream stream;
    stream.name = "Lost membership";
    stream.address = group;
    stream.port = port;
    stream.networkInterface = loopbackName();
    stream.ssrc = kSsrc;
    stream.source = sender;
    stream.rtpBytesPerSecond = 1000.0;
    stream.counters = [](uint64_t) { return RtcpReporter::Counters{}; };
    lastJoined = -1;
    reporter.start(id, stream);
    const int fd = lastJoined;
    CHECK(fd >= 0 && reporter.status(id), "the reporter should join the group");

    // A receiver's report of loss. Each one heard counts
    Rtcp::Report report;
    report.ssrc = kSsrc + 1;
    report.blocks.push_back({kSsrc, 64, 3, 0, 2, 0, 0});
    const std::vector<uint8_t> packet = Rtcp::build(report, "receiver");
    const auto lossReports = [&] {
        const auto status = reporter.status(id);
        return status ? status->lossReports : 0;
    };
    const auto hears = [&](std::chrono::milliseconds timeout = TestWait::kDefaultTimeout) {
        const uint64_t before = lossReports();
        sendToGroup(group, static_cast<uint16_t>(port + 1), packet);
        return TestWait::waitUntil([&] { return lossReports() > before; }, timeout);
    };
    CHECK(hears(), "it hears its receivers");
    CHECK(loseMembership(fd, group), "the membership should go");
    CHECK(!hears(kQuiet), "then it hears nothing");
    CHECK(reporter.leaveGroup(interfaceIndex, groupAddress), "leaving a group it is no longer in works");
    CHECK(reporter.joinGroup(interfaceIndex, groupAddress), "and so does joining it");
    CHECK(hears(), "it hears its receivers again");

    CHECK(reporter.leaveGroup(interfaceIndex, groupAddress) && regainMembership(fd, group, sender),
          "the membership should be there without its knowledge");
    CHECK(reporter.joinGroup(interfaceIndex, groupAddress), "joining a group it is already in works too");
    CHECK(hears(), "and it hears its receivers");
}

// #582: reports carry their stream's DSCP mark, and go unmarked if it can't be set
void testRtcpReportsCarryTheStreamsDscp() {
    std::cout << "RTCP reports carry their stream's DSCP mark" << std::endl;
    RtcpReporter reporter;
    const auto streamTo = [](const char* address, uint16_t port, RtcpSession::Role role) {
        RtcpReporter::Stream stream;
        stream.name = "DSCP";
        stream.address = address;
        stream.port = port;
        stream.networkInterface = loopbackName();
        stream.ttl = 1;
        stream.ssrc = 0x582;
        stream.rtpBytesPerSecond = 1000.0;
        stream.counters = [](uint64_t) { return RtcpReporter::Counters{}; };
        stream.role = role;
        return stream;
    };
    // The mark on the socket that the stream's reports are sent from
    const auto dscpFor = [&](const RtcpReporter::Stream& stream) {
        const StreamID id = StreamID::generate();
        lastWithTtl = -1;
        reporter.start(id, stream);
        CHECK(reporter.status(id), "the stream should be reported on");
        const int dscp = dscpOf(lastWithTtl);
        reporter.stop(id);
        return dscp;
    };

    const struct {
        const char* what;
        RtcpReporter::Stream stream;
    } cases[] = {
        {"a multicast send stream", streamTo("239.69.94.5", testPort(17010), RtcpSession::Role::Sender)},
        {"a unicast send stream", streamTo("127.0.0.1", testPort(17012), RtcpSession::Role::Sender)},
        {"a multicast receive stream", streamTo("239.69.94.5", testPort(17010), RtcpSession::Role::Receiver)},
        {"a unicast receive stream", streamTo("127.0.0.1", testPort(17012), RtcpSession::Role::Receiver)},
    };
    for (const auto& c : cases) {
        const int standard = dscpFor(c.stream);
        CHECK(standard == 34, c.what << " marks its reports AF41 (DSCP " << standard << ")");
        RtcpReporter::Stream own = c.stream;
        own.dscp = 10;
        const int custom = dscpFor(own);
        CHECK(custom == 10, c.what << " uses its own value (DSCP " << custom << ")");
        refusesDscp = true;
        const int refused = dscpFor(own);
        refusesDscp = false;
        CHECK(refused == 0, c.what << " still reports, unmarked, if the mark is refused (DSCP " << refused << ")");
    }
}

/// The address a socket is bound to, 0.0.0.0 if none
in_addr boundAddress(int fd) {
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    CHECK(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0, "a send socket should be open");
    return address.sin_addr;
}

// #603: a stream set to an address sends its audio and its reports from that
// address. With an interface's name the kernel picks one, as before.
void testAChosenAddressIsSentFrom() {
    std::cout << "Audio and RTCP reports are sent from a chosen address" << std::endl;
    MediaClock clock;
    TxRouting routing;
    const struct {
        std::string setting;
        in_addr expected;
    } cases[] = {{"127.0.0.1", addressOf("127.0.0.1")}, {loopbackName(), in_addr{}}};
    for (const auto& c : cases) {
        for (const char* destination : {"239.69.94.6", "127.0.0.1"}) {
            const std::string what = c.setting + " to " + destination;
            SDPSession sdp;
            sdp.sessionName = "Chosen address";
            sdp.connectionAddress = destination;
            sdp.port = testPort(17014);
            sdp.numChannels = 2;
            // Multicast stays on this machine. Linux has no unicast TTL of 0
            sdp.ttl = IN_MULTICAST(ntohl(addressOf(destination).s_addr)) ? 0 : 1;
            ChannelMapping mapping;
            mapping.streamID = StreamID::generate();
            mapping.streamChannelCount = mapping.deviceChannelCount = 2;
            RTPTransmitter transmitter(sdp, mapping, TxContext{clock, routing}, c.setting);
            lastWithTtl = -1;
            CHECK(transmitter.start(), what << ": the stream should start (" << transmitter.startFailure() << ")");
            CHECK(boundAddress(lastWithTtl).s_addr == c.expected.s_addr, what << ": the audio's address");
            transmitter.stop();

            RtcpReporter reporter;
            RtcpReporter::Stream stream;
            stream.name = sdp.sessionName;
            stream.address = destination;
            stream.port = sdp.port;
            stream.networkInterface = c.setting;
            stream.ttl = sdp.ttl;
            stream.rtpBytesPerSecond = 1000.0;
            stream.counters = [](uint64_t) { return RtcpReporter::Counters{}; };
            lastWithTtl = -1;
            reporter.start(mapping.streamID, stream);
            CHECK(boundAddress(lastWithTtl).s_addr == c.expected.s_addr, what << ": the reports' address");
        }
    }

    RTP::RTPSocket socket;
    CHECK(!socket.openTransmitter("127.0.0.1", 9, 0, 1, addressOf("192.0.2.1")) && !socket.isOpen(),
          "an address this machine doesn't have can't be sent from");
    CHECK(socket.openFailure().find("the address to send from can't be used") == 0,
          "and the reason says so (" << socket.openFailure() << ")");
}

void testWhenASendSocketIsOpenedAgain() {
    std::cout << "A send socket is opened again when every send fails, with a pause between tries" << std::endl;
    using std::chrono::seconds;
    SendFailureWatch watch;
    const SendFailureWatch::Clock::time_point start{};
    uint64_t sent = 0;
    uint64_t failed = 0;
    int second = 0;
    // One second of a stream, in which this many sends work and fail
    const auto pass = [&](uint64_t works, uint64_t fails) {
        sent += works;
        failed += fails;
        return watch.shouldReopen(sent, failed, start + seconds(second++));
    };

    CHECK(!pass(0, 3), "the first call has nothing to compare with");
    CHECK(!pass(1000, 0), "not while sends work");
    CHECK(!pass(900, 100), "not after a short burst of failures");
    CHECK(!pass(1, 999), "not while one send works");
    CHECK(!pass(0, 0), "not when nothing was sent");

    // A cable that is out for almost five minutes
    std::vector<int> reopened;
    const int outAt = second;
    for (int i = 0; i < 290; ++i) {
        if (pass(0, 1000)) reopened.push_back(second - 1 - outAt);
    }
    const std::vector<int> expected{0, 2, 6, 14, 30, 60, 90, 120, 150, 180, 210, 240, 270};
    CHECK(reopened == expected, "at once, then after 2, 4, 8, 16 and at most 30 s (" << reopened.size() << " times)");

    // Fails again soon after it worked: the long pause still holds
    CHECK(!pass(1000, 0) && !pass(0, 1000), "a socket that keeps failing isn't opened every 2 s");

    // Works for a while: the next failure is a new one
    for (int i = 0; i < 40; ++i) pass(1000, 0);
    CHECK(pass(0, 1000), "a new failure is acted on at once");
    CHECK(!pass(0, 1000) && pass(0, 1000), "and again after 2 s");

    // Started again for another reason, such as a change of its interface
    for (int i = 0; i < 40; ++i) pass(1000, 0);
    watch.restarted();
    CHECK(!pass(0, 1000), "failures from before a restart don't count");
    CHECK(pass(0, 1000), "those after it do");
}

void testANewSendSocketCarriesTheStreamOn() {
    std::cout << "With a new socket a send stream has the same SSRC, packet numbers and timeline" << std::endl;
    MediaClock clock;
    clock.reset(hostTimeNow(), 0, MediaClock::samplesPerTick(48000.0, 1.0, HostTimebase::current()));
    TxRouting routing;
    SDPSession sdp;
    sdp.sessionName = "New socket";
    sdp.connectionAddress = "127.0.0.1";
    sdp.port = testPort(17004);
    sdp.encoding = "L16";
    sdp.sampleRate = 48000;
    sdp.numChannels = 2;
    sdp.payloadType = RTP::PT_AES67_L16;
    sdp.ptime = 1;
    sdp.framecount = 48;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = 2;
    mapping.deviceChannelCount = 2;
    RTPTransmitter transmitter(sdp, mapping, TxContext{clock, routing});

    const auto triedCount = [] {
        std::lock_guard<std::mutex> lock(triedMutex);
        return tried.size();
    };
    CHECK(transmitter.start(), "the transmitter should start");
    CHECK(TestWait::waitUntil([&] { return triedCount() >= 5; }), "it should try to send");
    transmitter.stop();
    const size_t before = triedCount();
    CHECK(transmitter.start(), "it should start again");
    CHECK(TestWait::waitUntil([&] { return triedCount() >= before + 5; }), "it should try to send again");
    transmitter.stop();

    if (before == 0 || tried.size() <= before) return;  // failed above
    const RTP::RTPHeader& last = tried[before - 1];
    const RTP::RTPHeader& next = tried[before];
    CHECK(next.ssrc == last.ssrc, "the SSRC stays");
    CHECK(next.sequenceNumber == static_cast<uint16_t>(last.sequenceNumber + 1), "the packet numbers go on");
    const uint32_t step = next.timestamp - last.timestamp;
    CHECK(step > 0 && step % 48 == 0 && step < 10 * 48000, "the timestamps go on by whole packets (" << step << ")");
}

} // namespace

int main() {
    const in_addr any{};
    const in_addr loopback = addressOf("127.0.0.1");  // what a socket on loopback sends from
    testReceiverJoinsAgainAfterALostMembership("239.69.94.1", testPort(17000), any);
    testReceiverJoinsAgainAfterALostMembership("239.69.94.3", testPort(17006), loopback);
    testRtcpSocketJoinsAgainAfterALostMembership("239.69.94.2", testPort(17002), any);
    testRtcpSocketJoinsAgainAfterALostMembership("239.69.94.4", testPort(17008), loopback);
    testRtcpReportsCarryTheStreamsDscp();
    testAChosenAddressIsSentFrom();
    testWhenASendSocketIsOpenedAgain();
    testANewSendSocketCarriesTheStreamOn();

    std::cout << "\nStream recovery: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
