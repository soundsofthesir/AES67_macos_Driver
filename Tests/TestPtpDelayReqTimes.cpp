//
// TestPtpDelayReqTimes.cpp
// AES67 macOS Driver
// t3 for a Delay_Req: the kernel stamp on our own looped-back multicast
// Delay_Req when it was taken during sendto(), else the time read before
// sendto() (#122). A stale, late or out-of-window loopback must not change t3.
//

#include "../NetworkEngine/PTP/PtpDelayReqTimes.h"
#include <iostream>

using namespace AES67::Ptp;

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

// sendto() for request 7 runs from 1000000 ns to 1000040 ns
constexpr uint16_t kSequence = 7;
constexpr uint64_t kBefore = 1000000;
constexpr uint64_t kAfter = 1000040;
constexpr uint64_t kKernel = 1000025;

DelayReqTimes sentRequest() {
    DelayReqTimes times;
    times.sent(kSequence, kBefore, kAfter);
    return times;
}

void testLoopbackGivesT3() {
    std::cout << "A looped-back Delay_Req stamped during sendto() gives t3" << std::endl;
    auto times = sentRequest();
    CHECK(times.onLoopback(kSequence, kKernel), "the loopback is taken");
    CHECK(times.t3() == kKernel, "t3 is the kernel stamp");
    CHECK(times.fromKernel(), "and is marked as from the kernel");
    CHECK(times.sequenceId() == kSequence, "the request is still outstanding");
}

void testFallbackWithoutLoopback() {
    std::cout << "Without a loopback, t3 is the time before sendto()" << std::endl;
    auto times = sentRequest();
    CHECK(times.t3() == kBefore, "t3 is the user-space time before the send");
    CHECK(!times.fromKernel(), "and is not marked as from the kernel");
}

void testStaleLoopbackIgnored() {
    std::cout << "A loopback for another sequenceId is ignored" << std::endl;
    auto times = sentRequest();
    CHECK(!times.onLoopback(kSequence - 1, kKernel), "the previous request's loopback is not taken");
    CHECK(!times.onLoopback(kSequence + 1, kKernel), "nor a later one's");
    CHECK(times.t3() == kBefore, "t3 is unchanged");
}

void testLoopbackAfterResponseIgnored() {
    std::cout << "A loopback after the Delay_Resp is ignored" << std::endl;
    auto times = sentRequest();
    // The Delay_Resp came first: it used the user-space t3 and closed the request
    CHECK(times.t3() == kBefore, "the Delay_Resp is answered with the time before sendto()");
    times.clear();
    CHECK(!times.onLoopback(kSequence, kKernel), "the late loopback is not taken");
    CHECK(!times.t3() && !times.sequenceId(), "nothing is outstanding");
    // The next request is not affected by the old loopback
    times.sent(kSequence + 1, kBefore + 1000000, kAfter + 1000000);
    CHECK(!times.onLoopback(kSequence, kKernel + 1000000), "the old request's loopback does not touch the next one");
    CHECK(times.t3() == kBefore + 1000000, "the next request keeps its own t3");
}

void testStampOutsideTheSendIgnored() {
    std::cout << "A stamp outside the sendto() call is not used" << std::endl;
    auto early = sentRequest();
    CHECK(!early.onLoopback(kSequence, kBefore - 1), "a stamp before the send started");
    CHECK(early.t3() == kBefore, "keeps the user-space t3");
    auto late = sentRequest();
    CHECK(!late.onLoopback(kSequence, kAfter + 1), "a stamp after sendto() returned");
    CHECK(late.t3() == kBefore, "keeps the user-space t3");
    auto edges = sentRequest();
    CHECK(edges.onLoopback(kSequence, kAfter), "a stamp at the moment sendto() returned is used");
    CHECK(edges.t3() == kAfter, "as t3");
}

void testOnlyTheFirstLoopbackCounts() {
    std::cout << "A second loopback for the same request does not move t3" << std::endl;
    auto times = sentRequest();
    times.onLoopback(kSequence, kKernel);
    CHECK(!times.onLoopback(kSequence, kKernel + 5), "the duplicate is not taken");
    CHECK(times.t3() == kKernel, "t3 stays at the first stamp");
}

void testNewRequestReplacesOld() {
    std::cout << "A new request replaces an unanswered one" << std::endl;
    auto times = sentRequest();
    times.onLoopback(kSequence, kKernel);
    times.sent(kSequence + 1, kBefore + 1000000, kAfter + 1000000);
    CHECK(times.sequenceId() == kSequence + 1, "the new request is outstanding");
    CHECK(times.t3() == kBefore + 1000000 && !times.fromKernel(), "with its own user-space t3");
}

void testSequenceWrap() {
    std::cout << "The sequenceId wraps" << std::endl;
    DelayReqTimes times;
    times.sent(0xFFFF, kBefore, kAfter);
    CHECK(!times.onLoopback(0, kKernel), "a loopback for 0 is not 65535's");
    CHECK(times.onLoopback(0xFFFF, kKernel), "65535's own loopback is taken");
}

} // namespace

int main() {
    testLoopbackGivesT3();
    testFallbackWithoutLoopback();
    testStaleLoopbackIgnored();
    testLoopbackAfterResponseIgnored();
    testStampOutsideTheSendIgnored();
    testOnlyTheFirstLoopbackCounts();
    testNewRequestReplacesOld();
    testSequenceWrap();

    std::cout << "\nPTP Delay_Req times: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
