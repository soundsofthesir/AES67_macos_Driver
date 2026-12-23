//
// TestSAPAnnouncerSockets.cpp
// AES67 macOS Driver
// When SAPAnnouncer opens its socket again (#518), and which address it sends
// from (#603). setsockopt(), bind() and sendto() here take the place of the
// system's and only record the call, so nothing is sent and the test needs no
// network.
//

#include "../NetworkEngine/Discovery/SAPAnnouncer.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct Sent {
    int fd;
    bool deletion;
};

// The announcer's thread sends nothing within the interval set below, so
// only the test's own thread uses these
std::vector<Sent> sent;
int socketsOpened = 0;  // each sets its interface once
int sendFailuresLeft = 0;
bool addressGone = false;
std::vector<in_addr_t> bound;  // the addresses sockets were bound to

} // namespace

extern "C" int setsockopt(int /*fd*/, int level, int option, const void* /*value*/, socklen_t /*length*/) {
    if (level == IPPROTO_IP && option == IP_MULTICAST_IF) {
        if (addressGone) {
            errno = EADDRNOTAVAIL;
            return -1;
        }
        ++socketsOpened;
    }
    return 0;
}

extern "C" int bind(int /*fd*/, const struct sockaddr* address, socklen_t /*length*/) {
    bound.push_back(reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr);
    return 0;
}

extern "C" ssize_t sendto(int fd, const void* data, size_t size, int /*flags*/, const struct sockaddr* /*to*/,
                          socklen_t /*length*/) {
    if (sendFailuresLeft > 0) {
        --sendFailuresLeft;
        errno = ENXIO;
        return -1;
    }
    sent.push_back({fd, (static_cast<const uint8_t*>(data)[0] & 0x04) != 0});
    return static_cast<ssize_t>(size);
}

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

const std::string kSdp = "v=0\r\ns=Announced\r\n";
const std::string kAddress = "10.0.0.5";
constexpr uint8_t kTtl = 32;

SAPAnnouncer::Config quietConfig() {
    SAPAnnouncer::Config config;
    config.interval = std::chrono::hours(1);  // only the announcements made here
    return config;
}

void reset() {
    sent.clear();
    socketsOpened = 0;
    bound.clear();
}

void testAFailedSendOpensANewSocket() {
    std::cout << "A send that fails is tried again from a new socket" << std::endl;
    SAPAnnouncer announcer(quietConfig());
    const StreamID id = StreamID::generate();
    reset();
    announcer.announce(id, kSdp, kAddress, kTtl);
    announcer.announce(id, kSdp, kAddress, kTtl);
    CHECK(socketsOpened == 1 && sent.size() == 2, "one socket is kept while sends work");

    reset();
    sendFailuresLeft = 1;
    announcer.announce(id, kSdp, kAddress, kTtl);
    CHECK(socketsOpened == 1 && sent.size() == 1, "a new socket, and the announcement goes out at once");

    reset();
    sendFailuresLeft = 2;
    announcer.announce(id, kSdp, kAddress, kTtl);
    CHECK(sendFailuresLeft == 0 && sent.empty(), "it is tried once more, not for ever");
    announcer.announce(id, kSdp, kAddress, kTtl);
    CHECK(sent.size() == 1, "and the next announcement goes out");
    CHECK(socketsOpened == 2, "from a new socket again (opened " << socketsOpened << ")");
}

void testAnInterfaceChangeOpensANewSocket() {
    std::cout << "After an interface change with the same address, the socket is a new one" << std::endl;
    SAPAnnouncer announcer(quietConfig());
    const StreamID id = StreamID::generate();
    announcer.announce(id, kSdp, kAddress, kTtl);

    reset();
    announcer.announce(id, kSdp, kAddress, kTtl, true);
    CHECK(socketsOpened == 1, "the socket is opened again (opened " << socketsOpened << ")");
    CHECK(sent.size() == 1 && !sent[0].deletion, "the stream is announced once and not withdrawn");

    // A new address: the old description goes out on the socket it was announced from
    reset();
    announcer.announce(id, kSdp + "a=moved\r\n", "10.0.0.6", kTtl, true);
    CHECK(socketsOpened == 1, "a new address needs one new socket (opened " << socketsOpened << ")");
    CHECK(sent.size() == 2 && sent[0].deletion && !sent[1].deletion && sent[0].fd != sent[1].fd,
          "the old description is withdrawn on the old socket");
}

void testAnAddressThatIsGoneSendsNothing() {
    std::cout << "While its address is gone nothing is sent by another interface" << std::endl;
    SAPAnnouncer announcer(quietConfig());
    const StreamID id = StreamID::generate();
    reset();
    addressGone = true;
    announcer.announce(id, kSdp, kAddress, kTtl);
    CHECK(sent.empty(), "nothing is sent");
    addressGone = false;
    announcer.announce(id, kSdp, kAddress, kTtl);
    CHECK(socketsOpened == 1 && sent.size() == 1, "once it is back the stream is announced from it");
}

// #603: a stream set to an address is announced from it, as its audio is sent
void testAChosenAddressIsSentFrom() {
    std::cout << "Announcements come from a chosen address, and otherwise from the one the kernel picks" << std::endl;
    SAPAnnouncer announcer(quietConfig());
    reset();
    announcer.announce(StreamID::generate(), kSdp, kAddress, kTtl);
    CHECK(sent.size() == 1 && bound.empty(), "without a chosen address the socket isn't bound");

    announcer.announce(StreamID::generate(), kSdp + "a=chosen\r\n", kAddress, kTtl, false, true);
    CHECK(bound == std::vector<in_addr_t>{inet_addr(kAddress.c_str())}, "with one it is bound to that address");
    CHECK(sent.size() == 2 && sent[0].fd != sent[1].fd, "and the two streams don't share a socket");
}

} // namespace

int main() {
    testAFailedSendOpensANewSocket();
    testAnInterfaceChangeOpensANewSocket();
    testAnAddressThatIsGoneSendsNothing();
    testAChosenAddressIsSentFrom();

    std::cout << "\nSAP announcer sockets: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
