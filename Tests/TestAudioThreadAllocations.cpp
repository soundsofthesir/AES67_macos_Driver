// Tests/TestAudioThreadAllocations.cpp
//
// #536: the send and receive threads allocate nothing per packet. An
// allocation can wait for another thread, and then packets go out late.
//
// This binary replaces the global operator new to count each thread's
// allocations. It doesn't see malloc() called directly, or locks. The IO
// callbacks are counted in TestHalExceptions.cpp, which needs Core Audio.
//
// Host-only: the stream goes to 127.0.0.1, to a port the system picks.

#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/RTP/TxContext.h"
#include "RxTestSupport.h"
#include "TestWait.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>

using namespace AES67;
using namespace AES67::TestSupport;

namespace {

thread_local long allocations = 0;  // this thread's, since it started

void* allocate(std::size_t size) {
    ++allocations;
    if (void* p = std::malloc(size ? size : 1)) {
        return p;
    }
    throw std::bad_alloc();
}

} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    ++allocations;
    return std::malloc(size ? size : 1);
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

int failed = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        ++failed;
        std::cerr << "  FAIL: " << message << std::endl;
    }
}

// Counts what a thread allocates over kCounted packets, once it has settled.
// The thread calls packet() for each.
class PacketAllocations {
public:
    static constexpr int kSettling = 100;
    static constexpr int kCounted = 1000;

    void packet() {
        if (packets_ == kSettling) before_ = allocations;
        if (packets_ == kSettling + kCounted) found_ = allocations - before_;
        ++packets_;
    }

    bool done() const { return found_ >= 0; }
    long found() const { return found_; }

private:
    int packets_{0};  // before_ too: only that thread uses them
    long before_{0};
    std::atomic<long> found_{-1};
};

void testTheCountSeesAnAllocation() {
    PacketAllocations count;
    for (int i = 0; i <= PacketAllocations::kSettling + PacketAllocations::kCounted; ++i) {
        count.packet();
        // Called by name, which the compiler may not leave out
        if (i == 50 || i == 500) ::operator delete(::operator new(1));
    }
    check(count.found() == 1, "the count should see the one allocation made while it counts");
}

uint16_t freePort() {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    const bool bound = bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
                       getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) == 0;
    close(fd);
    return bound ? ntohs(address.sin_port) : uint16_t{0};
}

void testPacketsAllocateNothing(const char* encoding) {
    RxHarness harness;
    TxRouting txRouting;
    SDPSession sdp;
    sdp.sessionName = "Allocations";
    sdp.connectionAddress = "127.0.0.1";
    sdp.port = freePort();
    sdp.encoding = encoding;
    sdp.payloadType = kPayloadTypeL24;
    sdp.sampleRate = 48000;
    sdp.numChannels = 2;
    sdp.ptime = 1;
    sdp.framecount = 48;
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamChannelCount = 2;
    mapping.deviceChannelCount = 2;

    PacketAllocations sending;
    PacketAllocations receiving;
    RTPReceiver receiver(sdp, mapping, harness.context());
    receiver.placementContextForTesting = &receiving;
    receiver.placementObserverForTesting = [](void* context, uint32_t, uint64_t, RtpPlacement::Verdict, bool) {
        static_cast<PacketAllocations*>(context)->packet();
    };
    RTPTransmitter transmitter(sdp, mapping, TxContext{harness.clock, txRouting});
    transmitter.sendLatenessContextForTesting = &sending;
    transmitter.sentObserverForTesting = [](void* context, uint32_t, uint64_t) {
        static_cast<PacketAllocations*>(context)->packet();
    };

    check(receiver.start(), "the receiver should start");
    check(transmitter.start(), "the transmitter should start");
    // Takes 1.1 s; the limit only ends a test whose packets don't arrive
    const bool counted =
        TestWait::waitUntil([&] { return sending.done() && receiving.done(); }, std::chrono::seconds(60));
    transmitter.stop();
    receiver.stop();

    std::cout << "  " << encoding << ": over " << PacketAllocations::kCounted << " packets the send thread allocated "
              << sending.found() << " times, the receive thread " << receiving.found() << " times" << std::endl;
    check(counted, "both threads should handle every packet the test counts");
    check(sending.found() <= 0, "the send thread should allocate nothing per packet");
    check(receiving.found() <= 0, "the receive thread should allocate nothing per packet");
}

} // namespace

int main() {
    std::cout << "=== Audio thread allocation tests (#536) ===" << std::endl;
    testTheCountSeesAnAllocation();
    testPacketsAllocateNothing("L24");
    testPacketsAllocateNothing("L16");
    std::cout << (failed == 0 ? "All passed" : "FAILED") << std::endl;
    return failed == 0 ? 0 : 1;
}
