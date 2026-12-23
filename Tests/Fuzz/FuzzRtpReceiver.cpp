// Fuzzes what RTPReceiver does with packets after RTP::parsePacket: sequence
// numbers, timestamps, senders, arrival times and the playout buffer (#490).
//
// The input is a stream format and then a series of steps. A step is a packet
// from one of three senders, or something that happens around the packets: the
// device's timeline restarts, PTP locks, the IO thread reads, a sender moves
// its timestamps. Each sender sends one good packet per packet time unless the
// step says what to change, so a zero byte is a good packet from sender 0.
//
// Every packet must be counted once, and only an accepted one may be written,
// whole, inside the playable window and on the stream's own channels. Whatever
// came before, a sender that then sends steadily on its own must be heard, and
// bad packets and other senders' must not cost it one, also when they go on.
//
// Time comes from the input. There is no socket and no thread: the parts of
// the receiver that need them are replaced at the end of this file.

#include "../../NetworkEngine/RTP/RTPReceiver.h"
#include "../RTPReceiverTestAccess.h"
#include "FuzzCheck.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace AES67;

namespace {

constexpr int64_t kLinkOffset = 384;
constexpr uint8_t kPayloadType = 97;
constexpr uint64_t kStartHost = 1000000;
constexpr uint64_t kTicksPerSample = 16384;  // a power of two, so arrival positions are exact
constexpr int64_t kStartPosition = 1000000;
constexpr int kMaxPackets = 1000;    // from the input, so that every run is short
constexpr float kUntouched = 2.0f;   // no PCM sample decodes to this

// A device that isn't the stream's sender sends a packet now and then while the
// receiver decides to follow a new sender. That must not make it take longer (#552)
constexpr bool kStraysBeforeFollowed = true;
constexpr int kStrayEvery = 8;  // packets of the sender to follow

int64_t nowNs = 1;  // the receiver's clock

/// Reads the input, then zeros.
class Input {
public:
    Input(const uint8_t* data, size_t size) : data_(data), size_(size) {}
    bool done() const { return at_ >= size_; }
    uint8_t u8() { return done() ? uint8_t{0} : data_[at_++]; }
    int8_t i8() { return static_cast<int8_t>(u8()); }
    uint16_t u16() {
        const uint32_t high = u8();
        return static_cast<uint16_t>(high << 8 | u8());
    }
    int16_t i16() { return static_cast<int16_t>(u16()); }
    uint32_t u32() {
        const uint32_t high = u16();
        return high << 16 | u16();
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t at_{0};
};

struct PacketTime {
    uint32_t sampleRate;
    double ms;
    size_t fewestFrames;  // that a packet may hold
    size_t mostFrames;
    size_t alsoFrames{0};  // one more count it may hold, or 0

    bool takes(size_t frames) const {
        return (frames >= fewestFrames && frames <= mostFrames) || (alsoFrames != 0 && frames == alsoFrames);
    }
};
constexpr std::array<PacketTime, 8> kPacketTimes{{
    {48000, 1.0, 48, 48},
    {48000, 0.125, 6, 6},
    {48000, 0.25, 12, 12},
    {48000, 0.333, 16, 16},
    {44100, 1.0, 44, 45, 48},  // AES67's "1 ms" is 48 frames here too (#509)
    {96000, 1.0, 96, 96},
    {48000, 4.0, 192, 192},
    {96000, 4.0, 384, 384},
}};

// Mostly narrow streams: the receiver clears a playout buffer of 16384 frames
// at every start, which for a wide one takes most of the run
constexpr std::array<size_t, 16> kChannelCounts{1, 2, 3, 4, 5, 6, 7, 8, 1, 1, 2, 2, 10, 12, 16, 64};

struct Format {
    PacketTime time;
    size_t bytesPerSample;
    size_t channels;
    size_t deviceChannel;
    uint32_t mediaClockOffset;
    bool startsOnPtp;

    static Format from(Input& input) {
        const uint8_t kind = input.u8();
        Format format{};
        format.time = kPacketTimes[kind & 7];
        format.bytesPerSample = (kind & 8) != 0 ? 2 : 3;
        format.startsOnPtp = (kind & 16) != 0;
        const size_t fits = kMaxReceivePayloadBytes / (format.time.mostFrames * format.bytesPerSample);
        format.channels = std::min(kChannelCounts[input.u8() & 15], fits);
        format.deviceChannel = input.u8() % (DeviceConfig::kMaxChannels - format.channels + 1);
        format.mediaClockOffset = input.u8() * 1000u;
        return format;
    }

