//
// TestTimestampContinuity.cpp
// AES67 macOS Driver
// Every rule of the receiver's RTP timestamp check (#243), without a socket.
//

#include "../NetworkEngine/RTP/TimestampContinuity.h"
#include <cstdint>
#include <iostream>

using AES67::TimestampContinuity;
using State = TimestampContinuity::State;
using Event = TimestampContinuity::Event;
using Verdict = TimestampContinuity::Verdict;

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

constexpr uint32_t kFrames = 48;
constexpr uint32_t kSource = 0x12345678;
constexpr uint32_t kLastUnproven = TimestampContinuity::kProvenSteps - 1;

const char* name(State state) {
    switch (state) {
        case State::NoReference: return "NoReference";
        case State::Unproven: return "Unproven";
        case State::Proven: return "Proven";
    }
    return "?";
}

const char* name(Verdict verdict) {
    switch (verdict) {
        case Verdict::Accept: return "Accept";
        case Verdict::Follow: return "Follow";
        case Verdict::Drop: return "Drop";
    }
    return "?";
}

void testEveryTransition() {
    std::cout << "Each event in each state" << std::endl;

    struct Rule {
        const char* what;
        State state;
        uint32_t goodSteps;
        Event event;
        State stateAfter;
        uint32_t goodStepsAfter;
        Verdict verdict;
    };
    const Rule rules[] = {
        {"the first packet", State::NoReference, 0, Event::FirstPacket, State::Unproven, 0, Verdict::Accept},

        {"unproven, new source", State::Unproven, 5, Event::NewSource, State::Unproven, 0, Verdict::Accept},
        {"proven, new source", State::Proven, 0, Event::NewSource, State::Unproven, 0, Verdict::Accept},

        {"unproven, gap", State::Unproven, 5, Event::Gap, State::Unproven, 5, Verdict::Accept},
        {"proven, gap", State::Proven, 0, Event::Gap, State::Proven, 0, Verdict::Accept},

        {"the first correct step", State::Unproven, 0, Event::GoodStep, State::Unproven, 1, Verdict::Accept},
        {"the seventh correct step", State::Unproven, kLastUnproven - 1, Event::GoodStep, State::Unproven,
         kLastUnproven, Verdict::Accept},
        {"the eighth correct step", State::Unproven, kLastUnproven, Event::GoodStep, State::Proven, 0,
         Verdict::Accept},
        {"proven, correct step", State::Proven, 0, Event::GoodStep, State::Proven, 0, Verdict::Accept},

        {"jump before any correct step", State::Unproven, 0, Event::Jump, State::Unproven, 0, Verdict::Drop},
        {"jump after seven correct steps", State::Unproven, kLastUnproven, Event::Jump, State::Unproven, 0,
         Verdict::Drop},
        {"proven, jump", State::Proven, 0, Event::Jump, State::Proven, 0, Verdict::Follow},

        {"marked jump before any correct step", State::Unproven, 0, Event::MarkedJump, State::Unproven, 0,
         Verdict::Drop},
        {"marked jump after one correct step", State::Unproven, 1, Event::MarkedJump, State::Unproven, 1,
         Verdict::Follow},
        {"proven, marked jump", State::Proven, 0, Event::MarkedJump, State::Proven, 0, Verdict::Follow},
    };
    for (const Rule& rule : rules) {
        const auto got = TimestampContinuity::next({rule.state, rule.goodSteps}, rule.event);
        CHECK(got.verdict == rule.verdict,
              rule.what << ": want " << name(rule.verdict) << ", got " << name(got.verdict));
        CHECK(got.progress.state == rule.stateAfter && got.progress.goodSteps == rule.goodStepsAfter,
              rule.what << ": want " << name(rule.stateAfter) << " with " << rule.goodStepsAfter << " steps, got "
                        << name(got.progress.state) << " with " << got.progress.goodSteps);
    }
}

// A sender whose packets step correctly unless a test changes one
struct Stream {
    TimestampContinuity continuity;
    TimestampContinuity::Packet packet{kSource, 65530, 0xFFFFFF00u, kFrames, false};  // both wrap in the first packets

    Verdict send() { return continuity.onPacket(packet); }

    Verdict sendNext(uint32_t jump = 0, bool marked = false) {
        ++packet.sequence;
        packet.timestamp += packet.frames + jump;
        packet.marked = marked;
        return send();
    }

    // The first packet, then this many correct steps
    void start(uint32_t steps) {
        CHECK(send() == Verdict::Accept, "the first packet is accepted");
        for (uint32_t i = 0; i < steps; ++i) {
            CHECK(sendNext() == Verdict::Accept, "correct step " << i + 1 << " is accepted");
        }
    }

