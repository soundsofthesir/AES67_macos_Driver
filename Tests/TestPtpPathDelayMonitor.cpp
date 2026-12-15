//
// TestPtpPathDelayMonitor.cpp
// AES67 macOS Driver
// Whether the path delay is being measured and, if not, why (#173): one
// change per real change of state, and no false alarm when the Syncs stop too.
//

#include "../NetworkEngine/PTP/PtpPathDelayMonitor.h"
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
    void used(int n) {
        requests(n, [this](uint64_t t) {
            monitor.masterAnswered(t);
            count(monitor.used(t));
        });
    }
    void silent(int n, bool syncs = true) { requests(n, [](uint64_t) {}, syncs); }
    void refused(int n, Refusal why, bool syncs = true) {
        requests(n, [this, why](uint64_t t) {
            if (why == Refusal::WrongSequence) monitor.masterAnswered(t);
            monitor.refused(why);
        }, syncs);
    }
    void implausible(int n) {
        requests(n, [this](uint64_t t) {
            monitor.masterAnswered(t);
            count(monitor.implausible(t));
        });
    }
    void notSent(int n, int error) {
        for (int i = 0; i < n; ++i, nowNs += intervalNs) {
            count(monitor.nextRequestDue(nowNs));
            count(monitor.sendFailed(error, nowNs));
        }
    }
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
    CHECK(f.state() == State::NotAnswering && f.changes == 2, "four over 4 s: stopped, not never");
    f.used(1);
    CHECK(f.changes == 2, "one answer is not enough to call it measured again");
    f.used(4);
    CHECK(f.state() == State::Measured && f.changes == 3, "answers for 4 s are");
}

void testLossyMaster() {
    std::cout << "A master that answers one request in three, or one in eight" << std::endl;
    Feed third;
    for (int i = 0; i < 1000; ++i) {
        third.used(1);
        third.silent(2);
    }
    CHECK(third.state() == State::Measured && third.changes == 1,
          "one in three: being measured, one line in 3000 requests (" << third.changes << ")");

    Feed eighth;
    for (int i = 0; i < 1000; ++i) {
        eighth.used(1);
        eighth.silent(7);
    }
    CHECK(eighth.state() == State::NotAnswering && eighth.changes == 2,
          "one in eight: two lines in 8000 requests (" << eighth.changes << ")");
    const auto& report = eighth.monitor.report();
    CHECK(report.runLength == 4 && report.runMatches == 4, "the line speaks of the 4 that went unanswered");
    eighth.used(5);
    CHECK(eighth.state() == State::Measured, "measured again after a whole run of answers");

    Feed lateStart;
    for (int i = 0; i < 1000; ++i) {
        lateStart.silent(7);
        lateStart.used(1);
        if (i == 0) CHECK(lateStart.state() == State::NeverAnswered, "never answered, and one answer does not change that");
    }
    CHECK(lateStart.state() == State::NotAnswering && lateStart.changes == 2, "then it has answered, two lines in all (" << lateStart.changes << ")");

    Feed mixed;
    for (int i = 0; i < 1000; ++i) {
        mixed.refused(1, Refusal::WrongSequence);
        mixed.silent(3);
    }
    CHECK(mixed.changes == 1, "late and lost answers mixed: one line (" << mixed.changes << ")");
}

void testCannotSend() {
    std::cout << "Delay_Reqs that cannot be sent" << std::endl;
    Feed f;
    f.used(10);
    f.notSent(4, EHOSTUNREACH);
    CHECK(f.state() == State::Measured && f.changes == 1, "not yet after 3 s");
    f.notSent(1, EHOSTUNREACH);
    CHECK(f.state() == State::CannotSend && f.changes == 2 && f.monitor.report().sendError == EHOSTUNREACH,
          "four over 4 s, Syncs or not: reported with the error");
    f.notSent(1000, EHOSTUNREACH);
    CHECK(f.changes == 2, "once (" << f.changes << ")");
    CHECK(f.monitor.report().requests == 10, "they are not counted as sent");
    f.used(5);
    CHECK(f.state() == State::Measured && f.changes == 3, "and measured again");
}

void testChangesOfMasterDoNotFlood() {
    std::cout << "A change of master every second" << std::endl;
    Feed f;
    for (int i = 0; i < 100; ++i) {
        f.monitor.reset();
        f.used(1);
    }
    CHECK(f.changes == 25, "one line per 4 s (" << f.changes << " in 100 s)");
}

void testHeldBackFirstLine() {
    std::cout << "A first line held back by the 4 s between lines, then a problem" << std::endl;
    Feed f;
    f.used(1);
    f.monitor.reset();  // another master, a second later
    f.used(1);
    CHECK(f.state() == State::Waiting && f.changes == 1, "under 4 s after the last line: held back");
    f.silent(5);
    CHECK(f.state() == State::NotAnswering && f.changes == 2, "the problem is the first line for this master");
    f.used(1);
    CHECK(f.state() == State::NotAnswering && f.changes == 2, "one used answer does not end it");
    f.used(4);
    CHECK(f.state() == State::Measured && f.changes == 3, "a whole run does");
}

