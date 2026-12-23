/// @file SetupPlan.h
/// @brief What `aes67ctl setup` does with its options, and what `remove` says
/// of the default output, as pure functions (#590).

#pragma once

#include "Args.h"
#include "../../NetworkEngine/StreamSetup.h"
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// What is wrong with setup's options, or "". Without --send and --receive it
/// sets up only PTP, so options for a stream would do nothing. A group that is
/// given but empty, as from a script's unset variable, is still an error.
inline std::string setupProblem(const Args& args) {
    if (!args.value("--send").empty() || !args.value("--receive").empty()) return "";
    if (!args.all("--send").empty() || !args.all("--receive").empty()) return "give --send, --receive or both";
    for (const char* option : {"--send-channels", "--receive-channels", "--port", "--ttl"}) {
        if (!args.all(option).empty()) return std::string(option) + " needs --send or --receive";
    }
    return "";
}

/// What setup does with the Mac's default output.
enum class OutputStep {
    Leave,
    Set,
    ChooseAfterRestart,  ///< --no-restart: the user has to choose it later
};

/// Only a send stream carries the Mac's sound. Without one, the default
/// output stays as it is, or the Mac would go silent.
inline OutputStep outputStep(const Args& args) {
    if (args.value("--send").empty() || args.has("--no-default-output")) return OutputStep::Leave;
    return args.has("--no-restart") ? OutputStep::ChooseAfterRestart : OutputStep::Set;
}

/// What `remove` says if the Mac still plays to the device and none of the
/// streams `left` sends it, or "".
inline std::string silentOutputText(const std::vector<SavedStreamEntry>& left, bool isDefaultOutput) {
    if (!isDefaultOutput || Setup::hasEnabledSend(left)) return "";
    return "AES67 Device is still the default output, and no send stream carries it. To hear the Mac again, choose "
           "another output in System Settings > Sound";
}

}  // namespace Ctl
}  // namespace AES67
