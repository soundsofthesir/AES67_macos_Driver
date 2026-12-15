//
// TestPtpPathDelayMonitor.cpp
// AES67 macOS Driver
// Whether the path delay is being measured and, if not, why (#173): one
// change per real change of state, and no false alarm when the Syncs stop too.
//

#include "../NetworkEngine/PTP/PtpPathDelayMonitor.h"
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <utility>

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

using State = PathDelayMonitor::State;
using Refusal = PathDelayMonitor::Refusal;

constexpr uint64_t kSecond = 1000000000ULL;

// Delay_Reqs at a steady interval, each with a Sync after it unless told otherwise
struct Feed {
    PathDelayMonitor monitor;
    uint64_t nowNs{100 * kSecond};
    uint64_t intervalNs{kSecond};
    int changes{0};

    State state() const { return monitor.report().state; }
    void count(bool changed) { changes += changed ? 1 : 0; }
    // The request before is judged, the next goes out, `answer` happens to it
    template <typename Answer>
    void requests(int n, Answer&& answer, bool syncs = true) {
        for (int i = 0; i < n; ++i) {
            count(monitor.nextRequestDue(nowNs));
            monitor.sent(nowNs);
            if (syncs) monitor.syncReceived(nowNs + intervalNs / 4);
            answer(nowNs + intervalNs / 2);
            nowNs += intervalNs;
        }
    }
    void used(int n) { requests(n, [this](uint64_t t) { count(monitor.used(t)); }); }
    void silent(int n, bool syncs = true) { requests(n, [](uint64_t) {}, syncs); }
    void refused(int n, Refusal why) { requests(n, [this, why](uint64_t t) { monitor.refused(why, t); }); }
    void implausible(int n) { requests(n, [this](uint64_t t) { count(monitor.implausible(t)); }); }
};

void testNeverAnswered() {
    std::cout << "A master that never answers" << std::endl;
    Feed f;
    f.silent(4);
    CHECK(f.state() == State::Waiting && f.changes == 0, "three unanswered, the fourth still may be: nothing yet");
    f.silent(1);
    CHECK(f.state() == State::NeverAnswered && f.changes == 1, "four over 4 s: never answered");
    f.silent(1000);
    CHECK(f.changes == 1, "reported once (" << f.changes << ")");
    CHECK(!f.monitor.report().lastAnswerNs, "no last answer");
}

void testStopsAndComesBack() {
    std::cout << "A master that stops answering, then answers again" << std::endl;
    Feed f;
    f.used(1);
    CHECK(f.state() == State::Measured && f.changes == 1, "the first answer used: measured");
    f.used(100);
    CHECK(f.changes == 1, "reported once");
    f.silent(3);
    f.used(1);
    CHECK(f.state() == State::Measured && f.changes == 1, "three lost in a row change nothing");
    f.silent(5);
    CHECK(f.state() == State::StoppedAnswering && f.changes == 2, "four over 4 s: stopped, not never");
    f.used(1);
    CHECK(f.changes == 2, "one answer is not enough to call it measured again");
    f.used(4);
    CHECK(f.state() == State::Measured && f.changes == 3, "answers for 4 s are");
}

void testLossyMasterDoesNotFlap() {
    std::cout << "A master that answers one request in three" << std::endl;
    Feed f;
    for (int i = 0; i < 1000; ++i) {
        f.used(1);
        f.silent(2);
    }
    CHECK(f.state() == State::Measured && f.changes == 1, "one line in 3000 requests (" << f.changes << ")");
}

void testRefusals() {
    std::cout << "Answers that are refused, by reason" << std::endl;
    const Refusal reasons[] = {Refusal::WrongAddress, Refusal::WrongSequence, Refusal::OtherClock};
    for (const Refusal reason : reasons) {
        Feed f;
        f.refused(5, reason);
        CHECK(f.state() == State::Refused && f.monitor.report().reason == reason && f.changes == 1,
              "refused for reason " << static_cast<int>(reason));
        CHECK(f.monitor.report().refused[static_cast<std::size_t>(reason)] == 5, "and counted");
    }
    Feed f;
    f.used(10);
    f.implausible(6);
    CHECK(f.state() == State::Refused && f.monitor.report().reason == Refusal::ImplausibleDelay && f.changes == 2,
          "delays the servo refused");
    f.refused(5, Refusal::OtherClock);
    CHECK(f.state() == State::Refused && f.monitor.report().reason == Refusal::OtherClock && f.changes == 3,
          "another reason is another state");
    f.silent(8);
    CHECK(f.state() == State::StoppedAnswering && f.changes == 4, "then silence: it did answer before");
}

void testOthersAnswersAreNotTheMasters() {
    std::cout << "Refused answers from elsewhere do not count as the master's" << std::endl;
    Feed f;
    f.refused(5, Refusal::WrongAddress);
    f.silent(6);
    CHECK(f.state() == State::NeverAnswered, "the master itself never answered");
}

void testFloodOfBadAnswers() {
    std::cout << "A flood of bad Delay_Resps" << std::endl;
    Feed f;
    const auto flood = [&f](uint64_t t) {
        for (std::size_t i = 0; i < 1000; ++i) f.monitor.refused(static_cast<Refusal>(i % 3), t);
    };
    f.requests(100, [&](uint64_t t) {
        flood(t);
        f.count(f.monitor.used(t));
    });
    CHECK(f.state() == State::Measured && f.changes == 1, "next to good ones: still measured, one line");
    CHECK(f.monitor.report().refused[0] == 33400, "all counted (" << f.monitor.report().refused[0] << ")");
    f.requests(100, flood);
    CHECK(f.state() == State::Refused && f.changes == 2, "alone: one more line (" << f.changes << ")");

    // The worst a sender can do: change what happens as often as it can
    Feed worst;
    worst.intervalNs = kSecond / 128;
    for (int i = 0; i < 100; ++i) {
        worst.refused(520, Refusal::WrongAddress);
        worst.refused(520, Refusal::OtherClock);
    }
    const double seconds = 200.0 * 520.0 / 128.0;
    CHECK(worst.changes <= seconds / 4.0, worst.changes << " lines in " << seconds << " s: at most one per 4 s");
}

