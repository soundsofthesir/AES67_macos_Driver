/// @file OwnVariables.h
/// @brief The variables "AES67_..." that move aes67ctl's files, for its tests.

#pragma once

#include <unistd.h>
#include <cstdlib>
#include <string>
#include <vector>

extern char** environ;

namespace AES67 {
namespace Ctl {

/// Removes every variable whose name starts with "AES67_" if `user` is root.
/// Any program of a logged-in user can set variables for the others, and one of
/// these names a command to run. Call it before another thread starts.
inline void dropOwnVariables(uid_t user) {
    if (user != 0) return;
    std::vector<std::string> names;
    for (char** entry = environ; entry && *entry; ++entry) {
        const std::string text = *entry;
        if (text.rfind("AES67_", 0) == 0) names.push_back(text.substr(0, text.find('=')));
    }
    for (const auto& name : names) unsetenv(name.c_str());
}

}  // namespace Ctl
}  // namespace AES67
