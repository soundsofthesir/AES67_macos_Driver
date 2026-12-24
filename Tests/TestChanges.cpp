//
// TestChanges.cpp
// AES67 macOS Driver
// Requests that add streams to a running device, replace, remove or move them (#27). The
// tests make the calls the HAL makes, and send only on the loopback interface.
//

#include "DeviceTestRig.h"
#include "TestPorts.h"
#include "../NetworkEngine/ConfigLock.h"
#include "../NetworkEngine/Control/ChangeRequests.h"
#include <algorithm>
#include <set>

using namespace AES67;
using namespace AES67::TestRig;
namespace Code = Control::RefusalCode;

namespace {

constexpr const char* kPlaying = "239.69.91.1";
constexpr const char* kSending = "239.69.91.2";
constexpr const char* kOther = "239.69.91.3";
constexpr const char* kExtra = "239.69.91.4";
constexpr int kFirstPort = 13000;

// ---------------------------------------------------------------------------
// Requests
// ---------------------------------------------------------------------------

uint64_t revisionOf(const Rig& rig) {
    const auto list = JsonValue::parse(rig.read(Control::kStreamsPropertySelector));
    const JsonValue* const revision = list ? list->find("revision") : nullptr;
    CHECK(revision && revision->asUInt64(), "the list has a revision");
    return revision ? revision->asUInt64().value_or(0) : 0;
}

Control::AddRequest addReceive(const Rig& rig, const char* group, int channels = 2, int rate = 48000) {
    Control::AddRequest request;
    request.revision = revisionOf(rig);
    request.networkInterface = "lo0";
    request.stream = Control::NewReceive{"v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=Stage box\r\nc=IN IP4 " + std::string(group) +
                                         "/0\r\nt=0 0\r\nm=audio " + std::to_string(rigPort) +
                                         " RTP/AVP 97\r\na=rtpmap:97 L24/" + std::to_string(rate) + "/" +
                                         std::to_string(channels) + "\r\na=ptime:1\r\n"};
    return request;
}

// The same with the description corrected. The interface stays
Control::AddRequest replaceWith(const Rig& rig, const StreamID& id, const char* group, int channels = 2, int rate = 48000) {
    Control::AddRequest request = addReceive(rig, group, channels, rate);
    request.networkInterface.clear();
    std::get<Control::NewReceive>(request.stream).replaced = id;
    return request;
}
JsonValue replace(Rig& rig, const StreamID& id, const char* group, int channels = 2) {
    return rig.ask(Control::toJSON(replaceWith(rig, id, group, channels)));
}

// Without a group the driver takes one from 239.69.1.x, as the last number of 127.0.0.1 is 1
Control::AddRequest addSend(const Rig& rig, const char* group, uint16_t channels = 2, double packetMs = 1.0) {
    Control::AddRequest request;
    request.revision = revisionOf(rig);
    request.networkInterface = "lo0";
    Control::NewSend stream;
    stream.name = "Mix";
    stream.channels = channels;
    if (group) stream.group = group;
    stream.port = rigPort;
    stream.packetTimeMs = packetMs;
    stream.ttl = 0;
    request.stream = stream;
    return request;
}

JsonValue remove(Rig& rig, const std::vector<StreamID>& ids) {
    return rig.ask(Control::toJSON(Control::RemoveRequest{revisionOf(rig), ids}));
}

JsonValue remapTo(const Rig& rig, const StreamID& id, uint16_t first) {
    return Control::toJSON(Control::RemapRequest{revisionOf(rig), id, first});
}
JsonValue move(Rig& rig, const StreamID& id, uint16_t first) { return rig.ask(remapTo(rig, id, first)); }

// Its first channel in `text`, a stream list or streams.json. -1 if it isn't there
int firstChannelIn(const std::string& text, const StreamID& id) {
    const auto json = JsonValue::parse(text);
    const JsonValue* const streams = json ? json->find("streams") : nullptr;
    if (!streams || !streams->asArray()) return -1;
    for (const auto& stream : *streams->asArray()) {
        const JsonValue* const entry = stream.find("entry") ? stream.find("entry") : &stream;
        const JsonValue* const mapping = entry->find("mapping");
        const JsonValue* const streamID = mapping ? mapping->find("streamID") : nullptr;
        if (!streamID || !streamID->asString() || StreamID(*streamID->asString()) != id) continue;
        return static_cast<int>(mapping->find("deviceChannelStart")->asUInt64().value_or(999));
    }
    return -1;
}
bool isAt(const Rig& rig, const StreamID& id, int first) {
    return firstChannelIn(rig.read(Control::kStreamsPropertySelector), id) == first &&
           firstChannelIn(textOf(streamsPath()), id) == first;
}

std::string textIn(const JsonValue& json, const char* name) {
    const JsonValue* const value = json.find(name);
    return value && value->asString() ? *value->asString() : "";
}

bool wasSaved(const JsonValue& result) {
    const JsonValue* const saved = result.find("saved");
    return saved && saved->asBool().value_or(false);
}

JsonValue::Array addedIn(const JsonValue& result) {
    const JsonValue* const added = result.find("added");
    return added && added->asArray() ? *added->asArray() : JsonValue::Array{};
}

std::vector<StreamID> idsIn(const JsonValue& result) {
    std::vector<StreamID> ids;
    for (const auto& stream : addedIn(result)) ids.push_back(StreamID(textIn(stream, "streamID")));
    return ids;
}

// "address first+channels", for each new stream
std::string placesIn(const JsonValue& result) {
    std::string text;
    for (const auto& stream : addedIn(result)) {
        text += (text.empty() ? "" : ", ") + textIn(stream, "connectionAddress") + " " +
                stream.find("deviceChannelStart")->dump(0) + "+" + stream.find("numChannels")->dump(0);
    }
    return text;
}

std::set<std::string> savedIDs() {
    std::set<std::string> ids;
    const auto json = JsonValue::parse(textOf(streamsPath()));
    const JsonValue* const streams = json ? json->find("streams") : nullptr;
    if (!streams || !streams->asArray()) return ids;
    for (const auto& stream : *streams->asArray()) ids.insert(textIn(*stream.find("mapping"), "streamID"));
    return ids;
}

// Nothing may have changed after a refusal
struct Before {
    explicit Before(Rig& rig)
        : rig_(rig), list_(rig.read(Control::kStreamsPropertySelector)), file_(textOf(streamsPath())),
          count_(rig.manager().getStreamCount()) {}
    void expectRefused(const char* what, const JsonValue& command, const char* code, const std::string& reason) {
        const JsonValue result = rig_.ask(command);
        CHECK(!wasApplied(result) && textIn(result, "code") == code &&
                  reasonIn(result).find(reason) != std::string::npos && !reasonIn(result).empty(),
              what << " should be refused: " << result.dump(0));
        CHECK(addedIn(result).empty() && !result.find("saved"), what << ": the result has nothing else");
        CHECK(rig_.read(Control::kStreamsPropertySelector) == list_ && rig_.manager().getStreamCount() == count_,
              what << ": the streams are as they were");
        CHECK(textOf(streamsPath()) == file_, what << ": so is the file");
        CHECK(rig_.results().find(rig_.key) == std::string::npos, what << ": the key isn't in the results");
    }

private:
    Rig& rig_;
    const std::string list_;
    const std::string file_;
    const size_t count_;
};

// ---------------------------------------------------------------------------
// Adding
// ---------------------------------------------------------------------------

void testAddReceive() {
    std::cout << "A receive stream from an SDP, on free inputs" << std::endl;
    auto off = receiver("Off", kOther, 2);
    off.enabled = false;
    writeStreams({receiver("Playing", kPlaying, 0), off});
    Rig rig;
    const uint64_t revision = revisionOf(rig);
    const JsonValue result = rig.ask(Control::toJSON(addReceive(rig, kExtra)));
    CHECK(wasApplied(result) && wasSaved(result) && countsIn(result) == "1 0 1 0" && restartIn(result) == "[]",
          "it is added and saved: " << result.dump(0));
    CHECK(placesIn(result) == std::string(kExtra) + " 4+2", "after the one that is off: " << placesIn(result));
    const auto ids = idsIn(result);
    CHECK(ids.size() == 1 && rig.manager().hasStream(ids[0]) && savedIDs().count(ids[0].toString()) == 1 &&
              savedIDs().size() == 3,
          "it runs, and it is in the file with the others");
    CHECK(rig.read(Control::kStreamsPropertySelector).find(ids[0].toString()) != std::string::npos &&
              revisionOf(rig) != revision,
          "the list has it once the result is there");
    // What the app's tests read is what the driver writes
    const auto sample = JsonValue::parse(textOf(std::string(AES67_CONTROL_MESSAGES_DIR) + "/aesq-results.json"));
    const auto fields = [](const JsonValue& json) {
        std::string names;
        for (const auto& member : *json.asObject()) names += member.key + " ";
        return names;
    };
    const JsonValue& added = (*sample->find("results")->asArray())[1];
    CHECK(fields(added) == fields(result) && fields(addedIn(added)[0]) == fields(addedIn(result)[0]),
          "the fields differ from the sample: " << fields(result));

    // Packets reach it
    startIO(rig);
    LoopbackSender out(kExtra, rigPort, "lo0");
    CHECK(waitUntil([&, n = 0u]() mutable {
              out.sendL24(static_cast<uint16_t>(n), n * kFramesPerPacket, 2, 0.25f);
              ++n;
              return received(rig.manager(), ids[0]).packetsReceived > 10;
          }),
          "it receives");
    stopIO(rig);
}

void testAddSend() {
    std::cout << "A send stream in parts, at addresses the driver chooses" << std::endl;
    writeStreams({sender("Sending", "239.69.1.1", 0)});
    std::vector<StreamID> ids;
    {
        Rig rig;
        const JsonValue result = rig.ask(Control::toJSON(addSend(rig, nullptr, 20)));
        CHECK(wasApplied(result) && wasSaved(result) && countsIn(result) == "1 0 3 0", "got: " << result.dump(0));
        CHECK(placesIn(result) == "239.69.1.2 2+8, 239.69.1.3 10+8, 239.69.1.4 18+4", "got: " << placesIn(result));
        ids = idsIn(result);
        startIO(rig);
        CHECK(waitUntil([&] {
                  return std::all_of(ids.begin(), ids.end(),
                                     [&](const StreamID& id) { return sent(rig.manager(), id).packetsSent > 10; });
              }),
              "all of them send");
        stopIO(rig);
    }
    Rig next;
    CHECK(next.manager().getStreamCount() == 4 && ids.size() == 3 && next.manager().hasStream(ids[2]),
          "they are there after a restart");
}

void testLatency() {
    std::cout << "The status has the latency that the asker compares its packets with" << std::endl;
    writeStreams({sender("Sending", kSending, 0)});
    Rig rig;
    const auto latencyIn = [&rig] {
        // The first read after a pause can give an old one
        const auto json = JsonValue::parse(rig.read(Control::kStatusPropertySelector));
        const JsonValue* const samples = json ? json->find("outputLatencySamples") : nullptr;
        return samples ? samples->asUInt64().value_or(0) : 0;
    };
    CHECK(latencyIn() == 48 && rig.latency() == 48, "that of the stream: " << latencyIn());
    CHECK(wasApplied(rig.ask(Control::toJSON(addSend(rig, kOther, 2, 1.0)))) && rig.latency() == 48, "the same length");
    const JsonValue longer = rig.ask(Control::toJSON(addSend(rig, kExtra, 2, 4.0)));
    CHECK(wasApplied(longer) && rig.latency() == 192 && latencyIn() == 192,
          "longer packets raise it, and the result comes after that: " << latencyIn());
    CHECK(wasApplied(remove(rig, idsIn(longer))) && rig.latency() == 192 && latencyIn() == 192,
          "it stays when they go, so nothing stops: " << latencyIn());
}

void testRefusals() {
    std::cout << "What can't be done changes nothing, and has a reason" << std::endl;
    std::vector<PersistedStreamConfig> streams{receiver("Playing", kPlaying, 0), sender("Sending", kSending, 0)};
    // 126 inputs in use, by streams that are off
    for (uint16_t i = 1; i < 63; ++i) {
        const std::string group = "239.69.91." + std::to_string(100 + i);
        streams.push_back(receiver("Off", group.c_str(), static_cast<uint16_t>(2 * i)));
        streams.back().enabled = false;
    }
    writeStreams(streams);
    Rig rig;
    Before before(rig);
    const auto add = [](const Control::AddRequest& request) { return Control::toJSON(request); };

    auto old = addReceive(rig, kExtra);
    --old.revision;
    before.expectRefused("an old revision", add(old), Code::kListChanged, "changed meanwhile");
    before.expectRefused("an old revision, to remove",
                         Control::toJSON(Control::RemoveRequest{old.revision, {streams[0].mapping.streamID}}),
                         Code::kListChanged, "changed meanwhile");
    before.expectRefused("no free channels", add(addReceive(rig, kExtra, 8)), Code::kChannels, "only 2 are free");
    auto inUse = addReceive(rig, kExtra);
    inUse.firstDeviceChannel = 1;
    before.expectRefused("channels in use", add(inUse), Code::kChannels, "Inputs 1 to 2 are in use by \"Playing\"");
    before.expectRefused("another rate", add(addReceive(rig, kExtra, 2, 96000)), Code::kRate, "96");
    before.expectRefused("one that is there", add(addReceive(rig, kPlaying)), Code::kExists, "\"Playing\"");
    before.expectRefused("one that is there and off", add(addReceive(rig, "239.69.91.101")), Code::kExists, "\"Off\"");
    before.expectRefused("a send stream that is there", add(addSend(rig, kSending)), Code::kExists, "\"Sending\"");
    before.expectRefused("a later part's address is taken", add(addSend(rig, "239.69.91.99", 24)), Code::kExists, "239.69.91.101");
    before.expectRefused("a send stream to one device", add(addSend(rig, "192.168.1.9")), Code::kStream, "can't be added");
    auto nowhere = addSend(rig, kExtra);
    nowhere.networkInterface = "nosuch0";
    before.expectRefused("no such interface", add(nowhere), Code::kInterface, "nosuch0");
    before.expectRefused("one of two isn't there",
                         Control::toJSON(Control::RemoveRequest{revisionOf(rig), {streams[0].mapping.streamID, StreamID::generate()}}),
                         Code::kNotFound, "no stream with the ID");
    before.expectRefused("an unknown field", add(addSend(rig, kExtra)).add(rig.key, JsonValue::string(rig.key)), Code::kRequest,
                         "doesn't know the field");
    before.expectRefused("the key as a command", JsonValue::object().add("command", JsonValue::string(rig.key)), "",
                         "doesn't know the command");
    // The two that are free still are
    CHECK(wasApplied(rig.ask(add(addReceive(rig, kExtra)))), "none of them took anything");
}

void testPartsThatDoNotStart() {
    std::cout << "If one part doesn't start, none is added" << std::endl;
    writeStreams({sender("Sending", kSending, 0)});
    Rig rig;
    StreamManager& manager = rig.manager();
    Before before(rig);
    // 120 channels are 15 parts. The last one doesn't start
    manager.failNewTransmitterStartsForTesting(true, 14);
    before.expectRefused("a part that doesn't start", Control::toJSON(addSend(rig, nullptr, 120)), Code::kNotStarted, "");
    manager.failNewTransmitterStartsForTesting(true);
    before.expectRefused("a stream that doesn't start", Control::toJSON(addSend(rig, kExtra)), Code::kNotStarted, "");
    manager.failNewTransmitterStartsForTesting(true, 15);
    const JsonValue result = rig.ask(Control::toJSON(addSend(rig, nullptr, 120)));
    CHECK(wasApplied(result) && idsIn(result).size() == 15 && placesIn(result).rfind("239.69.1.1 2+8, ", 0) == 0,
          "and their channels and addresses are free again: " << result.dump(0).substr(0, 300));
}

// ---------------------------------------------------------------------------
// Replacing
// ---------------------------------------------------------------------------

// A receiver set up with 8 channels, whose sender sends 2
PersistedStreamConfig wrongReceiver(const std::string& name, const char* group, uint16_t first) {
    auto stream = receiver(name, group, first);
    stream.sdp.numChannels = stream.mapping.streamChannelCount = stream.mapping.deviceChannelCount = 8;
    return stream;
}

// Sends stereo to `group` until it goes
class StageBox {
public:
    explicit StageBox(const char* group, uint16_t channels = 2) : thread_([this, group, channels] {
        LoopbackSender out(group, rigPort, "lo0");
        SendPacer pacer;
        while (!done_) {
            const uint32_t n = packets_++;
            out.sendL24(static_cast<uint16_t>(n), 1000 + n * kFramesPerPacket, channels, 0.25f);
            pacer.wait();
        }
    }) {}
    ~StageBox() { stop(); }
    StageBox(const StageBox&) = delete;
    StageBox& operator=(const StageBox&) = delete;
    uint32_t stop() {
        done_ = true;
        if (thread_.joinable()) thread_.join();
        return packets_;
    }

private:
    std::atomic<bool> done_{false};
    std::atomic<uint32_t> packets_{0};
    std::thread thread_;  // last: it uses the others
};

bool receives(Rig& rig, const StreamID& id) {
    const uint64_t before = received(rig.manager(), id).packetsReceived;
    return waitUntil([&] { return received(rig.manager(), id).packetsReceived > before + 5; });
}

void testReplace() {
    std::cout << "A corrected description takes the place of the old one" << std::endl;
    auto wrong = wrongReceiver("Wrong", kPlaying, 4);
    wrong.trimDb = -6.0;
    wrong.description = "From the hall";
    writeStreams({wrong, receiver("Other", kOther, 0)});
    Rig rig;
    startIO(rig);
    StageBox stageBox(kPlaying);
    const StreamID id = wrong.mapping.streamID;
    const JsonValue result = replace(rig, id, kPlaying);
    CHECK(wasApplied(result) && wasSaved(result) && countsIn(result) == "1 1 1 0", "in one step: " << result.dump(0));
    CHECK(placesIn(result) == std::string(kPlaying) + " 4+2" && idsIn(result) == std::vector<StreamID>{id} && isAt(rig, id, 4),
          "in the same place, with the same ID: " << result.dump(0));
    CHECK(receives(rig, id), "the sound is there");
    for (const std::string& text : {textOf(streamsPath()), rig.read(Control::kStreamsPropertySelector)}) {
        CHECK(text.find("From the hall") != std::string::npos && text.find("\"trimDb\": -6") != std::string::npos &&
                  text.find("Stage box") != std::string::npos && text.find("Wrong") == std::string::npos,
              "what the user chose is there, and the old description isn't");
    }
    CHECK(countsIn(rig.reload()) == "2 0 0 0", "a reload finds nothing changed");
    CHECK(placesIn(rig.ask(Control::toJSON(addReceive(rig, kExtra, 6)))) == std::string(kExtra) + " 6+6",
          "the inputs that it gave up are free");
    const JsonValue wide = replace(rig, id, kPlaying, 8);
    CHECK(placesIn(wide) == std::string(kPlaying) + " 12+8", "without room it goes to the first free ones: " << wide.dump(0));
    stopIO(rig);
}

// The inputs with sound now, as an app reads them: "4+8" is 8 from the fifth on
std::string inputsWithSound(Rig& rig) {
    constexpr UInt32 kFrames = 256;
    std::vector<float> samples(kFrames * AES67Device::kNumChannels, 1.0f);
    const auto clock = rig.device->GetMediaClock().snapshot();
    AudioServerPlugInIOCycleInfo cycle{};
    cycle.mInputTime.mSampleTime = static_cast<Float64>(clock.sampleAt(hostTimeNow()) - clock.origin);
    rig.device->DoIOOperation(rig.device->GetID(), rig.device->GetInputStream()->GetID(), 0,
                              kAudioServerPlugInIOOperationReadInput, kFrames, &cycle, samples.data(), nullptr);
    std::string text;
    int count = 0;
    for (size_t channel = 0; channel <= AES67Device::kNumChannels; ++channel) {
        bool sounds = false;
        for (size_t at = channel; channel < AES67Device::kNumChannels && at < samples.size(); at += AES67Device::kNumChannels) {
            sounds = sounds || samples[at] != 0.0f;
        }
        if (sounds) {
            if (count++ == 0) text += (text.empty() ? "" : ", ") + std::to_string(channel);
        } else if (count > 0) {
            text += "+" + std::to_string(count);
            count = 0;
        }
    }
    return text;
}

void testOldInputsAreSilent() {
    std::cout << "After a replacement no sound is left on the inputs it gave up" << std::endl;
    const auto wide = wrongReceiver("Wide", kPlaying, 4);
    writeStreams({wide, receiver("Other", kOther, 12)});
    Rig rig;
    startIO(rig);
    const StreamID id = wide.mapping.streamID;
    const auto soundsOn = [&](const char* inputs) {
        return waitUntil([&] { return inputsWithSound(rig) == inputs; });
    };
    {
        StageBox stageBox(kPlaying, 8);
        CHECK(soundsOn("4+8"), "8 inputs have sound: " << inputsWithSound(rig));
    }
    CHECK(wasApplied(replace(rig, id, kPlaying)), "it gets narrower");
    // Nothing is sent now, so what is there would be from before
    CHECK(inputsWithSound(rig).empty(), "all are silent at once: " << inputsWithSound(rig));
    {
        StageBox stageBox(kPlaying);
        CHECK(soundsOn("4+2"), "only its 2 have sound: " << inputsWithSound(rig));
        CHECK(placesIn(rig.ask(Control::toJSON(addReceive(rig, kExtra, 2)))) == std::string(kExtra) + " 0+2" &&
                  placesIn(rig.ask(Control::toJSON(addReceive(rig, "239.69.91.5", 6)))) == "239.69.91.5 6+6",
              "others get what is free next to it");
        CHECK(soundsOn("4+2"), "and are silent: " << inputsWithSound(rig));
    }
    CHECK(placesIn(replace(rig, id, kPlaying, 8)) == std::string(kPlaying) + " 14+8", "it gets wider and moves");
    CHECK(inputsWithSound(rig).empty(), "its old ones are silent at once: " << inputsWithSound(rig));
    StageBox stageBox(kPlaying, 8);
    CHECK(soundsOn("14+8"), "and the new ones have the sound: " << inputsWithSound(rig));
    stopIO(rig);
}

void testReplaceRefusals() {
    std::cout << "A replacement that can't be made leaves the old stream playing" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    const auto sending = sender("Sending", kSending, 0);
    const auto broken = receiver("Broken", kExtra, 8);
    std::string text = StreamConfigManager::toJSON({playing, sending, receiver("Other", kOther, 2), broken}, {}, {});
    const std::string rate = "\"sampleRate\": 48000";
    text.replace(text.rfind(rate), rate.size(), "\"sampleRate\": \"48000\"");
    writeFile(streamsPath(), text);
    Rig rig;
    startIO(rig);
    const StreamID id = playing.mapping.streamID;
    StageBox stageBox(kPlaying);
    CHECK(receives(rig, id), "it plays");
    Before before(rig);
    const auto refuse = [&](const char* what, const Control::AddRequest& request, const char* code, const std::string& reason) {
        before.expectRefused(what, Control::toJSON(request), code, reason);
    };
    auto request = replaceWith(rig, id, kPlaying);
    --request.revision;
    refuse("an old revision", request, Code::kListChanged, "changed meanwhile");
    refuse("another address", replaceWith(rig, id, "239.69.91.9"), Code::kStream, "\"Playing\" is on 239.69.91.1");
    refuse("a send stream", replaceWith(rig, sending.mapping.streamID, kSending), Code::kStream, "it is a send stream");
    refuse("an entry that can't be read", replaceWith(rig, broken.mapping.streamID, kExtra), Code::kStream, "can't be read");
    refuse("no such stream", replaceWith(rig, StreamID::generate(), kPlaying), Code::kNotFound, "no stream with the ID");
    refuse("another rate", replaceWith(rig, id, kPlaying, 2, 96000), Code::kRate, "96");
    refuse("too many channels", replaceWith(rig, id, kPlaying, 129), Code::kChannels, "needs 129 inputs");
    request = replaceWith(rig, id, kPlaying);
    std::get<Control::NewReceive>(request.stream).sdp = "v=0";
    refuse("no description", request, Code::kStream, "The SDP can't be used");
    request = replaceWith(rig, id, kPlaying);
    request.firstDeviceChannel = 1;
    refuse("channels in use", request, Code::kChannels, "Inputs 3 to 4 are in use by \"Other\"");
    request = replaceWith(rig, id, kPlaying);
    request.networkInterface = "nosuch0";
    refuse("no such interface", request, Code::kInterface, "nosuch0");
    refuse("without the ID", addReceive(rig, kPlaying), Code::kExists, "\"Playing\"");

    const auto counters = received(rig.manager(), id);
    CHECK(counters.packetsLost == 0 && counters.packetsReceived > 0, "it lost nothing so far");
    rig.manager().failNextReceiversForTesting(1);
    refuse("one that doesn't start", replaceWith(rig, id, kPlaying), Code::kNotStarted,
           "\"Playing\" is as it was before. The new one didn't start: A test made this start fail");
    CHECK(receives(rig, id) && isAt(rig, id, 0), "the old one plays again");

    rig.manager().failNextReceiversForTesting(2);
    const JsonValue both = replace(rig, id, kPlaying);
    CHECK(textIn(both, "code") == Code::kNotStarted &&
              reasonIn(both).find("\"Playing\" is back, but doesn't run now: A test made") == 0,
          "if the old one doesn't start either, the reason says so: " << both.dump(0));
    CHECK(rig.manager().hasStream(id) && isAt(rig, id, 0), "it isn't lost");
    CHECK(countsIn(replace(rig, id, kPlaying)) == "2 1 1 1" && receives(rig, id), "a later one works");
    stopIO(rig);
}

void testReplaceOfStreamsThatDoNotRun() {
    std::cout << "A stream that is off or not loaded can be replaced too" << std::endl;
    auto off = wrongReceiver("Off", kOther, 8);
    off.enabled = false;
    const auto clash = wrongReceiver("Clash", kExtra, 1);
    writeStreams({receiver("Playing", kPlaying, 0), off, clash});
    Rig rig;
    startIO(rig);
    CHECK(rig.manager().getStreamCount() == 1, "one is loaded");
    const JsonValue one = replace(rig, off.mapping.streamID, kOther);
    CHECK(wasSaved(one) && countsIn(one) == "1 0 0 1" && placesIn(one) == std::string(kOther) + " 8+2" &&
              isAt(rig, off.mapping.streamID, 8) && !rig.manager().hasStream(off.mapping.streamID),
          "one that is off changes in the file, and stays off: " << one.dump(0));
    Before before(rig);
    rig.manager().failNextReceiversForTesting(1);
    before.expectRefused("one that wasn't loaded and doesn't start",
                         Control::toJSON(replaceWith(rig, clash.mapping.streamID, kExtra)), Code::kNotStarted,
                         "\"Clash\" is as it was before");
    const JsonValue two = replace(rig, clash.mapping.streamID, kExtra);
    CHECK(wasSaved(two) && countsIn(two) == "1 0 1 0" && placesIn(two) == std::string(kExtra) + " 2+2" &&
              rig.manager().hasStream(clash.mapping.streamID),
          "one whose channels were taken plays now, on free ones: " << two.dump(0));
    CHECK(countsIn(rig.reload()) == "2 0 0 0", "a reload finds nothing changed");
    stopIO(rig);
}

// ---------------------------------------------------------------------------
// Removing
// ---------------------------------------------------------------------------

void testRemove() {
    std::cout << "A stream goes from the device and the file, loaded or not" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    const auto loaded = receiver("Loaded", kSending, 2);
    auto off = receiver("Off", kOther, 4);
    off.enabled = false;
    auto stuck = receiver("Stuck", kExtra, 6);
    stuck.networkInterface = "nosuch0";
    const auto broken = receiver("Broken", "239.69.91.5", 8);
    const auto clash = receiver("Clash", "239.69.91.6", 1);
    std::string text = StreamConfigManager::toJSON({playing, loaded, off, stuck, clash, broken}, {}, {});
    const std::string rate = "\"sampleRate\": 48000";
    text.replace(text.rfind(rate), rate.size(), "\"sampleRate\": \"48000\"");
    writeFile(streamsPath(), text);
    Rig rig;
    startIO(rig);
    CHECK(rig.manager().getStreamCount() == 3 && rig.manager().getStreamsNotLoaded().size() == 3, "three are loaded");
    // The failed start is in the list too, so it has another revision then
    CHECK(waitUntil([&] { return rig.manager().getStartRetryCount() > 0; }), "one fails, and is tried again");

    const JsonValue one = remove(rig, {loaded.mapping.streamID});
    CHECK(wasApplied(one) && wasSaved(one) && countsIn(one) == "2 1 0 2", "a stream that runs: " << one.dump(0));
    CHECK(one.find("streams")->find("unreadable")->asUInt64() == 1u, "one that stays can't be read");
    const JsonValue others = remove(rig, {off.mapping.streamID, stuck.mapping.streamID, broken.mapping.streamID,
                                          clash.mapping.streamID});
    CHECK(wasApplied(others) && wasSaved(others) && countsIn(others) == "1 1 0 0",
          "off, failed, unreadable and not loaded, together: " << others.dump(0));
    CHECK(savedIDs() == std::set<std::string>{playing.mapping.streamID.toString()}, "the file has only the one that stays");
    const JsonValue added = rig.ask(Control::toJSON(addReceive(rig, kOther, 8)));
    CHECK(placesIn(added) == std::string(kOther) + " 2+8", "their channels are free: " << added.dump(0));
    CHECK(!wasApplied(remove(rig, {loaded.mapping.streamID})), "a second time there is nothing to remove");
    stopIO(rig);
}

// ---------------------------------------------------------------------------
// Moving
// ---------------------------------------------------------------------------

void testMoveRefusals() {
    std::cout << "A move that can't be done leaves the stream where it is" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    auto off = receiver("Off", kOther, 4);
    off.enabled = false;
    const auto sending = sender("Sending", kSending, 0);
    const auto broken = receiver("Broken", kExtra, 8);
    std::string text = StreamConfigManager::toJSON({playing, off, sending, broken}, {}, {});
    const std::string rate = "\"sampleRate\": 48000";
    text.replace(text.rfind(rate), rate.size(), "\"sampleRate\": \"48000\"");
    writeFile(streamsPath(), text);
    Rig rig;
    startIO(rig);
    Before before(rig);
    const StreamID id = playing.mapping.streamID;
    before.expectRefused("a stream that is off has them", remapTo(rig, id, 3), Code::kChannels,
                         "Inputs 5 to 6 are in use by \"Off\"");
    before.expectRefused("one that can't be read has them", remapTo(rig, id, 9), Code::kChannels,
                         "Inputs 9 to 10 are in use by \"Broken\"");
    before.expectRefused("a stream that plays has them", remapTo(rig, off.mapping.streamID, 1), Code::kChannels,
                         "Inputs 1 to 2 are in use by \"Playing\"");
    before.expectRefused("past the last one", remapTo(rig, id, 127), Code::kChannels, "the device has 128 inputs");
    before.expectRefused("no such stream", remapTo(rig, StreamID::generate(), 20), Code::kNotFound, "no stream with the ID");
    before.expectRefused("an entry that can't be read", remapTo(rig, broken.mapping.streamID, 20), Code::kStream,
                         "\"Broken\" can't be moved");
    before.expectRefused("a number that is no channel", remapTo(rig, id, 128), Code::kRequest, "deviceChannelStart");
    before.expectRefused("an old revision", Control::toJSON(Control::RemapRequest{revisionOf(rig) - 1, id, 20}),
                         Code::kListChanged, "changed meanwhile");
    CHECK(rig.manager().getStreamStatistics(id) && isAt(rig, id, 0), "it is still loaded, on its old channels");

    CHECK(wasApplied(move(rig, id, 1)) && isAt(rig, id, 1), "it can overlap its own old channels");
    CHECK(wasApplied(move(rig, sending.mapping.streamID, 4)) && isAt(rig, sending.mapping.streamID, 4),
          "inputs aren't in the way of outputs");
    CHECK(wasApplied(move(rig, id, 126)) && isAt(rig, id, 126), "the last two");
    const JsonValue added = rig.ask(Control::toJSON(addReceive(rig, "239.69.91.5", 4)));
    CHECK(placesIn(added) == "239.69.91.5 0+4", "what it left is free: " << added.dump(0));
    stopIO(rig);
}

void testMoveOfStreamsThatDoNotRun() {
    std::cout << "A stream that is off, failed or not loaded moves too" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    auto off = receiver("Off", kOther, 4);
    off.enabled = false;
    auto stuck = receiver("Stuck", kExtra, 6);
    stuck.networkInterface = "nosuch0";
    const auto clash = receiver("Clash", "239.69.91.5", 1);
    auto fast = receiver("Fast", "239.69.91.6", 10);
    fast.sdp.sampleRate = 96000;
    fast.sdp.framecount = framesPerPacket(fast.sdp);
    const auto longClash = withPacketTime(sender("Long", kSending, 1), 4.0);
    const auto sending = sender("Sending", "239.69.91.7", 0);
    writeStreams({playing, sending, off, stuck, clash, fast, longClash});
    Rig rig;
    startIO(rig);
    CHECK(rig.manager().getStreamCount() == 3 && waitUntil([&] { return rig.manager().getStartRetryCount() > 0; }),
          "two run, and one is tried again");

    const JsonValue one = move(rig, off.mapping.streamID, 20);
    CHECK(wasSaved(one) && countsIn(one) == "3 0 0 3" && isAt(rig, off.mapping.streamID, 20),
          "the one that is off moves in the file, and stays off: " << one.dump(0));
    const JsonValue two = move(rig, stuck.mapping.streamID, 22);
    CHECK(wasSaved(two) && countsIn(two) == "3 0 0 3" && isAt(rig, stuck.mapping.streamID, 22),
          "one that couldn't start is loaded, and moves: " << two.dump(0));
    const JsonValue three = move(rig, clash.mapping.streamID, 2);
    CHECK(wasSaved(three) && countsIn(three) == "3 0 1 2" && isAt(rig, clash.mapping.streamID, 2) &&
              rig.manager().hasStream(clash.mapping.streamID),
          "one whose channels were taken plays once it has others: " << three.dump(0));
    const JsonValue four = move(rig, fast.mapping.streamID, 24);
    CHECK(wasSaved(four) && countsIn(four) == "4 0 0 2" && isAt(rig, fast.mapping.streamID, 24),
          "one at another rate moves, and still isn't loaded: " << four.dump(0));
    CHECK(rig.read(Control::kStreamsPropertySelector).find("96") != std::string::npos, "the list says why");
    CHECK(rig.latency() == 48, "no longer packets yet");
    const JsonValue five = move(rig, longClash.mapping.streamID, 2);
    CHECK(countsIn(five) == "4 0 1 1" && rig.latency() == 192, "a send stream that starts so raises the latency: "
                                                                   << five.dump(0));
    const JsonValue added = rig.ask(Control::toJSON(addReceive(rig, "239.69.91.8", 8)));
    CHECK(placesIn(added) == "239.69.91.8 4+8", "what they left is free: " << added.dump(0));
    CHECK(countsIn(rig.reload()) == "6 0 0 1", "a reload finds nothing changed");
    stopIO(rig);
}

void testMoveOfAPart() {
    std::cout << "A part of a wide send stream moves alone" << std::endl;
    writeStreams({});
    Rig rig;
    const auto ids = idsIn(rig.ask(Control::toJSON(addSend(rig, nullptr, 16))));
    CHECK(ids.size() == 2, "it has two parts");
    if (ids.size() != 2) return;
    Before before(rig);
    before.expectRefused("the other part has them", remapTo(rig, ids[0], 4), Code::kChannels,
                         "Outputs 9 to 16 are in use by \"Mix 9-16\"");
    CHECK(countsIn(move(rig, ids[1], 12)) == "2 0 0 0" && isAt(rig, ids[1], 12) && isAt(rig, ids[0], 0),
          "the second goes first, and the first stays");
    CHECK(wasApplied(move(rig, ids[0], 4)) && isAt(rig, ids[0], 4), "then there is room for the first");
}

// ---------------------------------------------------------------------------
// streams.json
// ---------------------------------------------------------------------------

void testFileEditedMeanwhile() {
    std::cout << "A file that someone edited, that can't be saved over, or that is being changed" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    writeStreams({playing});
    Rig rig;
    const auto refuseAll = [&](const char* what, const char* code, const std::string& reason) {
        Before before(rig);
        before.expectRefused(what, Control::toJSON(addReceive(rig, kExtra)), code, reason);
        before.expectRefused(what, Control::toJSON(Control::RemoveRequest{revisionOf(rig), {playing.mapping.streamID}}), code,
                             reason);
        before.expectRefused(what, remapTo(rig, playing.mapping.streamID, 40), code, reason);
        before.expectRefused(what, Control::toJSON(replaceWith(rig, playing.mapping.streamID, kPlaying)), code, reason);
    };
    writeStreams({playing, receiver("By hand", kOther, 2)});
    refuseAll("an edited file", Code::kFileChanged, "aes67ctl reload");
    CHECK(countsIn(rig.reload()) == "1 0 1 0", "the edit isn't lost");
    CHECK(placesIn(rig.ask(Control::toJSON(addReceive(rig, kExtra)))) == std::string(kExtra) + " 4+2", "then it works");

    const std::string good = textOf(streamsPath());
    writeFile(streamsPath(), good.substr(0, good.size() / 2));
    refuseAll("a damaged file", Code::kFileNotReplaceable, "so no change can be saved in it");
    writeFile(streamsPath(), "{\"version\": \"9.0\", \"streams\": []}");
    refuseAll("a file of a newer version", Code::kFileNotReplaceable, "version \"9.0\"");
    writeFile(streamsPath(), good);
    {
        const ConfigLock lock(streamsPath(), std::chrono::milliseconds(0));
        CHECK(lock.state() == ConfigLock::State::Held, "the test should have the lock");
        refuseAll("another program's change", Code::kFileBusy, "Try again");
    }
    CHECK(wasApplied(rig.ask(Control::toJSON(addReceive(rig, "239.69.91.5")))), "then it works again");
}

void testFailedSave() {
    std::cout << "If the file can't be written, the change stays and the result says so" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    writeStreams({playing});
    Rig rig;
    const std::string file = textOf(streamsPath());
    // Nobody can replace such a file, root neither, but it can be read
    CHECK(chflags(streamsPath().c_str(), UF_IMMUTABLE) == 0, "can't protect the file");
    const JsonValue added = rig.ask(Control::toJSON(addReceive(rig, kExtra)));
    CHECK(wasApplied(added) && !wasSaved(added) && added.find("saved") && !textIn(added, "saveProblem").empty(),
          "it says why it isn't saved: " << added.dump(0));
    CHECK(rig.manager().getStreamCount() == 2 && textOf(streamsPath()) == file, "the stream runs, and the file is as it was");
    const JsonValue removed = remove(rig, idsIn(added));
    CHECK(wasApplied(removed) && !wasSaved(removed) && rig.manager().getStreamCount() == 1, "so does a removal");
    CHECK(wasApplied(rig.ask(Control::toJSON(addReceive(rig, kExtra)))), "a second change is still taken");
    const JsonValue moved = move(rig, playing.mapping.streamID, 40);
    CHECK(wasApplied(moved) && !wasSaved(moved) && !textIn(moved, "saveProblem").empty() &&
              firstChannelIn(rig.read(Control::kStreamsPropertySelector), playing.mapping.streamID) == 40,
          "so does a move: " << moved.dump(0));
    const JsonValue replaced = replace(rig, playing.mapping.streamID, kPlaying, 4);
    CHECK(wasApplied(replaced) && !wasSaved(replaced) && placesIn(replaced) == std::string(kPlaying) + " 40+4",
          "so does a replacement: " << replaced.dump(0));
    CHECK(chflags(streamsPath().c_str(), 0) == 0, "can't take the protection away");
    const JsonValue saved = rig.ask(Control::toJSON(addReceive(rig, kOther)));
    CHECK(wasSaved(saved) && savedIDs().size() == 3, "the next save has all of them: " << saved.dump(0));
    CHECK(isAt(rig, playing.mapping.streamID, 40), "and the move");
}

// ---------------------------------------------------------------------------
// While other things happen
// ---------------------------------------------------------------------------

void testWritesWhileTheStreamsAreLocked() {
    std::cout << "Writing a change, and reading, never wait for the streams" << std::endl;
    writeStreams({});
    Rig rig;
    const std::string add = Control::makeRequest(rig.key, "add", Control::toJSON(addSend(rig, nullptr, 16)));
    const std::string second = Control::makeRequest(rig.key, "second", Control::toJSON(addReceive(rig, kExtra)));
    {
        std::lock_guard<std::mutex> hold(rig.manager().streamsMutexForTesting());
        mustFinish("writing and reading", [&] {
            CHECK(rig.write(add) == kAudioHardwareNoError && rig.write(second) == kAudioHardwareNoError, "both are taken");
            for (const auto selector : {Control::kInfoPropertySelector, Control::kStatusPropertySelector,
                                        Control::kStreamsPropertySelector, Control::kDescriptionsPropertySelector,
                                        Control::kRequestsPropertySelector}) {
                CHECK(!rig.read(selector).empty(), "every message can be read");
            }
            return true;
        });
    }
    CHECK(wasApplied(rig.resultOf("add").value_or(JsonValue::object())), "then it runs: " << rig.results());
    CHECK(textIn(rig.resultOf("second").value_or(JsonValue::object()), "code") == Code::kListChanged,
          "the second one saw the list from before the first: " << rig.results());
}

void testTheOthersPlayOn() {
    std::cout << "Streams that don't change or only move lose no packet" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    const auto sending = sender("Sending", kSending, 0);
    writeStreams({playing, sending});
    Rig rig;
    startIO(rig);
    std::atomic<bool> done{false};
    std::atomic<uint32_t> packets{0};
    std::thread stageBox([&] {
        LoopbackSender out(kPlaying, rigPort, "lo0");
        SendPacer pacer;
        while (!done) {
            const uint32_t n = packets++;
            out.sendL24(static_cast<uint16_t>(n), 1000 + n * kFramesPerPacket, 2, 0.25f);
            pacer.wait();
        }
    });
    const StreamID playingID = playing.mapping.streamID;
    const StreamID sendingID = sending.mapping.streamID;
    CHECK(waitUntil([&] {
              return received(rig.manager(), playingID).packetsReceived > 50 &&
                     sent(rig.manager(), sendingID).packetsSent > 50;
          }),
          "both should run");
    for (int i = 0; i < 5; ++i) {
        const JsonValue in = rig.ask(Control::toJSON(addReceive(rig, kOther, 8)));
        const JsonValue out = rig.ask(Control::toJSON(addSend(rig, nullptr, 32)));
        auto ids = idsIn(in);
        if (!ids.empty()) {
            CHECK(countsIn(replace(rig, ids[0], kOther)) == "6 1 1 0", "round " << i << ": one of them is replaced");
        }
        for (const auto& id : idsIn(out)) ids.push_back(id);
        const JsonValue gone = remove(rig, ids);
        CHECK(countsIn(in) == "2 0 1 0" && countsIn(out) == "3 0 4 0" && countsIn(gone) == "2 5 0 0",
              "round " << i << ": " << countsIn(in) << ", " << countsIn(out) << ", " << countsIn(gone));
        const uint16_t first = i % 2 ? 0 : 1;
        CHECK(countsIn(move(rig, playingID, first)) == "2 0 0 0" && countsIn(move(rig, sendingID, first)) == "2 0 0 0" &&
                  isAt(rig, playingID, first) && isAt(rig, sendingID, first),
              "round " << i << ": both move");
    }
    done = true;
    stageBox.join();
    // The counters start at 0 with each start of a stream
    CHECK(waitUntil([&] { return received(rig.manager(), playingID).packetsReceived == packets.load(); }),
          "it should have all " << packets << " packets, but has "
                                << received(rig.manager(), playingID).packetsReceived);
    CHECK(received(rig.manager(), playingID).packetsLost == 0, "none is lost");
    CHECK(sent(rig.manager(), sendingID).packetsSkipped == 0, "none is skipped");
    stopIO(rig);
}

// For ThreadSanitizer: what the IO thread, the receive threads and readers use
// while streams come and go
void testChangesDuringIO() {
    std::cout << "Changes while audio runs" << std::endl;
    const auto playing = receiver("Playing", kPlaying, 0);
    const auto sending = sender("Sending", kSending, 0);
    writeStreams({playing, sending});
    Rig rig;
    startIO(rig);
    duringIO(rig, playing, [&] {
        uint64_t before = 0;
        for (int i = 0; i < 8; ++i) {
            const JsonValue in = rig.ask(Control::toJSON(addReceive(rig, kOther)));
            const JsonValue out = rig.ask(Control::toJSON(addSend(rig, kExtra, i % 2 ? 2 : 10, i % 2 ? 4.0 : 1.0)));
            auto ids = idsIn(in);
            for (const auto& id : idsIn(out)) ids.push_back(id);
            const JsonValue gone = remove(rig, ids);
            CHECK(countsIn(in) == "2 0 1 0" && countsIn(out) == (i % 2 ? "3 0 1 0" : "3 0 2 0") &&
                      countsIn(gone) == (i % 2 ? "2 2 0 0" : "2 3 0 0"),
                  "round " << i << ": " << countsIn(in) << ", " << countsIn(out) << ", " << countsIn(gone));
            const auto counters = received(rig.manager(), playing.mapping.streamID);
            CHECK(counters.packetsLost == 0 && counters.packetsReceived >= before, "the stream that stays loses none");
            before = counters.packetsReceived;
            // Onto channels that others had a moment ago, and partly onto its own
            for (const uint16_t first : {1, 2, 0}) {
                CHECK(wasApplied(move(rig, playing.mapping.streamID, first)) &&
                          wasApplied(move(rig, sending.mapping.streamID, first)),
                      "round " << i << ": both move to " << first);
            }
            // The one that packets come to. Each second time the old one has to come back
            rig.manager().failNextReceiversForTesting(static_cast<size_t>(i % 2));
            CHECK(wasApplied(replace(rig, playing.mapping.streamID, kPlaying, i % 2 ? 4 : 2)) == (i % 2 == 0),
                  "round " << i << ": it is replaced, or stays");
            CHECK(receives(rig, playing.mapping.streamID), "round " << i << ": and receives");
            before = 0;  // it counts from its start
        }
        CHECK(waitUntil([&] { return received(rig.manager(), playing.mapping.streamID).packetsReceived > before; }),
              "and still receives");
    });
    stopIO(rig);
}

void testDeviceGoesWhileRequestsWait() {
    std::cout << "The device goes while changes run and wait" << std::endl;
    for (int i = 0; i < 6; ++i) {
        writeStreams({receiver("Playing", kPlaying, 0)});
        Rig rig;
        for (int k = 0; k < 4; ++k) {
            rig.write(Control::makeRequest(rig.key, "r" + std::to_string(k), Control::toJSON(addSend(rig, nullptr, 64))));
        }
        mustFinish("the end of the device", [&] {
            rig.device.reset();
            return true;
        });
        const size_t saved = savedIDs().size();
        CHECK(saved == 1 || saved == 9, "the file has all of a change or nothing of it, got " << saved);
    }
}

} // namespace

int main() {
    std::cout << "=== Tests of adding, replacing, removing and moving streams (#27) ===" << std::endl;
    if (!setUpRig("changes", rowPort(kChangesRtpRow, kFirstPort))) return EXIT_FAILURE;
    testAddReceive();
    testAddSend();
    testLatency();
    testRefusals();
    testPartsThatDoNotStart();
    testReplace();
    testOldInputsAreSilent();
    testReplaceRefusals();
    testReplaceOfStreamsThatDoNotRun();
    testRemove();
    testMoveRefusals();
    testMoveOfStreamsThatDoNotRun();
    testMoveOfAPart();
    testFileEditedMeanwhile();
    testFailedSave();
    testWritesWhileTheStreamsAreLocked();
    testTheOthersPlayOn();
    testChangesDuringIO();
    testDeviceGoesWhileRequestsWait();
    return finishRig();
}
