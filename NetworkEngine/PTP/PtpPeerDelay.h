/// @file PtpPeerDelay.h
/// @brief Peer-to-peer delay: the delay of the link to the neighbouring port (#349).

#pragma once

#include "PtpDelayReqTimes.h"
#include "PtpMessages.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace AES67 {
namespace Ptp {

/// Measures the link delay from Pdelay_Req and its answers (IEEE 1588-2008
/// 11.4.3). We send Pdelay_Req at t1. The neighbour gets it at t2, answers at
/// t3, and we get the answer at t4. The delay is ((t4 - t1) - turnaround) / 2.
/// The turnaround, t3 - t2, comes in one of two ways:
/// - one-step: in the Pdelay_Resp's correction field;
/// - two-step: responseOriginTimestamp - requestReceiptTimestamp, plus the
///   correction fields of the Pdelay_Resp and its Follow_Up. A neighbour may
///   leave both timestamps zero and put it all in the correction.
///
/// An answer counts only if it is for our port and the outstanding request,
/// and comes from the neighbour's port identity and address. The neighbour is
/// the first to give a usable answer, and stays so until it has left
/// kUnansweredLimit requests in a row over kMinSilenceNs without one. As for
/// a Delay_Resp, this is a filter and not authentication.
///
/// The delay in use is the second lowest of the last kHistory: queueing only
/// adds delay, and one forged or broken answer alone can't lower it further
/// than the lowest real one. After kFreeFall exchanges it falls by at most
/// 2% and 1 us per second, as the servo's path delay does.
///
/// Until there is a neighbour, the answers of kMaxAnswers ports are held side
/// by side, so one that never sends its Follow_Up doesn't keep out one that
/// does. When there are more, the oldest goes. So memory and the work for each
/// packet are bounded, also by kHistory delays. Not thread-safe.
class PeerDelay {
public:
    enum class State { Waiting, Measured, NotAnswering };
    enum class Outcome {
        Used,
        Incomplete,   // a two-step answer whose other half has not come
        NotOurs,      // for another port or request, or a repeat
        OtherPort,    // answers our request, but another port has answered too
        Implausible,  // a turnaround or delay that can't be right
        TooLong,      // a delay over kMaxDelayNs
    };
    struct Neighbour {
        PortIdentity port;
        uint32_t address{0};  // IPv4, network byte order
        bool operator==(const Neighbour& other) const { return port == other.port && address == other.address; }
        bool operator!=(const Neighbour& other) const { return !(*this == other); }
    };

    static constexpr std::size_t kHistory = 64;
    static constexpr std::size_t kFreeFall = 16;
    static constexpr std::size_t kUnansweredLimit = 4;
    static constexpr uint64_t kMinSilenceNs = 4000000000ULL;
    // Two clocks 200 ppm apart disagree by 20 us over this, which is 10 us of delay
    static constexpr double kMaxTurnaroundNs = 100e6;
    // About 100 km of fibre, or a link of any length in a building plus what a
    // Mac adds between reading t1 and sending. An answer that came later was held up
    static constexpr double kMaxDelayNs = 500e3;
    static constexpr std::size_t kMaxAnswers = 4;
    static constexpr double kMaxFallFraction = 0.02;
    static constexpr double kMaxFallNs = 1000.0;
    static constexpr double kMaxFallGapSeconds = 2.0;

    /// The next Pdelay_Req is due: if the last one has no usable answer by now, count it.
    void nextRequestDue(uint64_t nowNs) {
        if (request_.sequenceId()) unanswered(*request_.t3(), nowNs);
        endRequest();
    }
    /// A Pdelay_Req went out, between these two host times
    void sent(uint16_t sequenceId, uint64_t beforeNs, uint64_t afterNs) {
        endRequest();
        request_.sent(sequenceId, beforeNs, afterNs);
        latestSequenceId_ = sequenceId;
        sendError_ = 0;
    }
    /// One was due, but could not be sent (errno)
    void sendFailed(int error, uint64_t nowNs) {
        endRequest();
        latestSequenceId_.reset();
        sendError_ = error;
        unanswered(nowNs, nowNs);
    }
    /// Our own Pdelay_Req came back with a kernel stamp: t1, as for t3 of a Delay_Req (DelayReqTimes)
    void onLoopback(uint16_t sequenceId, uint64_t kernelNs) { request_.onLoopback(sequenceId, kernelNs); }

