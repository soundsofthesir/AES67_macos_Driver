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
// process waits for one, and gives up after kLaneWaitLimit.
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
#include <cstdlib>
#include <cstring>
#include <thread>

namespace AES67 {
namespace TestSupport {

inline constexpr int kTestPortLanes = 3;
inline constexpr uint16_t kLaneLockPort = 32760;  // 32760-32762, below every system-assigned port
inline constexpr std::chrono::minutes kLaneWaitLimit{5};

// How far one lane moves a binary's ports. Each stride is at least the span
// of ports the lane-0 row uses, so lanes never overlap, and the top lane
// stays clear of the next row (Tests/CMakeLists.txt).
inline constexpr int kRtpLaneStride = 300;                // 15000, 22000, 23000 and 24000 rows: under 300 ports each
inline constexpr int kCriticalPathRtpLaneStride = 2000;  // 25000-26999, lanes 1 and 2 in 27000-30999
inline constexpr int kPtpLaneStride = 30;                 // the three PTP pairs at 31319-31348
inline constexpr int kSapLaneStride = 20;                 // the two SAP ports at 19875 and 19885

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
    const auto giveUp = std::chrono::steady_clock::now() + kLaneWaitLimit;
    bool reported = false;
    for (;;) {
        const LaneClaim claim = tryClaimLane();
        if (claim.lane >= 0) return claim.lane;  // its socket stays open until the process exits
        if (std::chrono::steady_clock::now() >= giveUp) {
            std::fprintf(stderr,
                         "test port lane: all %d lanes (UDP 127.0.0.1:%d-%d) stayed in use for %d minutes. "
                         "Other copies of the test binaries are running; stop them and run again.\n",
                         kTestPortLanes, kLaneLockPort, kLaneLockPort + kTestPortLanes - 1,
                         static_cast<int>(kLaneWaitLimit.count()));
            std::exit(EXIT_FAILURE);
        }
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

/// A port from the table moved to a lane.
inline uint16_t laneShiftedPort(int lane0Port, int laneStride, int lane) {
    return static_cast<uint16_t>(lane0Port + laneStride * lane);
}

/// A port from the table moved to this process's lane.
inline uint16_t laneShiftedPort(int lane0Port, int laneStride) {
    return laneShiftedPort(lane0Port, laneStride, testPortLane());
}

} // namespace TestSupport
} // namespace AES67
