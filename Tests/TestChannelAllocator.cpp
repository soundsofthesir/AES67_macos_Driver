/// @file TestChannelAllocator.cpp
/// @brief Which channels running and saved streams hold, and how a move is undone (#141).

#include "../NetworkEngine/ChannelAllocator.h"
#include "TestReport.h"
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace AES67;

namespace {

using Direction = ChannelAllocator::Direction;
using MoveResult = ChannelAllocator::MoveResult;

void check(bool holds, const std::string& description) {
    if (!holds) TestReport::problem(description);
}

void checkText(const std::string& actual, const std::string& expected) {
    if (actual != expected) TestReport::problem("expected \"" + expected + "\", got \"" + actual + "\"");
}

ChannelMapping makeMapping(const std::string& name, uint16_t start, uint16_t count) {
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = name;
    mapping.streamChannelCount = count;
    mapping.deviceChannelStart = start;
    mapping.deviceChannelCount = count;
    return mapping;
}

KeptStream readable(const ChannelMapping& mapping, const std::string& direction = "recvonly") {
    PersistedStreamConfig config;
    config.sdp.sessionName = mapping.streamName;
    config.sdp.numChannels = mapping.streamChannelCount;
    config.sdp.direction = direction;
    config.mapping = mapping;
    config.enabled = false;
    KeptStream kept;
    kept.entry.config = std::move(config);
    return kept;
}

/// An entry that couldn't be read as a whole. `direction` "" leaves it out.
KeptStream unreadable(const std::string& id, uint64_t start, uint64_t count, const std::string& direction = "") {
    JsonValue sdp = JsonValue::object();
    sdp.add("sessionName", JsonValue::string("Unreadable"));
    if (!direction.empty()) sdp.add("direction", JsonValue::string(direction));
    JsonValue mapping = JsonValue::object();
    mapping.add("streamID", JsonValue::string(id));
    mapping.add("deviceChannelStart", JsonValue::number(start));
    mapping.add("deviceChannelCount", JsonValue::number(count));
    KeptStream kept;
    kept.entry.raw = JsonValue::object();
    kept.entry.raw.add("sdp", std::move(sdp));
    kept.entry.raw.add("mapping", std::move(mapping));
    return kept;
}

/// The first channel `id` holds, nullopt if it holds none.
std::optional<uint16_t> startOf(const ChannelAllocator& channels, Direction direction, const StreamID& id) {
    for (const auto& mapping : channels.getAllMappings(direction)) {
        if (mapping.streamID == id) return mapping.deviceChannelStart;
    }
    return std::nullopt;
}

void testDirectionsAreSeparate() {
    std::cout << "Inputs and outputs are separate sets of channels" << std::endl;
    ChannelAllocator channels;
    check(channels.addMapping(Direction::Receive, makeMapping("In", 0, 8)), "a receive stream takes inputs 1-8");
    check(channels.addMapping(Direction::Transmit, makeMapping("Out", 0, 2)), "a send stream takes outputs 1-2");
    check(channels.getAvailableChannelCount(Direction::Receive) == 120, "120 inputs are left");
    check(channels.getAvailableChannelCount(Direction::Transmit) == 126, "126 outputs are left");

    SDPSession sdp;
    sdp.numChannels = 2;
    const auto input = channels.createDefaultMapping(Direction::Receive, sdp);
    const auto output = channels.createDefaultMapping(Direction::Transmit, sdp);
    check(input && input->deviceChannelStart == 8, "the first free input is 9");
    check(output && output->deviceChannelStart == 2, "the first free output is 3");
    check(channels.getAvailableChannelCount(Direction::Receive) == 120, "a default mapping reserves nothing");

    for (const char* direction : {"sendonly", "sendrecv"}) {
        sdp.direction = direction;
        check(ChannelAllocator::directionOf(sdp) == Direction::Transmit, std::string(direction) + " uses outputs");
    }
    for (const char* direction : {"recvonly", "inactive"}) {
        sdp.direction = direction;
        check(ChannelAllocator::directionOf(sdp) == Direction::Receive, std::string(direction) + " uses inputs");
    }
}

void testRefusals() {
    std::cout << "A refusal says why" << std::endl;
    ChannelAllocator channels;
    std::string error;
    check(!channels.validateChannelAvailability(0, Direction::Receive, &error), "no channels are refused");
    checkText(error, "Invalid channel count: 0 (must be 1-128)");
    check(!channels.validateChannelAvailability(129, Direction::Receive, &error), "129 channels are refused");
    checkText(error, "Invalid channel count: 129 (must be 1-128)");

    check(channels.addMapping(Direction::Receive, makeMapping("Big", 0, 125)), "Big takes inputs 1-125");
    check(!channels.validateChannelAvailability(4, Direction::Receive, &error), "4 of 3 free inputs are refused");
    checkText(error, "Insufficient channels: need 4, have 3");
    check(!channels.validateChannelAvailability(4, Direction::Receive, nullptr), "also when nobody asks why");
    check(channels.validateChannelAvailability(3, Direction::Receive, &error), "3 fit");
    check(channels.validateChannelAvailability(128, Direction::Transmit, &error), "and all outputs are free");

    const ChannelMapping overlap = makeMapping("New", 123, 4);
    check(!channels.addMapping(Direction::Receive, overlap), "taken inputs are refused");
    checkText(channels.mappingProblem(Direction::Receive, overlap),
              "'Big' was using its input channels 124-125 when it was loaded");
    checkText(channels.mappingProblem(Direction::Receive, makeMapping("New", 124, 4)),
              "'Big' was using its input channel 125 when it was loaded");
    checkText(channels.mappingProblem(Direction::Transmit, overlap), "Its output channels 124-127 could not be reserved");
    checkText(channels.mappingProblem(Direction::Receive, makeMapping("New", 126, 4)),
              "Device channel range exceeds maximum (128 channels)");
}

void testSavedStreamsHoldFreeChannels() {
    std::cout << "Saved streams hold the channels nobody else has, in file order" << std::endl;
    ChannelAllocator channels;
    const ChannelMapping running = makeMapping("Running", 0, 2);
    check(channels.addMapping(Direction::Receive, running), "Running takes inputs 1-2");

    const StreamID unreadableID = StreamID::generate();
    enum { Clash, First, Second, Output, Partly, PartlyOutput, Entries };
    std::vector<KeptStream> kept(Entries);
    kept[Clash] = readable(makeMapping("Clash", 1, 2));
    kept[First] = readable(makeMapping("First", 4, 2));
    kept[Second] = readable(makeMapping("Second", 5, 2));
    kept[Output] = readable(makeMapping("Output", 0, 2), "sendonly");
    kept[Partly] = unreadable(unreadableID.toString(), 10, 2);
    kept[PartlyOutput] = unreadable(StreamID::generate().toString(), 10, 2, "sendonly");
    channels.reserveKeptChannels(kept);
    check(!kept[Clash].channelsReserved, "a running stream keeps its channels");
    check(kept[First].channelsReserved && !kept[Second].channelsReserved, "the earlier of two saved streams wins");
    check(kept[Output].channelsReserved, "a saved send stream holds outputs");
    check(kept[Partly].channelsReserved && startOf(channels, Direction::Receive, unreadableID) == 10,
          "an unreadable entry holds the channels that can be read");
    check(kept[PartlyOutput].channelsReserved, "and outputs if it says it sends");
    check(channels.getAvailableChannelCount(Direction::Receive) == 122, "6 inputs are held");
    check(channels.getAvailableChannelCount(Direction::Transmit) == 124, "4 outputs are held");

    channels.reserveKeptChannels(kept);
    check(kept[First].channelsReserved && channels.getAvailableChannelCount(Direction::Receive) == 122,
          "a second call changes nothing");

    channels.releaseKeptChannels(kept[Clash]);
    check(startOf(channels, Direction::Receive, running.streamID) == 0, "releasing an entry that holds none frees none");

    channels.releaseKeptChannels(kept[First]);
    check(!kept[First].channelsReserved, "a released entry holds none");
    kept.erase(kept.begin() + First);
    check(channels.removeMapping(Direction::Receive, running.streamID), "Running goes");
    channels.reserveKeptChannels(kept);
    check(kept[Clash].channelsReserved, "a saved stream takes what a running one left");
    check(kept[First].channelsReserved && kept[First].entry.config->sdp.sessionName == "Second",
          "and what a removed saved one left");
}

void testLentChannelsComeBack() {
    std::cout << "A saved stream lends its channels to the one that replaces it" << std::endl;
    ChannelAllocator channels;
    std::vector<KeptStream> kept{readable(makeMapping("Saved", 0, 2))};
    channels.reserveKeptChannels(kept);
    const ChannelMapping added = makeMapping("Added", 0, 2);
    check(!channels.addMapping(Direction::Receive, added), "nobody else gets them");
    channels.releaseKeptChannels(kept[0]);
    check(channels.addMapping(Direction::Receive, added), "until they are lent");

    // The new stream doesn't start
    check(channels.removeMapping(Direction::Receive, added.streamID), "it gives them back");
    channels.reserveKeptChannels(kept);
    check(kept[0].channelsReserved && !channels.addMapping(Direction::Receive, added), "and the saved one holds them");
}

void testEntriesThatHoldNothing() {
    std::cout << "Entries without a usable ID or range hold nothing" << std::endl;
    ChannelAllocator channels;
    const ChannelMapping running = makeMapping("Running", 0, 2);
    check(channels.addMapping(Direction::Receive, running), "Running takes inputs 1-2");

    ChannelMapping sameID = makeMapping("SameID", 20, 2);
    sameID.streamID = running.streamID;
    ChannelMapping firstCopy = makeMapping("FirstCopy", 30, 2);
    ChannelMapping secondCopy = makeMapping("SecondCopy", 40, 2);
    secondCopy.streamID = firstCopy.streamID;
    ChannelMapping noID = makeMapping("NoID", 50, 2);
    noID.streamID = StreamID::null();
    std::vector<KeptStream> kept{readable(sameID),
                                 readable(secondCopy),
                                 readable(noID),
                                 readable(makeMapping("PastTheEnd", 127, 2)),
                                 unreadable("", 60, 2),
                                 unreadable(StreamID::generate().toString(), 65596, 2),  // 60 in 16 bits, which is free
                                 unreadable(StreamID::generate().toString(), 60, 0),
                                 KeptStream{}};
    channels.reserveKeptChannels(kept);
    check(kept[1].channelsReserved, "an entry with an ID of its own holds its channels");
    for (size_t i = 0; i < kept.size(); ++i) {
        if (i != 1) check(!kept[i].channelsReserved, "entry " + std::to_string(i) + " holds none");
    }
    check(startOf(channels, Direction::Receive, running.streamID) == 0, "Running keeps its own channels");
    check(channels.getAvailableChannelCount(Direction::Receive) == 124, "nothing else is held");

    kept.push_back(readable(firstCopy));
    channels.reserveKeptChannels(kept);
    check(!kept.back().channelsReserved, "a later entry with the same ID holds none");
    channels.releaseKeptChannels(kept.back());
    channels.releaseKeptChannels(kept[0]);
    check(startOf(channels, Direction::Receive, firstCopy.streamID) == 40 &&
              startOf(channels, Direction::Receive, running.streamID) == 0,
          "and releasing it leaves the holder's channels alone");
}

void testSavedMappingCoversTheWholeStream() {
    std::cout << "A saved stream holds as many channels as it has, whatever its mapping says" << std::endl;
    KeptStream kept = readable(makeMapping("Short", 0, 8));
    kept.entry.config->mapping.deviceChannelCount = 2;
    kept.entry.config->mapping.streamChannelCount = 2;
    const auto mapping = keptMapping(kept.entry);
    check(mapping && mapping->deviceChannelCount == 8 && mapping->streamChannelCount == 8, "all 8 (#69)");
}

void testMoves() {
    std::cout << "A move that fails puts the stream back" << std::endl;
    ChannelAllocator channels;
    const ChannelMapping before = makeMapping("Moved", 0, 4);
    const ChannelMapping other = makeMapping("Other", 8, 4);
    check(channels.addMapping(Direction::Transmit, before) && channels.addMapping(Direction::Transmit, other),
          "two streams hold outputs");
    ChannelMapping after = before;
    after.deviceChannelStart = 2;  // overlaps its own old channels

    // What routeTo() answers, and the channels it was asked for
    std::vector<bool> answers;
    std::vector<uint16_t> asked;
    const auto routeTo = [&](const ChannelMapping& mapping) {
        check(startOf(channels, Direction::Transmit, before.streamID) == mapping.deviceChannelStart,
              "the stream holds the channels before it is put on them");
        asked.push_back(mapping.deviceChannelStart);
        return asked.size() <= answers.size() && answers[asked.size() - 1];
    };
    const auto move = [&](const ChannelMapping& from, const ChannelMapping& to, std::vector<bool> routeAnswers) {
        answers = std::move(routeAnswers);
        asked.clear();
        return channels.moveMapping(Direction::Transmit, from, to, routeTo);
    };
    const auto start = [&] { return startOf(channels, Direction::Transmit, before.streamID); };

    ChannelMapping taken = before;
    taken.deviceChannelStart = 6;
    check(move(before, taken, {true}) == MoveResult::Refused && asked.empty(), "taken channels are refused at once");
    check(start() == 0, "and the stream keeps its own");
    taken.deviceChannelStart = 126;
    check(move(before, taken, {true}) == MoveResult::Refused && asked.empty() && start() == 0,
          "so are channels past the last one");

    check(move(before, after, {false, true}) == MoveResult::Restored, "a move that fails is undone");
    check(asked == std::vector<uint16_t>{2, 0} && start() == 0, "with the stream on its old channels");
    check(move(before, after, {false, false}) == MoveResult::NotRestored, "a stream may not get back on them");
    check(asked == std::vector<uint16_t>{2, 0} && start() == 0, "but still holds them");
    check(channels.getAvailableChannelCount(Direction::Transmit) == 120, "and no others");

    check(move(before, after, {true}) == MoveResult::Moved && asked == std::vector<uint16_t>{2}, "a move that works");
    check(start() == 2 && channels.getAvailableChannelCount(Direction::Transmit) == 120, "frees the old channels");
    check(channels.addMapping(Direction::Transmit, makeMapping("New", 0, 2)), "for another stream");
}

} // namespace

int main() {
    testDirectionsAreSeparate();
    testRefusals();
    testSavedStreamsHoldFreeChannels();
    testLentChannelsComeBack();
    testEntriesThatHoldNothing();
    testSavedMappingCoversTheWholeStream();
    testMoves();
    return TestReport::finish();
}
