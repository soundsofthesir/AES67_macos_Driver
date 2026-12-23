//
// TestHalNotifier.cpp
// AES67 macOS Driver
// #529: Core Audio is told of changes from a thread that nothing waits for,
// so a notice it holds back can't keep StopIO from ending. No change may be
// lost, and no call may be made once the notifier has stopped.
//

#include "../Driver/HalNotifier.h"
#include "../NetworkEngine/Clock/RecoveredClockSource.h"
#include "TestReport.h"
#include "TestWait.h"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;

namespace {

void check(bool condition, const std::string& what) {
    if (!condition) TestReport::problem(what);
}

bool waitUntilIdle(const HalNotifier& notifier) {
    return TestWait::waitUntil([&] { return notifier.idle(); });
}

// Core Audio holds the notice until the stop has returned, and the stop joins
// the receive thread that changed the clock, as StopIO does
void testStopReturnsWhileANoticeIsHeld() {
    std::cout << "A stop returns while Core Audio holds the clock notice" << std::endl;
    std::atomic<bool> held{false};
    std::atomic<bool> stopReturned{false};
    std::atomic<bool> timedOut{false};
    HalNotifier notifier(1, [&](std::size_t) {
        held = true;
        if (!TestWait::waitUntil([&] { return stopReturned.load(); })) timedOut = true;
    });
    RecoveredClockSource source(ClockServo::Config{}, {}, HostTimebase{1, 1}, [&] { notifier.post(0); });

    int stream = 0;
    std::atomic<bool> receiving{true};
    std::thread receiveThread([&] {
        for (uint64_t now = 0; receiving; now += 1000000) {
            source.observe(&stream, now, 384.0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    check(TestWait::waitUntil([&] { return held.load(); }), "the first packet is not reported");
    receiving = false;
    receiveThread.join();
    source.streamStopped(&stream);
    stopReturned = true;

    check(waitUntilIdle(notifier), "the notices don't end");
    check(!timedOut, "the stop waited for the notice");
}

void testChangesDuringACallBecomeOneCall() {
    std::cout << "Changes during a call become one more call, with the last value" << std::endl;
    std::atomic<int> value{0};
    std::atomic<bool> release{false};
    std::vector<int> told;  // read only once idle
    std::atomic<int> calls{0};
    HalNotifier notifier(2, [&](std::size_t notice) {
        if (notice != 1) return;
        const int now = value;
        told.push_back(now);
        ++calls;
        TestWait::waitUntil([&] { return release.load(); });
    });
    value = 1;
    notifier.post(1);
    check(TestWait::waitUntil([&] { return calls == 1; }), "the first change is not reported");
    for (int i = 2; i <= 100; ++i) {
        value = i;
        notifier.post(1);
    }
    release = true;
    check(waitUntilIdle(notifier), "the notices don't end");
    check(told == std::vector<int>{1, 100}, "expected the values 1 and 100, in " + std::to_string(told.size()) +
                                                " calls");
}

void testNoChangeIsLost() {
    std::cout << "The last change of each of several threads is reported" << std::endl;
    constexpr std::size_t kThreads = 4;
    constexpr int kChanges = 20000;
    std::vector<std::atomic<int>> values(kThreads);
    std::vector<std::atomic<int>> told(kThreads);
    for (std::size_t i = 0; i < kThreads; ++i) {
        values[i] = 0;
        told[i] = 0;
    }
    // Two threads share a notice, and each call reads both of their values
    HalNotifier notifier(kThreads / 2, [&](std::size_t notice) {
        for (std::size_t i = notice; i < kThreads; i += kThreads / 2) told[i] = values[i].load();
    });
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            for (int change = 1; change <= kChanges; ++change) {
                values[i] = change;
                notifier.post(i % (kThreads / 2));
            }
        });
    }
    for (auto& thread : threads) thread.join();
    check(waitUntilIdle(notifier), "the notices don't end");
    for (std::size_t i = 0; i < kThreads; ++i) {
        check(told[i] == kChanges, "thread " + std::to_string(i) + ": the last value told is " +
                                       std::to_string(told[i].load()));
    }
}

void testFailedCallIsMadeAgain() {
    std::cout << "A call that throws is made again" << std::endl;
    std::atomic<int> calls{0};
    HalNotifier notifier(1, [&](std::size_t) {
        if (++calls == 1) throw std::runtime_error("test");
    });
    notifier.post(0);
    check(TestWait::waitUntil([&] { return calls == 2; }), "the notice is lost after an exception");
    check(waitUntilIdle(notifier), "the notices don't end");
}

void testFailingNoticeDoesNotHoldUpTheOthers() {
    std::cout << "A notice that keeps throwing is dropped in the end, and the others don't wait for it" << std::endl;
    std::atomic<int> failing{0};
    std::atomic<int> others{0};
    HalNotifier notifier(2, [&](std::size_t notice) {
        if (notice == 0) {
            ++failing;
            throw std::runtime_error("test");
        }
        ++others;
    });
    notifier.post(0);
    check(TestWait::waitUntil([&] { return failing > 0; }), "the failing notice is not tried");
    constexpr int kRounds = 4 * HalNotifier::kMaxRetries;
    const auto start = std::chrono::steady_clock::now();
    for (int round = 1; round <= kRounds; ++round) {
        notifier.post(1);
        check(TestWait::waitUntil([&] { return others == round; }), "a notice waits for the failing one");
    }
    check(std::chrono::steady_clock::now() - start < kRounds * kThreadFaultBackoff / 2,
          "each notice waited for the failing one");
    check(TestWait::waitUntil([&] { return notifier.idle(); }, std::chrono::seconds(20)), "the retries don't end");
    check(failing == 1 + HalNotifier::kMaxRetries, "the failing notice was tried " + std::to_string(failing.load()) +
                                                       " times");
    notifier.post(0);
    check(TestWait::waitUntil([&] { return failing > 1 + HalNotifier::kMaxRetries; }),
          "a dropped notice is not tried again when posted");
}

void testNoCallAfterStop() {
    std::cout << "stop() waits for the call being made, and none follows" << std::endl;
    std::atomic<bool> calling{false};
    std::atomic<int> calls{0};
    HalNotifier notifier(2, [&](std::size_t) {
        calling = true;
        ++calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        calling = false;
    });
    notifier.post(0);
    check(TestWait::waitUntil([&] { return calling.load(); }), "the change is not reported");
    notifier.post(1);
    notifier.stop();
    check(!calling, "stop() returned during a call");
    const int before = calls;
    notifier.post(0);
    notifier.post(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    check(calls == before, "a call was made after stop()");
    notifier.stop();  // again, as the destructor does
}

} // namespace

int main() {
    testStopReturnsWhileANoticeIsHeld();
    testChangesDuringACallBecomeOneCall();
    testNoChangeIsLost();
    testFailedCallIsMadeAgain();
    testFailingNoticeDoesNotHoldUpTheOthers();
    testNoCallAfterStop();
    return TestReport::finish();
}
