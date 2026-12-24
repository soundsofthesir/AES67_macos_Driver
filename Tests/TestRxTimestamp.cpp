//
// TestRxTimestamp.cpp
// AES67 macOS Driver
// Step 2, phase 2: placing received packets by RTP timestamp (RtpPlacement,
// NetworkTimeMapping) and the IO thread's lock-free view of the receive
// buffers (RxRouting). Placement tests are deterministic: they feed explicit
// local media positions as arrival times.
//

#include "../NetworkEngine/RTP/RtpPlacement.h"
#include "../NetworkEngine/RTP/RxRouting.h"
#include "../NetworkEngine/Clock/TimestampedAudioBuffer.h"
#include "../NetworkEngine/Clock/TimelineRestart.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <ostream>
#include <thread>
#include <vector>

using namespace AES67;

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

constexpr uint32_t kFrames = 48;           // 1 ms packets at 48 kHz
constexpr int64_t kLinkOffset = 8 * 48;    // 8 x packet time
// Packets in a run that confirms a timeline change (50 ms at 1 ms packets)
constexpr int kSwitchPackets = static_cast<int>(RtpPlacement::Config{}.sourceSwitchFrames / kFrames);
constexpr uint32_t kSsrcA = 0xAAAA0001;
constexpr uint32_t kSsrcB = 0xBBBB0002;

RtpPlacement::Config config(uint32_t mediaClockOffset = 0) {
    RtpPlacement::Config c;
    c.mediaClockOffset = mediaClockOffset;
    c.linkOffsetFrames = kLinkOffset;
    return c;
}

// Packet times and rates that real senders use, all with 8 ms latency
struct Format {
    const char* name;
    uint32_t frames;
    int64_t linkOffset;
    int64_t switchFrames;  // 50 ms

    // Rounded up: at 44.1 kHz 50 ms is no whole number of packets
    int runPackets() const { return static_cast<int>((switchFrames + frames - 1) / frames); }
    // How old a copy can be and still leave a run as it is: 16 packets or 16 ms
    int copyPackets() const { return std::max(16, static_cast<int>(switchFrames * 16 / 50 / frames)); }
    RtpPlacement::Config config() const {
        RtpPlacement::Config c;
        c.linkOffsetFrames = linkOffset;
        c.sourceSwitchFrames = switchFrames;
        return c;
    }
};
constexpr Format kFormats[] = {
    {"48 kHz, 1 ms", 48, 384, 2400},
    {"48 kHz, 125 us", 6, 384, 2400},
    {"44.1 kHz, 1 ms", 48, 353, 2205},
    {"44.1 kHz, 125 us", 6, 353, 2205},
    {"96 kHz, 1 ms", 96, 768, 4800},
    {"96 kHz, 125 us", 12, 768, 4800},
};

// A packet's margin: how far its end lands ahead of the read point on arrival
int64_t marginOf(const RtpPlacement::Result& r, int64_t localNow) {
    return r.position + kFrames - (localNow - kLinkOffset);
}

// Places enough packets, `ts` and `now` advancing by one each time, to confirm
// the sender. Returns the last result.
RtpPlacement::Result confirmSender(RtpPlacement& stream, uint32_t ssrc, uint32_t& ts, int64_t& now) {
    RtpPlacement::Result r{};
    for (int i = 0; i < RtpPlacement::kSourceSwitchPackets; ++i, ts += kFrames, now += kFrames) {
        r = stream.place(ts, ssrc, kFrames, now);
    }
    return r;
}

// ---------------------------------------------------------------------------
// Placement basics
// ---------------------------------------------------------------------------
void testFirstPacketsAnchor() {
    std::cout << "The first packets play at once, and anchor the shared mapping once the sender is confirmed" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    CHECK(!mapping.anchored(), "mapping should start unanchored");

    const auto r = stream.place(1000, kSsrcA, kFrames, 50000);
    CHECK(r.verdict == RtpPlacement::Verdict::Accepted, "first packet should be accepted");
    CHECK(r.position == 50000 - kFrames, "first packet should end at its arrival position");
    CHECK(!mapping.anchored(), "one packet should not anchor the mapping");
    for (int i = 1; i < RtpPlacement::kSourceSwitchPackets; ++i) {
        const auto next = stream.place(1000 + i * kFrames, kSsrcA, kFrames, 50000 + i * kFrames);
        CHECK(next.verdict == RtpPlacement::Verdict::Accepted && next.position == r.position + i * kFrames,
              "packet " << i << " should follow on");
    }
    CHECK(mapping.anchored() && mapping.offset() == 50000 - kFrames - 1000, "a run of packets should, where it plays");
}

// #107: anyone can send one packet to the group. It must not decide where
// this stream, or any other, is placed
void testStrayFirstPacketAnchorsNothing() {
    std::cout << "A stray first packet does not anchor the mapping or keep the stream" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    RtpPlacement other(config(), mapping);
    int64_t now = 70000;
    stream.place(3000000000u, kSsrcB, kFrames, now);

    // The real sender, with a stray packet from the first source among its own
    uint32_t ts = 5000;
    int accepted = 0;
    for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) {
        accepted += stream.place(ts, kSsrcA, kFrames, now).verdict == RtpPlacement::Verdict::Accepted;
        if (i == 0) CHECK(!mapping.anchored(), "neither sender is confirmed yet");
        if (i == 1) stream.place(3000000000u + kFrames, kSsrcB, kFrames, now);
    }
    CHECK(accepted == 20 - (RtpPlacement::kSourceSwitchPackets - 1),
          "the real sender should play from the packet that confirms it (accepted " << accepted << ")");
    CHECK(mapping.offset() == 70000 - kFrames - 5000,
          "and anchor the mapping (" << mapping.offset() << ")");
    const auto r = stream.place(ts, kSsrcA, kFrames, now);
    const auto o = other.place(ts, 0xCCCC0003, kFrames, now + 5);
    CHECK(o.verdict == RtpPlacement::Verdict::Accepted && o.position == r.position,
          "another stream on the real timeline is aligned with it");
    CHECK(stream.reanchors() == 0, "nothing had to be re-anchored");
}

// #107: PTP fixing the mapping, or a timeline restart, starts placement over.
// The stream's sender has not changed, so another's packet must not take it
void testResetKeepsTheConfirmedSender() {
    std::cout << "A reset keeps the confirmed sender" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    uint32_t ts = 5000;
    int64_t now = 70000;
    confirmSender(stream, kSsrcA, ts, now);
    mapping.reset(NetworkTimeMapping::kAnyTimeline);
    stream.reset();

    CHECK(stream.place(3000000000u, kSsrcB, kFrames, now).verdict == RtpPlacement::Verdict::Foreign,
          "another sender's packet right after the reset should be dropped");
    CHECK(!mapping.anchored(), "and anchor nothing");
    CHECK(stream.place(ts, kSsrcA, kFrames, now).verdict == RtpPlacement::Verdict::Accepted, "the stream's own should play");
    CHECK(mapping.offset() == now - kFrames - static_cast<int64_t>(ts), "and anchor the mapping");

    // Enough packets to confirm a new stream's sender, all between two of the
    // confirmed one's
    ts += kFrames;
    now += kFrames;
    mapping.reset(NetworkTimeMapping::kAnyTimeline);
    stream.reset();
    for (int i = 0; i < 2 * RtpPlacement::kSourceSwitchPackets; ++i) {
        CHECK(stream.place(3000000000u + i * kFrames, kSsrcB, kFrames, now + i).verdict == RtpPlacement::Verdict::Foreign,
              "packet " << i << " of a burst from another sender should be dropped");
    }
    CHECK(!mapping.anchored(), "and anchor nothing");
    int accepted = 0;
    for (int i = 0; i < 100; ++i, ts += kFrames, now += kFrames) {
        accepted += stream.place(ts, kSsrcA, kFrames, now + 10).verdict == RtpPlacement::Verdict::Accepted;
        stream.place(3000000000u + (8 + i) * kFrames, kSsrcB, kFrames, now + 20);
    }
    CHECK(accepted == 100, "the confirmed sender plays on while the other keeps sending (accepted " << accepted << ")");
    CHECK(stream.isForeign(kSsrcB) && !stream.isForeign(kSsrcA), "and stays the stream's sender");

    // A sender that restarted with a new SSRC meanwhile is followed
    stream.reset();
    int dropped = 0;
    for (uint32_t newTs = 900000; dropped <= 2 * kSwitchPackets; ++dropped, newTs += kFrames, now += kFrames) {
        if (stream.place(newTs, kSsrcB, kFrames, now).verdict == RtpPlacement::Verdict::Accepted) break;
    }
    CHECK(dropped == kSwitchPackets && stream.tookOver(),
          "a new sender is followed once the old one has been silent for 50 ms (dropped " << dropped << ")");
}

void testContiguousStreamAndWraparound() {
    std::cout << "Contiguous stream across RTP timestamp wraparound" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    uint32_t ts = 0xFFFFFFFFu - 10 * kFrames;  // wraps after 10 packets
    int64_t now = 100000;
    int64_t expected = 0;
    bool contiguous = true;
    bool accepted = true;
    for (int i = 0; i < 40; ++i, ts += kFrames, now += kFrames) {
        const auto r = stream.place(ts, kSsrcA, kFrames, now);
        accepted = accepted && r.verdict == RtpPlacement::Verdict::Accepted && !r.reanchored;
        if (i > 0) contiguous = contiguous && r.position == expected;
        expected = r.position + kFrames;
    }
    CHECK(accepted, "every in-order packet should be accepted without re-anchoring");
    CHECK(contiguous, "positions should be contiguous across the 32-bit wrap");
}

void testMediaClockOffsetIsRemoved() {
    std::cout << "SDP mediaclk offset is removed before placement" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement a(config(0), mapping);
    RtpPlacement b(config(123456), mapping);
    // Same network time: B's RTP timestamps carry its 123456 mediaclk offset
    a.place(5000, kSsrcA, kFrames, 80000);
    const auto ra = a.place(5000 + kFrames, kSsrcA, kFrames, 80000 + kFrames);
    const auto rb = b.place(5000 + kFrames + 123456, kSsrcB, kFrames, 80000 + kFrames + 7);
    CHECK(rb.verdict == RtpPlacement::Verdict::Accepted, "stream with an offset should be accepted");
    CHECK(rb.position == ra.position, "same network time should land at the same position");
}

// ---------------------------------------------------------------------------
// Late packets, jitter and second sources
// ---------------------------------------------------------------------------
void testLateAndJitteredPackets() {
    std::cout << "Late and jittered packets" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    uint32_t ts = 7000;
    int64_t now = 20000;
    for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) stream.place(ts, kSsrcA, kFrames, now);

    const auto jittered = stream.place(ts, kSsrcA, kFrames, now + kLinkOffset / 2);
    CHECK(jittered.verdict == RtpPlacement::Verdict::Accepted, "a packet delayed by half the link offset should still play");

    const auto tooLate = stream.place(ts + kFrames, kSsrcA, kFrames, now + kFrames + kLinkOffset + kFrames);
    CHECK(tooLate.verdict == RtpPlacement::Verdict::Late, "a packet delayed beyond the link offset should be late");

    const auto ancient = stream.place(ts - 400 * kFrames, kSsrcA, kFrames, now + 2 * kFrames);
    CHECK(ancient.verdict == RtpPlacement::Verdict::Late && !ancient.reanchored, "a very old packet should be dropped as late");

    const auto next = stream.place(ts + 3 * kFrames, kSsrcA, kFrames, now + 3 * kFrames);
    CHECK(next.verdict == RtpPlacement::Verdict::Accepted && next.position == jittered.position + 3 * kFrames,
          "the stream should continue unchanged after late packets");
    CHECK(stream.lateDrops() == 2 && stream.reanchors() == 0, "two late drops, no re-anchor");
}

void testInterleavedSecondSource() {
    std::cout << "Interleaved second source is ignored" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    uint32_t tsA = 5000;
    uint32_t tsB = 2000000000u;
    int64_t now = 30000;
    size_t acceptedA = 0;
    size_t foreignB = 0;
    for (int i = 0; i < 100; ++i, tsA += kFrames, tsB += kFrames, now += kFrames) {
        acceptedA += stream.place(tsA, kSsrcA, kFrames, now).verdict == RtpPlacement::Verdict::Accepted;
        foreignB += stream.place(tsB, kSsrcB, kFrames, now + 3).verdict == RtpPlacement::Verdict::Foreign;
    }
    CHECK(acceptedA == 100, "every packet from the first source should play (got " << acceptedA << ")");
    CHECK(foreignB == 100, "every packet from the second source should be dropped (got " << foreignB << ")");
    CHECK(stream.reanchors() == 0, "interleaving must not trigger a re-anchor");
}

// #429: a burst whose timestamps hardly advance has margins that agree, though
// all of it arrives between two packets of the sender in use
void testForgedBurstDoesNotReplaceTheSender() {
    std::cout << "A burst with nearly equal timestamps does not replace the sender" << std::endl;

    for (const bool sameTimeline : {true, false}) {
        const char* where = sameTimeline ? "same timeline" : "unrelated timestamps";
        NetworkTimeMapping mapping;
        RtpPlacement stream(config(), mapping);
        uint32_t ts = 5000;
        int64_t now = 30000;
        for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) stream.place(ts, kSsrcA, kFrames, now);
        const int64_t shared = mapping.offset();

        const uint32_t forgedTs = sameTimeline ? ts : 2000000000u;
        int foreign = 0;
        for (int i = 0; i < 4 * kSwitchPackets; ++i) {
            foreign += stream.place(forgedTs + i, kSsrcB, kFrames, now - kFrames / 2).verdict ==
                       RtpPlacement::Verdict::Foreign;
        }
        CHECK(foreign == 4 * kSwitchPackets, where << ": the whole burst should be dropped (dropped " << foreign << ")");

        int accepted = 0;
        for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) {
            accepted += stream.place(ts, kSsrcA, kFrames, now).verdict == RtpPlacement::Verdict::Accepted;
        }
        CHECK(accepted == 20, where << ": the sender in use should play on (accepted " << accepted << ")");
        CHECK(stream.reanchors() == 0 && mapping.offset() == shared, where << ": and nothing should move");
    }
}

