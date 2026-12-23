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

/// Which of setup's options --no-ptp makes useless, or "".
inline std::string ignoredPtpOptions(const Args& args) {
    if (!args.has("--no-ptp")) return "";
    const bool domain = !args.all("--ptp-domain").empty();
    const bool hybrid = args.has("--ptp-hybrid");
    if (domain && hybrid) return "--ptp-domain and --ptp-hybrid are ignored with --no-ptp";
    if (domain) return "--ptp-domain is ignored with --no-ptp";
    return hybrid ? "--ptp-hybrid is ignored with --no-ptp" : "";
}

/// What is wrong with setup's options, or "". Without --send and --receive it
/// sets up only PTP, so options for a stream would do nothing. A group that is
/// given but empty, as from a script's unset variable, is still an error.
inline std::string setupProblem(const Args& args) {
    if (!args.value("--send").empty() || !args.value("--receive").empty()) return "";
    if (!args.all("--send").empty() || !args.all("--receive").empty()) return "give --send, --receive or both";
    for (const char* option : {"--send-channels", "--receive-channels", "--port", "--ttl"}) {
        if (!args.all(option).empty()) return std::string(option) + " needs --send or --receive";
    }
    return ignoredPtpOptions(args);
}

/// The setup command `args` gave, without its receive stream: what to run to
/// keep the saved one. "" if nothing is left for it to do.
inline std::string commandWithoutReceive(const Args& args) {
    const bool sends = !args.value("--send").empty();
    const bool ptpOn = !args.has("--no-ptp");
    if (!sends && !ptpOn) return "";
    std::string command = "sudo aes67ctl setup";
    const auto addValue = [&](const char* option) {
        if (const std::string value = args.value(option); !value.empty()) command += std::string(" ") + option + " " + value;
    };
    const auto addFlag = [&](const char* option) {
        if (args.has(option)) command += std::string(" ") + option;
    };
    addValue("--interface");
    if (sends) {
        for (const char* option : {"--send", "--send-channels", "--port", "--ttl"}) addValue(option);
        addFlag("--no-default-output");
    }
    if (ptpOn) {
        addValue("--ptp-domain");
        addFlag("--ptp-hybrid");
    }
    addFlag("--no-ptp");
    addFlag("--no-restart");
    return command;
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
/// streams `left` sends it, or "". Until Core Audio restarts, the driver still sends.
inline std::string silentOutputText(const std::vector<SavedStreamEntry>& left, bool isDefaultOutput, bool isRestarted) {
    if (!isDefaultOutput || Setup::hasEnabledSend(left)) return "";
    return std::string("AES67 Device is still the default output, and ") + (isRestarted ? "" : "after the restart ") +
           "no send stream carries it. To hear the Mac again, choose another output in System Settings > Sound";
}

}  // namespace Ctl
}  // namespace AES67
