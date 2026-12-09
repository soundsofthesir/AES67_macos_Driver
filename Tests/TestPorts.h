//
// TestPorts.h
// AES67 macOS Driver
// Test ports per process. Each test binary has fixed ports (the table in
// Tests/CMakeLists.txt), and ctest's resource lock keeps two network tests
// of one ctest run apart. Two ctest runs at once, from two checkouts, can
// still start the same binary twice: both copies bind the same ports with
// SO_REUSEPORT and each receives the other's packets (#254).
//
// So each process claims a lane, and a binary's ports move by its lane
// times a stride (see each binary's row in the table). A process claims lane
// k by binding UDP 127.0.0.1 port kLaneLockPort + k without SO_REUSEADDR or
// SO_REUSEPORT and keeping the socket open: a second process can't bind the
// same port, and the kernel frees it when the process exits, however it
// exits. Lane 0 is the table's own ports. When every lane is taken, the
// process waits for one.
//

#pragma once

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

namespace AES67 {
namespace TestSupport {

inline constexpr int kTestPortLanes = 3;
inline constexpr uint16_t kLaneLockPort = 32760;  // 32760-32762, below every system-assigned port

namespace detail {

// A claimed lane and the socket that holds it
struct LaneClaim {
    int lane{-1};  // -1: every lane is taken
    int fd{-1};    // -1: no socket holds the lane
};

// A socket error other than a taken port gives lane 0 with no socket: the
// ports as they were before lanes.
inline LaneClaim tryClaimLane() {
    for (int lane = 0; lane < kTestPortLanes; ++lane) {
        const int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) {
            std::fprintf(stderr, "test port lane: socket failed (%s), using lane 0\n", std::strerror(errno));
            return {0, -1};
        }
        fcntl(fd, F_SETFD, FD_CLOEXEC);  // a child process must not hold the lane
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(kLaneLockPort + lane));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) return {lane, fd};
        const int error = errno;
        close(fd);
        if (error != EADDRINUSE) {
            std::fprintf(stderr, "test port lane: bind failed (%s), using lane 0\n", std::strerror(error));
            return {0, -1};
        }
    }
    return {};
}

inline int claimLane() {
    bool reported = false;
    for (;;) {
        const LaneClaim claim = tryClaimLane();
        if (claim.lane >= 0) return claim.lane;  // its socket stays open until the process exits
        if (!reported) {
            std::fprintf(stderr, "test port lane: all %d lanes are in use, waiting for one\n", kTestPortLanes);
            reported = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

} // namespace detail

/// This process's lane, 0 to kTestPortLanes - 1, claimed on first use.
inline int testPortLane() {
    static const int lane = detail::claimLane();
    return lane;
}

/// A port from the table moved to this process's lane.
inline uint16_t laneShiftedPort(int lane0Port, int laneStride) {
    return static_cast<uint16_t>(lane0Port + laneStride * testPortLane());
}

} // namespace TestSupport
} // namespace AES67
