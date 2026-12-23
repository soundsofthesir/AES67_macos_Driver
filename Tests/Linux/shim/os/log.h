// Linux stand-in for <os/log.h>, for the portable test build only. Info
// messages go to stderr so test output still shows what the driver logged;
// AES67_QUIET_LOG=1 (set by Tests/Fuzz/run-fuzzers.sh) drops them.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>

typedef void* os_log_t;
// An enum, as on macOS: a number doesn't convert to it
enum os_log_type_t : uint8_t { OS_LOG_TYPE_DEFAULT = 0x00, OS_LOG_TYPE_INFO = 0x01, OS_LOG_TYPE_ERROR = 0x10 };

static inline os_log_t os_log_create(const char*, const char*) { return nullptr; }

static inline void aes67_shim_log(const char* message) {
    static const bool quiet = std::getenv("AES67_QUIET_LOG") != nullptr;
    if (!quiet) {
        std::fprintf(stderr, "[log] %s\n", message);
    }
}

#define os_log_info(log, format, message) aes67_shim_log(message)
#define os_log_error(log, format, ...) ((void)0)
#define os_log(log, format, message) aes67_shim_log(message)
