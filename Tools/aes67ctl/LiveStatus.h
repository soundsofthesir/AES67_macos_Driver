/// @file LiveStatus.h
/// @brief Reads the running driver's own status over its control channel (#27).

#pragma once

#include "../../NetworkEngine/Control/ControlMessages.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace AES67 {
namespace Ctl {

/// One of the driver's properties that hold a message.
struct PropertyText {
    enum class State {
        Missing,  ///< there is no driver, or it doesn't have the property
        Failed,   ///< it has, but Core Audio gave no text
        Read,
    };
    State state{State::Missing};
    std::string text;  ///< if Read
};

/// What readLiveStatus() asks this Mac. Tests pass their own.
struct LiveSources {
    std::function<PropertyText(uint32_t selector)> read;
    std::function<void(std::chrono::milliseconds)> sleep;
};

struct LiveStatus {
    Control::DriverStatus status;
    Control::StreamList list;
    bool canReload{false};  ///< the driver takes `aes67ctl reload`
};

/// Neither is set for a driver from before the control channel. `problem` says
/// why a newer one's status can't be used, to follow "driver ".
struct LiveAnswer {
    std::optional<LiveStatus> live;
    std::string problem;
};

/// The driver makes its status only while someone reads it, so the first one
/// after a pause is old. The first one after a restart is from before PTP and
/// the streams had started. So this reads until the driver makes the next one.
/// It waits 3 s at most for that, usually less than 1 s, plus the time that
/// Core Audio takes for each read. A message with a field missing or of the
/// wrong type isn't used at all: guessed values could hide a fault. Unknown
/// fields are ignored.
LiveAnswer readLiveStatus(const LiveSources& sources);

/// Whether "aesi" lists this command.
bool hasCommand(const JsonValue& info, const std::string& name);

}  // namespace Ctl
}  // namespace AES67