// The time a run must last is measured by its timestamps, so a real change of
// sender is followed on the same packet however its packets jitter
void testNewSenderIsFollowedAfter50ms() {
    std::cout << "A new sender is followed on the packet that completes 50 ms" << std::endl;

    for (const bool sameTimeline : {true, false}) {
        const char* where = sameTimeline ? "same timeline" : "unrelated timestamps";
        NetworkTimeMapping mapping;
        RtpPlacement stream(config(), mapping);
        uint32_t ts = 5000;
        int64_t now = 30000;
        for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) stream.place(ts, kSsrcA, kFrames, now);

        uint32_t newTs = sameTimeline ? ts : 2000000000u;
        int dropped = 0;
        for (; dropped < 2 * kSwitchPackets; ++dropped, newTs += kFrames, now += kFrames) {
            const int64_t jitter = dropped == 0 ? 40 : 0;  // the run arrives over less than 50 ms
            if (stream.place(newTs, kSsrcB, kFrames, now + jitter).verdict == RtpPlacement::Verdict::Accepted) break;
        }
        CHECK(dropped == kSwitchPackets - 1, where << ": packets dropped before the switch: " << dropped);
    }
}

// #455: the same at other packet times and rates, and with a packet lost
void testNewSenderIsFollowedInEveryFormat() {
    std::cout << "A new sender is followed after 50 ms at 125 us packets, at 96 kHz and with a lost packet" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        for (const bool sameTimeline : {true, false}) {
            for (const bool losesOne : {false, true}) {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                // The timestamps wrap around halfway through the new sender's run
                uint32_t ts = 0u - static_cast<uint32_t>(20 + runPackets / 2) * format.frames;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }

                uint32_t newTs = sameTimeline ? ts : 2000000000u;
                int followedAt = -1;
                for (int i = 0; i < 2 * runPackets && followedAt < 0; ++i, newTs += format.frames, now += format.frames) {
                    if (losesOne && i == 10) continue;
                    if (stream.place(newTs, kSsrcB, format.frames, now).verdict == RtpPlacement::Verdict::Accepted) {
                        followedAt = i;
                    }
                }
                // 50 ms of audio must arrive, so a lost packet costs one more
                CHECK(followedAt == runPackets - 1 + (losesOne ? 1 : 0),
                      format.name << (sameTimeline ? ", same timeline" : ", unrelated timestamps")
                                  << (losesOne ? ", one lost" : "") << ": followed at packet " << followedAt);
            }
        }
    }
}

// #507: every packet arrives twice (a mirror port, or two joined paths), the
// second copy up to 16 packets or 16 ms after the first (#526). The copies are
// dropped, and a new sender or a jump by the same one is followed as soon as
// without them
void testChangeIsFollowedWhenEveryPacketArrivesTwice() {
    std::cout << "A new sender or a timestamp jump is followed after 50 ms when every packet arrives twice" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        for (const uint32_t newSsrc : {kSsrcA, kSsrcB}) {
            for (const int copyAge : {0, 3, 16, 17, 40, 117, 128}) {  // packets between a packet and its copy
                if (copyAge > format.copyPackets()) continue;
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }

                const auto expected =
                    newSsrc == kSsrcA ? RtpPlacement::Verdict::Early : RtpPlacement::Verdict::Foreign;
                uint32_t newTs = 2000000000u;
                int followedAt = -1;
                int wrongVerdicts = 0;
                uint64_t dropped = 0;
                for (int i = 0; i < 2 * runPackets && followedAt < 0; ++i, newTs += format.frames, now += format.frames) {
                    const auto r = stream.place(newTs, newSsrc, format.frames, now);
                    if (r.verdict == RtpPlacement::Verdict::Accepted) {
                        followedAt = i;
                        break;
                    }
                    ++dropped;
                    wrongVerdicts += r.verdict != expected;
                    if (i < copyAge) continue;
                    const auto copy = stream.place(newTs - static_cast<uint32_t>(copyAge) * format.frames, newSsrc,
                                                   format.frames, now + 1);
                    ++dropped;
                    wrongVerdicts += copy.verdict != expected;
                }
                const char* change = newSsrc == kSsrcA ? ", timestamp jump" : ", new sender";
                CHECK(followedAt == runPackets - 1, format.name << change << ", copies " << copyAge
                                                                << " packets old: followed at packet " << followedAt);
                const uint64_t counted = newSsrc == kSsrcA ? stream.earlyDrops() : stream.foreignDrops();
                CHECK(wrongVerdicts == 0 && counted == dropped,
                      format.name << change << ", copies " << copyAge << " packets old: " << counted << " of " << dropped
                                  << " drops counted, " << wrongVerdicts << " with another verdict");
            }
        }
    }
}

// #507: a sender that jumps back a few packets during its run looks like
// copies until it passes where it was. It must still be followed after that
void testSenderThatJumpsBackIsFollowed() {
    std::cout << "A sender that jumps back a few packets during its run is still followed" << std::endl;

    constexpr int kJumpAt = 30;
    for (const uint32_t newSsrc : {kSsrcA, kSsrcB}) {
        for (const int back : {1, 2, 5, 16, 40}) {
            NetworkTimeMapping mapping;
            RtpPlacement stream(config(), mapping);
            uint32_t ts = 5000;
            int64_t now = 30000;
            for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) stream.place(ts, kSsrcA, kFrames, now);

            uint32_t newTs = 2000000000u;
            int followedAt = -1;
            int acceptedAfter = 0;
            for (int i = 0; i < 4 * kSwitchPackets; ++i, newTs += kFrames, now += kFrames) {
                if (i == kJumpAt) newTs -= static_cast<uint32_t>(back) * kFrames;
                const bool accepted =
                    stream.place(newTs, newSsrc, kFrames, now).verdict == RtpPlacement::Verdict::Accepted;
                if (accepted && followedAt < 0) followedAt = i;
                acceptedAfter += accepted;
            }
            // At most 16 packets pass for copies, then a full run
            CHECK(followedAt >= 0 && followedAt < kJumpAt + 16 + kSwitchPackets,
                  "back " << back << " packets: followed at packet " << followedAt);
            CHECK(acceptedAfter == 4 * kSwitchPackets - followedAt,
                  "back " << back << " packets: and plays on (accepted " << acceptedAfter << ")");
        }
    }
}

// #526: with 125 us packets a jump back of up to 16 ms and one packet looks
// like copies. The sender is followed after at most that much longer, and a
// longer jump back starts a new run at once
void testSenderThatJumpsBackIsFollowedInEveryFormat() {
    std::cout << "A sender that jumps back once, by less or more than 16 ms, is still followed in every format" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        const int jumpAt = runPackets * 3 / 5;  // 30 ms into the run
        for (const uint32_t newSsrc : {kSsrcA, kSsrcB}) {
            for (const int back : {1, 16, 17, 18, 40, 118, 119, 129, 130, 320}) {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }

                uint32_t newTs = 2000000000u;
                int followedAt = -1;
                int acceptedAfter = 0;
                for (int i = 0; i < 4 * runPackets; ++i, newTs += format.frames, now += format.frames) {
                    if (i == jumpAt) newTs -= static_cast<uint32_t>(back) * format.frames;
                    const bool accepted =
                        stream.place(newTs, newSsrc, format.frames, now).verdict == RtpPlacement::Verdict::Accepted;
                    if (accepted && followedAt < 0) followedAt = i;
                    acceptedAfter += accepted;
                }
                // The first packet after the jump is back - 1 packets older than the last one
                const int ignored = back - 1 <= format.copyPackets() ? back : 0;
                CHECK(followedAt >= 0 && followedAt < jumpAt + ignored + runPackets,
                      format.name << ", back " << back << " packets: followed at packet " << followedAt);
                CHECK(acceptedAfter == 4 * runPackets - followedAt,
                      format.name << ", back " << back << " packets: and plays on (accepted " << acceptedAfter << ")");
            }
        }
    }
}

// #526: copies in a burst sent all at once must not help it: it still replaces
// no sender and takes no stream back to PTP's mapping (#429, #455)
void testForgedBurstWithRepeatsMovesNothing() {
    std::cout << "A burst in which every packet comes twice moves nothing" << std::endl;

    for (const Format& format : kFormats) {
        const int64_t frames = format.frames;
        const int burstPackets = 4 * format.runPackets();
        for (const int step : {1, 0, -1}) {
            // Another sender's burst, while the stream plays
            {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }
                for (int i = 0; i < 2 * burstPackets; ++i) {
                    stream.place(ts + static_cast<uint32_t>(i / 2 * step), kSsrcB, format.frames, now - frames / 2);
                }
                CHECK(stream.foreignDrops() == static_cast<uint64_t>(2 * burstPackets) && stream.reanchors() == 0,
                      format.name << ", step " << step << ": the whole burst should be dropped (dropped "
                                  << stream.foreignDrops() << ")");
                CHECK(stream.place(ts, kSsrcA, format.frames, now).verdict == RtpPlacement::Verdict::Accepted,
                      format.name << ", step " << step << ": the sender in use should play on");
            }
            // A burst that fits PTP's window, while the stream is off PTP time
            {
                NetworkTimeMapping mapping;
                const int64_t k = 3000000;
                mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
                RtpPlacement stream(format.config(), mapping);
                const int64_t transit = 50;
                const int64_t late = 2 * format.linkOffset + transit;
                int64_t p = 700000;  // PTP time of the stream's next packet, in samples
                const auto placeNext = [&] {
                    const auto r =
                        stream.place(static_cast<uint32_t>(p), kSsrcA, format.frames, p + frames + k + late);
                    p += frames;
                    return r.verdict == RtpPlacement::Verdict::Accepted;
                };
                for (int i = 0; i < 2 * format.runPackets(); ++i) placeNext();
                CHECK(stream.reanchors() == 1, format.name << ", step " << step << ": the stream is off PTP time");

                const int64_t burstArrival = p + frames / 2 + k + late;
                const int64_t forged = burstArrival - transit - frames - k;  // on time by PTP
                for (int i = 0; i < 2 * burstPackets; ++i) {
                    stream.place(static_cast<uint32_t>(forged + i / 2 * step), kSsrcA, format.frames, burstArrival);
                }
                int accepted = 0;
                for (int i = 0; i < 20; ++i) accepted += placeNext();
                CHECK(accepted == 20 && stream.reanchors() == 1,
                      format.name << ", step " << step << ": the stream should play on where it was (accepted "
                                  << accepted << ", re-anchors " << stream.reanchors() << ")");
            }
        }
    }
}

// #539: the stream is joined while every packet arrives twice, so old copies
// come from the start. The first sender is confirmed as soon as without them
void testFirstSenderIsConfirmedWhenEveryPacketArrivesTwice() {
    std::cout << "A first sender is confirmed when every packet arrives twice" << std::endl;

    for (const Format& format : kFormats) {
        for (const int copyAge : {0, 3, 16, 17, 40, 117, 128}) {
            if (copyAge > format.copyPackets()) continue;
            NetworkTimeMapping mapping;
            RtpPlacement stream(format.config(), mapping);
            const int64_t anchor = 30000 - static_cast<int64_t>(format.frames) - 5000;
            uint32_t ts = 5000;
            int64_t now = 30000;
            int confirmedAt = -1;
            for (int i = 0; i < 2 * format.runPackets(); ++i, ts += format.frames, now += format.frames) {
                stream.place(ts, kSsrcA, format.frames, now);
                if (confirmedAt < 0 && stream.isForeign(kSsrcB)) confirmedAt = i;
                stream.place(ts - static_cast<uint32_t>(copyAge) * format.frames, kSsrcA, format.frames,
                             now + format.frames - 1);
            }
            CHECK(confirmedAt == RtpPlacement::kSourceSwitchPackets - 1,
                  format.name << ", copies " << copyAge << " packets old: confirmed at packet " << confirmedAt);
            CHECK(mapping.anchored() && mapping.offset() == anchor && stream.reanchors() == 0,
                  format.name << ", copies " << copyAge << " packets old: it anchors the mapping where it plays");
        }
    }
}

// #539: the same for a new sender after a reset. A new packet of its has to
// complete the change: a copy would anchor the stream as late as it is old
void testNewSenderAfterAResetIsFollowedWhenEveryPacketArrivesTwice() {
    std::cout << "A new sender after a reset is followed when every packet arrives twice" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        for (const int copyAge : {0, 3, 16, 17, 40, 117, 128}) {
            if (copyAge > format.copyPackets()) continue;
            for (const int64_t copyDelay : {int64_t{1}, static_cast<int64_t>(format.frames) - 1}) {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }
                mapping.reset(NetworkTimeMapping::kAnyTimeline);
                stream.reset();

                uint32_t newTs = 2000000000u;
                int followedAt = -1;
                int inPlace = 0;
                for (int i = 0; i < 3 * runPackets; ++i, newTs += format.frames, now += format.frames) {
                    const auto r = stream.place(newTs, kSsrcB, format.frames, now);
                    if (r.verdict == RtpPlacement::Verdict::Accepted) {
                        if (followedAt < 0) followedAt = i;
                        inPlace += r.position == now - format.frames;
                    }
                    stream.place(newTs - static_cast<uint32_t>(copyAge) * format.frames, kSsrcB, format.frames,
                                 now + copyDelay);
                }
                CHECK(followedAt == runPackets,
                      format.name << ", copies " << copyAge << " packets old, " << copyDelay
                                  << " frames after a packet: followed at packet " << followedAt);
                CHECK(inPlace == 3 * runPackets - followedAt && stream.reanchors() == 0,
                      format.name << ", copies " << copyAge << " packets old, " << copyDelay
                                  << " frames after a packet: every packet plays as it arrives (" << inPlace << ")");
            }
        }
    }
}

