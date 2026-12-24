/// @file ExitWithCoreAudio.h
/// @brief Ends the driver's process as soon as Core Audio has gone (#667).

#pragma once

#include "DebugLog.h"
#include <chrono>
#include <csignal>
#include <dispatch/dispatch.h>
#include <mutex>
#include <unistd.h>

namespace AES67 {

/// How long the process waits for a save before it ends all the same.
constexpr std::chrono::milliseconds kExitSaveWait{500};

/// Call once in the process that Core Audio runs the driver in.
///
/// Apple's AudioServerPlugIn.h says that a plug-in runs in a process of its
/// own, apart from the system daemon. Seen so on macOS 26 and 27, not checked
/// on 13 to 15. That process is macOS's own helper. When coreaudiod ends, launchd sends the helper SIGTERM. If audio IO ran at
/// that moment, the helper still holds an XPC transaction, so it doesn't end
/// until launchd kills it 5 seconds later. Seen on macOS 27.3.1, also with
/// libASPL's example driver.
/// Until then it would send every stream a second time, next to the new
/// process. So the driver ends it: nothing in it is of use without coreaudiod.
///
/// This says no goodbye for the streams, on purpose. The new process announces
/// the same streams about 0.1 s later, and a goodbye that came after that would
/// remove them from the receivers' lists.
///
/// @param writing Held while a file is written. Taken first and kept, so that
///        a save is whole and leaves no temporary file.
inline void exitWithCoreAudio(std::timed_mutex& writing) {
    // Sees the signal whatever its disposition is, which stays libxpc's own.
    // Never released: it lasts as long as the process
    static dispatch_source_t terminated = nullptr;
    if (terminated) return;
    terminated = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
                                        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    if (!terminated) {
        AES67_LOG("No signal source: the driver can go on sending for 5 s after Core Audio has gone");
        return;
    }
    std::timed_mutex* const held = &writing;
    dispatch_source_set_event_handler(terminated, ^{
      const bool saved = held->try_lock_for(kExitSaveWait);
      AES67_NOTICEF("Core Audio has gone: the driver ends%s", saved ? "" : ", though a save isn't done");
      // Not exit(): it would destroy what the other threads still use
      _exit(0);
    });
    dispatch_resume(terminated);
}

} // namespace AES67
