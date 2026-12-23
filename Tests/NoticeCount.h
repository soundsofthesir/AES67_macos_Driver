//
// NoticeCount.h
// AES67 macOS Driver
// Counts the driver's log lines at notice level, which macOS keeps on disk.
// For one source file of a test binary: it takes the place of a system function.
//

#pragma once

#include "../Driver/DebugLog.h"
#include <atomic>
#include <dlfcn.h>
#include <os/log.h>

namespace AES67::TestSupport {

inline std::atomic<int> noticesLogged{0};

} // namespace AES67::TestSupport

// The log macros ask this first, then format the text
extern "C" bool os_log_type_enabled(os_log_t log, os_log_type_t type) {
    constexpr os_log_type_t kNotice = 0;  // OS_LOG_TYPE_DEFAULT
    if (type == kNotice && log == AES67::Debug::Logger()) ++AES67::TestSupport::noticesLogged;
    static const auto real =
        reinterpret_cast<bool (*)(os_log_t, os_log_type_t)>(dlsym(RTLD_NEXT, "os_log_type_enabled"));
    return real(log, type);
}