// #539: what the copies' limit costs a sender that really jumps back before it
// is confirmed. Up to 16 ms and one packet passes for copies
void testSenderThatJumpsBackIsConfirmed() {
    std::cout << "A sender that jumps back before it is confirmed is confirmed once it passes where it was" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        for (const int back : {1, 16, 17, 18, 40, 118, 119, 129, 130}) {
            // The first packet after the jump is back - 1 packets older than the last one
            const bool passesForCopies = back - 1 <= format.copyPackets();
            {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                int confirmedAt = -1;
                for (int i = 0; i < runPackets && confirmedAt < 0; ++i, ts += format.frames, now += format.frames) {
                    if (i == 2) ts -= static_cast<uint32_t>(back) * format.frames;
                    stream.place(ts, kSsrcA, format.frames, now);
                    if (stream.isForeign(kSsrcB)) confirmedAt = i;
                }
                CHECK(confirmedAt == RtpPlacement::kSourceSwitchPackets - 1 + (passesForCopies ? back : 2),
                      format.name << ", first sender, back " << back << " packets: confirmed at packet " << confirmedAt);
            }
            {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }
                stream.reset();
                const int jumpAt = runPackets * 3 / 5;  // 30 ms into the old sender's silence
                uint32_t newTs = 2000000000u;
                int followedAt = -1;
                for (int i = 0; i < 3 * runPackets && followedAt < 0; ++i, newTs += format.frames, now += format.frames) {
                    if (i == jumpAt) newTs -= static_cast<uint32_t>(back) * format.frames;
                    if (stream.place(newTs, kSsrcB, format.frames, now).verdict == RtpPlacement::Verdict::Accepted) {
                        followedAt = i;
                    }
                }
                // A jump that passes for copies doesn't start the 50 ms again
                CHECK(followedAt == (passesForCopies ? std::max(runPackets, jumpAt + back) : jumpAt + runPackets),
                      format.name << ", after a reset, back " << back << " packets: followed at packet " << followedAt);
            }
        }
    }
}

// #539: after a reset the confirmed sender may only be late (#107). A burst
// from another one must not replace it, not even if it comes again after 50 ms
void testBurstWithRepeatsAfterAResetReplacesNoSender() {
    std::cout << "A burst in which every packet comes twice replaces no sender after a reset" << std::endl;

    for (const Format& format : kFormats) {
        for (const int copyAge : {0, 16, 17, 40, 117, 128}) {
            if (copyAge > format.copyPackets()) continue;
            for (const bool copiesAfterSwitchTime : {false, true}) {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }
                mapping.reset(NetworkTimeMapping::kAnyTimeline);
                stream.reset();

                const int burstPackets = 4 * format.runPackets();
                const uint32_t forged = 2000000000u;
                const uint32_t age = static_cast<uint32_t>(copyAge) * format.frames;
                for (int i = 0; i < burstPackets; ++i) {
                    const uint32_t forgedTs = forged + static_cast<uint32_t>(i) * format.frames;
                    stream.place(forgedTs, kSsrcB, format.frames, now);
                    if (!copiesAfterSwitchTime) stream.place(forgedTs - age, kSsrcB, format.frames, now);
                }
                if (copiesAfterSwitchTime) {
                    now += format.switchFrames;
                    const uint32_t last = forged + static_cast<uint32_t>(burstPackets - 1) * format.frames;
                    for (int i = 0; i < burstPackets; ++i) stream.place(last - age, kSsrcB, format.frames, now);
                }
                const char* when = copiesAfterSwitchTime ? " packets old, 50 ms later" : " packets old";
                CHECK(stream.foreignDrops() == static_cast<uint64_t>(2 * burstPackets) && !mapping.anchored(),
                      format.name << ", copies " << copyAge << when << ": the whole burst should be dropped (dropped "
                                  << stream.foreignDrops() << ")");
                CHECK(stream.place(ts, kSsrcA, format.frames, now).verdict == RtpPlacement::Verdict::Accepted,
                      format.name << ", copies " << copyAge << when << ": the confirmed sender should play on");
            }
        }
    }
}

// #552: where a stream stands when senders compete for it
enum class Contest {
    InUse,       // its confirmed sender has just stopped
    AfterReset,  // the same, and placement started over
    Unconfirmed  // it has heard one stray packet
};
constexpr Contest kContests[] = {Contest::InUse, Contest::AfterReset, Contest::Unconfirmed};

const char* nameOf(Contest contest) {
    switch (contest) {
        case Contest::InUse: return ", old sender silent";
        case Contest::AfterReset: return ", after a reset";
        case Contest::Unconfirmed: return ", no sender yet";
    }
    return "";
}

// The packet, counted from 0, on which a sender that is alone is followed
int followedAlone(Contest contest, const Format& format) {
    switch (contest) {
        case Contest::InUse: return format.runPackets() - 1;
        case Contest::AfterReset: return format.runPackets();
        case Contest::Unconfirmed: return RtpPlacement::kSourceSwitchPackets - 1;
    }
    return -1;
}

void startContest(Contest contest, const Format& format, NetworkTimeMapping& mapping, RtpPlacement& stream,
                  int64_t& now) {
    if (contest == Contest::Unconfirmed) {
        stream.place(77777777, kSsrcA, format.frames, now);
        now += format.frames;
        return;
    }
    uint32_t ts = 5000;
    for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
        stream.place(ts, kSsrcA, format.frames, now);
    }
    if (contest == Contest::AfterReset) {
        mapping.reset(NetworkTimeMapping::kAnyTimeline);
        stream.reset();
    }
}

// #552: packets of others between a new sender's own must not set its run back
void testNewSenderIsFollowedBetweenStrayPackets() {
    std::cout << "A new sender is followed as soon as if it were alone while stray packets come" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        for (const Contest contest : kContests) {
            for (const bool newSsrcEachTime : {false, true}) {
                for (const int every : {2, 5, 16, runPackets * 4 / 5}) {  // packets; the last is 40 ms
                    NetworkTimeMapping mapping;
                    RtpPlacement stream(format.config(), mapping);
                    int64_t now = 30000;
                    startContest(contest, format, mapping, stream, now);

                    uint32_t newTs = 2000000000u;
                    uint32_t strays = 0;
                    int followedAt = -1;
                    // The strays come for half a run before the new sender starts
                    for (int i = -runPackets / 2; i < 4 * runPackets && followedAt < 0; ++i, now += format.frames) {
                        if ((i + runPackets) % every == 0) {
                            stream.place(3000000000u + strays * 1000003u, 0x1000u + (newSsrcEachTime ? strays : 0),
                                         format.frames, now - format.frames / 2);
                            ++strays;
                        }
                        if (i < 0) continue;
                        if (stream.place(newTs, kSsrcB, format.frames, now).verdict == RtpPlacement::Verdict::Accepted) {
                            followedAt = i;
                        }
                        newTs += format.frames;
                    }
                    CHECK(followedAt == followedAlone(contest, format),
                          format.name << nameOf(contest) << ", a stray every " << every << " packets"
                                      << (newSsrcEachTime ? ", each from another SSRC" : "")
                                      << ": followed at packet " << followedAt);
                }
            }
        }
    }
}

// #552: with senders of equal strength one wins, as soon as if it were alone,
// and it stays. More of them than the runs placement keeps make no difference
void testOneOfSeveralEqualSendersWins() {
    std::cout << "One of several senders that send equally often is followed, and kept" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        for (const Contest contest : kContests) {
            for (const int senders : {2, RtpPlacement::kSenderRuns, RtpPlacement::kSenderRuns + 1, 20}) {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                int64_t now = 30000;
                startContest(contest, format, mapping, stream, now);

                int winner = -1;
                int followedAt = -1;
                int changes = 0;
                int missed = 0;  // packets of the winner that did not play
                for (int i = 0; i < 8 * runPackets; ++i, now += format.frames) {
                    for (int k = 0; k < senders; ++k) {
                        const uint32_t ts = static_cast<uint32_t>(k + 1) * 200000000u +
                                            static_cast<uint32_t>(i) * format.frames;
                        const bool accepted = stream.place(ts, 0x1000u + static_cast<uint32_t>(k), format.frames,
                                                           now + k * static_cast<int64_t>(format.frames) / senders)
                                                  .verdict == RtpPlacement::Verdict::Accepted;
                        if (accepted && k != winner) {
                            if (winner < 0) {
                                followedAt = i;
                            } else {
                                ++changes;
                            }
                            winner = k;
                        } else if (!accepted && k == winner) {
                            ++missed;
                        }
                    }
                }
                CHECK(followedAt == followedAlone(contest, format),
                      format.name << nameOf(contest) << ", " << senders << " senders: one followed at packet "
                                  << followedAt);
                CHECK(changes == 0 && missed == 0, format.name << nameOf(contest) << ", " << senders << " senders: "
                                                               << changes << " changes after that, " << missed
                                                               << " of its packets dropped");
            }
        }
    }
}

// #552: the stream's own sender moves its timestamps while another one sends.
// It keeps the stream, though the other one's run started before its own
void testOwnSenderIsFollowedWhileAnotherSends() {
    std::cout << "The sender in use is followed to new timestamps while another one sends" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        const auto late = static_cast<uint32_t>(-3 * format.linkOffset);
        const auto early = static_cast<uint32_t>(3 * format.linkOffset);
        for (const uint32_t jump : {2000000000u, late, early}) {
            for (const int every : {1, runPackets * 4 / 5}) {
                NetworkTimeMapping mapping;
                RtpPlacement stream(format.config(), mapping);
                uint32_t ts = 5000;
                int64_t now = 30000;
                for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
                    stream.place(ts, kSsrcA, format.frames, now);
                }

                ts += jump;
                int followedAt = -1;
                int accepted = 0;
                int othersAccepted = 0;
                for (int i = 0; i < 4 * runPackets; ++i, ts += format.frames, now += format.frames) {
                    if (i % every == 0) {
                        othersAccepted += stream.place(3000000000u + static_cast<uint32_t>(i) * format.frames, kSsrcB,
                                                       format.frames, now - format.frames / 2)
                                              .verdict == RtpPlacement::Verdict::Accepted;
                    }
                    if (stream.place(ts, kSsrcA, format.frames, now).verdict == RtpPlacement::Verdict::Accepted) {
                        if (followedAt < 0) followedAt = i;
                        ++accepted;
                    }
                }
                const auto by = static_cast<int32_t>(jump);
                CHECK(followedAt == runPackets - 1 && accepted == 4 * runPackets - followedAt,
                      format.name << ", jump " << by << ", another's packet every " << every
                                  << ": followed at packet " << followedAt << ", " << accepted << " played");
                CHECK(othersAccepted == 0, format.name << ", jump " << by << ", another's packet every " << every << ": "
                                                       << othersAccepted << " of the other's played");
            }
        }
    }
}

// #552: that must not let a few late packets of the old sender hold the stream
void testLatePacketsOfTheOldSenderHoldNoStream() {
    std::cout << "A new sender is followed while a few late packets of the old one still come" << std::endl;

    for (const Format& format : kFormats) {
        const int runPackets = format.runPackets();
        NetworkTimeMapping mapping;
        RtpPlacement stream(format.config(), mapping);
        uint32_t ts = 5000;
        int64_t now = 30000;
        for (int i = 0; i < 20; ++i, ts += format.frames, now += format.frames) {
            stream.place(ts, kSsrcA, format.frames, now);
        }

        ts -= static_cast<uint32_t>(3 * format.linkOffset);
        uint32_t newTs = 2000000000u;
        int followedAt = -1;
        for (int i = 0; i < 4 * runPackets && followedAt < 0; ++i) {
            if (i % 5 == 0) stream.place(ts, kSsrcA, format.frames, now - 1);
            if (stream.place(newTs, kSsrcB, format.frames, now).verdict == RtpPlacement::Verdict::Accepted) {
                followedAt = i;
            }
            ts += format.frames;
            newTs += format.frames;
            now += format.frames;
        }
        CHECK(followedAt == runPackets - 1, format.name << ": followed at packet " << followedAt);
    }
}

// ---------------------------------------------------------------------------
// Restarts
// ---------------------------------------------------------------------------
void testRestartWithNewTimestampsReanchors() {
    std::cout << "Restart with unrelated timestamps re-anchors after a sustained run" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    uint32_t ts = 9000;
    int64_t now = 40000;
    for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) stream.place(ts, kSsrcA, kFrames, now);

    // Same SSRC, timestamps jump far away (e.g. sender rebooted)
    uint32_t restartTs = 3000000000u;
    RtpPlacement::Result r{};
    int dropped = 0;
    for (int i = 0; i < kSwitchPackets; ++i, restartTs += kFrames, now += kFrames) {
        r = stream.place(restartTs, kSsrcA, kFrames, now);
        if (r.verdict != RtpPlacement::Verdict::Accepted) ++dropped;
    }
    CHECK(dropped == kSwitchPackets - 1,
          "the new run should be dropped until it has lasted 50 ms (dropped " << dropped << ")");
    CHECK(r.verdict == RtpPlacement::Verdict::Accepted && r.reanchored, "the packet completing 50 ms should re-anchor and play");
    CHECK(r.position == now - kFrames - kFrames, "the re-anchored packet should end at its arrival");
    const auto next = stream.place(restartTs, kSsrcA, kFrames, now);
    CHECK(next.verdict == RtpPlacement::Verdict::Accepted && next.position == r.position + kFrames,
          "the restarted stream should continue contiguously");
}