    size_t frameBytes() const { return bytesPerSample * channels; }

    SDPSession sdp() const {
        SDPSession sdp;
        sdp.sessionName = "Fuzz";
        sdp.connectionAddress = "239.69.96.1";
        sdp.encoding = bytesPerSample == 2 ? "L16" : "L24";
        sdp.payloadType = kPayloadType;
        sdp.numChannels = static_cast<uint16_t>(channels);
        sdp.sampleRate = time.sampleRate;
        sdp.ptime = time.ms;
        sdp.framecount = static_cast<uint32_t>(time.fewestFrames);
        sdp.mediaClockType = "direct=" + std::to_string(mediaClockOffset);
        return sdp;
    }

    ChannelMapping mapping() const {
        ChannelMapping mapping;
        mapping.streamName = "Fuzz";
        mapping.streamChannelCount = static_cast<uint16_t>(channels);
        mapping.deviceChannelStart = static_cast<uint16_t>(deviceChannel);
        mapping.deviceChannelCount = static_cast<uint16_t>(channels);
        return mapping;
    }
};

struct Sender {
    uint32_t ssrc;
    uint16_t sequence;   // of its packet at packet time 0
    uint32_t timestamp;  // the same
    int64_t lastSlot{-1};
};

/// How one packet differs from the good one its sender would send.
struct Change {
    int16_t sequence{0};
    uint32_t timestamp{0};
    int64_t delay{0};             // of its arrival, in samples
    std::optional<size_t> bytes;  // of audio
    bool marker{false};
    uint8_t version{2};
    uint8_t payloadType{kPayloadType};
    uint32_t address{1};
};

enum class Outcome { Malformed, StepDropped, Foreign, NoTimeline, Late, Early, Accepted };

struct Judged {
    Outcome outcome;
    int64_t position{0};  // Accepted only
};

/// Byte `index` of packet `id`'s audio.
uint8_t audioByte(uint32_t id, size_t index) {
    return static_cast<uint8_t>(((id << 16 ^ static_cast<uint32_t>(index)) * 2654435761u) >> 24);
}

class Bench {
public:
    explicit Bench(const Format& format)
        : format_(format),
          frames_(static_cast<int64_t>(format.time.fewestFrames)),
          receiver_(format.sdp(), format.mapping(), RxContext{clock_, networkTime_, routing_, linkOffset_}) {
        nowNs = 1;
        RTPReceiverTestAccess::setClock(receiver_, [] { return nowNs; });
        beginRestart(format.startsOnPtp, 0, kStartPosition);
        finishRestart();
        FUZZ_CHECK(RTPReceiverTestAccess::prepare(receiver_), "the receiver isn't ready for packets");
        size_t capacity = 0;
        routing_.read([&](const RxRouting::Route& route) { capacity = route.buffer->capacity(); });
        FUZZ_CHECK(capacity > 0, "no route to the playout buffer");
        written_.resize(capacity);
    }
    ~Bench() { RTPReceiverTestAccess::finish(receiver_); }
    Bench(const Bench&) = delete;
    Bench& operator=(const Bench&) = delete;

    void run(Input& input) {
        while (!input.done() && packets_ < kMaxPackets) {
            const uint8_t step = input.u8();
            const int sender = step & 3;
            if (sender < 3) {
                send(sender, readChange(input, step >> 2));
            } else {
                around(input, step >> 2 & 7);
            }
        }
        checkRecovery();
    }

private:
    struct Written {
        int64_t position{INT64_MIN};
        uint32_t packet{0};
        uint32_t frame{0};
    };

    static Change readChange(Input& input, int what) {
        Change change;
        if ((what & 1) != 0) change.sequence = input.i16();
        if ((what & 2) != 0) change.timestamp = input.u32();
        if ((what & 4) != 0) change.delay = input.i8() * 8;
        if ((what & 8) != 0) change.bytes = input.u16() % 1600;
        if ((what & 16) != 0) {
            const uint8_t header = input.u8();
            change.marker = (header & 1) != 0;
            change.version ^= header >> 1 & 3;
            change.payloadType ^= header >> 3 & 15;
        }
        if ((what & 32) != 0) change.address = input.u8();
        return change;
    }

