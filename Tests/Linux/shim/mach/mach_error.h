// Linux stand-in for <mach/mach_error.h>, for the portable test build only
#pragma once
#include <mach/thread_policy.h>

static inline const char* mach_error_string(kern_return_t) { return "not supported on Linux"; }
