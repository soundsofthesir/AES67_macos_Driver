/// @file TimestampContinuity.h
/// @brief Whether a packet's RTP timestamp follows on from the packet before it,
/// and what to do when it does not (#59, #103, #144, #301).

#pragma once

#include <cstdint>
#include <utility>

namespace AES67 {

/// The packet after another from the same source must start where that one's
/// frames end. A stream configured with the wrong packet size never steps
/// that way, so a wrong step is dropped until the stream has shown its packet
/// size fits. After that a jump is the sender moving its timestamps (onto PTP
/// time, or after skipping packets), and placement decides where it goes.
///
/// next() holds the rules:
///
/// | Event       | NoReference      | Unproven                          | Proven           |
/// |-------------|------------------|-----------------------------------|------------------|
/// | FirstPacket | Accept, Unproven | (does not happen)                 | (does not happen)|
/// | NewSource   | (as FirstPacket) | Accept, count 0                   | Accept, Unproven |
/// | Gap         | (as FirstPacket) | Accept, count kept                | Accept           |
/// | GoodStep    | (as FirstPacket) | Accept, count + 1, Proven at 8    | Accept           |
/// | Jump        | (as FirstPacket) | Drop, count 0                     | Follow           |
/// | MarkedJump  | (as FirstPacket) | count 0: Drop. Else Follow, kept  | Follow           |
///
/// Anyone can send to the group, and this check runs before placement knows
/// whether a packet's sender is the one in use. So the sender in use has its
/// own record, and every other sender shares a second one: their packets take
/// nothing from the first (#457). NewSource happens only in the second.
/// follow() makes the sender placement chose the one in use.
///
/// No allocation, locks or logging; receive thread only.
class TimestampContinuity {
public:
    /// Correct timestamp steps (from one source, none wrong between them)
    /// after which any jump is followed. A marked jump is followed after one:
    /// a stream of another packet size never makes one (#59, #301)
    static constexpr uint32_t kProvenSteps = 8;

    enum class State {
        NoReference,  // no packet yet
        Unproven,     // fewer than kProvenSteps correct steps
        Proven,       // the packet size fits: jumps are followed
    };

    /// What a packet is, compared with the one before it.
    enum class Event {
        FirstPacket,  // there is none before it
        NewSource,    // another SSRC, whatever its sequence number and timestamp
        Gap,          // not the next sequence number (loss, reordering, a duplicate): the timestamp is not checked
        GoodStep,     // next in sequence, and its timestamp is where the last packet's frames end
        Jump,         // next in sequence, with any other timestamp
        MarkedJump,   // the same with the marker set: the sender says it moved its timestamps (RFC 3551)
    };

    enum class Verdict {
        Accept,  // nothing wrong with the timestamp, or nothing to check it against
        Follow,  // a jump by the sender: use the packet
        Drop,    // a wrong step from a stream that has not shown its packet size fits
    };

    struct Progress {
        State state{State::NoReference};
        uint32_t goodSteps{0};  // counted while Unproven only; 0 in the other states
    };

    struct Transition {
        Progress progress;
        Verdict verdict;
    };

    /// The one transition function.
    static constexpr Transition next(Progress now, Event event) noexcept {
        constexpr Progress unproven{State::Unproven, 0};
        if (now.state == State::NoReference) return {unproven, Verdict::Accept};

        const bool proven = now.state == State::Proven;
        switch (event) {
            case Event::FirstPacket:
            case Event::NewSource:
                return {unproven, Verdict::Accept};
            case Event::Gap:
                return {now, Verdict::Accept};  // proves nothing either way
            case Event::GoodStep:
                if (proven) return {now, Verdict::Accept};
                if (now.goodSteps + 1 >= kProvenSteps) return {{State::Proven, 0}, Verdict::Accept};
                return {{State::Unproven, now.goodSteps + 1}, Verdict::Accept};
            case Event::Jump:
            case Event::MarkedJump:
                // A followed jump changes nothing: the packet size still fits,
                // and a sender that skips twice in a row (a descheduled
                // transmitter catching up) moves its timestamps twice. A
                // marked one is followed after one correct step, so a
                // transmitter that stalls and skips soon after it starts loses
                // at most the jumps before that step (#301)
                if (proven || (event == Event::MarkedJump && now.goodSteps > 0)) return {now, Verdict::Follow};
                return {unproven, Verdict::Drop};
        }
        return {now, Verdict::Accept};  // not reached: every event is handled above
    }

    struct Packet {
        uint32_t ssrc{0};
        uint16_t sequence{0};
        uint32_t timestamp{0};
        uint32_t frames{0};
        bool marked{false};
    };

    /// Judge a structurally valid packet and make it the reference for its
    /// source's next one, even when it is dropped: a real sender restart or
    /// timestamp jump then costs one packet, not the rest of the stream (#144).
    Verdict onPacket(const Packet& packet) noexcept {
        // The first packet's source is the one in use until follow() is called
        const bool isInUse = inUse_.progress.state == State::NoReference || packet.ssrc == inUse_.last.ssrc;
        Source& source = isInUse ? inUse_ : other_;
        const Transition transition = next(source.progress, classify(source, packet));
        source = {packet, transition.progress};
        return transition.verdict;
    }

    /// Placement took the packet just judged as the stream's own. If its source
    /// was not the one in use, it is now, with what it has proven so far.
    void follow(uint32_t ssrc) noexcept {
        if (ssrc != inUse_.last.ssrc) std::swap(inUse_, other_);
    }

    void reset() noexcept { *this = TimestampContinuity{}; }

    /// Of the source in use.
    Progress progress() const noexcept { return inUse_.progress; }

private:
    struct Source {
        Packet last;  // the reference; unused in NoReference
        Progress progress;
    };

    static Event classify(const Source& source, const Packet& packet) noexcept {
        const Packet& last = source.last;
        if (source.progress.state == State::NoReference) return Event::FirstPacket;
        if (packet.ssrc != last.ssrc) return Event::NewSource;
        if (packet.sequence != static_cast<uint16_t>(last.sequence + 1)) return Event::Gap;
        if (packet.timestamp - last.timestamp == last.frames) return Event::GoodStep;
        return packet.marked ? Event::MarkedJump : Event::Jump;
    }

    Source inUse_;
    Source other_;  // the last other source heard
};

} // namespace AES67