    void around(Input& input, int what) {
        ++packets_;  // counted as one, so that these are limited too
        switch (what) {
            case 0: {  // the device's timeline restarts, or is left part-way through it
                const uint8_t how = input.u8();
                const int64_t offBy = input.i8() * 64;
                const int64_t jump = input.i16() * 64;
                finishRestart();
                beginRestart((how & 1) != 0, offBy, positionAt(now()) + jump);
                if ((how & 2) == 0) finishRestart();
                break;
            }
            case 1:
                finishRestart();
                break;
            case 2: {  // PTP locks, or its offset moves
                const int64_t offBy = input.i8() * 64;
                if (!pending_) networkTime_.fix(ptpOffset(origin_, offBy), clock_.snapshot().generation);
                onPtp_ = false;
                break;
            }
            case 3:
                play(positionAt(now()) - kLinkOffset + input.i8() * 8, 128);
                break;
            case 4:  // nobody sends for a while
                slot_ += input.u8();
                break;
            case 5: {  // a sender moves its timestamps and sequence numbers for good
                Sender& sender = senders_[input.u8() % senders_.size()];
                sender.sequence = static_cast<uint16_t>(sender.sequence + input.u16());
                sender.timestamp += input.u32();
                break;
            }
            default: {  // a sender sends steadily
                const int sender = input.u8() % static_cast<int>(senders_.size());
                for (int left = input.u8() % 128; left > 0 && packets_ < kMaxPackets; --left) send(sender, {});
                break;
            }
        }
    }

    // The device's time in samples, which no restart changes

    int64_t dueAt(int64_t slot) const { return (slot + 1) * frames_; }
    int64_t now() const { return std::max(lastArrival_, dueAt(slot_)); }
    static uint64_t hostAt(int64_t time) { return kStartHost + static_cast<uint64_t>(time) * kTicksPerSample; }

    // Local media position: origin_ is where time 0 is on the clock's timeline
    int64_t positionAt(int64_t time) const { return origin_ + time; }

    /// PTP's offset with which sender 0's packets end as they arrive, or `offBy` samples away.
    int64_t ptpOffset(int64_t origin, int64_t offBy) const {
        return origin - static_cast<int64_t>(senders_[0].timestamp - format_.mediaClockOffset) + offBy;
    }

    /// As the device does: the mapping for the new timeline first, then the clock.
    void beginRestart(bool ptp, int64_t offBy, int64_t position) {
        const int64_t time = now();
        pending_ = Pending{time, position, clock_.nextGeneration()};
        onPtp_ = ptp;
        if (ptp) {
            fixedOffset_ = ptpOffset(position - time, offBy);
            networkTime_.fix(fixedOffset_, pending_->generation);
        } else {
            networkTime_.reset(pending_->generation);
        }
    }

    void finishRestart() {
        if (!pending_) return;
        clock_.reset(hostAt(pending_->time), pending_->position, 1.0 / static_cast<double>(kTicksPerSample), 0.0,
                     pending_->generation);
        origin_ = pending_->position - pending_->time;
        pending_.reset();
    }

    /// The sender's next packet: a new packet time starts if it has already sent in this one.
    Judged send(int index, const Change& change) {
        Sender& sender = senders_[static_cast<size_t>(index)];
        if (sender.lastSlot == slot_) ++slot_;
        sender.lastSlot = slot_;
        return deliver(sender, slot_, change);
    }