    /// @param self Our port.
    /// @param receiveNs Host time the Pdelay_Resp came (t4).
    Outcome onResponse(const Message& message, const PortIdentity& self, uint32_t address, uint64_t receiveNs) {
        const Neighbour from{message.header.source, address};
        const Outcome check = checkSender(message, self, from);
        if (check != Outcome::Used) return check;
        Answer& answer = answerFrom(from);
        if (answer.response) return Outcome::NotOurs;
        answer.response = halfOf(message);
        answer.receiveNs = receiveNs;
        answer.twoStep = message.header.twoStep();
        return complete(answer);
    }

    /// A Pdelay_Resp_Follow_Up. It may come before its Pdelay_Resp: they use different ports.
    Outcome onFollowUp(const Message& message, const PortIdentity& self, uint32_t address) {
        const Neighbour from{message.header.source, address};
        const Outcome check = checkSender(message, self, from);
        if (check != Outcome::Used) return check;
        Answer& answer = answerFrom(from);
        if (answer.followUp) return Outcome::NotOurs;
        answer.followUp = halfOf(message);
        return complete(answer);
    }

    /// The link delay in use. Empty until two exchanges have been measured,
    /// and kept when the neighbour stops answering
    std::optional<double> delayNs() const { return delayNs_; }
    State state() const { return state_; }
    /// The latest neighbour, also when it has stopped answering
    const std::optional<Neighbour>& neighbour() const { return neighbour_; }
    /// Whether this is the port whose answers are taken now
    bool isNeighbour(const PortIdentity& port, uint32_t address) const {
        return pinned_ && neighbour_ == Neighbour{port, address};
    }
    /// errno if the latest Pdelay_Req could not be sent, else 0
    int sendError() const { return sendError_; }

    /// The sockets were opened again: the neighbour may be another one. The
    /// delay is kept until a new one is measured
    void restart() {
        endRequest();
        latestSequenceId_.reset();
        pinned_ = false;
        unanswered_ = 0;
    }

private:
    struct Half {
        uint64_t timestampNs;
        double correctionNs;
    };
    struct Answer {
        Neighbour from;
        std::optional<Half> response;
        std::optional<Half> followUp;
        uint64_t receiveNs{0};  // of the response
        bool twoStep{false};
    };

    static Half halfOf(const Message& message) {
        return Half{message.timestamp.totalNanoseconds(), message.header.correctionNanoseconds()};
    }

    /// What has come from this port for the outstanding request, empty if nothing has
    Answer& answerFrom(const Neighbour& from) {
        const auto found =
            std::find_if(answers_.begin(), answers_.end(), [&](const Answer& a) { return a.from == from; });
        if (found != answers_.end()) return *found;
        if (answers_.size() >= kMaxAnswers) answers_.erase(answers_.begin());
        answers_.push_back(Answer{from, std::nullopt, std::nullopt});
        return answers_.back();
    }

    void endRequest() {
        request_.clear();
        answers_.clear();
    }

    void unanswered(uint64_t sentNs, uint64_t nowNs) {
        if (unanswered_++ == 0) firstUnansweredNs_ = sentNs;
        if (unanswered_ < kUnansweredLimit || nowNs - firstUnansweredNs_ < kMinSilenceNs) return;
        pinned_ = false;
        state_ = State::NotAnswering;
    }

    /// Used if the message may be taken
    Outcome checkSender(const Message& message, const PortIdentity& self, const Neighbour& from) const {
        if (message.requestingPort != self || !latestSequenceId_ || message.header.sequenceId != *latestSequenceId_) {
            return Outcome::NotOurs;
        }
        if (pinned_ && neighbour_ != from) return Outcome::OtherPort;
        return request_.sequenceId() ? Outcome::Used : Outcome::NotOurs;  // else a repeat of one already used
    }

