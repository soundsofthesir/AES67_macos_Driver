/// @file RunCommand.h
/// @brief Runs the command line tools that aes67ctl reads.

#pragma once

#include <chrono>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// Run `argv` (no shell) and return its exit status, with stdout in `output`.
/// -1 if it can't be started or ends by a signal.
/// @param limit How long it may take until its output ends. It is then killed,
///        and the result is -1. 0 is no limit.
int run(const std::vector<std::string>& argv, std::string* output = nullptr,
        std::chrono::milliseconds limit = std::chrono::milliseconds(0));

}  // namespace Ctl
}  // namespace AES67