    Judged deliver(const Sender& sender, int64_t slot, const Change& change) {
        const auto id = static_cast<uint32_t>(++packets_);
        // On the heap at its exact size, so that ASan sees a read past it
        std::vector<uint8_t> audio(change.bytes.value_or(format_.time.fewestFrames * format_.frameBytes()));
        for (size_t i = 0; i < audio.size(); ++i) audio[i] = audioByte(id, i);

        RTP::RTPPacket packet;
        packet.header.version = change.version & 3;
        packet.header.payloadType = change.payloadType & 127;
        packet.header.marker = change.marker ? 1 : 0;
        packet.header.sequenceNumber = static_cast<uint16_t>(sender.sequence + slot + change.sequence);
        packet.header.timestamp = sender.timestamp + static_cast<uint32_t>(slot * frames_) + change.timestamp;
        packet.header.ssrc = sender.ssrc;
        packet.source.s_addr = change.address;
        packet.payload = audio.data();
        packet.payloadSize = audio.size();

        lastArrival_ = std::max(lastArrival_, dueAt(slot) + change.delay);
        nowNs = static_cast<int64_t>(hostAt(lastArrival_));
        const StatisticsSnapshot before = receiver_.getStatistics();
        const RTPReceiver::PlacementStatistics placedBefore = receiver_.getPlacementStatistics();
        const auto heardBefore = receiver_.getReception();
        RTPReceiverTestAccess::deliver(receiver_, packet, hostAt(lastArrival_));
        checkReception(packet, before, heardBefore);
        return judge(packet, id, before, placedBefore);
    }

    /// Checks what an RTCP report would say against the packet and the loss counted for it.
    void checkReception(const RTP::RTPPacket& packet, const StatisticsSnapshot& before,
                        const std::optional<RtpReception>& heardBefore) {
        const StatisticsSnapshot after = receiver_.getStatistics();
        const auto heard = receiver_.getReception();
        if (!heard) {
            FUZZ_CHECK(!heardBefore && after.packetsReceived == 0, "no reception for a stream that is received");
            return;
        }
        const RtpReception was = heardBefore.value_or(RtpReception{});
        const uint16_t sequence = packet.header.sequenceNumber;
        const uint64_t lost = after.packetsLost - before.packetsLost;
        const bool inOrder = after.outOfOrderPackets == before.outOfOrderPackets;
        FUZZ_CHECK(heard->jitter <= format_.time.sampleRate, "jitter of more than a second");
        if (heard->restarts != was.restarts) {
            FUZZ_CHECK(heard->restarts == was.restarts + 1 && heard->received == 1 &&
                           heard->ssrc == packet.header.ssrc && heard->address == packet.source.s_addr &&
                           heard->firstSequence == sequence && heard->highestSequence == sequence,
                       "the reception didn't start over at the packet");
            FUZZ_CHECK(lost == 0 && inOrder, "the packet a count starts at was lost or out of order");
        } else if (heard->received == was.received) {
            FUZZ_CHECK(heard->highestSequence == was.highestSequence && lost == 0 && inOrder,
                       "a packet outside the reception changed it");
        } else {
            FUZZ_CHECK(heard->received == was.received + 1 && heard->ssrc == packet.header.ssrc,
                       "the reception counts another sender's packet");
            FUZZ_CHECK(heard->highestSequence == was.highestSequence + (inOrder ? lost + 1 : 0),
                       "the highest sequence number and the loss don't agree");
            FUZZ_CHECK(!inOrder || static_cast<uint16_t>(heard->highestSequence) == sequence,
                       "a packet in order is not the highest");
        }
    }