    bool is(State state, uint32_t goodSteps) const {
        return continuity.progress().state == state && continuity.progress().goodSteps == goodSteps;
    }
};

void testProvenAfterEightSteps() {
    std::cout << "Eight correct steps prove a stream, across a wrap of both counters" << std::endl;
    Stream s;
    CHECK(s.is(State::NoReference, 0), "no reference before the first packet");
    s.start(kLastUnproven);
    CHECK(s.is(State::Unproven, kLastUnproven), "not proven after seven");
    CHECK(s.sendNext() == Verdict::Accept && s.is(State::Proven, 0), "proven after eight");
    CHECK(s.sendNext(1000) == Verdict::Follow, "then a jump is followed");
    CHECK(s.sendNext(1000) == Verdict::Follow, "and one straight after it");
    CHECK(s.sendNext(static_cast<uint32_t>(-5000)) == Verdict::Follow, "and one back");
    CHECK(s.sendNext() == Verdict::Accept && s.is(State::Proven, 0), "and the stream stays proven");
}

void testDroppedJumpIsTheReference() {
    std::cout << "A dropped packet is the reference for the next" << std::endl;
    Stream s;
    s.start(3);
    CHECK(s.sendNext(1000) == Verdict::Drop && s.is(State::Unproven, 0), "an early jump is dropped");
    CHECK(s.sendNext() == Verdict::Accept && s.is(State::Unproven, 1), "the packet after it steps correctly");
}

void testMarker() {
    std::cout << "The marker matters only on a jump" << std::endl;
    Stream s;
    s.start(0);
    CHECK(s.sendNext(1000, true) == Verdict::Drop, "a marked jump before any correct step is dropped");
    CHECK(s.sendNext(0, true) == Verdict::Accept && s.is(State::Unproven, 1), "a marked correct step counts");
    CHECK(s.sendNext(1000, true) == Verdict::Follow && s.is(State::Unproven, 1), "a marked jump is then followed");
    CHECK(s.sendNext(1000) == Verdict::Drop && s.is(State::Unproven, 0), "an unmarked one is still dropped");
}

void testGapSkipsTheTimestampCheck() {
    std::cout << "A sequence gap: no timestamp check, and the count stays" << std::endl;
    Stream s;
    s.start(3);
    s.packet.sequence = static_cast<uint16_t>(s.packet.sequence + 1);  // one lost
    CHECK(s.sendNext(1000) == Verdict::Accept && s.is(State::Unproven, 3), "a jump on a lost packet is accepted");
    CHECK(s.send() == Verdict::Accept && s.is(State::Unproven, 3), "a duplicate is a gap");
    s.packet.sequence = static_cast<uint16_t>(s.packet.sequence - 5);
    CHECK(s.send() == Verdict::Accept && s.is(State::Unproven, 3), "a late packet is a gap");
    CHECK(s.sendNext() == Verdict::Accept && s.is(State::Unproven, 4), "and the reference for the next packet");

    Stream proven;
    proven.start(TimestampContinuity::kProvenSteps);
    proven.packet.sequence = static_cast<uint16_t>(proven.packet.sequence + 1);
    CHECK(proven.sendNext(1000, true) == Verdict::Accept && proven.is(State::Proven, 0),
          "a proven stream stays proven, and the jump is not counted as followed");
}

void testNewSource() {
    std::cout << "Another SSRC starts from nothing, and keeps its steps when it is followed" << std::endl;
    Stream s;
    s.start(TimestampContinuity::kProvenSteps);
    const TimestampContinuity::Packet first = s.packet;
    s.packet.ssrc = kSource + 1;
    CHECK(s.sendNext(1000) == Verdict::Accept, "accepted even next in sequence with a jump");
    CHECK(s.sendNext(1000) == Verdict::Drop, "its own early jump is dropped");
    CHECK(s.sendNext() == Verdict::Accept && s.sendNext() == Verdict::Accept, "its correct steps are accepted");
    CHECK(s.is(State::Proven, 0), "the source in use stays proven");
    s.continuity.follow(s.packet.ssrc);
    CHECK(s.is(State::Unproven, 2), "once followed, its own two steps count and not the first source's");
    CHECK(s.sendNext(1000, true) == Verdict::Follow, "so its marked jump is followed");
    s.continuity.follow(s.packet.ssrc);
    CHECK(s.is(State::Unproven, 2), "following the source in use changes nothing");

    s.packet = first;
    CHECK(s.sendNext(1000) == Verdict::Follow, "the first source has lost nothing");
    s.packet.ssrc = kSource + 2;
    CHECK(s.sendNext() == Verdict::Accept && s.sendNext(1000) == Verdict::Drop,
          "but a third one takes over its record, and starts from nothing");
    CHECK(s.is(State::Unproven, 2), "and the source in use keeps its steps");
}

