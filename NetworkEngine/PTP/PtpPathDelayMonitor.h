/// @file PtpPathDelayMonitor.h
/// @brief Whether the path delay is being measured and, if not, why (#173).

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

namespace AES67 {
namespace Ptp {

/// Follows what became of each Delay_Req sent to the selected master and
/// reports a change of state once. It only watches: nothing here changes how
/// the path delay is measured or used.
///
/// The first answer used makes the state Measured. Every later change needs
/// kRunLength Delay_Reqs in a row that point the same way, the first of them
/// sent at least kMinRunNs ago. So one lost packet changes nothing, a master
/// that answers only some requests keeps the state it has, and a flood of bad
/// Delay_Resps gives at most one change per kMinRunNs.
///
/// An unanswered Delay_Req counts only if a Sync came from the master after
/// it was sent: when the Syncs stop too, the master or the network has gone,
/// which is not a path delay problem. With no Sync for kMinRunNs the run
/// starts again. So a master that sends Syncs further apart than that is
/// never reported as not answering.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class PathDelayMonitor {
public:
    enum class State {
        Waiting,          // nothing known about this master yet
        Measured,         // answers come and are used
        NeverAnswered,    // the master has not answered since it was selected
        StoppedAnswering, // it did, and no longer does
        Refused,          // answers come, but none is used: see Report::reason
    };
    enum class Refusal : std::size_t {
        WrongAddress,     // not from the address the master announces from
        WrongSequence,    // answers another sequence number: late, or for another program with our identity
        OtherClock,       // to us, but from a clock or port other than the master
        ImplausibleDelay, // the servo did not use it: zero or less, or far below the others
    };
    static constexpr std::size_t kRefusals = 4;

    struct Report {
        State state{State::Waiting};
        Refusal reason{Refusal::WrongAddress};  // only for Refused
        uint64_t requests{0};                   // Delay_Reqs sent to this master
        std::array<uint64_t, kRefusals> refused{};  // Delay_Resps refused since this master, by reason
        std::optional<uint64_t> lastAnswerNs;   // host time of the master's last answer, used or not
    };

    static constexpr std::size_t kRunLength = 4;
    static constexpr uint64_t kMinRunNs = 4000000000ULL;

    const Report& report() const { return report_; }

    /// Another master, grandmaster or timeline: start again
    void reset() { *this = PathDelayMonitor{}; }

    /// Forget the current run and the request awaiting its answer, but keep
    /// the state: the requests so far say nothing about the next ones (the
    /// sockets were opened again, or Delay_Req changed to multicast)
    void restartRun() {
        run_ = Run{};
        request_.reset();
    }

    void syncReceived(uint64_t nowNs) { lastSyncNs_ = nowNs; }

    void sent(uint64_t nowNs) {
        ++report_.requests;
        request_ = Request{nowNs, std::nullopt};
    }

    /// A Delay_Resp to us that does not count as the answer
    void refused(Refusal reason, uint64_t nowNs) {
        ++report_.refused[static_cast<std::size_t>(reason)];
        if (reason == Refusal::WrongSequence) report_.lastAnswerNs = nowNs;
        if (request_) request_->refusal = reason;
    }

    /// The answer came and the servo used it.
    /// @return true if the state changed.
    bool used(uint64_t nowNs) {
        report_.lastAnswerNs = nowNs;
        return finish(true, std::nullopt, nowNs);
    }

    /// The answer came and the servo refused it.
    /// @return true if the state changed.
    bool implausible(uint64_t nowNs) {
        report_.lastAnswerNs = nowNs;
        ++report_.refused[static_cast<std::size_t>(Refusal::ImplausibleDelay)];
        return finish(false, Refusal::ImplausibleDelay, nowNs);
    }

    /// The answer came, but there is no path delay to judge it by yet
    void answeredTooEarly(uint64_t nowNs) {
        report_.lastAnswerNs = nowNs;
        restartRun();
    }

    /// The next Delay_Req is due: if the last one has no answer by now, count it.
    /// @return true if the state changed.
    bool nextRequestDue(uint64_t nowNs) {
        if (!request_) return false;
        if (!request_->refusal) {
            if (!lastSyncNs_ || nowNs - *lastSyncNs_ > kMinRunNs) {
                restartRun();
                return false;
            }
            if (*lastSyncNs_ < request_->sentNs) {
                request_.reset();
                return false;
            }
        }
        return finish(false, request_->refusal, nowNs);
    }

private:
    struct Request {
        uint64_t sentNs;
        std::optional<Refusal> refusal;  // of the last Delay_Resp refused since it was sent
    };
    struct Run {
        bool used{false};
        std::size_t count{0};
        uint64_t firstSentNs{0};
        std::array<std::size_t, kRefusals> refused{};
    };