void testNewSourceOnSameTimelineKeepsPlacement() {
    std::cout << "New SSRC on the same timeline switches without moving" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    uint32_t ts = 11000;
    int64_t now = 60000;
    RtpPlacement::Result last{};
    for (int i = 0; i < 20; ++i, ts += kFrames, now += kFrames) last = stream.place(ts, kSsrcA, kFrames, now);

    // A PTP-locked sender restarts with a new SSRC but its timestamps still
    // follow network time, so placement must not move
    RtpPlacement::Result r{};
    for (int i = 0; i < kSwitchPackets; ++i, ts += kFrames, now += kFrames) r = stream.place(ts, kSsrcB, kFrames, now);
    CHECK(r.verdict == RtpPlacement::Verdict::Accepted && !r.reanchored, "the new source should be adopted without re-anchoring");
    CHECK(r.position == last.position + kSwitchPackets * kFrames, "positions should continue on the same timeline");
    CHECK(stream.place(ts, kSsrcA, kFrames, now).verdict == RtpPlacement::Verdict::Foreign, "the old SSRC is now foreign");
}

// ---------------------------------------------------------------------------
// Shared mapping across streams
// ---------------------------------------------------------------------------
void testStreamsShareAlignment() {
    std::cout << "Streams on one network timeline are sample-aligned" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement a(config(), mapping);
    RtpPlacement b(config(), mapping);
    uint32_t ts = 15000;
    int64_t now = 90000;
    bool aligned = true;
    for (int i = 0; i < 50; ++i, ts += kFrames, now += kFrames) {
        const auto ra = a.place(ts, kSsrcA, kFrames, now);
        const auto rb = b.place(ts, kSsrcB, kFrames, now + 13 + (i % 7) * 5);  // B arrives with its own jitter
        aligned = aligned && ra.position == rb.position;
    }
    CHECK(aligned, "the same RTP timestamp should land at the same position on both streams despite arrival jitter");
}

void testUnrelatedClockGetsOwnAnchor() {
    std::cout << "A stream on an unrelated timeline gets its own anchor" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement a(config(), mapping);
    RtpPlacement b(config(), mapping);
    int64_t now = 120000;
    uint32_t tsA = 1000;
    confirmSender(a, kSsrcA, tsA, now);
    const int64_t shared = mapping.offset();
    CHECK(mapping.anchored(), "the first stream anchors the mapping");

    const auto first = b.place(1500000000u, kSsrcB, kFrames, now + kFrames);
    CHECK(first.verdict == RtpPlacement::Verdict::Accepted && first.position == now + kFrames - kFrames,
          "an unrelated stream's first packet should play, anchored at its arrival");
    CHECK(mapping.offset() == shared, "the shared mapping must not move for an unrelated stream");
    const auto second = b.place(1500000000u + kFrames, kSsrcB, kFrames, now + 2 * kFrames);
    CHECK(second.verdict == RtpPlacement::Verdict::Accepted && second.position == first.position + kFrames,
          "the unrelated stream should continue contiguously");
}

// #107: an unconfirmed stream plays by an anchor of its own until another
// stream anchors the shared mapping, and is then placed again
void testUnconfirmedStreamIsPlacedAgain() {
    std::cout << "An unconfirmed stream on an unrelated timeline plays on when another stream anchors" << std::endl;

    NetworkTimeMapping mapping;
    RtpPlacement a(config(), mapping);
    RtpPlacement b(config(), mapping);
    int64_t now = 120000;
    uint32_t tsA = 1000;
    uint32_t tsB = 1500000000u;
    const auto first = b.place(tsB, kSsrcB, kFrames, now);
    CHECK(first.verdict == RtpPlacement::Verdict::Accepted && !mapping.anchored(), "its first packet plays, anchoring nothing");

    const int64_t start = now;
    confirmSender(a, kSsrcA, tsA, now);
    const int64_t shared = mapping.offset();
    CHECK(shared == start - kFrames - 1000, "the other stream anchors the mapping by its own timestamps (" << shared << ")");
    tsB += static_cast<uint32_t>(now - start);
    for (int i = 0; i < 10; ++i, tsB += kFrames, now += kFrames) {
        const auto r = b.place(tsB, kSsrcB, kFrames, now);
        CHECK(r.verdict == RtpPlacement::Verdict::Accepted && r.position == first.position + (now - start),
              "packet " << i << " should play where it did before");
    }
    CHECK(mapping.offset() == shared, "and the shared mapping stays");
    CHECK(b.reanchors() == 0 && b.foreignDrops() == 0, "with no re-anchor or foreign packet");
}

// ---------------------------------------------------------------------------
// Without PTP, two or three streams on one mapping (#543)
// ---------------------------------------------------------------------------

// The formats above, and the shortest and longest latency setting
constexpr Format kSharedFormats[] = {
    {"48 kHz, 1 ms", 48, 384, 2400},
    {"48 kHz, 125 us", 6, 384, 2400},
    {"44.1 kHz, 1 ms, 2 ms latency", 48, 88, 2205},
    {"44.1 kHz, 1 ms, 20 ms latency", 48, 882, 2205},
    {"96 kHz, 125 us", 12, 768, 4800},
    {"192 kHz, 1 ms, 2 ms latency", 192, 384, 9600},
    {"192 kHz, 1 ms, 20 ms latency", 192, 3840, 9600},
};

constexpr uint32_t kUnrelated = 1500000000u;  // from timestamps that the shared mapping fits

// One stream: what it sends, and how it plays
struct SharedStream {
    RtpPlacement placement;
    const Format& format;
    uint32_t ssrc;
    uint32_t timestamp;
    int64_t next{0};     // where the next packet plays if the stream doesn't move
    int packets{0};
    int refused{0};      // packets that didn't play
    int jumps{0};        // packets that played anywhere but after the one before
    RtpPlacement::Result last{};

    SharedStream(const Format& f, NetworkTimeMapping& mapping, uint32_t source, uint32_t firstTimestamp)
        : placement(f.config(), mapping), format(f), ssrc(source), timestamp(firstTimestamp) {}

    void send(int64_t arrival) {
        last = placement.place(timestamp, ssrc, format.frames, arrival);
        timestamp += format.frames;
        if (last.verdict == RtpPlacement::Verdict::Accepted) {
            jumps += packets > 0 && last.position != next;
            next = last.position;
        } else {
            ++refused;
        }
        next += format.frames;
        ++packets;
    }
    // Streams that start together can be placed again once, when the first of
    // them anchors the mapping. Count from here
    void startCounting() { refused = jumps = 0; }
    bool undisturbed() const { return refused == 0 && jumps == 0 && placement.reanchors() == 0; }
};

std::ostream& operator<<(std::ostream& out, const SharedStream& s) {
    return out << "refused " << s.refused << ", jumps " << s.jumps << ", re-anchors " << s.placement.reanchors();
}

void testOwnAnchorStaysWhenAnotherStreamDrifts() {
    std::cout << "A stream with its own anchor stays where it is when another one drifts (#543)" << std::endl;
    for (const Format& f : kSharedFormats) {
        for (const int direction : {1, -1}) {
            NetworkTimeMapping mapping;
            SharedStream a(f, mapping, kSsrcA, 1000);
            SharedStream sameClock(f, mapping, 0xCCCC0003, 1000);
            SharedStream b(f, mapping, kSsrcB, kUnrelated);
            const int64_t start = 1000000;
            const auto jitter = static_cast<int64_t>(f.linkOffset / 16);
            int64_t largestStep = 0;
            bool aligned = true;
            // About 1000 ppm, for three times the drift that takes A out of its window
            const auto packets = static_cast<int>(3 * f.linkOffset * 960 / f.frames);
            for (int i = 0; i < packets; ++i) {
                const int64_t now = start + int64_t{i} * f.frames;
                const int64_t drift = direction * int64_t{i} * f.frames / 960;
                const uint64_t before = a.placement.reanchors();
                if (i == 20) b.startCounting();
                a.send(now + drift + (i * 7 % 5) * jitter / 4);
                if (a.placement.reanchors() != before) {
                    const auto& why = a.placement.lastReanchor();
                    CHECK(why.movedShared, f.name << ": A moves the shared mapping");
                    largestStep = std::max<int64_t>(largestStep, std::llabs(why.offsetAfter - why.offsetBefore));
                }
                sameClock.send(now + drift + (i * 3 % 5) * jitter / 4);
                aligned = aligned && (sameClock.last.verdict != RtpPlacement::Verdict::Accepted ||
                                      a.last.verdict != RtpPlacement::Verdict::Accepted ||
                                      sameClock.last.position == a.last.position);
                b.send(now + (i % 5) * jitter / 4);
            }
            CHECK(a.placement.reanchors() + sameClock.placement.reanchors() >= 2,
                  f.name << ": the shared mapping moves (" << a << ")");
            CHECK(b.undisturbed(), f.name << ", drift " << direction << ": B plays on unmoved (" << b << ")");
            CHECK(!sameClock.placement.hasOwnAnchor() && aligned,
                  f.name << ", drift " << direction << ": a stream on A's clock goes along with it");
            CHECK(largestStep <= f.linkOffset * 3 / 2 + 1,
                  f.name << ": drift makes steps of up to 1.5 link offsets (" << largestStep << ")");
        }
    }
}

void testRestartLeavesOtherStreamsAlone() {
    std::cout << "A sender that restarts moves no other stream (#543)" << std::endl;
    for (const Format& f : kSharedFormats) {
        for (const uint32_t restartAt : {3000000000u, 500000u}) {
            NetworkTimeMapping mapping;
            SharedStream a(f, mapping, kSsrcA, 1000);
            SharedStream follower(f, mapping, 0xCCCC0003, 1000);
            SharedStream follower2(f, mapping, 0xDDDD0004, 1000);
            SharedStream b(f, mapping, kSsrcB, kUnrelated);
            int64_t now = 1000000;
            const auto step = [&] {
                a.send(now);
                follower.send(now + 5);
                follower2.send(now + 9);
                b.send(now + 3);
                now += f.frames;
            };
            for (int i = 0; i < 20; ++i) step();
            for (SharedStream* s : {&a, &follower, &follower2, &b}) s->startCounting();
            CHECK(!follower.placement.hasOwnAnchor() && b.placement.hasOwnAnchor(), f.name << ": the setup");
            a.timestamp = restartAt;
            for (int i = 0; i < 6 * f.runPackets(); ++i) {
                // Another sender's packet is the first the follower gets after every move
                follower.placement.place(77, 0xEEEE0005, f.frames, now);
                step();
                follower.placement.place(77, 0xEEEE0005, f.frames, now);
            }
            CHECK(a.refused == f.runPackets() - 1 && a.placement.reanchors() == 1,
                  f.name << ": A plays again after 50 ms, and goes on (" << a << ")");
            CHECK(follower.undisturbed(), f.name << ": a stream on the shared mapping plays on unmoved (" << follower << ")");
            CHECK(follower2.undisturbed() && follower2.last.position == follower.last.position,
                  f.name << ": so does another, still aligned with it (" << follower2 << ")");
            CHECK(b.undisturbed(), f.name << ": and one with its own anchor (" << b << ")");
        }
    }
}

// A jump of up to two link offsets looks like drift, so the streams on the
// shared mapping go along, and out of their windows. They must not move the
// mapping back: each side would push the other out in turn
void testJumpThatLooksLikeDriftSettles() {
    std::cout << "After a jump of 1.1 to 1.9 link offsets every stream plays on (#543)" << std::endl;
    for (const Format& f : kSharedFormats) {
        for (const int tenths : {11, 15, 19, -11, -15, -19}) {
            NetworkTimeMapping mapping;
            SharedStream a(f, mapping, kSsrcA, 1000000);
            SharedStream follower(f, mapping, 0xCCCC0003, 1000000);
            SharedStream follower2(f, mapping, 0xDDDD0004, 1000000);
            SharedStream b(f, mapping, kSsrcB, kUnrelated);
            int64_t now = 1000000;
            const auto step = [&] {
                a.send(now);
                follower.send(now + 1);
                follower2.send(now + 2);
                b.send(now + 3);
                now += f.frames;
            };
            for (int i = 0; i < 20; ++i) step();
            for (SharedStream* s : {&a, &follower, &follower2, &b}) s->startCounting();
            a.timestamp += static_cast<uint32_t>(f.linkOffset * tenths / 10);
            for (int i = 0; i < 20 * f.runPackets(); ++i) step();
            CHECK(a.refused == f.runPackets() - 1 && a.placement.reanchors() == 1,
                  f.name << ", " << tenths << ": A is silent for 50 ms once (" << a << ")");
            for (const SharedStream* s : {&follower, &follower2}) {
                CHECK(s->refused < f.runPackets() && s->placement.reanchors() == 1 && s->jumps == 0,
                      f.name << ", " << tenths << ": so is a stream on the shared mapping, and then plays where it did ("
                             << *s << ")");
            }
            CHECK(follower.last.position == follower2.last.position,
                  f.name << ", " << tenths << ": two of them stay aligned");
            CHECK(b.undisturbed(), f.name << ", " << tenths << ": one with its own anchor plays on (" << b << ")");
        }
    }
}