// #457: the check runs before placement refuses another sender's packets
void testStrayPacketsTakeNothingAway() {
    std::cout << "Packets from other sources take nothing from the one in use" << std::endl;
    Stream s;
    TimestampContinuity::Packet stray{kSource + 1, 7, 7000, kFrames, false};
    CHECK(s.send() == Verdict::Accept, "the first packet is accepted");
    for (uint32_t i = 0; i < TimestampContinuity::kProvenSteps; ++i) {
        ++stray.ssrc;  // another one each time
        s.continuity.onPacket(stray);
        CHECK(s.sendNext() == Verdict::Accept, "correct step " << i + 1 << " is accepted");
    }
    CHECK(s.is(State::Proven, 0), "the steps count with a stray packet before each");

    s.continuity.onPacket(stray);
    CHECK(s.sendNext(1000) == Verdict::Follow, "a jump straight after a stray packet is followed");
    s.continuity.onPacket(stray);
    CHECK(s.sendNext() == Verdict::Accept && s.sendNext(1000) == Verdict::Follow, "and one a packet later");

    Stream early;
    early.start(1);
    early.continuity.onPacket(stray);
    CHECK(early.sendNext(1000, true) == Verdict::Follow, "a marked jump is still followed after one correct step");
    early.continuity.onPacket(stray);
    CHECK(early.sendNext(1000) == Verdict::Drop, "an unmarked one is still dropped");
}

void testWrongPacketSizeAmongStrayPackets() {
    std::cout << "Stray packets don't let a stream of another packet size through (#59)" << std::endl;
    Stream s;
    s.start(0);
    TimestampContinuity::Packet stray{kSource + 1, 7, 7000, kFrames, false};
    int dropped = 0;
    for (int i = 0; i < 100; ++i) {
        s.continuity.onPacket(stray);
        if (s.sendNext(kFrames, i % 2 == 0) == Verdict::Drop) ++dropped;
    }
    CHECK(dropped == 100 && s.is(State::Unproven, 0), "all but the first packet (" << dropped << " of 100)");
}

void testStepIsThePreviousPacketsFrames() {
    std::cout << "The step is the frame count of the packet before" << std::endl;
    Stream s;
    s.start(1);
    const uint32_t end = s.packet.timestamp + kFrames;
    ++s.packet.sequence;
    s.packet.timestamp = end;
    s.packet.frames = 2 * kFrames;
    CHECK(s.send() == Verdict::Accept, "a longer packet starts where the one before ends");
    ++s.packet.sequence;
    s.packet.timestamp = end + 2 * kFrames;
    s.packet.frames = kFrames;
    CHECK(s.send() == Verdict::Accept && s.is(State::Unproven, 3), "and the next one where the longer one ends");
}

void testWrongPacketSizeIsNeverProven() {
    std::cout << "A stream of another packet size is dropped, marked or not (#59)" << std::endl;
    Stream s;
    s.start(0);
    int dropped = 0;
    for (int i = 0; i < 100; ++i) {
        if (s.sendNext(kFrames, i % 2 == 0) == Verdict::Drop) ++dropped;
    }
    CHECK(dropped == 100 && s.is(State::Unproven, 0), "all but the first packet (" << dropped << " of 100)");
}

void testReset() {
    std::cout << "A reset forgets the stream" << std::endl;
    Stream s;
    s.start(TimestampContinuity::kProvenSteps);
    s.continuity.reset();
    CHECK(s.is(State::NoReference, 0), "no reference");
    CHECK(s.sendNext(1000) == Verdict::Accept && s.is(State::Unproven, 0), "the next packet is a first one");
}

} // namespace

int main() {
    testEveryTransition();
    testProvenAfterEightSteps();
    testDroppedJumpIsTheReference();
    testMarker();
    testGapSkipsTheTimestampCheck();
    testNewSource();
    testStrayPacketsTakeNothingAway();
    testWrongPacketSizeAmongStrayPackets();
    testStepIsThePreviousPacketsFrames();
    testWrongPacketSizeIsNeverProven();
    testReset();

    std::cout << "\nTimestamp continuity: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
