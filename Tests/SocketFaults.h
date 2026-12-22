//
// SocketFaults.h
// AES67 macOS Driver
// Makes setsockopt(), sendmsg() and poll() fail on request, for the code linked into
// the test binary. The definitions here take the place of the system's, and
// pass every other call on to them. Include in one source file per binary.
//

#pragma once

#include <dlfcn.h>
#include <poll.h>
#include <sys/socket.h>
#include <atomic>
#include <cerrno>

namespace AES67 {
namespace TestSupport {

inline std::atomic<int> refusedOptionLevel{-1};
inline std::atomic<int> refusedOption{-1};
inline std::atomic<int> sendFailuresLeft{0};
inline std::atomic<int> sendFailureError{0};
inline std::atomic<int> sendCalls{0};
inline std::atomic<bool> pollFails{false};
inline std::atomic<short> pollEvents{0};
inline std::atomic<int> pollCalls{0};

/// setsockopt() refuses this option while it is in scope.
struct RefuseOption {
    RefuseOption(int level, int option) {
        refusedOptionLevel = level;
        refusedOption = option;
    }
    ~RefuseOption() { refusedOptionLevel = refusedOption = -1; }
};

/// The next `count` calls of sendmsg() fail with `error`.
inline void failSends(int count, int error) {
    sendCalls = 0;
    sendFailureError = error;
    sendFailuresLeft = count;
}

/// While it is in scope, poll() returns at once: with `events` on the first
/// descriptor, or failing with EINVAL if `events` is 0.
struct FailPolls {
    explicit FailPolls(short events) {
        pollEvents = events;
        pollCalls = 0;
        pollFails = true;
    }
    ~FailPolls() { pollFails = false; }
};

} // namespace TestSupport
} // namespace AES67

extern "C" int setsockopt(int fd, int level, int option, const void* value, socklen_t length) {
    using namespace AES67::TestSupport;
    if (level == refusedOptionLevel && option == refusedOption) {
        errno = ENOPROTOOPT;
        return -1;
    }
    static const auto real = reinterpret_cast<int (*)(int, int, int, const void*, socklen_t)>(dlsym(RTLD_NEXT, "setsockopt"));
    return real(fd, level, option, value, length);
}

extern "C" ssize_t sendmsg(int fd, const struct msghdr* message, int flags) {
    using namespace AES67::TestSupport;
    ++sendCalls;
    if (sendFailuresLeft > 0) {
        --sendFailuresLeft;
        errno = sendFailureError;
        return -1;
    }
    static const auto real = reinterpret_cast<ssize_t (*)(int, const struct msghdr*, int)>(dlsym(RTLD_NEXT, "sendmsg"));
    return real(fd, message, flags);
}

extern "C" int poll(struct pollfd* fds, nfds_t count, int timeout) {
    using namespace AES67::TestSupport;
    ++pollCalls;
    if (pollFails && count > 0) {
        fds[0].revents = pollEvents;
        if (fds[0].revents != 0) return 1;
        errno = EINVAL;
        return -1;
    }
    static const auto real = reinterpret_cast<int (*)(struct pollfd*, nfds_t, int)>(dlsym(RTLD_NEXT, "poll"));
    return real(fds, count, timeout);
}