// Pushed out from a place near the edge of its window, a stream must not go
// back there: a little more jitter would take its packets outside
void testStreamNearTheEdgeIsPlacedAnew() {
    std::cout << "A stream that is pushed out from the edge of its window is placed anew (#543)" << std::endl;
    for (const Format& f : kSharedFormats) {
        for (const int side : {1, -1}) {  // it arrives late, or early
            NetworkTimeMapping mapping;
            SharedStream a(f, mapping, kSsrcA, 1000000);
            SharedStream b(f, mapping, kSsrcB, 1000000);
            const int64_t link = f.linkOffset;
            const int jumpAt = 20;
            const int settled = jumpAt + 3 * f.runPackets();
            for (int i = 0; i < settled + 4 * f.runPackets(); ++i) {
                const int64_t now = 1000000 + int64_t{i} * f.frames;
                if (i == jumpAt) {
                    CHECK(b.refused == 0 && !b.placement.hasOwnAnchor(), f.name << ", side " << side << ": the setup (" << b << ")");
                    a.timestamp += static_cast<uint32_t>(side * link * 3 / 2);
                }
                if (i == settled) b.startCounting();
                a.send(now);
                // 1/16 to 3/16 of a link offset from the edge, and at last over it
                const int64_t off = link * 13 / 16 + (i * 7 % 5) * link / 32 + (i >= settled ? link / 8 : 0);
                b.send(now + side * off);
            }
            CHECK(b.placement.hasOwnAnchor() && b.placement.reanchors() == 1,
                  f.name << ", side " << side << ": it gets its own anchor once (" << b << ")");
            const int64_t after = b.placement.lastReanchor().marginAfter;
            CHECK(after == link, f.name << ", side " << side << ": in the middle of its window (" << after << ")");
            CHECK(b.refused == 0 && b.jumps == 0, f.name << ", side " << side << ": and loses no more packets (" << b << ")");
        }
    }
}

// A stream with its own anchor drifts out of its window, at a moment when its
// packets happen to fit the shared mapping. A late packet or two on the way
// must not pass for a jump of its timestamps, or it would go over to the
// mapping of another clock
void testLatePacketOfADriftingStreamIsNoJump() {
    std::cout << "A late packet doesn't take a drifting stream to the shared mapping (#543)" << std::endl;
    for (const Format& f : kSharedFormats) {
        for (const int side : {1, -1}) {  // its packets come later and later, or earlier
            for (const int late : {1, 2}) {
                NetworkTimeMapping mapping;
                const int64_t link = f.linkOffset;
                SharedStream a(f, mapping, kSsrcA, 1000000);
                // Out of the shared window by half a link offset, until it has drifted
                SharedStream b(f, mapping, kSsrcB, 1000000 + static_cast<uint32_t>(side * link * 3 / 2));
                int refusedAt = -1;
                const auto packets = static_cast<int>(3 * link * 240 / f.frames / 2);
                for (int i = 0; i < packets; ++i) {
                    const int64_t now = 1000000 + int64_t{i} * f.frames;
                    a.send(now);
                    if (i == 10) CHECK(b.placement.hasOwnAnchor(), f.name << ", side " << side << ": the setup");
                    const bool isLate = refusedAt >= 0 && (i == refusedAt + 10 || (late == 2 && i == refusedAt + 30));
                    b.send(now + side * int64_t{i} * f.frames / 240 + (isLate ? link * 3 / 4 : 0));
                    if (refusedAt < 0 && b.refused > 0) refusedAt = i;
                }
                CHECK(refusedAt > 0 && b.placement.reanchors() == 1,
                      f.name << ", side " << side << ": it drifts out once (" << b << ")");
                CHECK(b.placement.hasOwnAnchor(), f.name << ", side " << side << ", " << late << " late: it keeps its own anchor");
                CHECK(b.last.verdict == RtpPlacement::Verdict::Accepted && a.undisturbed(),
                      f.name << ", side " << side << ": both play on (" << a << ")");
            }
        }
    }
}

// The streams of one sender restart with it. They were aligned and must be
// again, also if one of them restarts after the first has moved the mapping
void testStreamsThatRestartTogetherStayAligned() {
    std::cout << "Streams of one sender are aligned again after it restarts (#543)" << std::endl;
    for (const Format& f : kSharedFormats) {
        const auto tenth = static_cast<int32_t>(f.linkOffset / 10);
        for (const int32_t jump : {2000000000, 19 * tenth, 15 * tenth, 11 * tenth, -11 * tenth, -15 * tenth, -19 * tenth}) {
            for (const int later : {0, 3, 2 * f.runPackets()}) {
                NetworkTimeMapping mapping;
                SharedStream a(f, mapping, kSsrcA, 1000000);
                SharedStream a2(f, mapping, kSsrcB, 1000000);
                int64_t now = 1000000;
                const int packets = 6 * f.runPackets();
                for (int i = 0; i < 20 + packets; ++i, now += f.frames) {
                    if (i == 20) a.timestamp += static_cast<uint32_t>(jump);
                    if (i == 20 + later) a2.timestamp = a.timestamp;
                    a.send(now);
                    a2.send(now + 1);
                }
                CHECK(a.last.verdict == RtpPlacement::Verdict::Accepted && a2.last.verdict == RtpPlacement::Verdict::Accepted &&
                          a.last.position == a2.last.position,
                      f.name << ", jump " << jump << ", " << later << " packets later: aligned ("
                             << a.last.position - a2.last.position << " off)");
                CHECK(!a.placement.hasOwnAnchor() && !a2.placement.hasOwnAnchor(),
                      f.name << ", jump " << jump << ", " << later << " packets later: both on the shared mapping");
                // The first one's jump can silence it once, and its own once more
                CHECK(a2.refused < 2 * f.runPackets(), f.name << ": the second is silent for 100 ms at most (" << a2 << ")");
            }
        }
    }
}

// A restart and another stream's move at the same moment: A read the offset,
// and the other thread moves it before A does (#112, #275)
void testRestartThatLosesTheRaceLeavesOthersAlone() {
    std::cout << "Two senders that restart at the same moment move no other stream (#543)" << std::endl;
    const Format& f = kSharedFormats[0];
    NetworkTimeMapping mapping;
    SharedStream a(f, mapping, kSsrcA, 1000);
    SharedStream b(f, mapping, kSsrcB, kUnrelated);
    SharedStream follower(f, mapping, 0xCCCC0003, 1000);
    int64_t now = 1000000;
    const auto step = [&] {
        a.send(now);
        follower.send(now + 5);
        b.send(now + 3);
        now += f.frames;
    };
    for (int i = 0; i < 20; ++i) step();
    for (SharedStream* s : {&a, &b, &follower}) s->startCounting();
    const int64_t before = mapping.offset();
    int64_t winner = 0;
    mapping.beforeReanchorIf = [&](NetworkTimeMapping& m) {
        winner = before + 700000;
        CHECK(m.reanchorIf(before, winner), "the other stream moves the mapping first");
    };
    a.timestamp = 3000000000u;
    for (int i = 0; i < 6 * f.runPackets(); ++i) step();
    CHECK(winner != 0 && mapping.offset() == winner, "the winner's offset stands");
    CHECK(a.last.verdict == RtpPlacement::Verdict::Accepted && a.placement.hasOwnAnchor(),
          "A plays by an anchor of its own (" << a << ")");
    CHECK(a.refused <= 2 * f.runPackets(), "after a second run at most (" << a << ")");
    CHECK(follower.undisturbed() && b.undisturbed(), "the others play on (" << follower << "; " << b << ")");
}

// ---------------------------------------------------------------------------
// Drift (host clock source): re-anchors keep latency bounded
// ---------------------------------------------------------------------------
void simulateDrift(double senderPpm) {
    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    const double localPerNetwork = 1.0 / (1.0 + senderPpm * 1e-6);  // local samples per sender sample
    uint32_t ts = 1234;
    bool marginsInWindow = true;
    size_t accepted = 0;
    const int packets = 3600 * 1000;  // one hour
    for (int i = 0; i < packets; ++i, ts += kFrames) {
        const auto now = static_cast<int64_t>(1000000 + i * kFrames * localPerNetwork);
        const auto r = stream.place(ts, kSsrcA, kFrames, now);
        if (r.verdict == RtpPlacement::Verdict::Accepted) {
            ++accepted;
            const int64_t m = marginOf(r, now);
            marginsInWindow = marginsInWindow && m > 0 && m <= 2 * kLinkOffset;
        }
    }
    // Drift of senderPpm moves the margin by 48000 * ppm * 1e-6 samples per second;
    // a re-anchor is needed each time it crosses a link offset
    const double expected = 3600.0 * 48000.0 * std::fabs(senderPpm) * 1e-6 / kLinkOffset;
    CHECK(marginsInWindow, senderPpm << " ppm: every accepted packet should land inside the playout window");
    CHECK(stream.reanchors() >= 0.8 * expected && stream.reanchors() <= 1.25 * expected + 1,
          senderPpm << " ppm: re-anchors should match the drift (got " << stream.reanchors() << ", expected ~" << expected << ")");
    const uint64_t confirming = static_cast<uint64_t>(kSwitchPackets - 1) * stream.reanchors();
    CHECK(stream.lateDrops() + stream.earlyDrops() <= confirming,
          senderPpm << " ppm: only the packets confirming each re-anchor may be dropped");
    CHECK(accepted >= static_cast<size_t>(packets) - confirming, senderPpm << " ppm: everything else should play");
}

void testDriftIsBounded() {
    std::cout << "Drift on the host clock re-anchors with bounded latency" << std::endl;
    simulateDrift(+50.0);
    simulateDrift(-50.0);
    simulateDrift(0.0);
}

// ---------------------------------------------------------------------------
// RxRouting
// ---------------------------------------------------------------------------
void testRoutingPublishAndRead() {
    std::cout << "RxRouting publish, read and unpublish" << std::endl;

    RxRouting routing;
    TimestampedAudioBuffer a(2, 256);
    TimestampedAudioBuffer b(8, 256);
    CHECK(routing.publish(&a, 4), "publishing a route should succeed");
    CHECK(routing.publish(&b, 10), "publishing a second route should succeed");
    CHECK(!routing.publish(&b, 125), "a route past the last device channel should be rejected");

    size_t visits = 0;
    bool startsCorrect = true;
    routing.read([&](const RxRouting::Route& route) {
        ++visits;
        startsCorrect = startsCorrect && ((route.buffer == &a && route.deviceChannelStart == 4) ||
                                          (route.buffer == &b && route.deviceChannelStart == 10));
    });
    CHECK(visits == 2 && startsCorrect, "both routes should be visited with their channel starts");

    routing.unpublish(&a);
    visits = 0;
    routing.read([&](const RxRouting::Route& route) { ++visits; CHECK(route.buffer == &b, "only b should remain"); });
    CHECK(visits == 1, "an unpublished route should no longer be visited");
}

// #151: one route per device channel, so 128 mono streams all get one, in
// the receive table and in the send table
template<typename Routing>
void checkRoutePerDeviceChannel(const char* name) {
    Routing routing;
    std::vector<std::unique_ptr<TimestampedAudioBuffer>> buffers;
    size_t published = 0;
    for (uint32_t channel = 0; channel < Routing::kDeviceChannels; ++channel) {
        buffers.push_back(std::make_unique<TimestampedAudioBuffer>(1, 64));
        if (routing.publish(buffers.back().get(), channel)) ++published;
    }
    CHECK(published == Routing::kDeviceChannels, name << ": 128 mono routes are published (" << published << ")");
    std::vector<int> visitsPerChannel(Routing::kDeviceChannels, 0);
    routing.read([&](const typename Routing::Route& route) { ++visitsPerChannel[route.deviceChannelStart]; });
    CHECK(std::all_of(visitsPerChannel.begin(), visitsPerChannel.end(), [](int v) { return v == 1; }),
          name << ": the IO thread visits each exactly once");
    TimestampedAudioBuffer extra(1, 64);
    CHECK(!routing.publish(&extra, 0), name << ": a full table refuses another route");
    for (const auto& buffer : buffers) routing.unpublish(buffer.get());
    CHECK(routing.publish(&extra, 0), name << ": and takes one again once routes are removed");
}

void testRoutingHoldsARoutePerDeviceChannel() {
    std::cout << "RxRouting and TxRouting hold a route for every device channel" << std::endl;
    checkRoutePerDeviceChannel<RxRouting>("RX");
    checkRoutePerDeviceChannel<TxRouting>("TX");
}

