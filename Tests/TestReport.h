//
// TestReport.h
// AES67 macOS Driver
// Counts and prints what a small test binary finds wrong.
//

#pragma once

#include <iostream>
#include <string>

namespace AES67::TestReport {

inline int problemsFound = 0;

inline void problem(const std::string& description) {
    ++problemsFound;
    std::cerr << "FAIL: " << description << std::endl;
}

/// Prints the outcome. What main() returns.
inline int finish() {
    if (problemsFound == 0) {
        std::cout << "No problems found" << std::endl;
        return 0;
    }
    std::cout << problemsFound << " problem(s) found" << std::endl;
    return 1;
}

} // namespace AES67::TestReport
