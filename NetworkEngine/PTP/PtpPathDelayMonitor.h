/// @file PtpPathDelayMonitor.h
/// @brief Whether the path delay is being measured and, if not, why (#173).

#pragma once

#include "PtpLogLines.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

namespace AES67 {
namespace Ptp {

/// Follows what became of each Delay_Req to the selected master and reports a
/// change of state once. It only watches: nothing here changes how the path
/// delay is measured or used.
///
/// While the state is Waiting, one answer the servo uses makes it Measured.
/// Every other change needs a run of kRunLength Delay_Reqs or more, the first
/// at least kMinRunNs ago, all used or all not used. From one problem to
/// another, all of them must have the new one. So one lost packet changes
/// nothing. A master that answers rarely enough to miss a whole run is
/// reported as not answering, and stays so until a whole run is used,
/// although the servo still uses each answer that comes.
///
/// Changes are at least kMinRunNs apart, also across a change of master, so
/// nothing on the network can flood the log.
///
/// An unanswered Delay_Req counts only if a Sync came from the master after
/// it was sent: when the Syncs stop too, the master or the network has gone,
/// which is not a path delay problem. With no Sync for kMinRunNs the run
/// starts again, so a master that sends Syncs further apart than that is
/// never reported as not answering. Answers that come, and Delay_Reqs that
/// cannot be sent, count with or without Syncs.
///
/// Not thread-safe: the TimeReceiver's thread owns it.
class PathDelayMonitor {
public:
    enum class State {
        Waiting,        // nothing known about this master yet
        Measured,       // answers come and are used
        NeverAnswered,  // no answer from this master so far
        NotAnswering,   // it has answered, but not the latest Delay_Reqs
        Refused,        // answers come but are not used: see Report::reason
        CannotSend,     // Delay_Reqs do not leave this Mac: see Report::sendError
    };
    enum class Refusal : std::size_t {
        WrongAddress,     // not from the address the master announces from
        WrongSequence,    // answers another sequence number: late, or for another program with our identity
        OtherPort,        // to us, but from another clock, or another port of the master's clock
        ImplausibleDelay, // the servo did not use it: zero or less, or far below the others
    };
    static constexpr std::size_t kRefusals = 4;

    struct Report {
        State state{State::Waiting};
        Refusal reason{Refusal::WrongAddress};  // only for Refused
        int sendError{0};                       // only for CannotSend: the latest errno
        std::size_t runLength{0};               // Delay_Reqs in the run that gave this state
        std::size_t runMatches{0};              // and how many of them had this problem
        uint64_t requests{0};                   // Delay_Reqs sent since reset()
        std::array<uint64_t, kRefusals> refused{};  // Delay_Resps refused since reset(), by reason
        std::optional<uint64_t> lastAnswerNs;   // host time of the master's last answer, used or not
    };

    static constexpr std::size_t kRunLength = 4;
    static constexpr uint64_t kMinRunNs = 4000000000ULL;

    const Report& report() const { return report_; }

    /// Another master, grandmaster or timeline: start again
    void reset() {
        const auto lastChangeNs = lastChangeNs_;
        *this = PathDelayMonitor{};
        lastChangeNs_ = lastChangeNs;
    }

    /// Forget the current run and the request awaiting its answer, but keep
    /// the state: the requests so far say nothing about the next ones (the
    /// sockets were opened again, or Delay_Req changed to multicast), or the
    /// answer came but there is nothing to measure it against yet
    void restartRun() {
        run_ = Run{};
        request_.reset();
    }

    void syncReceived(uint64_t nowNs) { lastSyncNs_ = nowNs; }

    /// A Delay_Resp to us from the master, whatever becomes of it
    void masterAnswered(uint64_t nowNs) { report_.lastAnswerNs = nowNs; }

    void sent(uint64_t nowNs) {
        ++report_.requests;
        request_ = Request{nowNs, Cause::Unanswered};
    }