// Routes are published, unpublished and their buffers destroyed while an IO
// thread reads continuously. Unpublish must not return while a read could
// still touch the buffer (run under AddressSanitizer to catch a violation).
void testRoutingReclamationUnderLoad() {
    std::cout << "RxRouting reclamation under concurrent reads" << std::endl;

    RxRouting routing;
    std::atomic<bool> running{true};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> badReads{0};

    std::thread io([&] {
        std::vector<float> out(64 * 128);
        while (running.load(std::memory_order_relaxed)) {
            routing.read([&](const RxRouting::Route& route) {
                // Every published buffer holds the value 1.0 at positions 0..63
                if (route.buffer->read(0, 64, out.data(), 128, route.deviceChannelStart) != 64 ||
                    out[route.deviceChannelStart] != 1.0f) {
                    badReads.fetch_add(1, std::memory_order_relaxed);
                }
            });
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // A fixed amount of work on both threads (with a generous time cap), so a
    // loaded machine slows the test down rather than failing it: the cycles
    // start once the reader runs, and go on until it has read enough
    const std::vector<float> ones(64 * 2, 1.0f);
    size_t cycles = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (reads.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    while ((cycles < 500 || reads.load() <= 1000) && std::chrono::steady_clock::now() < deadline) {
        auto buffer = std::make_unique<TimestampedAudioBuffer>(2, 256);
        buffer->write(0, 64, ones.data(), 2, 0);
        routing.publish(buffer.get(), static_cast<uint32_t>(cycles % 100));
        routing.unpublish(buffer.get());
        buffer.reset();  // freed immediately after unpublish returns
        ++cycles;
    }
    running = false;
    io.join();

    CHECK(cycles > 100 && reads.load() > 1000, "both threads should have run (" << cycles << " cycles, " << reads.load() << " reads)");
    CHECK(badReads.load() == 0, "no read may see a freed or partially published buffer (got " << badReads.load() << ")");
}

// #27: a route moves while an IO thread reads. Every read has all of the sound,
// on the old channels or on the new ones. Once move() returns, no read uses the
// old ones, so another stream can have them.
void testRoutingMovesWithoutAGap() {
    std::cout << "A route moves to other channels while the IO thread reads" << std::endl;
    constexpr size_t kFrames = 64;
    constexpr size_t kChannels = 128;
    RxRouting routing;
    const std::vector<float> ones(kFrames * 2, 1.0f);
    const std::vector<float> twos(kFrames * 2, 2.0f);
    TimestampedAudioBuffer moving(2, 256);
    TimestampedAudioBuffer following(2, 256);
    TimestampedAudioBuffer unknown(2, 256);
    moving.write(0, kFrames, ones.data(), 2, 0);
    following.write(0, kFrames, twos.data(), 2, 0);
    CHECK(routing.publish(&moving, 0) && routing.publish(&following, 2), "both routes should publish");
    CHECK(!routing.move(&moving, 127) && !routing.move(&unknown, 4) && !routing.move(nullptr, 4),
          "channels past the last, a buffer without a route, and none");

    std::atomic<bool> running{true};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> gaps{0};
    std::thread io([&] {
        std::vector<float> out(kFrames * kChannels);
        while (running.load(std::memory_order_relaxed)) {
            std::fill(out.begin(), out.end(), 0.0f);
            routing.read([&](const RxRouting::Route& route) {
                route.buffer->read(0, kFrames, out.data(), kChannels, route.deviceChannelStart);
            });
            // Neither stream has written over the other, and none is missing
            const auto ofFirst = std::count(out.begin(), out.end(), 1.0f);
            const auto ofSecond = std::count(out.begin(), out.end(), 2.0f);
            if (ofFirst != kFrames * 2 || ofSecond != kFrames * 2) gaps.fetch_add(1, std::memory_order_relaxed);
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    // Each takes the channels that the other has just left. The first also overlaps its own
    size_t moves = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((moves < 2000 || reads.load() <= 1000) && std::chrono::steady_clock::now() < deadline) {
        const bool all = routing.move(&moving, 5) && routing.move(&moving, 4) && routing.move(&following, 0) &&
                         routing.move(&moving, 2) && routing.move(&following, 4) && routing.move(&moving, 0) &&
                         routing.move(&following, 2);
        CHECK(all, "every move should work");
        moves += 7;
    }
    running = false;
    io.join();
    CHECK(moves > 500 && reads.load() > 1000, "both threads should have run (" << moves << " moves, " << reads.load() << " reads)");
    CHECK(gaps.load() == 0, "no read may miss a stream's sound (" << gaps.load() << " of " << reads.load() << " did)");
}

// ---------------------------------------------------------------------------
// A sender or network stall followed by a catch-up burst: the late packets
// are dropped, but the burst must not re-anchor the timeline (which would add
// the stall to the latency, then jump back as the burst turns early).
// ---------------------------------------------------------------------------
void runStallAndBurst(uint32_t frames, int stallPackets, const char* label) {
    NetworkTimeMapping mapping;
    RtpPlacement::Config c = config();
    RtpPlacement stream(c, mapping);
    uint32_t ts = 4000;
    int64_t now = 200000;
    RtpPlacement::Result before{};
    for (int i = 0; i < 100; ++i, ts += frames, now += frames) before = stream.place(ts, kSsrcA, frames, now);

    // Nothing arrives for the stall, then the backlog arrives at once
    now += static_cast<int64_t>(stallPackets) * frames;
    for (int i = 0; i < stallPackets; ++i, ts += frames) stream.place(ts, kSsrcA, frames, now);

    // Back on schedule
    RtpPlacement::Result after{};
    bool allAccepted = true;
    for (int i = 0; i < 50; ++i, ts += frames, now += frames) {
        after = stream.place(ts, kSsrcA, frames, now);
        allAccepted = allAccepted && after.verdict == RtpPlacement::Verdict::Accepted;
    }
    CHECK(stream.reanchors() == 0, label << ": a stall and burst must not re-anchor (got " << stream.reanchors() << ")");
    CHECK(allAccepted, label << ": packets after the burst should all play");
    CHECK(after.position == before.position + static_cast<int64_t>(stallPackets + 50) * frames,
          label << ": the timeline should be unchanged, so latency is unchanged");
    CHECK(stream.lateDrops() > 0, label << ": the burst's late packets should be dropped");
}

void testStallAndBurstDoesNotReanchor() {
    std::cout << "A stall and catch-up burst does not re-anchor" << std::endl;
    runStallAndBurst(48, 30, "1 ms packets, 30 ms stall");
    runStallAndBurst(6, 240, "125 us packets, 30 ms stall");
    runStallAndBurst(48, 12, "1 ms packets, 12 ms stall");
}

// A stalled sender need not burst at once: in the real HAL a sender stalled
// 15 ms, then sent its next 4 packets at normal pace (all 15 ms late, so their
// margins agreed) before bursting the rest. Those 4 packets looked exactly like
// a timeline change and re-anchored, and the catch-up then re-anchored back.
// A real timeline change persists; a stall does not.
void runStallWithSteadyLateRun(int stallPackets, int steadyPackets, const char* label) {
    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    const uint32_t frames = kFrames;
    const int64_t stall = static_cast<int64_t>(stallPackets) * frames;
    uint32_t ts = 4000;
    int64_t now = 200000;  // when the next packet is due
    RtpPlacement::Result before{};
    for (int i = 0; i < 100; ++i, ts += frames, now += frames) before = stream.place(ts, kSsrcA, frames, now);

    // The next packets arrive at the normal pace, each `stall` late
    for (int i = 0; i < steadyPackets; ++i, ts += frames, now += frames) stream.place(ts, kSsrcA, frames, now + stall);
    // The rest of the backlog arrives at once, then back on schedule
    const int64_t burstArrival = now + stall;
    int packets = 100 + steadyPackets;
    for (; now < burstArrival; ts += frames, now += frames, ++packets) stream.place(ts, kSsrcA, frames, burstArrival);
    RtpPlacement::Result after{};
    bool allAccepted = true;
    for (int i = 0; i < 50; ++i, ts += frames, now += frames, ++packets) {
        after = stream.place(ts, kSsrcA, frames, now);
        allAccepted = allAccepted && after.verdict == RtpPlacement::Verdict::Accepted;
    }
    CHECK(stream.reanchors() == 0, label << ": a stall must not re-anchor (got " << stream.reanchors() << ")");
    CHECK(allAccepted, label << ": packets after the stall should all play");
    CHECK(after.position == before.position + static_cast<int64_t>(packets - 100) * frames,
          label << ": the timeline should be unchanged");
}

void testStallWithSteadyLateRunDoesNotReanchor() {
    std::cout << "A stall whose first late packets keep pace does not re-anchor" << std::endl;
    runStallWithSteadyLateRun(15, 4, "15 ms stall, 4 steady late packets (seen in the HAL)");
    runStallWithSteadyLateRun(22, 10, "22 ms stall, 10 steady late packets");
}

} // namespace

// ---------------------------------------------------------------------------
// PTP: the mapping is PTP's offset (media position minus PTP time), fixed
// ---------------------------------------------------------------------------
void testPtpMappingPlacesByTimestamp() {
    std::cout << "PTP mapping: packets land at PTP time plus the offset, whenever they arrive" << std::endl;
    NetworkTimeMapping mapping;
    const int64_t k = 123456789;
    mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
    CHECK(mapping.fixed() && mapping.anchored() && mapping.offset() == k, "fixed at PTP's offset");

    const uint32_t mediaclk = 3000000000u;  // the sender's SDP a=mediaclk:direct=
    RtpPlacement stream(config(mediaclk), mapping);
    const int64_t ptp = 4000000;  // PTP time in samples of the first packet
    for (int i = 0; i < 20; ++i) {
        const int64_t p = ptp + i * kFrames;
        const int64_t arrival = p + kFrames + k + 37 + (i % 5) * 11;  // network delay and jitter
        const auto r = stream.place(static_cast<uint32_t>(p) + mediaclk, kSsrcA, kFrames, arrival);
        CHECK(r.verdict == RtpPlacement::Verdict::Accepted && r.position == p + k,
              "packet " << i << " at PTP time + offset (" << r.position - (p + k) << " off)");
    }
    CHECK(mapping.offset() == k, "the first packet did not re-anchor it");
}

void testPtpMappingIsNeverMoved() {
    std::cout << "PTP mapping: a stream off PTP time anchors on its own; the mapping stays" << std::endl;
    NetworkTimeMapping mapping;
    const int64_t k = 5000000;
    mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
    RtpPlacement onPtp(config(), mapping);
    RtpPlacement offPtp(config(), mapping);
    int64_t p = 800000;
    // The second sender's timestamps are 1 s away from PTP time (another clock)
    RtpPlacement::Result off{};
    for (int i = 0; i < 20 + kSwitchPackets; ++i, p += kFrames) {
        const int64_t arrival = p + kFrames + k + 50;
        const auto r = onPtp.place(static_cast<uint32_t>(p), kSsrcA, kFrames, arrival);
        CHECK(r.position == p + k, "the PTP stream stays at PTP time");
        off = offPtp.place(static_cast<uint32_t>(p + 48000), kSsrcB, kFrames, arrival + 3);
    }
    CHECK(off.verdict == RtpPlacement::Verdict::Accepted, "the other stream plays, on its own anchor");
    CHECK(mapping.offset() == k && mapping.fixed(), "and never moves PTP's mapping");

    // Same for a PTP stream that drifts out of the window (the sender left PTP)
    RtpPlacement drifting(config(), mapping);
    drifting.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + 50);
    RtpPlacement::Result r{};
    for (int i = 0; i < kSwitchPackets + 2; ++i) {
        p += kFrames;
        r = drifting.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + 50 + 3 * kLinkOffset);
    }
    CHECK(r.verdict == RtpPlacement::Verdict::Accepted && drifting.reanchors() == 1, "it re-anchors, on its own");
    CHECK(mapping.offset() == k, "PTP's mapping is not moved (" << mapping.offset() - k << ")");
}

void testPtpMappingIgnoresStragglers() {
    std::cout << "PTP mapping: a first packet off PTP time is not trusted; a sustained run is" << std::endl;
    NetworkTimeMapping mapping;
    const int64_t k = 2000000;
    mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
    RtpPlacement stream(config(), mapping);
    int64_t p = 600000;
    // Two stragglers stamped before the sender moved onto PTP time
    const auto first = stream.place(static_cast<uint32_t>(p + 9999999), kSsrcA, kFrames, p + kFrames + k + 50);
    CHECK(first.verdict != RtpPlacement::Verdict::Accepted, "a first packet that does not fit is dropped");
    p += kFrames;
    stream.place(static_cast<uint32_t>(p + 9999999), kSsrcA, kFrames, p + kFrames + k + 50);
    p += kFrames;
    // Then the sender on PTP time
    const auto onPtp = stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + 50);
    CHECK(onPtp.verdict == RtpPlacement::Verdict::Accepted && onPtp.position == p + k,
          "the next packet on PTP time plays at PTP time");
    CHECK(stream.reanchors() == 0, "no anchor of its own was taken");
}

// #315: a spell of late packets (a loaded machine, a slow network) makes a
// stream on PTP's mapping take an anchor of its own. Once its packets are on
// time again it must go back to PTP time, not anchor them on their arrival,
// which is off PTP time by their transit time for good
void testPtpMappingIsRejoinedAfterALateRun() {
    std::cout << "PTP mapping: a stream that left it on a run of late packets goes back when they are on time"
              << std::endl;
    NetworkTimeMapping mapping;
    const int64_t k = 3000000;
    mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
    RtpPlacement stream(config(), mapping);
    const int64_t transit = 50;  // how long after its end a packet arrives
    // Late: its end is then a link offset and the transit behind the read point
    const int64_t late = 2 * kLinkOffset + transit;
    int64_t p = 700000;  // PTP time of the next packet, in samples
    RtpPlacement::Result r{};
    bool onPtp = false;  // the last packet was placed at its PTP time
    const auto place = [&](int64_t arrivesAfterItsEnd) {
        r = stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + arrivesAfterItsEnd);
        onPtp = r.verdict == RtpPlacement::Verdict::Accepted && r.position == p + k;
        p += kFrames;
    };
    for (int i = 0; i < 20; ++i) place(transit);
    CHECK(onPtp && stream.reanchors() == 0, "on time, at PTP time");

    for (int i = 0; i < 2 * kSwitchPackets; ++i) place(late);
    const RtpPlacement::Reanchor left = stream.lastReanchor();
    CHECK(stream.reanchors() == 1 && r.verdict == RtpPlacement::Verdict::Accepted && !onPtp,
          "a run of late packets as long as a timeline change takes it off PTP time, on an anchor of its own");
    CHECK(left.margin == kLinkOffset - late && left.marginAfter == kLinkOffset && left.runPackets == kSwitchPackets &&
              left.offsetBefore == k && left.offsetAfter == k + late && left.ptpFixed && !left.movedShared &&
              !left.backToPtp,
          "and says so: margin " << left.margin << " then " << left.marginAfter << " after " << left.runPackets
                                 << ", offset " << left.offsetBefore - k << " then " << left.offsetAfter - k
                                 << " from PTP's");

    int firstOnPtp = -1;
    for (int i = 0; i < 2 * kSwitchPackets; ++i) {
        place(transit);
        if (onPtp && firstOnPtp < 0) firstOnPtp = i;
    }
    CHECK(onPtp, "on time again, it is back at PTP time (" << r.position - (p - kFrames + k) << " off)");
    CHECK(firstOnPtp == kSwitchPackets - 1, "once that has lasted as long as a timeline change (packet "
                                                << firstOnPtp << ")");
    const RtpPlacement::Reanchor back = stream.lastReanchor();
    CHECK(stream.reanchors() == 2 && back.backToPtp && back.offsetBefore == k + late && back.offsetAfter == k,
          "one re-anchor back, onto PTP's offset (" << back.offsetAfter - k << " from it)");
    CHECK(back.margin == kLinkOffset + late - transit && back.marginAfter == kLinkOffset - transit,
          "early by its own anchor, on time by PTP's (margin " << back.margin << " then " << back.marginAfter << ")");
    CHECK(mapping.offset() == k && mapping.fixed(), "PTP's mapping is never moved");
}

// #315: a run only just late enough to leave PTP's mapping gives the stream
// an anchor so near PTP's that its on-time packets fit both windows. They
// must still take it back. Packets near an edge of PTP's window neither take
// it back nor, once it is back, take it off again
void testPtpMappingIsRejoinedWhenBothFit() {
    std::cout << "PTP mapping: a stream goes back once its packets fit PTP's window with room to spare, even if "
                 "its own anchor still holds them"
              << std::endl;
    NetworkTimeMapping mapping;
    const int64_t k = 4000000;
    mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
    RtpPlacement stream(config(), mapping);
    const int64_t transit = 50;                // how long after its end a packet arrives
    const int64_t justLate = kLinkOffset + 16;  // its end 16 samples behind the read point
    const int64_t nearEdge = kLinkOffset - 30;  // 30 samples ahead of it: inside the window, near its edge
    int64_t p = 900000;  // PTP time of the next packet, in samples
    RtpPlacement::Result r{};
    bool onPtp = false;  // the last packet was placed at its PTP time
    int dropped = 0;
    const auto place = [&](int64_t arrivesAfterItsEnd, int packets) {
        for (int i = 0; i < packets; ++i, p += kFrames) {
            r = stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + arrivesAfterItsEnd);
            onPtp = r.verdict == RtpPlacement::Verdict::Accepted && r.position == p + k;
            if (r.verdict != RtpPlacement::Verdict::Accepted) ++dropped;
        }
    };
    place(transit, 20);
    place(justLate, 2 * kSwitchPackets);
    CHECK(stream.reanchors() == 1 && !onPtp && stream.lastReanchor().offsetAfter == k + justLate,
          "a run just late enough takes it off PTP time (" << stream.lastReanchor().offsetAfter - k << ")");

    dropped = 0;
    place(nearEdge, 2 * kSwitchPackets);
    CHECK(stream.reanchors() == 1 && !onPtp && dropped == 0,
          "packets near an edge of PTP's window leave it on its own anchor, and play (" << dropped << " dropped)");
    place(transit, kSwitchPackets - 1);
    CHECK(!onPtp && dropped == 0, "on time, they fit both windows, and play on its own anchor while the run builds");
    place(transit, 1);
    CHECK(onPtp && stream.reanchors() == 2 && dropped == 0,
          "once the run is as long as a timeline change, it is back at PTP time (" << r.position - (p - kFrames + k)
                                                                                    << " off)");
    const RtpPlacement::Reanchor back = stream.lastReanchor();
    CHECK(back.backToPtp && back.runPackets == kSwitchPackets && back.margin == kLinkOffset + justLate - transit &&
              back.marginAfter == kLinkOffset - transit && back.offsetBefore == k + justLate && back.offsetAfter == k,
          "and says so: margin " << back.margin << " then " << back.marginAfter << " after " << back.runPackets
                                 << ", offset " << back.offsetBefore - k << " then " << back.offsetAfter - k
                                 << " from PTP's");

    place(nearEdge, 2 * kSwitchPackets);
    CHECK(onPtp && stream.reanchors() == 2 && dropped == 0, "back on PTP's mapping, packets near the edge keep it there");
    CHECK(mapping.offset() == k && mapping.fixed(), "PTP's mapping is never moved");
}

// #455: a burst whose timestamps hardly advance, or go backwards, can fit
// PTP's window, though all of it arrives between two packets of a stream that
// is off PTP time. It must not move the stream
void testForgedBurstDoesNotRejoinPtp() {
    std::cout << "PTP mapping: a burst with nearly equal timestamps does not take a stream back" << std::endl;
    for (const int step : {1, 0, -1}) {
        NetworkTimeMapping mapping;
        const int64_t k = 3000000;
        mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
        RtpPlacement stream(config(), mapping);
        const int64_t transit = 50;
        const int64_t late = 2 * kLinkOffset + transit;
        int64_t p = 700000;  // PTP time of the stream's next packet, in samples
        const auto arrival = [&] { return p + kFrames + k + late; };
        for (int i = 0; i < 2 * kSwitchPackets; ++i, p += kFrames) {
            stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, arrival());
        }
        CHECK(stream.reanchors() == 1, "step " << step << ": the stream is off PTP time, on its own anchor");

        const int64_t burstArrival = arrival() - kFrames / 2;
        const int64_t forged = burstArrival - transit - kFrames - k;  // on time by PTP
        for (int i = 0; i < 4 * kSwitchPackets; ++i) {
            stream.place(static_cast<uint32_t>(forged + i * step), kSsrcA, kFrames, burstArrival);
        }
        CHECK(stream.reanchors() == 1, "step " << step << ": the burst should move nothing (re-anchors "
                                               << stream.reanchors() << ")");

        int accepted = 0;
        for (int i = 0; i < 20; ++i, p += kFrames) {
            const auto r = stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, arrival());
            accepted += r.verdict == RtpPlacement::Verdict::Accepted && r.position == p + k + late;
        }
        CHECK(accepted == 20, "step " << step << ": the stream should play on where it was (accepted " << accepted << ")");
    }
}