    bool finish(bool used, std::optional<Refusal> refusal, uint64_t nowNs) {
        if (!request_) return false;
        const uint64_t sentNs = request_->sentNs;
        request_.reset();
        if (run_.count == 0 || run_.used != used) {
            run_ = Run{};
            run_.used = used;
            run_.firstSentNs = sentNs;
        }
        ++run_.count;
        if (refusal) ++run_.refused[static_cast<std::size_t>(*refusal)];
        if (used && report_.state == State::Waiting) return become(State::Measured, report_.reason);
        if (run_.count < kRunLength || nowNs - run_.firstSentNs < kMinRunNs) return false;
        const Run done = run_;
        run_ = Run{};
        if (done.used) return become(State::Measured, report_.reason);
        // At least half got a refused answer: that is the reason, else silence
        std::size_t total = 0;
        std::size_t most = 0;
        for (std::size_t i = 0; i < kRefusals; ++i) {
            total += done.refused[i];
            if (done.refused[i] > done.refused[most]) most = i;
        }
        if (2 * total >= done.count) return become(State::Refused, static_cast<Refusal>(most));
        return become(report_.lastAnswerNs ? State::StoppedAnswering : State::NeverAnswered, report_.reason);
    }

    bool become(State state, Refusal reason) {
        if (state == report_.state && (state != State::Refused || reason == report_.reason)) return false;
        report_.state = state;
        report_.reason = reason;
        return true;
    }

    Report report_;
    Run run_;
    std::optional<Request> request_;
    std::optional<uint64_t> lastSyncNs_;
};

/// The log line for a report, without the "PTP: path delay: " before it.
/// It gives no value while measuring: the first ones, before lock, are rough,
/// and the "PTP: locked" line has a later one.
/// @param pathDelayNs What the servo uses now; 0 or less if it has none.
inline std::string describe(const PathDelayMonitor::Report& report, const std::string& master, double pathDelayNs,
                            uint64_t nowNs) {
    using State = PathDelayMonitor::State;
    using Refusal = PathDelayMonitor::Refusal;
    char delay[48];
    std::snprintf(delay, sizeof(delay), "%.1f us", pathDelayNs / 1000.0);
    const std::string meanwhile = pathDelayNs > 0.0 ? std::string("; carrying on with the last one, ") + delay
                                                    : std::string("; carrying on without one");
    std::string text;
    switch (report.state) {
        case State::Waiting: return "waiting for " + master + " to answer Delay_Req";
        case State::Measured: text = "being measured, " + master + " answers Delay_Req"; break;
        case State::NeverAnswered:
            text = "not measured: " + master + " has not answered any of " + std::to_string(report.requests) +
                   " Delay_Req" + meanwhile;
            break;
        case State::StoppedAnswering: {
            char ago[32];
            const uint64_t silentNs = report.lastAnswerNs ? nowNs - *report.lastAnswerNs : 0;
            std::snprintf(ago, sizeof(ago), "%.0f s", static_cast<double>(silentNs) / 1e9);
            text = "not measured: " + master + " stopped answering Delay_Req, last answer " + ago + " before" + meanwhile;
            break;
        }
        case State::Refused: {
            const char* why = "";
            switch (report.reason) {
                case Refusal::WrongAddress: why = "not from the master's address"; break;
                case Refusal::WrongSequence: why = "late, or the wrong sequence number"; break;
                case Refusal::OtherClock: why = "from a clock other than the master"; break;
                case Refusal::ImplausibleDelay: why = "the delay is zero or less, or far below the others"; break;
            }
            text = "not measured: answers refused (" + std::string(why) + "), master " + master + meanwhile;
            break;
        }
    }
    static constexpr const char* kNames[PathDelayMonitor::kRefusals] = {"wrong address", "wrong sequence",
                                                                       "other clock", "implausible delay"};
    std::string counts;
    for (std::size_t i = 0; i < PathDelayMonitor::kRefusals; ++i) {
        if (report.refused[i] == 0) continue;
        counts += (counts.empty() ? "" : ", ") + std::to_string(report.refused[i]) + " " + kNames[i];
    }
    return counts.empty() ? text : text + " (refused so far: " + counts + ")";
}

} // namespace Ptp
} // namespace AES67