    /// The nanoseconds from one time to another of the same clock
    static double nanosBetween(uint64_t later, uint64_t earlier) {
        return static_cast<double>(static_cast<int64_t>(later - earlier));
    }

    Outcome complete(Answer& answer) {
        if (!answer.response || (answer.twoStep && !answer.followUp)) return Outcome::Incomplete;
        double turnaroundNs = answer.response->correctionNs;
        if (answer.twoStep) {
            turnaroundNs += nanosBetween(answer.followUp->timestampNs, answer.response->timestampNs) +
                            answer.followUp->correctionNs;
        }
        const Neighbour from = answer.from;
        const uint64_t t1 = *request_.t3();
        const double delay = (nanosBetween(answer.receiveNs, t1) - turnaroundNs) / 2.0;
        // If it can't be used, the request stays outstanding: the right answer may still come
        answer.response.reset();
        answer.followUp.reset();
        if (turnaroundNs < 0.0 || turnaroundNs > kMaxTurnaroundNs || delay <= 0.0) return Outcome::Implausible;
        if (delay > kMaxDelayNs) return Outcome::TooLong;
        endRequest();
        measured(from, delay, t1);
        return Outcome::Used;
    }

    void measured(const Neighbour& from, double delay, uint64_t sentNs) {
        if (neighbour_ != from) history_.clear();  // another link
        neighbour_ = from;
        pinned_ = true;
        unanswered_ = 0;
        state_ = State::Measured;

        history_.push_back(delay);
        if (history_.size() > kHistory) history_.pop_front();
        const double gapSeconds = std::clamp(nanosBetween(sentNs, lastSentNs_) / 1e9, 0.0, kMaxFallGapSeconds);
        lastSentNs_ = sentNs;
        if (history_.size() < 2) return;
        std::vector<double> sorted(history_.begin(), history_.end());
        std::nth_element(sorted.begin(), sorted.begin() + 1, sorted.end());
        double next = sorted[1];
        if (delayNs_ && history_.size() > kFreeFall) {
            next = std::max(next, *delayNs_ - (kMaxFallFraction * *delayNs_ + kMaxFallNs) * gapSeconds);
        }
        delayNs_ = next;
    }

    DelayReqTimes request_;  // its t3 is our t1
    std::optional<uint16_t> latestSequenceId_;  // kept once answered, to see others answer it too
    std::vector<Answer> answers_;  // to it, from at most kMaxAnswers ports, oldest first

    std::optional<Neighbour> neighbour_;
    bool pinned_{false};  // only neighbour_ may answer
    std::size_t unanswered_{0};
    uint64_t firstUnansweredNs_{0};
    int sendError_{0};
    State state_{State::Waiting};

    std::deque<double> history_;  // newest last
    uint64_t lastSentNs_{0};
    std::optional<double> delayNs_;
};

/// Limits how many Pdelay_Req we answer, as each makes us send two packets to
/// the whole link: kBurst at once, for those that waited while our thread was
/// held up, and then one every kIntervalNs.
class PdelayAnswerLimit {
public:
    static constexpr uint64_t kPerSecond = 160;  // over the fastest rate PTP profiles use, 128
    static constexpr uint64_t kBurst = 16;
    static constexpr uint64_t kIntervalNs = 1000000000ULL / kPerSecond;

    bool allow(uint64_t nowNs) {
        const uint64_t usedUntilNs = std::max(usedUpNs_, nowNs) + kIntervalNs;
        if (usedUntilNs - nowNs > kBurst * kIntervalNs) return false;
        usedUpNs_ = usedUntilNs;
        return true;
    }

private:
    uint64_t usedUpNs_{0};  // each answer moves this on by kIntervalNs; once it is past, kBurst are free again
};

} // namespace Ptp
} // namespace AES67