// #455: a real stream still goes back after 50 ms, whatever the network does
// to its packets. Its timestamps wrap around halfway through the run
void testPtpMappingIsRejoinedInEveryFormat() {
    std::cout << "PTP mapping: a real stream goes back after 50 ms with loss, jitter, repeats and a wraparound"
              << std::endl;
    struct Network {
        const char* name;
        bool losesOne;
        bool jitters;
        bool repeats;
    };
    constexpr Network kNetworks[] = {
        {"clean", false, false, false},
        {"one lost", true, false, false},
        {"jitter", false, true, false},
        {"every packet twice", false, false, true},
    };
    for (const Format& format : kFormats) {
        for (const Network& network : kNetworks) {
            const int runPackets = format.runPackets();
            const int64_t frames = format.frames;
            NetworkTimeMapping mapping;
            const int64_t k = 3000000;
            mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
            RtpPlacement stream(format.config(), mapping);
            const int64_t transit = 50;
            const int64_t late = 2 * format.linkOffset + transit;
            int64_t p = (int64_t{1} << 32) - (20 + 2 * runPackets + runPackets / 2) * frames;
            const auto placeNext = [&](int64_t arrivesAfterItsEnd) {
                const auto r = stream.place(static_cast<uint32_t>(p), kSsrcA, format.frames,
                                            p + frames + k + arrivesAfterItsEnd);
                return r.verdict == RtpPlacement::Verdict::Accepted && r.position == p + k;
            };
            for (int i = 0; i < 20; ++i, p += frames) placeNext(transit);
            for (int i = 0; i < 2 * runPackets; ++i, p += frames) placeNext(late);
            CHECK(stream.reanchors() == 1, format.name << ", " << network.name << ": late packets take it off PTP time");

            int backAt = -1;
            bool staysBack = true;
            for (int i = 0; i < 2 * runPackets; ++i, p += frames) {
                if (network.losesOne && i == 10) continue;
                const int64_t jitter = network.jitters ? (i % 4) * format.linkOffset / 16 : 0;
                const bool onPtp = placeNext(transit + jitter);
                if (onPtp && backAt < 0) backAt = i;
                staysBack = staysBack && (backAt < 0 || onPtp);
                if (network.repeats) placeNext(transit + jitter);
            }
            // 50 ms of audio must arrive, so a lost packet costs one more
            CHECK(backAt == runPackets - 1 + (network.losesOne ? 1 : 0),
                  format.name << ", " << network.name << ": back at packet " << backAt);
            CHECK(staysBack && stream.reanchors() == 2, format.name << ", " << network.name << ": and stays there");
        }
    }
}

// #507: the runs that take a stream off PTP's mapping and back onto it last
// as long when every packet arrives twice. An old copy is too late for PTP's
// window even when the stream is on time, and must not break the run back
void testPtpMappingIsLeftAndRejoinedWithCopies() {
    std::cout << "PTP mapping: a stream leaves and goes back after 50 ms when every packet arrives twice" << std::endl;
    for (const Format& format : kFormats) {
        for (const int copyAge : {0, 3, 16, 17, 40, 117, 128}) {  // packets between a packet and its copy
            if (copyAge > format.copyPackets()) continue;
            const int runPackets = format.runPackets();
            const int64_t frames = format.frames;
            NetworkTimeMapping mapping;
            const int64_t k = 3000000;
            mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
            RtpPlacement stream(format.config(), mapping);
            const int64_t transit = 50;
            const int64_t late = 2 * format.linkOffset + transit;
            int64_t p = 700000;  // PTP time of the next packet, in samples
            // Places packets and their copies; returns the first at which the stream had re-anchored
            const auto run = [&](int packets, int64_t arrivesAfterItsEnd) {
                const uint64_t before = stream.reanchors();
                int movedAt = -1;
                for (int i = 0; i < packets; ++i, p += frames) {
                    const int64_t arrival = p + frames + k + arrivesAfterItsEnd;
                    stream.place(static_cast<uint32_t>(p), kSsrcA, format.frames, arrival);
                    if (movedAt < 0 && stream.reanchors() != before) movedAt = i;
                    stream.place(static_cast<uint32_t>(p - copyAge * frames), kSsrcA, format.frames, arrival + 1);
                }
                return movedAt;
            };
            run(20, transit);
            CHECK(stream.reanchors() == 0, format.name << ", copies " << copyAge << " packets old: on PTP's mapping");
            const int leftAt = run(2 * runPackets, late);
            CHECK(leftAt == runPackets - 1 && stream.reanchors() == 1,
                  format.name << ", copies " << copyAge << " packets old: left at packet " << leftAt);
            const int backAt = run(2 * runPackets, transit);
            const RtpPlacement::Reanchor back = stream.lastReanchor();
            CHECK(backAt == runPackets - 1 && stream.reanchors() == 2 && back.backToPtp && back.runPackets == runPackets,
                  format.name << ", copies " << copyAge << " packets old: back at packet " << backAt << " after a run of "
                              << back.runPackets);
        }
    }
}

// #507: a sender that jumps back a few packets on its way back, and still
// fits PTP's window, goes back once it has passed where it was
void testPtpMappingIsRejoinedAfterAJumpBack() {
    std::cout << "PTP mapping: a stream that jumps back 3 packets during its run still goes back" << std::endl;
    NetworkTimeMapping mapping;
    const int64_t k = 3000000;
    mapping.fix(k, NetworkTimeMapping::kAnyTimeline);
    RtpPlacement stream(config(), mapping);
    const int64_t transit = 50;
    const int64_t late = 2 * kLinkOffset + transit;
    constexpr int kBack = 3;
    int64_t p = 700000;
    for (int i = 0; i < 2 * kSwitchPackets; ++i, p += kFrames) {
        stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + late);
    }
    CHECK(stream.reanchors() == 1, "late packets take it off PTP time");

    int backAt = -1;
    for (int i = 0; i < 2 * kSwitchPackets; ++i, p += kFrames) {
        const int64_t stamped = p - (i >= 30 ? kBack * kFrames : 0);
        const auto r = stream.place(static_cast<uint32_t>(stamped), kSsrcA, kFrames, p + kFrames + k + transit);
        if (backAt < 0 && r.verdict == RtpPlacement::Verdict::Accepted && r.position == stamped + k) backAt = i;
    }
    CHECK(backAt == kSwitchPackets - 1 + kBack && stream.reanchors() == 2, "back at packet " << backAt);
}

void testFixReplacesAnArrivalAnchor() {
    std::cout << "PTP fixing the mapping replaces an arrival anchor; a timeline restart clears it" << std::endl;
    NetworkTimeMapping mapping;
    CHECK(mapping.anchorIfUnset(777) == 777 && !mapping.fixed(), "anchored by a packet's arrival");
    mapping.fix(999, NetworkTimeMapping::kAnyTimeline);
    CHECK(mapping.offset() == 999 && mapping.fixed(), "PTP's offset replaces it");
    CHECK(mapping.anchorIfUnset(1) == 999, "a first packet does not move it");
    mapping.reset(NetworkTimeMapping::kAnyTimeline);
    CHECK(!mapping.anchored() && !mapping.fixed(), "a restart clears it until PTP fixes it again");
}

void testReanchorLosesToFix() {
    std::cout << "A re-anchor placed by the arrival anchor does not overwrite PTP's offset (#112)" << std::endl;
    NetworkTimeMapping mapping;
    const int64_t shared = mapping.anchorIfUnset(1000);
    // A placement checked fixed() and read `shared`; PTP fixes the mapping
    // before the placement writes its re-anchor
    CHECK(!mapping.fixed(), "an arrival anchor, so placement may move it");
    mapping.fix(5000000, NetworkTimeMapping::kAnyTimeline);
    CHECK(!mapping.reanchorIf(shared, shared + 300), "the stale re-anchor fails");
    CHECK(mapping.offset() == 5000000 && mapping.fixed(), "PTP's offset stands");
}

