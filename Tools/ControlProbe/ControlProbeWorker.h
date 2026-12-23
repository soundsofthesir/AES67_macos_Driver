//
// ControlProbeWorker.h
// AES67 macOS Driver - issue #27, step 0 of Docs/ControlChannel-Plan.md
//

#pragma once

#include <string>
#include <vector>

namespace ControlProbe {

/// Runs one part of the test as the user with this ID, and prints what it
/// found as "key=value" lines. macOS ends the process after `limitSeconds`.
int runWorker(const std::string& uid, unsigned limitSeconds, const std::vector<std::string>& args);

/// The Mach service that the probe's LaunchDaemon offers. It answers each
/// message with the user ID of the sender, and never returns.
[[noreturn]] int runService();

}  // namespace ControlProbe
