/// @file ThreadGuard.h
/// @brief Keeps exceptions inside a background thread's loop.
///
/// An exception that leaves a std::thread body calls std::terminate. Inside
/// coreaudiod that stops audio for every client on the Mac (#113). Each
/// background loop runs one pass at a time through runGuarded(); a pass that
/// throws is logged, and the loop backs off and tries again.

#pragma once

#include "../Driver/DebugLog.h"
#include <chrono>
#include <exception>

namespace AES67 {

/// How long a loop waits after a pass threw, so a fault that repeats does not
/// spin the thread or flood the log.
constexpr std::chrono::milliseconds kThreadFaultBackoff{500};

/// Run one pass of `thread`'s loop.
/// @return false if the pass threw; the exception has been logged.
template <typename Body>
bool runGuarded(const char* thread, Body&& body) noexcept {
    try {
        body();
        return true;
    } catch (const std::exception& e) {
        AES67_LOGF("%s: thread pass failed (%s); retrying", thread, e.what());
    } catch (...) {
        AES67_LOGF("%s: thread pass failed; retrying", thread);
    }
    return false;
}

} // namespace AES67