void testConcurrentReanchorsDoNotDoubleCorrect() {
    std::cout << "Two streams re-anchoring from the same offset move the mapping once (#112)" << std::endl;
    NetworkTimeMapping mapping;
    const int64_t shared = mapping.anchorIfUnset(1000);
    // Both streams placed by `shared` and saw the same drift
    CHECK(mapping.reanchorIf(shared, shared + 300), "the first re-anchor moves it");
    CHECK(!mapping.reanchorIf(shared, shared + 300), "the second, placed by the old offset, fails");
    CHECK(mapping.offset() == shared + 300, "moved by the drift once (" << mapping.offset() - shared << ")");
    CHECK(mapping.reanchorIf(shared + 300, shared + 310), "a re-anchor from the current offset still moves it");
}

void testPlacementReanchorUsesTheOffsetItPlacedBy() {
    std::cout << "A drifting stream re-anchors from the offset it placed by" << std::endl;
    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    int64_t p = 600000;
    const int64_t k = 1000;
    for (int i = 0; i < RtpPlacement::kSourceSwitchPackets; ++i) {
        p += kFrames;
        stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + 50);
    }
    const int64_t anchored = mapping.offset();
    RtpPlacement::Result r{};
    for (int i = 0; i < kSwitchPackets + 2 && !r.reanchored; ++i) {
        p += kFrames;
        r = stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + 50 + 3 * kLinkOffset);
    }
    CHECK(r.reanchored && stream.reanchors() == 1, "it re-anchors the shared mapping");
    CHECK(mapping.offset() == anchored + 3 * kLinkOffset, "by the drift (" << mapping.offset() - anchored << ")");
}

// A stream drifts by `drift` frames until it confirms the drift and tries to
// re-anchor the shared mapping. `change` runs on the mapping just before that
// re-anchor, as another thread's fix() or re-anchor would after the placement
// read the offset, so the placement's compare-exchange fails (#275).
// `change` moves the mapping kWinnerShift frames past where this stream would
// have put it, so a later overwrite by this stream would show.
constexpr int64_t kWinnerShift = kFrames;

void checkReanchorLosesTheRace(int64_t drift, RtpPlacement::Verdict expected,
                               void (*change)(NetworkTimeMapping&, int64_t anchored, int64_t drift)) {
    NetworkTimeMapping mapping;
    RtpPlacement stream(config(), mapping);
    int64_t p = 600000;
    const int64_t k = 1000;
    for (int i = 0; i < RtpPlacement::kSourceSwitchPackets; ++i) {
        p += kFrames;
        stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + 50);
    }
    const int64_t anchored = mapping.offset();
    bool changed = false;
    mapping.beforeReanchorIf = [&](NetworkTimeMapping& m) {
        change(m, anchored, drift);
        changed = true;
    };

    RtpPlacement::Result r{};
    uint64_t lateBefore = 0;
    uint64_t earlyBefore = 0;
    for (int i = 0; i < kSwitchPackets + 2 && !changed; ++i) {
        p += kFrames;
        lateBefore = stream.lateDrops();
        earlyBefore = stream.earlyDrops();
        r = stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, p + kFrames + k + 50 + drift);
    }
    const int64_t winner = mapping.offset();
    CHECK(changed, "the stream tried to re-anchor");
    CHECK(r.verdict == expected && !r.reanchored, "the packet that lost the re-anchor is dropped");
    const bool late = expected == RtpPlacement::Verdict::Late;
    CHECK(stream.lateDrops() == lateBefore + (late ? 1 : 0), "late drops " << stream.lateDrops() - lateBefore);
    CHECK(stream.earlyDrops() == earlyBefore + (late ? 0 : 1), "early drops " << stream.earlyDrops() - earlyBefore);
    CHECK(stream.reanchors() == 0, "no re-anchor is counted");
    CHECK(winner == anchored + drift + kWinnerShift, "the winner's offset stands (" << winner - anchored << ")");

    p += kFrames;
    const int64_t arrival = p + kFrames + k + 50 + drift;
    const auto next = stream.place(static_cast<uint32_t>(p), kSsrcA, kFrames, arrival);
    CHECK(next.verdict == RtpPlacement::Verdict::Accepted && !next.reanchored, "the next packet is accepted");
    CHECK(next.position == p + winner, "placed by the winner's offset (" << next.position - (p + winner) << " off)");
    CHECK(marginOf(next, arrival) == kLinkOffset + kWinnerShift, "the winner's shift ahead of a link offset");
    CHECK(mapping.offset() == winner && stream.reanchors() == 0, "and the mapping is not moved again");
}

void testPlacementReanchorLosesToAnotherStream() {
    std::cout << "A late stream whose re-anchor loses to another stream's drops the packet (#275)" << std::endl;
    // Another stream saw the same drift and re-anchored first
    checkReanchorLosesTheRace(3 * kLinkOffset, RtpPlacement::Verdict::Late,
                              [](NetworkTimeMapping& m, int64_t anchored, int64_t drift) {
                                  CHECK(m.reanchorIf(anchored, anchored + drift + kWinnerShift), "the other stream re-anchors");
                              });
}

void testPlacementReanchorLosesToFix() {
    std::cout << "An early stream whose re-anchor loses to PTP's fix() drops the packet (#275)" << std::endl;
    // PTP fixes the mapping where this stream's packets now belong
    checkReanchorLosesTheRace(-3 * kLinkOffset, RtpPlacement::Verdict::Early,
                              [](NetworkTimeMapping& m, int64_t anchored, int64_t drift) {
                                  m.fix(anchored + drift + kWinnerShift, NetworkTimeMapping::kAnyTimeline);
                              });
}

// ---------------------------------------------------------------------------
// Timeline restarts (#103)

constexpr double kTicksPerSample = 0.01;  // any rate: these tests pass explicit host times
constexpr int64_t kGap = int64_t{1} << 20;

void testRestartCarriesPtpOffset() {
    std::cout << "A timeline restart moves PTP's offset by the gap: PTP time maps to the same instant" << std::endl;
    MediaClock clock;
    NetworkTimeMapping mapping;
    restartTimeline(clock, mapping, 1000, kTicksPerSample, kGap, true);
    const MediaClock::Snapshot first = clock.snapshot();
    CHECK(first.sampleAt(1000) == 0, "the first timeline starts at 0");
    CHECK(!mapping.anchored() && mapping.belongsTo(first.generation), "with no anchor yet");
    const int64_t offset = -86000000000000;  // media position minus PTP time in samples
    mapping.fix(offset, first.generation);

    const uint64_t restartHost = 1000 + 123457;  // mid-sample on the old timeline
    restartTimeline(clock, mapping, restartHost, kTicksPerSample, kGap, true);
    const MediaClock::Snapshot second = clock.snapshot();
    CHECK(second.generation != first.generation, "a new generation");
    CHECK(mapping.fixedOffsetFor(second.generation) == offset + kGap, "PTP's offset moved by the gap");
    CHECK(!mapping.fixedOffsetFor(first.generation), "and no longer answers for the old timeline");
    CHECK(mapping.belongsTo(second.generation) && !mapping.belongsTo(first.generation), "the mapping is the new timeline's");
    for (const uint64_t host : {restartHost, restartHost + 50, restartHost + 99999}) {
        const MediaPosition before = first.positionAt(host);
        const MediaPosition after = second.positionAt(host);
        const double moved = static_cast<double>((after.sample - (offset + kGap)) - (before.sample - offset)) +
                             (after.fraction - before.fraction);
        CHECK(std::fabs(moved) < 1e-6, "PTP time at host " << host << " is unchanged (moved " << moved << " samples)");
    }
    CHECK(second.sampleAt(restartHost) == first.sampleAt(restartHost) + kGap, "positions start beyond the old timeline");
}

void testRestartForgetsWhatItCannotCarry() {
    std::cout << "A timeline restart forgets an arrival anchor, and PTP's offset when the rate changed" << std::endl;
    {
        MediaClock clock;
        NetworkTimeMapping mapping;
        restartTimeline(clock, mapping, 1000, kTicksPerSample, kGap, true);
        mapping.anchorIfUnset(4242);  // from a packet's arrival, not PTP
        restartTimeline(clock, mapping, 5000, kTicksPerSample, kGap, true);
        CHECK(!mapping.anchored() && !mapping.fixed(), "an arrival anchor does not survive");
        CHECK(mapping.belongsTo(clock.snapshot().generation), "the next anchor is the new timeline's");
    }
    {
        MediaClock clock;
        NetworkTimeMapping mapping;
        restartTimeline(clock, mapping, 1000, kTicksPerSample, kGap, true);
        mapping.fix(-777, clock.snapshot().generation);
        restartTimeline(clock, mapping, 5000, 2 * kTicksPerSample, kGap, false);
        const MediaClock::Snapshot now = clock.snapshot();
        CHECK(!mapping.fixed() && !mapping.fixedOffsetFor(now.generation), "PTP's offset at another rate is not carried");
        CHECK(now.positionAt(5000).fraction == 0.0, "and the new timeline starts on a whole sample");
    }
    {
        // An offset fixed for an earlier timeline is not this one's to carry
        MediaClock clock;
        NetworkTimeMapping mapping;
        restartTimeline(clock, mapping, 1000, kTicksPerSample, kGap, true);
        mapping.fix(-777, clock.snapshot().generation + 5);
        restartTimeline(clock, mapping, 5000, kTicksPerSample, kGap, true);
        CHECK(!mapping.fixed(), "an offset for another timeline is forgotten");
    }
}

void testPlacementSurvivesAMappingReset() {
    std::cout << "A mapping forgotten under a running stream is re-anchored, not used unset" << std::endl;
    NetworkTimeMapping mapping;
    RtpPlacement placement(config(), mapping);
    int64_t now = 100000;
    uint32_t ts = 5000;
    for (int i = 0; i < 10; ++i, now += kFrames, ts += kFrames) {
        CHECK(placement.place(ts, kSsrcA, kFrames, now).verdict == RtpPlacement::Verdict::Accepted, "accepted before");
    }
    mapping.reset(NetworkTimeMapping::kAnyTimeline);  // the device restarted the timeline; this stream has not noticed yet
    now += kGap;
    const RtpPlacement::Result r = placement.place(ts, kSsrcA, kFrames, now);
    CHECK(r.verdict == RtpPlacement::Verdict::Accepted, "the next packet is accepted");
    CHECK(r.position == now - kFrames, "at its arrival, as a first packet is (" << r.position << ")");
    CHECK(mapping.anchored() && mapping.offset() == now - kFrames - static_cast<int64_t>(ts), "and it anchored the mapping");
    CHECK(placement.reanchors() == 0 && placement.lateDrops() == 0 && placement.earlyDrops() == 0,
          "with no drops or re-anchors");
}

int main() {
    testPtpMappingPlacesByTimestamp();
    testPtpMappingIsNeverMoved();
    testPtpMappingIgnoresStragglers();
    testPtpMappingIsRejoinedAfterALateRun();
    testPtpMappingIsRejoinedWhenBothFit();
    testForgedBurstDoesNotRejoinPtp();
    testPtpMappingIsRejoinedInEveryFormat();
    testPtpMappingIsLeftAndRejoinedWithCopies();
    testPtpMappingIsRejoinedAfterAJumpBack();
    testFixReplacesAnArrivalAnchor();
    testReanchorLosesToFix();
    testConcurrentReanchorsDoNotDoubleCorrect();
    testPlacementReanchorUsesTheOffsetItPlacedBy();
    testPlacementReanchorLosesToAnotherStream();
    testPlacementReanchorLosesToFix();
    testRestartCarriesPtpOffset();
    testRestartForgetsWhatItCannotCarry();
    testPlacementSurvivesAMappingReset();
    testFirstPacketsAnchor();
    testStrayFirstPacketAnchorsNothing();
    testResetKeepsTheConfirmedSender();
    testContiguousStreamAndWraparound();
    testMediaClockOffsetIsRemoved();
    testLateAndJitteredPackets();
    testInterleavedSecondSource();
    testForgedBurstDoesNotReplaceTheSender();
    testNewSenderIsFollowedAfter50ms();
    testNewSenderIsFollowedInEveryFormat();
    testChangeIsFollowedWhenEveryPacketArrivesTwice();
    testSenderThatJumpsBackIsFollowed();
    testSenderThatJumpsBackIsFollowedInEveryFormat();
    testForgedBurstWithRepeatsMovesNothing();
    testFirstSenderIsConfirmedWhenEveryPacketArrivesTwice();
    testNewSenderAfterAResetIsFollowedWhenEveryPacketArrivesTwice();
    testSenderThatJumpsBackIsConfirmed();
    testBurstWithRepeatsAfterAResetReplacesNoSender();
    testNewSenderIsFollowedBetweenStrayPackets();
    testOneOfSeveralEqualSendersWins();
    testOwnSenderIsFollowedWhileAnotherSends();
    testLatePacketsOfTheOldSenderHoldNoStream();
    testRestartWithNewTimestampsReanchors();
    testNewSourceOnSameTimelineKeepsPlacement();
    testStreamsShareAlignment();
    testUnrelatedClockGetsOwnAnchor();
    testUnconfirmedStreamIsPlacedAgain();
    testOwnAnchorStaysWhenAnotherStreamDrifts();
    testRestartLeavesOtherStreamsAlone();
    testJumpThatLooksLikeDriftSettles();
    testStreamNearTheEdgeIsPlacedAnew();
    testLatePacketOfADriftingStreamIsNoJump();
    testStreamsThatRestartTogetherStayAligned();
    testRestartThatLosesTheRaceLeavesOthersAlone();
    testDriftIsBounded();
    testStallAndBurstDoesNotReanchor();
    testStallWithSteadyLateRunDoesNotReanchor();
    testRoutingPublishAndRead();
    testRoutingHoldsARoutePerDeviceChannel();
    testRoutingReclamationUnderLoad();
    testRoutingMovesWithoutAGap();

    std::cout << "\nRX timestamp placement: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