void testRefusals() {
    std::cout << "Answers that are refused, by reason" << std::endl;
    const Refusal reasons[] = {Refusal::WrongAddress, Refusal::WrongSequence, Refusal::OtherPort};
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
    f.refused(9, Refusal::OtherPort);
    CHECK(f.state() == State::Refused && f.monitor.report().reason == Refusal::OtherPort && f.changes == 3,
          "another reason is another state");
    f.silent(8);
    CHECK(f.state() == State::NotAnswering && f.changes == 4, "then silence: it did answer before");
}

void testOthersAnswersAreNotTheMasters() {
    std::cout << "Refused answers from elsewhere do not count as the master's" << std::endl;
    Feed f;
    f.refused(5, Refusal::WrongAddress);
    f.silent(10);
    CHECK(f.state() == State::NeverAnswered, "the master itself never answered");
}

void testFloodOfBadAnswers() {
    std::cout << "A flood of bad Delay_Resps" << std::endl;
    Feed f;
    const auto flood = [&f](uint64_t) {
        for (std::size_t i = 0; i < 1000; ++i) f.monitor.refused(static_cast<Refusal>(i % 3));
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
        worst.used(520);
    }
    const double seconds = 200.0 * 520.0 / 128.0;
    CHECK(worst.changes > 100 && worst.changes <= seconds / 4.0,
          worst.changes << " lines in " << seconds << " s: at most one per 4 s");
}

void testRates() {
    std::cout << "The fastest and slowest Delay_Req rates" << std::endl;
    Feed fast;
    fast.intervalNs = kSecond / 128;
    fast.used(1);
    fast.silent(500);
    CHECK(fast.state() == State::Measured, "500 unanswered in under 4 s: not yet");
    fast.silent(20);
    CHECK(fast.state() == State::NotAnswering && fast.changes == 2, "over 4 s: stopped");

    Feed slow;
    slow.intervalNs = 64 * kSecond;
    // A Sync a second: the latest is always recent when a request is due
    const auto syncs = [&slow](uint64_t t) { slow.monitor.syncReceived(t + slow.intervalNs / 2 - 1); };
    slow.used(1);
    slow.requests(4, syncs);
    CHECK(slow.state() == State::Measured, "one every 64 s: 4 minutes without an answer, not yet");
    slow.requests(1, syncs);
    CHECK(slow.state() == State::NotAnswering, "the fourth: stopped");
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

    // Answers that still come are judged, whatever the Syncs do
    f.refused(6, Refusal::WrongAddress, false);
    CHECK(f.state() == State::Refused && f.changes == 2, "refused answers are reported without Syncs");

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
    CHECK(f.state() == State::NotAnswering, "and are reported if unanswered too");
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
    f.requests(50, [&f](uint64_t t) {
        f.monitor.masterAnswered(t);
        f.monitor.restartRun();
    });
    CHECK(f.state() == State::Waiting && f.changes == 0, "still waiting");
    f.silent(6);
    CHECK(f.state() == State::NotAnswering, "but it has answered, so silence later is not never");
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
    CHECK(text == "M has not answered any of 5 Delay_Req; carrying on without a path delay", text);

    r.state = State::NotAnswering;
    r.runLength = r.runMatches = 4;
    r.lastAnswerNs = 10 * kSecond;
    text = describe(r, "M", 62000, 15 * kSecond);
    CHECK(text == "no answer in time from M to the last 4 Delay_Req, last answer 5 s before; "
                  "carrying on with the last path delay, 62.0 us",
          text);
    r.runMatches = 3;
    CHECK(has(describe(r, "M", 62000, 15 * kSecond), "to 3 of the last 4 Delay_Req"), "not all of them: says so");

    r.state = State::CannotSend;
    r.runMatches = 4;
    r.sendError = EHOSTUNREACH;
    text = describe(r, "M", 62000, 0);
    CHECK(has(text, std::string("could not send the last 4 Delay_Req (last error: ") + std::strerror(EHOSTUNREACH) + "), master M;"),
          text);

    r.state = State::Refused;
    const std::pair<Refusal, const char*> reasons[] = {
        {Refusal::WrongAddress, "not from the master's address"},
        {Refusal::WrongSequence, "late, or the wrong sequence number"},
        {Refusal::OtherPort, "from another clock, or another port of the master's clock"},
        {Refusal::ImplausibleDelay, "the delay is zero or less, or far below the others"},
    };
    for (const auto& [reason, words] : reasons) {
        r.reason = reason;
        text = describe(r, "M", 62000, 0);
        CHECK(has(text, std::string("answers refused for the last 4 Delay_Req (") + words + "), master M;"), text);
    }
    r.refused = {3, 0, 0, 2};
    text = describe(r, "M", 62000, 0);
    CHECK(has(text, "(refused so far: 3 wrong address, 2 implausible delay)"), text);
}

} // namespace

int main() {
    testNeverAnswered();
    testStopsAndComesBack();
    testLossyMaster();
    testCannotSend();
    testChangesOfMasterDoNotFlood();
    testHeldBackFirstLine();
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
