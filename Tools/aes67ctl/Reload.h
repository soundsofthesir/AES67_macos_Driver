/// @file Reload.h
/// @brief Has the running driver read streams.json again without a restart of
/// Core Audio (#27, Docs/ControlChannel-Plan.md).

#pragma once

#include "LiveStatus.h"
#include "../../NetworkEngine/Control/ControlRequests.h"
#include "../../NetworkEngine/StreamConfig.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// What Core Audio answered to a request
enum class RequestAnswer {
    Taken,
    WrongKey,
    Failed,
};

/// What reloadStreams() asks this Mac. Tests pass their own.
struct ReloadSources {
    std::function<PropertyText(uint32_t selector)> read;
    /// The text of the key file. nullopt, with the reason, if it can't be read
    std::function<std::optional<std::string>(std::string* problem)> readKey;
    std::function<RequestAnswer(const std::string& request)> write;
    std::function<std::string()> newID;
    std::function<void(std::chrono::milliseconds)> sleep;
};

struct ReloadAnswer {
    enum class State {
        Unavailable,  ///< the driver was asked nothing: it is older, or takes no changes
        Applied,
        Refused,   ///< the driver didn't do it, and `problem` is its reason
        NoAnswer,  ///< the driver may still do it
    };
    State state{State::Unavailable};
    std::string problem;            ///< why it isn't Applied, for the user
    Control::CommandResult result;  ///< if Applied
};

/// Asks the driver for a reload and waits up to 10 s for its result. It never
/// asks a second time, except when the driver refused the key: that is new
/// after each restart of Core Audio.
ReloadAnswer reloadStreams(const ReloadSources& sources);

/// What an applied reload did, a line each.
std::vector<std::string> reloadLines(const Control::CommandResult& result);

/// Whether what a command set up needs a restart after this reload too. Other
/// settings that wait for one don't: reloadLines() names them.
/// @param setsUpPtp the command wants the driver to use ptp.json as it is now
bool stillNeedsRestart(const Control::CommandResult& result, bool setsUpPtp);

/// What the device tells apps about its output now
struct OutputLatency {
    uint32_t frames{0};
    double sampleRate{0.0};
};

/// The warning before a reload that makes the device's output latency longer,
/// as Core Audio may then stop the device's sound for a moment. "" if no send
/// stream in `entries` has packets longer than the latency the device has now.
std::string longerPacketsText(const std::vector<SavedStreamEntry>& entries, const std::optional<OutputLatency>& now);

}  // namespace Ctl
}  // namespace AES67