void testRates() {
    std::cout << "The fastest and slowest Delay_Req rates" << std::endl;
    Feed fast;
    fast.intervalNs = kSecond / 128;
    fast.used(1);
    fast.silent(500);
    CHECK(fast.state() == State::Measured, "500 unanswered in under 4 s: not yet");
    fast.silent(20);
    CHECK(fast.state() == State::StoppedAnswering && fast.changes == 2, "over 4 s: stopped");

    Feed slow;
    slow.intervalNs = 64 * kSecond;
    // A Sync a second: the latest is always recent when a request is due
    const auto syncs = [&slow](uint64_t t) { slow.monitor.syncReceived(t + slow.intervalNs / 2 - 1); };
    slow.used(1);
    slow.requests(4, syncs);
    CHECK(slow.state() == State::Measured, "one every 64 s: 4 minutes without an answer, not yet");
    slow.requests(1, syncs);
    CHECK(slow.state() == State::StoppedAnswering, "the fourth: stopped");
}

void testSyncsStopToo() {
    std::cout << "No false alarm when the Syncs stop as well" << std::endl;
    Feed f;
    f.used(10);
    f.silent(1);  // the last request before the cable was pulled
    f.silent(100, false);
    CHECK(f.state() == State::Measured && f.changes == 1, "the master or the network is gone: no path delay line");
    // Back, as after sleep or a replug: the first requests are lost
    f.silent(3);
    f.used(1);
    CHECK(f.state() == State::Measured && f.changes == 1, "requests lost before the gap do not add to those after");

    // Syncs every 2 s, two Delay_Reqs to each: those with no Sync since are left out
    Feed sparse;
    for (int i = 0; i < 10; ++i) {
        sparse.silent(1, true);
        sparse.silent(1, false);
    }
    CHECK(sparse.state() == State::NeverAnswered, "Syncs every 2 s are enough to judge");
}

void testRestartRunAndReset() {
    std::cout << "Unicast fallback, a reopened socket, another master" << std::endl;
    Feed f;
    f.used(1);
    f.silent(4);
    f.monitor.restartRun();  // the unicast ones were unanswered: multicast from here
    f.silent(4);
    CHECK(f.state() == State::Measured && f.changes == 1, "the multicast ones start their own count");
    f.silent(1);
    CHECK(f.state() == State::StoppedAnswering, "and are reported if unanswered too");
    f.monitor.reset();
    CHECK(f.state() == State::Waiting && f.monitor.report().requests == 0 && !f.monitor.report().lastAnswerNs,
          "another master: nothing known");
    f.silent(5);
    CHECK(f.state() == State::NeverAnswered, "which never answered, whatever the last one did");
    f.monitor.reset();
    CHECK(!f.monitor.nextRequestDue(f.nowNs) && !f.monitor.used(f.nowNs), "no request outstanding: no change");
}

void testAnsweredTooEarly() {
    std::cout << "Answers before there is a line are neither used nor missing" << std::endl;
    Feed f;
    f.requests(50, [&f](uint64_t t) { f.monitor.answeredTooEarly(t); });
    CHECK(f.state() == State::Waiting && f.changes == 0 && f.monitor.report().lastAnswerNs, "still waiting");
    f.silent(6);
    CHECK(f.state() == State::StoppedAnswering, "but it has answered: silence later is stopping");
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

void testDescribe() {
    std::cout << "The log lines" << std::endl;
    PathDelayMonitor::Report r;
    r.state = State::Measured;
    std::string text = describe(r, "M", 62000, 0);
    CHECK(text == "being measured, M answers Delay_Req", text);

    r.state = State::NeverAnswered;
    r.requests = 5;
    text = describe(r, "M", 0, 0);
    CHECK(has(text, "M has not answered any of 5 Delay_Req") && has(text, "carrying on without one"), text);

    r.state = State::StoppedAnswering;
    r.lastAnswerNs = 10 * kSecond;
    text = describe(r, "M", 62000, 15 * kSecond);
    CHECK(has(text, "M stopped answering Delay_Req, last answer 5 s before") &&
              has(text, "carrying on with the last one, 62.0 us") && !has(text, "refused"),
          text);

    r.state = State::Refused;
    const std::pair<Refusal, const char*> reasons[] = {
        {Refusal::WrongAddress, "not from the master's address"},
        {Refusal::WrongSequence, "late, or the wrong sequence number"},
        {Refusal::OtherClock, "from a clock other than the master"},
        {Refusal::ImplausibleDelay, "the delay is zero or less, or far below the others"},
    };
    for (const auto& [reason, words] : reasons) {
        r.reason = reason;
        text = describe(r, "M", 62000, 0);
        CHECK(has(text, std::string("answers refused (") + words + ")"), text);
    }
    r.refused = {3, 0, 0, 2};
    text = describe(r, "M", 62000, 0);
    CHECK(has(text, "(refused so far: 3 wrong address, 2 implausible delay)"), text);
}

} // namespace

int main() {
    testNeverAnswered();
    testStopsAndComesBack();
    testLossyMasterDoesNotFlap();
    testRefusals();
    testOthersAnswersAreNotTheMasters();
    testFloodOfBadAnswers();
    testRates();
    testSyncsStopToo();
    testRestartRunAndReset();
    testAnsweredTooEarly();
    testDescribe();

    std::cout << "\nPTP path delay monitor: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