    /// Checks what the receiver counted for the packet and where it says it put it.
    Judged judge(const RTP::RTPPacket& packet, uint32_t id, const StatisticsSnapshot& before,
                 const RTPReceiver::PlacementStatistics& placedBefore) {
        const StatisticsSnapshot after = receiver_.getStatistics();
        const RTPReceiver::PlacementStatistics placed = receiver_.getPlacementStatistics();
        const uint64_t malformed = after.malformedPackets - before.malformedPackets;
        const uint64_t received = after.packetsReceived - before.packetsReceived;
        const uint64_t foreign = placed.foreignDrops - placedBefore.foreignDrops;
        const uint64_t stepDrops = placed.timestampStepDrops - placedBefore.timestampStepDrops;
        const uint64_t late = placed.lateDrops - placedBefore.lateDrops;
        const uint64_t early = placed.earlyDrops - placedBefore.earlyDrops;
        const uint64_t missed = placed.missedPlayout - placedBefore.missedPlayout;
        const uint64_t reanchors = placed.reanchors - placedBefore.reanchors;
        const uint64_t outOfOrder = after.outOfOrderPackets - before.outOfOrderPackets;
        const auto lost = static_cast<int64_t>(after.packetsLost - before.packetsLost);

        const size_t frames = packet.payloadSize / format_.frameBytes();
        const bool usable = packet.header.version == 2 && packet.header.payloadType == kPayloadType &&
                            packet.payloadSize % format_.frameBytes() == 0 && format_.time.takes(frames) &&
                            packet.payloadSize <= kMaxReceivePayloadBytes;

        // Another sender's packet is in no count while there is no timeline to place it on
        const uint64_t counted = malformed + received + foreign;
        FUZZ_CHECK(counted == 1 || (pending_ && counted == 0), "a packet was not counted exactly once");
        FUZZ_CHECK(stepDrops <= 1 && malformed == (usable ? stepDrops : 1), "the wrong packets count as malformed");
        FUZZ_CHECK(usable || stepDrops == 0, "an unusable packet's timestamp was judged");
        FUZZ_CHECK(after.bytesReceived - before.bytesReceived == received * packet.payloadSize,
                   "the bytes received don't add up");
        FUZZ_CHECK(outOfOrder <= 1 && lost >= -1 && lost < 3000, "one packet changed the loss by too much");
        FUZZ_CHECK(lost >= 0 || outOfOrder == 1, "a packet in order was taken off the loss");
        // A timestamp step from the stream's own sender is refused, but not lost
        FUZZ_CHECK(received == 1 || stepDrops == 1 || (lost == 0 && outOfOrder == 0),
                   "a packet that isn't the stream's changed its loss");
        FUZZ_CHECK(late + early + missed <= 1 && reanchors <= 1, "a packet had more than one outcome");
        const bool judgedInTime = received == 1 && !pending_;
        FUZZ_CHECK(judgedInTime || late + early + missed + reanchors == 0, "a packet with no place was placed");
        FUZZ_CHECK(received == 0 || receiver_.isConnected(), "a received packet left the stream disconnected");

        const TimingRange range = receiver_.takeMargins();
        FUZZ_CHECK(range.empty() != judgedInTime, "the margins are not those of the stream's packets");
        if (reanchors > 0) onPtp_ = false;
        if (malformed == 1) return {usable ? Outcome::StepDropped : Outcome::Malformed};
        if (!judgedInTime) return {pending_ ? Outcome::NoTimeline : Outcome::Foreign};

        // How far the packet's end is ahead of the read point as it arrives
        const auto margin =
            static_cast<int64_t>(std::llround(static_cast<double>(range.smallest) * format_.time.sampleRate / 1000.0));
        if (late == 1) {
            FUZZ_CHECK(margin <= 0 && reanchors == 0, "a packet in time was dropped as late");
            return {Outcome::Late};
        }
        if (early == 1) {
            FUZZ_CHECK(margin > 2 * kLinkOffset && reanchors == 0, "a playable packet was dropped as early");
            return {Outcome::Early};
        }
        FUZZ_CHECK(margin > 0 && margin <= 2 * kLinkOffset, "a packet outside the playable window was accepted");
        const int64_t position = positionAt(lastArrival_) - kLinkOffset + margin - static_cast<int64_t>(frames);
        FUZZ_CHECK(!onPtp_ || static_cast<uint32_t>(position - fixedOffset_) ==
                                  packet.header.timestamp - format_.mediaClockOffset,
                   "under PTP a packet is not where its timestamp says");
        FUZZ_CHECK(missed == (position < readEnd_ ? 1u : 0u), "missed playout was miscounted");
        for (size_t f = 0; f < frames; ++f) {
            const int64_t at = position + static_cast<int64_t>(f);
            slotOf(at) = {at, id, static_cast<uint32_t>(f)};
        }
        return {Outcome::Accepted, position};
    }

    Written& slotOf(int64_t position) { return written_[static_cast<uint64_t>(position) % written_.size()]; }

    float expectedSample(const Written& from, size_t channel) const {
        const size_t at = (from.frame * format_.channels + channel) * format_.bytesPerSample;
        int32_t value = 0;
        for (size_t i = 0; i < format_.bytesPerSample; ++i) value = value * 256 + audioByte(from.packet, at + i);
        const int32_t fullScale = format_.bytesPerSample == 2 ? 32768 : 8388608;
        if (value >= fullScale) value -= 2 * fullScale;
        return static_cast<float>(value) / static_cast<float>(fullScale);
    }

