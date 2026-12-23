/// @file TestStreamLifecycle.cpp
/// @brief How one stream starts, stops and is tried again, and why it isn't running (#141).
/// Also when the reason for a silent stream is logged (#577).

#include "../NetworkEngine/SilenceNotices.h"
#include "../NetworkEngine/StreamLifecycle.h"
#include "TestReport.h"
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;
using namespace std::chrono_literals;

namespace {

void check(bool holds, const std::string& description) {
    if (!holds) TestReport::problem(description);
}

void checkText(const std::string& actual, const std::string& expected) {
    if (actual != expected) TestReport::problem("expected \"" + expected + "\", got \"" + actual + "\"");
}

/// Stands in for RTPReceiver and RTPTransmitter: starts work or fail as told
struct FakeEndpoint {
    bool startsWork{true};
    std::string reason;
    std::string calls;                // "start", "stop" and "map <channel>", in order
    std::vector<uint16_t> badStarts;  // first channels on which a start fails
    uint64_t sent{0};
    uint64_t failed{0};

    bool start() {
        calls += "start ";
        for (const uint16_t channel : badStarts) {
            if (channel == channel_) return false;
        }
        running_ = startsWork;
        return startsWork;
    }
    void stop() {
        calls += "stop ";
        running_ = false;
    }
    bool isRunning() const { return running_; }
    const std::string& startFailure() const { return reason; }
    // As the real ones: a running stream is stopped and started again
    bool updateMapping(const ChannelMapping& mapping) {
        calls += "map " + std::to_string(mapping.deviceChannelStart) + " ";
        channel_ = mapping.deviceChannelStart;
        if (!running_) return true;
        stop();
        return start();
    }
    StatisticsSnapshot getStatistics() const {
        StatisticsSnapshot stats;
        stats.packetsSent = sent;
        stats.sendErrors = failed;
        return stats;
    }

private:
    bool running_{false};
    uint16_t channel_{0};
};

struct FakeReceiver : FakeEndpoint {};
struct FakeTransmitter : FakeEndpoint {
    bool start(bool isReopening = false) {
        if (isReopening) calls += "re";
        return FakeEndpoint::start();
    }
};

using Lifecycle = StreamLifecycle<FakeReceiver, FakeTransmitter>;
using Clock = Lifecycle::Clock;

Lifecycle receiving() { return Lifecycle(std::make_unique<FakeReceiver>()); }
Lifecycle sending() { return Lifecycle(std::make_unique<FakeTransmitter>()); }

ChannelMapping mappingAt(uint16_t start) {
    ChannelMapping mapping;
    mapping.deviceChannelStart = start;
    mapping.deviceChannelCount = 2;
    mapping.streamChannelCount = 2;
    return mapping;
}

void testNewStreams() {
    Lifecycle receiver = receiving();
    check(receiver.receiver() != nullptr && receiver.transmitter() == nullptr, "a receive stream has a receiver");
    check(receiver.startNew(false), "a new receiver without IO is accepted");
    checkText(receiver.receiver()->calls, "");
    check(receiver.isActive() && !receiver.isRunning(), "and only waits");
    check(receiver.startNew(true) && receiver.isRunning(), "with IO it starts");

    Lifecycle transmitter = sending();
    check(transmitter.transmitter() != nullptr && transmitter.receiver() == nullptr,
          "a send stream has a transmitter");
    check(transmitter.startNew(false) && transmitter.isRunning(), "a transmitter starts without IO");

    Lifecycle refused = receiving();
    refused.receiver()->startsWork = false;
    refused.receiver()->reason = "No such interface";
    check(!refused.startNew(true), "a start that fails is reported");
    checkText(refused.startFailure(), "No such interface");
}

void testStopAndRestart() {
    Lifecycle stream = receiving();
    stream.start();
    stream.stop();
    check(stream.isActive() && !stream.isRunning(), "a receiver stopped with IO stays active");
    check(!stream.retryDue(Clock::now() + 1h, true), "and isn't due for a retry");
    stream.receiver()->calls.clear();
    check(stream.restart(), "a restart");
    checkText(stream.receiver()->calls, "stop start ");
}

/// Restarts the stream and checks that the next try is due `wait` later, no sooner
void checkFailedRestart(Lifecycle& stream, std::chrono::milliseconds wait) {
    const std::string text = std::to_string(wait.count()) + " ms";
    const auto before = Clock::now();
    check(!stream.restart(), "the start fails");
    const auto after = Clock::now();
    check(stream.retryDelay() == wait, "the wait should be " + text);
    check(!stream.retryDue(before + wait - 1ns, true), "not due before " + text);
    check(stream.retryDue(after + wait, true), "due after " + text);
}

void testRetryTimes() {
    Lifecycle stream = sending();
    stream.transmitter()->startsWork = false;
    for (const auto wait : {1000ms, 2000ms, 4000ms, 8000ms, 16000ms, 30000ms, 30000ms}) {
        checkFailedRestart(stream, wait);
    }

    stream.transmitter()->startsWork = true;
    check(stream.restart() && stream.isActive(), "a retry that works");
    check(stream.retryDelay() == 0ms && !stream.retryDue(Clock::now() + 1h, true), "ends the retries");

    stream.transmitter()->startsWork = false;
    checkFailedRestart(stream, 1000ms);  // the waits start over
}

void testTimes() {
    Lifecycle stream = receiving();
    check(!stream.runningFor(Clock::now()) && !stream.nextTryIn(Clock::now(), true), "a new stream has neither time");

    auto before = Clock::now();
    stream.start();
    auto after = Clock::now();
    // The start was between `before` and `after`
    const auto ranFor = [&](std::chrono::milliseconds time) {
        const auto atMost = stream.runningFor(before + time);
        const auto atLeast = stream.runningFor(after + time);
        return atMost && atLeast && *atMost <= time && *atLeast >= time;
    };
    check(ranFor(0ms) && ranFor(5000ms), "it runs since its start");
    check(!stream.nextTryIn(after, true), "and isn't tried again");
    const auto expectNewStart = [&](const char* what, const auto& act) {
        std::this_thread::sleep_for(2ms);
        before = Clock::now();
        act();
        after = Clock::now();
        check(ranFor(5000ms), std::string("it runs since ") + what);
    };
    expectNewStart("a restart", [&] { stream.restart(); });
    expectNewStart("a move", [&] { stream.routeTo(mappingAt(2), true); });
    stream.stop();
    check(!stream.runningFor(Clock::now()), "a stopped stream runs for no time");

    stream.receiver()->startsWork = false;
    before = Clock::now();
    stream.start();
    after = Clock::now();
    check(!stream.runningFor(after), "nor does one that didn't start");
    const auto early = stream.nextTryIn(before, true);
    const auto late = stream.nextTryIn(after, true);
    check(early && late && *early >= 1000ms && *late <= 1000ms && *late > 0ms, "it is tried again after 1 s");
    check(stream.nextTryIn(after + 1h, true) == 0ms, "a try that is due is never in the past");
    check(!stream.nextTryIn(after, false), "without IO a receiver isn't tried");
}

void testRetriesAndIO() {
    Lifecycle receiver = receiving();
    receiver.receiver()->startsWork = false;
    receiver.start();
    const auto later = Clock::now() + 1h;
    check(receiver.retryDue(later, true) && !receiver.retryDue(later, false), "a receiver is retried only with IO");

    Lifecycle transmitter = sending();
    transmitter.transmitter()->startsWork = false;
    transmitter.start();
    check(transmitter.retryDue(later, true) && transmitter.retryDue(later, false),
          "a transmitter is retried without IO too");
}

void testReasons() {
    Lifecycle receiver = receiving();
    check(!receiver.notRunningReason(true) && !receiver.notRunningReason(false), "a new stream has no reason");
    receiver.receiver()->startsWork = false;
    receiver.receiver()->reason = "The port is in use";
    receiver.start();
    check(!receiver.isActive(), "a failed start");
    checkText(receiver.notRunningReason(true).value_or("none"), "The port is in use");
    check(!receiver.notRunningReason(false), "without IO a receiver only waits for it");

    receiver.receiver()->reason.clear();
    receiver.restart();
    check(!receiver.isActive(), "a failure without a text is one too");
    checkText(receiver.notRunningReason(true).value_or("none"), "The driver couldn't start the stream");

    receiver.receiver()->startsWork = true;
    receiver.restart();
    check(!receiver.notRunningReason(true) && receiver.startFailure().empty(), "none once it runs");

    Lifecycle transmitter = sending();
    transmitter.transmitter()->startsWork = false;
    transmitter.transmitter()->reason = "No route";
    transmitter.start();
    checkText(transmitter.notRunningReason(false).value_or("none"), "No route");
}

void testMoves() {
    Lifecycle stream = sending();
    FakeTransmitter& endpoint = *stream.transmitter();
    check(stream.routeTo(mappingAt(2), stream.isRunning()), "a stopped stream moves");
    checkText(endpoint.calls, "map 2 ");

    stream.start();
    endpoint.calls.clear();
    check(stream.routeTo(mappingAt(4), true) && stream.isRunning(), "a running one runs on");
    checkText(endpoint.calls, "map 4 stop start ");

    // The new channels fail and the old ones work, on which it must start
    // again although it no longer runs
    endpoint.badStarts = {6};
    endpoint.calls.clear();
    check(!stream.routeTo(mappingAt(6), true), "channels that fail");
    check(stream.isActive(), "aren't noted while the old ones may work");
    check(stream.routeTo(mappingAt(4), true) && stream.isRunning(), "back on the old channels");
    checkText(endpoint.calls, "map 6 stop start map 4 start ");

    endpoint.badStarts = {4, 6};
    endpoint.reason = "Nothing works";
    check(!stream.routeTo(mappingAt(6), true) && !stream.routeTo(mappingAt(4), true), "both fail");
    stream.noteFailedMove();
    checkText(stream.startFailure(), "Nothing works");
    check(stream.retryDelay() == 1000ms, "and the stream is tried again");
}

void testReasonAfterMove() {
    const std::string moved = "The stream was moved to other channels and hasn't been started on them yet";
    Lifecycle transmitter = sending();
    transmitter.transmitter()->startsWork = false;
    transmitter.transmitter()->reason = StartFailure::noRoute("output", 2, 2);
    transmitter.start();
    transmitter.noteMoved(mappingAt(4), 2);
    checkText(transmitter.startFailure(), StartFailure::noRoute("output", 2, 2));
    transmitter.noteMoved(mappingAt(2), 2);
    checkText(transmitter.startFailure(), moved);
    check(!transmitter.isActive() && transmitter.retryDelay() == 1000ms, "it still waits for its retry");

    Lifecycle receiver = receiving();
    receiver.receiver()->startsWork = false;
    receiver.receiver()->reason = StartFailure::noRoute("input", 2, 2);
    receiver.start();
    receiver.noteMoved(mappingAt(2), 2);
    checkText(receiver.startFailure(), moved);

    receiver.receiver()->reason = "No such interface";
    receiver.restart();
    receiver.noteMoved(mappingAt(2), 2);
    checkText(receiver.startFailure(), "No such interface");

    Lifecycle running = sending();
    running.start();
    running.noteMoved(mappingAt(2), 2);
    check(running.isActive(), "a move gives a running stream no reason");
}

void testFailingSends() {
    Lifecycle stream = sending();
    FakeTransmitter& endpoint = *stream.transmitter();
    stream.start();
    const auto start = Clock::now();
    check(!stream.shouldReopenSender(start), "the first look only notes the counters");
    endpoint.failed = 10;
    check(stream.shouldReopenSender(start + 1s), "every send failed");

    endpoint.calls.clear();
    check(stream.reopenSender(), "a new socket");
    checkText(endpoint.calls, "stop restart ");  // the transmitter is told, so that it logs less (#613)
    endpoint.failed = 20;
    check(!stream.shouldReopenSender(start + 10s), "failures up to the restart don't count");
    endpoint.failed = 30;
    check(stream.shouldReopenSender(start + 11s), "later ones do");

    stream.routeTo(mappingAt(2), true);
    endpoint.failed = 40;
    check(!stream.shouldReopenSender(start + 30s), "nor do those up to a move");

    endpoint.startsWork = false;
    check(!stream.reopenSender() && !stream.isActive(), "a new socket that can't be opened is a failed start");
    endpoint.failed = 50;
    check(!stream.shouldReopenSender(start + 60s), "a stream that waits for a retry is left to it");

    Lifecycle receiver = receiving();
    receiver.start();
    receiver.shouldReopenSender(start);
    receiver.receiver()->failed = 10;
    check(!receiver.shouldReopenSender(start + 1s), "a receiver sends nothing");
}

void testReasonIsLoggedOnce() {
    ReasonLog log;
    check(log.isNews("no interface"), "the first failure is logged");
    check(!log.isNews("no interface") && !log.isNews("no interface"), "the retries aren't");
    check(log.isNews("port in use"), "another reason is");
    log.runs();
    check(log.isNews("port in use"), "and one that comes back after the stream ran");
}

void testNoPacketIsNoticedOnce() {
    const FirstPacketWatch::Time start{1000s};
    FirstPacketWatch silent;
    const auto lines = [&](int from, int to, bool isRunning) {
        int count = 0;
        for (int s = from; s < to; ++s) count += silent.isDue(isRunning, false, start + std::chrono::seconds(s)) ? 1 : 0;
        return count;
    };
    check(lines(0, 60, false) == 0, "nothing without IO");
    check(lines(60, 65, true) == 0 && lines(65, 70, false) == 0 && lines(70, 80, true) == 0,
          "or before 10 s of it in a row");
    check(lines(80, 81, true) == 1, "then the notice");
    check(lines(81, 200, true) == 0 && lines(200, 210, false) == 0 && lines(210, 300, true) == 0,
          "once, also when IO starts again");

    FirstPacketWatch heard;
    check(!heard.isDue(true, false, start) && !heard.isDue(true, true, start + 5s), "a packet came");
    check(!heard.isDue(true, true, start + 6s) && !heard.isDue(true, true, start + 100s), "so there is never a notice");
}

void testWaitForPacketsStartsAgainAfterSleep() {
    const FirstPacketWatch::Time start{1000s};
    const FirstPacketWatch::Time wake = start + 1h;
    FirstPacketWatch watch;
    bool isEarly = false;
    for (int s = 0; s < 10; ++s) isEarly = isEarly || watch.isDue(true, false, start + std::chrono::seconds(s));
    for (int s = 0; s < 10; ++s) isEarly = isEarly || watch.isDue(true, false, wake + std::chrono::seconds(s));
    check(!isEarly, "9 s before sleep don't count after it");
    check(watch.isDue(true, false, wake + 10s), "10 s after wake do");
}

} // namespace

int main() {
    testNewStreams();
    testStopAndRestart();
    testRetryTimes();
    testTimes();
    testRetriesAndIO();
    testReasons();
    testMoves();
    testReasonAfterMove();
    testFailingSends();
    testReasonIsLoggedOnce();
    testNoPacketIsNoticedOnce();
    testWaitForPacketsStartsAgainAfterSleep();
    return TestReport::finish();
}
