/// @file BrowseJson.cpp
/// @brief The lines of browse --json.

#include "BrowseJson.h"
#include "../../NetworkEngine/Control/ControlMessages.h"
#include "../../NetworkEngine/Json.h"
#include "../../NetworkEngine/LogText.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <algorithm>
#include <utility>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxProblem = 256;  // it can quote the description

std::string line(const char* kind, JsonValue value) {
    std::string text = JsonValue::object().add(kind, std::move(value)).dump(0);
    // A line break in a text is escaped, so these are only between the fields
    std::replace(text.begin(), text.end(), '\n', ' ');
    return text + "\n";
}

/// A text from the network. JSON can only have valid UTF-8.
JsonValue text(const std::string& value) { return JsonValue::string(Control::safeName(value)); }

}  // namespace

std::string streamLine(const DiscoveredSession& session, const std::string& networkInterface) {
    const SDPSession& sdp = session.sdp;
    JsonValue stream = JsonValue::object()
                           .add("name", text(sdp.sessionName))
                           .add("address", text(sdp.connectionAddress))
                           .add("port", JsonValue::number(int{sdp.port}))
                           .add("channels", JsonValue::number(int{sdp.numChannels}))
                           .add("sampleRate", JsonValue::number(uint64_t{sdp.sampleRate}))
                           .add("sender", text(session.sourceAddress));
    std::string problem;
    // The driver takes no request that isn't valid UTF-8
    const bool isReadable = Control::isUtf8(session.sdpText);
    if (!isReadable) {
        stream.add("problem", JsonValue::string("its description isn't valid UTF-8 text"));
    } else if (!Setup::buildAnnouncedReceive(sdp, networkInterface, 0, &problem)) {
        stream.add("problem", text(forLog(problem, kMaxProblem)));
    } else if (!Setup::isDeviceRate(sdp.sampleRate)) {
        stream.add("problem", JsonValue::string("the device can't run at " + Setup::rateText(sdp.sampleRate)));
    }
    if (isReadable) stream.add("sdp", JsonValue::string(session.sdpText));
    return line("stream", std::move(stream));
}

std::string unreadableLine(const std::string& name, const UnreadableStream& stream) {
    return line("unreadable", JsonValue::object()
                                  .add("name", text(name))
                                  .add("sender", text(stream.sourceAddress))
                                  .add("problem", text(unreadableText(stream.problem))));
}

std::string silentLine(const DanteDevice& device) {
    JsonValue addresses = JsonValue::array();
    for (const auto& address : device.addresses) addresses.push(text(address));
    return line("silent", JsonValue::object()
                              .add("name", text(device.name))
                              .add("addresses", std::move(addresses)));
}

std::string deniedLine() { return line("denied", JsonValue::boolean(true)); }

}  // namespace Ctl
}  // namespace AES67