    /// Reads as the IO thread does. Each frame must hold the last packet
    /// accepted for it, or silence, and no other device channel may change.
    void play(int64_t position, size_t frames) {
        constexpr size_t kDeviceChannels = RxRouting::kDeviceChannels;
        device_.assign(frames * kDeviceChannels, kUntouched);
        size_t valid = 0;
        routing_.read([&](const RxRouting::Route& route) {
            valid += route.buffer->read(position, frames, device_.data(), kDeviceChannels, route.deviceChannelStart);
        });
        readEnd_ = std::max(readEnd_, position + static_cast<int64_t>(frames));

        size_t expectedValid = 0;
        for (size_t f = 0; f < frames; ++f) {
            const int64_t at = position + static_cast<int64_t>(f);
            const Written& from = slotOf(at);
            const bool isWritten = from.position == at;
            if (isWritten) ++expectedValid;
            for (size_t c = 0; c < kDeviceChannels; ++c) {
                const float sample = device_[f * kDeviceChannels + c];
                if (c < format_.deviceChannel || c >= format_.deviceChannel + format_.channels) {
                    FUZZ_CHECK(sample == kUntouched, "audio on a channel that isn't the stream's");
                } else {
                    const float expected = isWritten ? expectedSample(from, c - format_.deviceChannel) : 0.0f;
                    FUZZ_CHECK(sample == expected, "a channel doesn't play what was sent for it");
                }
            }
        }
        FUZZ_CHECK(valid == expectedValid, "the wrong number of frames was written");
    }

    /// {packets lost, packets out of order}
    std::pair<uint64_t, uint64_t> sequenceCounts() const {
        const StatisticsSnapshot stats = receiver_.getStatistics();
        return {stats.packetsLost, stats.outOfOrderPackets};
    }

    /// Sender 0 sends steadily and alone: it must be heard, and stay so.
    void checkRecovery() {
        finishRestart();
        slot_ = std::max(slot_ + 1, (lastArrival_ + frames_ - 1) / frames_);

        // A sender takes over, or moves its timeline, after a run of 50 ms and
        // at least 4 packets. It may need both, one after the other, and as
        // many packets as a copy can be old to pass a timestamp it sent before.
        // A sequence number up to 100 ahead of the others makes the packets
        // after it out of order until they pass it; from further ahead,
        // counting starts over.
        const auto copyReachPackets =
            std::max(int{RtpPlacement::kRunReachPackets},
                     static_cast<int>(std::ceil(RtpPlacement::kCopyReachSeconds * format_.time.sampleRate /
                                                static_cast<double>(frames_))));
        // Enough in a row for the sender to be confirmed as the stream's:
        // those, a run, and a few to spare. Its packets play before that, but
        // until then another sender may take its place (#645)
        const int enoughInARow = copyReachPackets + RtpPlacement::kSourceSwitchPackets + 4;
        constexpr int kMostBehind = 100;
        const auto runPackets =
            static_cast<int>(std::max<int64_t>(4, format_.time.sampleRate / 20 / format_.time.fewestFrames + 1));
        const int most = 3 * runPackets + kMostBehind + copyReachPackets + enoughInARow + 24;
        int inARow = 0;
        for (int sent = 0; inARow < enoughInARow; ++sent) {
            FUZZ_CHECK(sent < most, "a steady sender is not heard, or not in order");
            // The same packet each time, so it never makes a run of its own
            if (kStraysBeforeFollowed && sent % kStrayEvery == 0) deliver(stray_, 0, {});
            const auto before = sequenceCounts();
            const bool accepted = send(0, {}).outcome == Outcome::Accepted;
            inARow = accepted && sequenceCounts() == before ? inARow + 1 : 0;
        }

        // Unusable packets in the next one's place, and other senders'
        ++slot_;
        const size_t goodBytes = format_.time.fewestFrames * format_.frameBytes();
        std::array<Change, 5> unusable;
        unusable[0].version = 1;
        unusable[1].payloadType = kPayloadType + 1;
        unusable[2].bytes = goodBytes - 1;
        unusable[3].bytes = 0;
        unusable[4].bytes = goodBytes - format_.frameBytes();
        for (const Change& change : unusable) {
            FUZZ_CHECK(deliver(senders_[0], slot_, change).outcome == Outcome::Malformed, "an unusable packet was used");
        }
        for (size_t other = 1; other < senders_.size(); ++other) {
            const Outcome outcome = deliver(senders_[other], slot_, {}).outcome;
            FUZZ_CHECK(outcome == Outcome::Foreign || outcome == Outcome::StepDropped,
                       "one packet from another sender was taken as the stream's");
        }

        const auto before = sequenceCounts();
        const Judged good = deliver(senders_[0], slot_, {});
        FUZZ_CHECK(good.outcome == Outcome::Accepted, "bad packets cost the sender its next one");
        FUZZ_CHECK(sequenceCounts() == before, "bad packets were counted in the sender's sequence");
        play(good.position - frames_ - 1, static_cast<size_t>(2 * frames_ + 2));

        // One other sender, by turns, goes on for longer than it takes to
        // replace a sender that is silent
        const Sender& other = senders_[slot_ % 2 == 0 ? 1 : 2];
        for (int sent = 0; sent < runPackets + enoughInARow; ++sent) {
            ++slot_;
            const Outcome outcome = deliver(other, slot_, {}).outcome;
            FUZZ_CHECK(outcome == Outcome::Foreign || outcome == Outcome::StepDropped,
                       "another sender took over from one that still sends");
            const auto counts = sequenceCounts();
            FUZZ_CHECK(deliver(senders_[0], slot_, {}).outcome == Outcome::Accepted,
                       "another sender cost the stream's a packet");
            FUZZ_CHECK(sequenceCounts() == counts, "another sender changed the stream's sequence");
        }

        nowNs += 1000000000;
        FUZZ_CHECK(!receiver_.isConnected(), "still connected a second after the last packet");
    }