    /// A Delay_Req was due but could not be sent.
    /// @param fallsBack It makes hybrid mode change to multicast: then the
    /// run may only be reported as CannotSend. Whether the master answers is
    /// for the multicast ones to show (#406).
    /// @return true if the state changed.
    bool sendFailed(int error, uint64_t nowNs, bool fallsBack = false) {
        report_.sendError = error;
        request_ = Request{nowNs, Cause::NotSent};
        return finish(false, nowNs, fallsBack);
    }

    /// A Delay_Resp to us that does not count as the answer
    void refused(Refusal reason) {
        ++report_.refused[static_cast<std::size_t>(reason)];
        if (request_) request_->cause = causeOf(reason);
    }

    /// The answer came and the servo used it.
    /// @return true if the state changed.
    bool used(uint64_t nowNs) { return finish(true, nowNs); }

    /// The answer came and the servo refused it.
    /// @return true if the state changed.
    bool implausible(uint64_t nowNs) {
        refused(Refusal::ImplausibleDelay);
        return finish(false, nowNs);
    }

    /// The next Delay_Req is due: if the last one has no answer by now, count it.
    /// @return true if the state changed.
    bool nextRequestDue(uint64_t nowNs) {
        if (!request_) return false;
        if (request_->cause == Cause::Unanswered) {
            if (!lastSyncNs_ || nowNs - *lastSyncNs_ > kMinRunNs) {
                restartRun();
                return false;
            }
            if (*lastSyncNs_ < request_->sentNs) {
                request_.reset();
                return false;
            }
        }
        return finish(false, nowNs);
    }

private:
    // Why a Delay_Req gave nothing to use: unanswered, one for each Refusal, or not sent
    enum class Cause : std::size_t { Unanswered = 0, FirstRefusal = 1, NotSent = kRefusals + 1 };
    static constexpr std::size_t kCauses = kRefusals + 2;
    static constexpr Cause causeOf(Refusal reason) {
        return static_cast<Cause>(static_cast<std::size_t>(Cause::FirstRefusal) + static_cast<std::size_t>(reason));
    }

    struct Request {
        uint64_t sentNs;
        Cause cause;  // if nothing better comes; the last refusal since it was sent
    };
    struct Run {
        bool used{false};
        std::size_t count{0};
        uint64_t firstSentNs{0};
        std::array<std::size_t, kCauses> causes{};
    };

    bool finish(bool used, uint64_t nowNs, bool onlyCannotSend = false) {
        if (!request_) return false;
        const Request request = *request_;
        request_.reset();
        if (run_.count == 0 || run_.used != used) {
            run_ = Run{};
            run_.used = used;
            run_.firstSentNs = request.sentNs;
        }
        ++run_.count;
        if (!used) ++run_.causes[static_cast<std::size_t>(request.cause)];
        if (used && report_.state == State::Waiting) return become(State::Measured, report_.reason, nowNs);
        if (run_.count < kRunLength || nowNs - run_.firstSentNs < kMinRunNs) return false;
        const Run done = run_;
        run_ = Run{};
        return done.used ? become(State::Measured, report_.reason, nowNs) : becomeProblem(done, nowNs, onlyCannotSend);
    }

    bool becomeProblem(const Run& run, uint64_t nowNs, bool onlyCannotSend) {
        // The most common cause; on a tie, one that says more than silence
        std::size_t most = 0;
        for (std::size_t i = 1; i < kCauses; ++i) {
            if (run.causes[i] > 0 && run.causes[i] >= run.causes[most]) most = i;
        }
        if (onlyCannotSend && static_cast<Cause>(most) != Cause::NotSent) return false;
        // A mix of problems does not move one problem to another and back
        const bool inProblem = report_.state != State::Waiting && report_.state != State::Measured;
        if (inProblem && run.causes[most] != run.count) return false;

        State state = State::Refused;
        Refusal reason = report_.reason;
        const auto cause = static_cast<Cause>(most);
        if (cause == Cause::Unanswered) {
            state = report_.lastAnswerNs ? State::NotAnswering : State::NeverAnswered;
        } else if (cause == Cause::NotSent) {
            state = State::CannotSend;
        } else {
            reason = static_cast<Refusal>(most - static_cast<std::size_t>(Cause::FirstRefusal));
        }
        if (!become(state, reason, nowNs)) return false;
        report_.runLength = run.count;
        report_.runMatches = run.causes[most];
        return true;
    }

