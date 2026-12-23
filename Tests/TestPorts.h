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
// TestPtpTimeReceiver claims its lanes on ports of its own (kLaneLockPort).
// CI runs two copies of it beside two copies of TestPtpClockSource, and four
// processes would not fit in one set of three lanes. The two binaries' ports
// differ in every lane, so they may hold the same one.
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
#include <string>
#include <thread>

namespace AES67 {
namespace TestSupport {

inline constexpr int kTestPortLanes = 3;
// The first of kTestPortLanes ports, below every system-assigned port:
// 32760-32762, and 32763-32765 for TestPtpTimeReceiver (Tests/CMakeLists.txt)
#ifndef AES67_TEST_LANE_LOCK_PORT
#define AES67_TEST_LANE_LOCK_PORT 32760
#endif
inline constexpr uint16_t kLaneLockPort = AES67_TEST_LANE_LOCK_PORT;
inline constexpr std::chrono::minutes kLaneWaitLimit{5};

// How far one lane moves a binary's ports. Each stride is at least the span
// of ports the lane-0 row uses, so lanes never overlap, and the top lane
// stays clear of the next row (Tests/CMakeLists.txt).
inline constexpr int kRtpLaneStride = 300;                // 14000, 15000, 16000, 17000, 18000, 22000, 23000 and 24000 rows: under 300 ports each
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

/// A temp file or directory for this process: $TMPDIR (or /tmp/), then
/// "<prefix>lane<k>_<name>". Two copies running at once hold different lanes,
/// so neither reads, overwrites or deletes the other's file, whose streams
/// carry the other lane's ports.
inline std::string laneTempPath(const std::string& prefix, const std::string& name) {
    const char* tmp = std::getenv("TMPDIR");
    return std::string(tmp ? tmp : "/tmp/") + prefix + "lane" + std::to_string(testPortLane()) + "_" + name;
}

/// A port from the table moved to a lane.
inline uint16_t laneShiftedPort(int lane0Port, int laneStride, int lane) {
    return static_cast<uint16_t>(lane0Port + laneStride * lane);
}

/// A port from the table moved to this process's lane.
inline uint16_t laneShiftedPort(int lane0Port, int laneStride) {
    return laneShiftedPort(lane0Port, laneStride, testPortLane());
}

// A row of the table: the ports a binary (or the PTP and SAP tests) may use
// in lane 0, how far a lane moves them, and the first port its top lane must
// stay below. TestCriticalPathRegressions checks that no two rows' lanes
// overlap, and rowPort() refuses a port outside its row.
struct PortRow {
    const char* what;
    int first;
    int last;
    int stride;
    int limit;
};
inline constexpr PortRow kChangesRtpRow{"TestChanges RTP", 13000, 13299, kRtpLaneStride, 14000};
inline constexpr PortRow kReloadRtpRow{"TestReload RTP", 14000, 14299, kRtpLaneStride, 15000};
inline constexpr PortRow kIntegrationAudioPathRtpRow{"TestIntegrationAudioPath RTP", 15000, 15299, kRtpLaneStride, 16000};
inline constexpr PortRow kLoadTestRtpRow{"LoadTest RTP", 16000, 16299, kRtpLaneStride, 17000};
inline constexpr PortRow kStreamRecoveryRtpRow{"TestStreamRecovery RTP", 17000, 17299, kRtpLaneStride, 18000};
inline constexpr PortRow kControlChannelRtpRow{"TestControlChannel RTP", 18000, 18299, kRtpLaneStride, 19000};
inline constexpr PortRow kSapRow{"SAP", 19875, 19894, kSapLaneStride, 20000};
inline constexpr PortRow kClockRecoveryRtpRow{"TestClockRecovery RTP", 22000, 22299, kRtpLaneStride, 23000};
inline constexpr PortRow kHalExceptionsRtpRow{"TestHalExceptions RTP", 23000, 23299, kRtpLaneStride, 24000};
inline constexpr PortRow kTxMediaClockRtpRow{"TestTxMediaClock RTP", 24000, 24299, kRtpLaneStride, 25000};
inline constexpr PortRow kCriticalPathRtpRow{"TestCriticalPathRegressions RTP", 25000, 26999, kCriticalPathRtpLaneStride,
                                             31319};
inline constexpr PortRow kPtpRow{"PTP", 31319, 31348, kPtpLaneStride, kLaneLockPort};
inline constexpr PortRow kPortRows[] = {kIntegrationAudioPathRtpRow, kLoadTestRtpRow,     kSapRow,
                                        kClockRecoveryRtpRow,        kHalExceptionsRtpRow, kTxMediaClockRtpRow,
                                        kCriticalPathRtpRow,         kPtpRow,             kStreamRecoveryRtpRow,
                                        kControlChannelRtpRow,       kReloadRtpRow,        kChangesRtpRow};

/// A lane-0 port from a row, moved to this process's lane. A port outside
/// the row would land in another row's lanes, so the test stops there.
inline uint16_t rowPort(const PortRow& row, int lane0Port) {
    if (lane0Port < row.first || lane0Port > row.last) {
        std::fprintf(stderr, "test port %d is outside the %s row, %d-%d (Tests/TestPorts.h)\n", lane0Port, row.what,
                     row.first, row.last);
        std::exit(EXIT_FAILURE);
    }
    return laneShiftedPort(lane0Port, row.stride);
}

} // namespace TestSupport
} // namespace AES67