    const Format format_;
    const int64_t frames_;  // in a good packet, which is also the packet time
    // Senders 0 and 1 share a timeline, as two on one PTP grandmaster do.
    // Sender 0's sequence numbers and timestamps wrap soon
    std::array<Sender, 3> senders_{{{0x12345678, 65500, 0xFFFFF000}, {0, 100, 0xFFFFF000}, {0x0BAD0001, 0, 5000000}}};
    const Sender stray_{0x0BAD0002, 7, 123456};

    // What the device provides
    MediaClock clock_;
    NetworkTimeMapping networkTime_;
    RxRouting routing_;
    const std::atomic<int64_t> linkOffset_{kLinkOffset};
    RTPReceiver receiver_;

    /// A restart whose mapping is written and whose clock is not
    struct Pending {
        int64_t time;
        int64_t position;
        uint32_t generation;
    };
    std::optional<Pending> pending_;
    int64_t origin_{0};
    // Packets go where PTP's offset says: the timeline began on PTP and no
    // packet has moved the stream off it
    bool onPtp_{false};
    int64_t fixedOffset_{0};

    int packets_{0};
    int64_t slot_{0};         // the packet time
    int64_t lastArrival_{0};  // packets arrive in the order they are delivered
    int64_t readEnd_{INT64_MIN};
    std::vector<Written> written_;  // what each slot of the playout buffer should hold
    std::vector<float> device_;
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    Input input(data, size);
    Bench bench(Format::from(input));
    bench.run(input);
    return 0;
}

// What start() and the receive thread use, neither of which runs here. The
// real ones need macOS socket options and threads.
namespace AES67 {

namespace RTP {
RTPSocket::RTPSocket() : sockfd_(-1), multicastAddr_{}, isReceiver_(false) {}
RTPSocket::~RTPSocket() = default;
bool RTPSocket::openReceiver(const char*, uint16_t, unsigned, in_addr, int) { return false; }
ssize_t RTPSocket::receive(RTPPacket&, uint8_t*, size_t, uint64_t*) { return -1; }
void RTPSocket::close() {}
} // namespace RTP

bool NetworkInterfaceDetection::socketInterfaceIndex(const std::string&, const std::string&, unsigned&, std::string&,
                                                     std::string*) {
    return false;
}
std::optional<bool> NetworkInterfaceDetection::hasAddress(const std::string&) { return std::nullopt; }

bool AudioThreadPriority::configureForRealTime(std::chrono::nanoseconds) { return false; }

} // namespace AES67