    bool become(State state, Refusal reason, uint64_t nowNs) {
        if (state == report_.state && (state != State::Refused || reason == report_.reason)) return false;
        if (lastChangeNs_ && nowNs - *lastChangeNs_ < kMinRunNs) return false;
        lastChangeNs_ = nowNs;
        report_.state = state;
        report_.reason = reason;
        return true;
    }

    Report report_;
    Run run_;
    std::optional<Request> request_;
    std::optional<uint64_t> lastSyncNs_;
    std::optional<uint64_t> lastChangeNs_;  // kept by reset()
};

/// The log line for a report, without the "PTP: path delay: " before it.
/// Each is true of the Delay_Reqs up to now, not a promise about later ones.
/// It gives no value while measuring: the first ones, before lock, are rough,
/// and the "PTP: locked" line has a later one.
/// @param pathDelayNs What the servo uses now; 0 or less if it has none.
inline std::string describe(const PathDelayMonitor::Report& report, const std::string& master, double pathDelayNs,
                            uint64_t nowNs) {
    using State = PathDelayMonitor::State;
    using Refusal = PathDelayMonitor::Refusal;
    // "the last 4 Delay_Req", or "3 of the last 4 Delay_Req"
    const std::string requests =
        (report.runMatches == report.runLength ? std::string() : std::to_string(report.runMatches) + " of ") +
        "the last " + std::to_string(report.runLength) + " Delay_Req";
    std::string text;
    switch (report.state) {
        case State::Waiting: return "waiting for " + master + " to answer Delay_Req";
        case State::Measured: text = LogLines::kBeingMeasured + (", " + master) + " answers Delay_Req"; break;
        case State::NeverAnswered:
            text = master + " has not answered any of " + std::to_string(report.requests) + " Delay_Req";
            break;
        case State::NotAnswering: {
            char ago[32];
            const uint64_t silentNs = report.lastAnswerNs ? nowNs - *report.lastAnswerNs : 0;
            std::snprintf(ago, sizeof(ago), "%.0f s", static_cast<double>(silentNs) / 1e9);
            text = "no answer in time from " + master + " to " + requests + ", last answer " + ago + " before";
            break;
        }
        case State::Refused: {
            const char* why = "";
            switch (report.reason) {
                case Refusal::WrongAddress: why = "not from the master's address"; break;
                case Refusal::WrongSequence: why = "late, or the wrong sequence number"; break;
                case Refusal::OtherPort: why = "from another clock, or another port of the master's clock"; break;
                case Refusal::ImplausibleDelay: why = "the delay is zero or less, or far below the others"; break;
            }
            text = "answers refused for " + requests + " (" + why + "), master " + master;
            break;
        }
        case State::CannotSend:
            text = "could not send " + requests + " (last error: " + std::strerror(report.sendError) + "), master " + master;
            break;
    }
    if (report.state != State::Measured) {
        char delay[48];
        std::snprintf(delay, sizeof(delay), "%.1f us", pathDelayNs / 1000.0);
        text += pathDelayNs > 0.0 ? std::string("; carrying on with the last path delay, ") + delay
                                  : std::string("; carrying on without a path delay");
    }
    static constexpr const char* kNames[PathDelayMonitor::kRefusals] = {"wrong address", "wrong sequence",
                                                                       "other clock or port", "implausible delay"};
    std::string counts;
    for (std::size_t i = 0; i < PathDelayMonitor::kRefusals; ++i) {
        if (report.refused[i] == 0) continue;
        counts += (counts.empty() ? "" : ", ") + std::to_string(report.refused[i]) + " " + kNames[i];
    }
    return counts.empty() ? text : text + " (refused so far: " + counts + ")";
}

} // namespace Ptp
} // namespace AES67
