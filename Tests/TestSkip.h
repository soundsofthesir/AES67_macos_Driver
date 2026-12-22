//
// TestSkip.h
// AES67 macOS Driver
// Checks that can't run on this machine (no network interface, say) are
// reported as skipped, not passed. The rest of the binary still runs, and a
// failure outranks a skip.
//

#pragma once

#include <iostream>
#include <string>

namespace AES67::TestSkip {

/// ctest reports a test that exits with this as skipped (SKIP_RETURN_CODE in
/// Tests/CMakeLists.txt; .github/scripts/run-two-copies.sh knows it too).
constexpr int kExitCode = 77;

inline int skippedCount = 0;

inline void skip(const std::string& reason) {
    ++skippedCount;
    std::cout << "  SKIPPED: " << reason << std::endl;
}

/// What main() returns.
inline int exitCode(int checksFailed) {
    if (checksFailed != 0) return 1;
    return skippedCount != 0 ? kExitCode : 0;
}

} // namespace AES67::TestSkip
