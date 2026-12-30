#!/usr/bin/env bash
# Builds and runs the unit tests that don't need Core Audio, libASPL or
# macOS-only socket options, on Linux, with AddressSanitizer and
# UndefinedBehaviorSanitizer. CI runs this; the full suite runs on macOS
# through CMake/ctest.
#
# The source lists mirror the targets in Tests/CMakeLists.txt. Add a test here
# when it builds without Apple headers beyond the stand-ins in shim/. A test
# leaves out its checks that need macOS (Tests/TestSkip.h). One with nothing
# useful to run here is only compiled, so that a compile error still shows.
#
# Needs the libuuid headers (Debian/Ubuntu: uuid-dev) for Shared/Types.h, and
# libcurl with its headers (libcurl4-openssl-dev) for aes67ctl.
#
# Usage: Tests/Linux/run-portable-tests.sh [build-dir]   (CXX picks the compiler)
#        COVERAGE=1 ... adds llvm-cov instrumentation and writes one .profraw
#        per test into the build dir (ci.yml merges them).

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SHIM="$ROOT/Tests/Linux/shim"
OUT="${1:-$ROOT/build-linux}"
CXX="${CXX:-g++}"
mkdir -p "$OUT"
# Absolute from here on: the tests run with $OUT as their working directory,
# and LLVM_PROFILE_FILE below must not be resolved a second time
OUT="$(cd "$OUT" && pwd)"

# F_FULLFSYNC is macOS-only; -1 makes that fcntl() fail, so StreamConfig
# falls back to fsync() as it would on a filesystem without full sync.
# shellcheck disable=SC2054  # the commas are inside -fsanitize=..., not separators
FLAGS=(-std=c++17 -g -O1 -Wall -Wextra -UNDEBUG
       -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
       -pthread -I"$ROOT" -I"$SHIM" -DF_FULLFSYNC=-1)

# COVERAGE=1 instruments every binary for llvm-cov (see ci.yml).
if [[ "${COVERAGE:-0}" == "1" ]]; then
    FLAGS+=(-fprofile-instr-generate -fcoverage-mapping)
fi

export ASAN_OPTIONS="detect_leaks=1:abort_on_error=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

failed=()
skipped=()
compiled=()

run() {
    local name="$1"; shift
    local sources=()
    for source in "$@"; do sources+=("$ROOT/$source"); done
    echo "::group::$name"
    if ! "$CXX" "${FLAGS[@]}" "${EXTRA_DEFS[@]}" "${sources[@]}" -o "$OUT/$name" "${EXTRA_LIBS[@]}"; then
        echo "BUILD FAILED: $name"
        failed+=("$name (build)")
    elif ! (cd "$OUT" && LLVM_PROFILE_FILE="$OUT/$name-%p.profraw" timeout 600 "./$name"); then
        local code=${PIPESTATUS[0]}  # the test's own exit code, before the "!"
        if ((code == 77)); then       # checks skipped, none failed (Tests/TestSkip.h)
            echo "CHECKS SKIPPED: $name"
            skipped+=("$name")
        else
            echo "TEST FAILED: $name"
            failed+=("$name")
        fi
    fi
    echo "::endgroup::"
}

# Compiles the sources and runs nothing
compile() {
    local name="$1"; shift
    local source built=1
    echo "::group::$name"
    for source in "$@"; do
        if ! "$CXX" "${FLAGS[@]}" "${EXTRA_DEFS[@]}" -fsyntax-only "$ROOT/$source"; then
            echo "BUILD FAILED: $name ($source)"
            built=0
        fi
    done
    if ((built)); then
        echo "COMPILED ONLY, NOT RUN: $name"
        compiled+=("$name")
    else
        failed+=("$name (build)")
    fi
    echo "::endgroup::"
}

EXTRA_LIBS=()
EXTRA_DEFS=()
run TestSDPParser       Tests/TestSDPParser.cpp Driver/SDPParser.cpp Shared/Types.cpp
run TestChannelMapper   Tests/TestChannelMapper.cpp NetworkEngine/StreamChannelMapper.cpp Shared/Types.cpp
run TestGeneratedStreamID Tests/TestGeneratedStreamID.cpp Shared/Types.cpp
run TestStreamConfig    Tests/TestStreamConfig.cpp NetworkEngine/Json.cpp NetworkEngine/StreamConfig.cpp \
                        NetworkEngine/NetworkUtils.cpp NetworkEngine/StreamChannelMapper.cpp \
                        Driver/SDPParser.cpp Shared/Types.cpp
run TestStreamsFile     Tests/TestStreamsFile.cpp NetworkEngine/StreamsFile.cpp NetworkEngine/Json.cpp \
                        NetworkEngine/StreamConfig.cpp NetworkEngine/NetworkUtils.cpp \
                        NetworkEngine/StreamChannelMapper.cpp Driver/SDPParser.cpp Shared/Types.cpp
run TestChannelAllocator Tests/TestChannelAllocator.cpp NetworkEngine/ChannelAllocator.cpp NetworkEngine/Json.cpp \
                        NetworkEngine/StreamChannelMapper.cpp Driver/SDPParser.cpp Shared/Types.cpp
run TestStreamLifecycle Tests/TestStreamLifecycle.cpp NetworkEngine/StreamChannelMapper.cpp Shared/Types.cpp
EXTRA_DEFS=(-DAES67_STREAM_MANAGER_TEST_HOOK)
run TestStreamAnnouncer Tests/TestStreamAnnouncer.cpp NetworkEngine/StreamAnnouncer.cpp \
                        NetworkEngine/SendDescription.cpp NetworkEngine/NetworkInterfaceDetection.cpp \
                        NetworkEngine/Discovery/SAPAnnouncer.cpp Driver/SDPParser.cpp Shared/Types.cpp
EXTRA_DEFS=("-DAES67_CONTROL_MESSAGES_DIR=\"$ROOT/Tests/ControlMessages\"")
run TestControlMessages Tests/TestControlMessages.cpp NetworkEngine/Control/ControlMessages.cpp \
                        NetworkEngine/Json.cpp NetworkEngine/StreamConfig.cpp \
                        NetworkEngine/NetworkUtils.cpp NetworkEngine/StreamChannelMapper.cpp \
                        Driver/SDPParser.cpp Shared/Types.cpp
run TestChangeRequests  Tests/TestChangeRequests.cpp NetworkEngine/Control/ChangeRequests.cpp \
                        NetworkEngine/Control/ControlRequests.cpp NetworkEngine/Control/ControlMessages.cpp \
                        NetworkEngine/Json.cpp Shared/Types.cpp
EXTRA_DEFS=()
run TestControlRequests Tests/TestControlRequests.cpp NetworkEngine/Control/ControlRequests.cpp \
                        NetworkEngine/Control/ControlMessages.cpp NetworkEngine/Json.cpp Shared/Types.cpp
run TestNewStreams      Tests/TestNewStreams.cpp NetworkEngine/NewStreams.cpp NetworkEngine/ChannelAllocator.cpp \
                        NetworkEngine/StreamSetup.cpp NetworkEngine/Json.cpp NetworkEngine/StreamConfig.cpp \
                        NetworkEngine/NetworkUtils.cpp NetworkEngine/StreamChannelMapper.cpp \
                        NetworkEngine/PTP/PtpSettings.cpp Driver/SDPParser.cpp Shared/Types.cpp
run TestStreamSetup     Tests/TestStreamSetup.cpp NetworkEngine/StreamSetup.cpp NetworkEngine/Json.cpp \
                        NetworkEngine/StreamConfig.cpp NetworkEngine/NetworkUtils.cpp \
                        NetworkEngine/StreamChannelMapper.cpp NetworkEngine/PTP/PtpSettings.cpp \
                        Driver/SDPParser.cpp Shared/Types.cpp
EXTRA_LIBS=(-lcurl)
EXTRA_DEFS=("-DAES67_CONTROL_MESSAGES_DIR=\"$ROOT/Tests/ControlMessages\"")
run TestAes67ctl       Tests/TestAes67ctl.cpp Tools/aes67ctl/Args.cpp Tools/aes67ctl/Browse.cpp \
                        Tools/aes67ctl/BrowseJson.cpp Tools/aes67ctl/Checks.cpp \
                        Tools/aes67ctl/Dante.cpp Tools/aes67ctl/HttpGet.cpp Tools/aes67ctl/LocalNetwork.cpp \
                        Tools/aes67ctl/Nmos.cpp Tools/aes67ctl/PacketProbe.cpp Tools/aes67ctl/PlayCheck.cpp \
                        Tools/aes67ctl/Ravenna.cpp Tools/aes67ctl/RunCommand.cpp Tools/aes67ctl/SendSdp.cpp \
                        NetworkEngine/SendDescription.cpp NetworkEngine/Control/ControlMessages.cpp \
                        NetworkEngine/ChannelAllocator.cpp NetworkEngine/Discovery/RTSPClient.cpp \
                        NetworkEngine/Discovery/SAPListener.cpp NetworkEngine/StreamSetup.cpp \
                        NetworkEngine/NetworkInterfaceDetection.cpp NetworkEngine/Json.cpp \
                        NetworkEngine/StreamConfig.cpp NetworkEngine/NetworkUtils.cpp \
                        NetworkEngine/StreamChannelMapper.cpp NetworkEngine/PTP/PtpSettings.cpp \
                        NetworkEngine/PTP/PtpMessages.cpp Driver/SDPParser.cpp Shared/Types.cpp
EXTRA_LIBS=()
run TestAes67ctlStatus Tests/TestAes67ctlStatus.cpp \
                        Tools/aes67ctl/Args.cpp Tools/aes67ctl/Checks.cpp Tools/aes67ctl/LiveStatus.cpp \
                        Tools/aes67ctl/PacketProbe.cpp Tools/aes67ctl/PlayCheck.cpp Tools/aes67ctl/StatusReport.cpp \
                        NetworkEngine/ChannelAllocator.cpp NetworkEngine/NetworkInterfaceDetection.cpp NetworkEngine/StreamSetup.cpp \
                        NetworkEngine/Json.cpp NetworkEngine/StreamConfig.cpp NetworkEngine/NetworkUtils.cpp \
                        NetworkEngine/StreamChannelMapper.cpp NetworkEngine/PTP/PtpSettings.cpp Driver/SDPParser.cpp \
                        Shared/Types.cpp
EXTRA_DEFS=()
run TestAes67ctlReload Tests/TestAes67ctlReload.cpp \
                        Tools/aes67ctl/DriverChange.cpp Tools/aes67ctl/LiveStatus.cpp Tools/aes67ctl/Reload.cpp \
                        NetworkEngine/ChannelAllocator.cpp NetworkEngine/Control/ChangeRequests.cpp \
                        NetworkEngine/Control/ControlMessages.cpp NetworkEngine/Control/ControlRequests.cpp \
                        NetworkEngine/StreamSetup.cpp NetworkEngine/Json.cpp NetworkEngine/StreamConfig.cpp \
                        NetworkEngine/NetworkUtils.cpp NetworkEngine/StreamChannelMapper.cpp \
                        NetworkEngine/PTP/PtpSettings.cpp Driver/SDPParser.cpp Shared/Types.cpp
run TestToolChecks     Tests/TestToolChecks.cpp
run TestHalNotifier    Tests/TestHalNotifier.cpp NetworkEngine/Clock/RecoveredClockSource.cpp
EXTRA_DEFS=(-DAES67_NETWORK_TIME_MAPPING_TEST_HOOK)
run TestRxTimestamp     Tests/TestRxTimestamp.cpp NetworkEngine/RTP/RtpPlacement.cpp \
                        NetworkEngine/Clock/TimestampedAudioBuffer.cpp
EXTRA_DEFS=()
run TestTimestampContinuity Tests/TestTimestampContinuity.cpp
run TestLevelRamp       Tests/TestLevelRamp.cpp
run TestSAPListener     Tests/TestSAPListener.cpp NetworkEngine/Discovery/SAPListener.cpp \
                        Driver/SDPParser.cpp Shared/Types.cpp
run TestSAPAnnouncerSockets Tests/TestSAPAnnouncerSockets.cpp NetworkEngine/Discovery/SAPAnnouncer.cpp \
                        Shared/Types.cpp
run TestRtspClient      Tests/TestRtspClient.cpp NetworkEngine/Discovery/RTSPClient.cpp \
                        NetworkEngine/NetworkUtils.cpp Driver/SDPParser.cpp Shared/Types.cpp
run TestRtcp            Tests/TestRtcp.cpp NetworkEngine/RTP/RtcpPacket.cpp NetworkEngine/RTP/RtcpSession.cpp
run TestPtpMessages     Tests/TestPtpMessages.cpp NetworkEngine/PTP/PtpMessages.cpp
run TestPtpBestMaster   Tests/TestPtpBestMaster.cpp NetworkEngine/PTP/PtpBestMaster.cpp NetworkEngine/PTP/PtpMessages.cpp
run TestPtpSyncPairer   Tests/TestPtpSyncPairer.cpp
run TestPtpDelayReqTimes Tests/TestPtpDelayReqTimes.cpp
run TestPtpPathDelayMonitor Tests/TestPtpPathDelayMonitor.cpp
run TestPtpPeerDelay    Tests/TestPtpPeerDelay.cpp NetworkEngine/PTP/PtpMessages.cpp
run TestPtpSilence      Tests/TestPtpSilence.cpp
run TestPtpOtherDomains Tests/TestPtpOtherDomains.cpp NetworkEngine/PTP/PtpMessages.cpp
run TestPtpOwnSends     Tests/TestPtpOwnSends.cpp
run TestPtpTimeToKeep   Tests/TestPtpTimeToKeep.cpp NetworkEngine/PTP/PtpOwnTimeFile.cpp NetworkEngine/PTP/PtpServo.cpp
run TestPtpServo        Tests/TestPtpServo.cpp NetworkEngine/PTP/PtpServo.cpp
run TestPtpTimeCheck    Tests/TestPtpTimeCheck.cpp NetworkEngine/PTP/PtpServo.cpp
run TestPtpServoEarlySyncs Tests/TestPtpServoEarlySyncs.cpp NetworkEngine/PTP/PtpServo.cpp
run TestPtpServoHeldSyncs Tests/TestPtpServoHeldSyncs.cpp NetworkEngine/PTP/PtpServo.cpp
run TestPtpServoPathDelay Tests/TestPtpServoPathDelay.cpp NetworkEngine/PTP/PtpServo.cpp
# TestPtpServoScenarios has its own CI job (ci.yml, servo-scenarios)
run TestClockHandover   Tests/TestClockHandover.cpp NetworkEngine/Clock/RecoveredClockSource.cpp
run TestPtpClockControl Tests/TestPtpClockControl.cpp NetworkEngine/Clock/PtpClockControl.cpp NetworkEngine/PTP/PtpServo.cpp
run TestPtpSettings     Tests/TestPtpSettings.cpp NetworkEngine/PTP/PtpSettings.cpp NetworkEngine/Json.cpp
run TestPtpServoGaps    Tests/TestPtpServoGaps.cpp NetworkEngine/PTP/PtpServo.cpp
run TestClockFoundations Tests/TestClockFoundations.cpp NetworkEngine/Clock/TimestampedAudioBuffer.cpp
run TestNetworkMonitor  Tests/TestNetworkMonitor.cpp NetworkEngine/NetworkMonitor.cpp \
                        NetworkEngine/NetworkInterfaceDetection.cpp

# The receive and send path. Linux has none of these socket options: as -1 they
# make setsockopt() fail. So a stream can't be sent or received on a chosen
# interface here, and no test may try. Linux's sockaddr_in has no length
# field, and ignores sin_zero. Not in shim/: other code asks with #ifdef
# whether IP_BOUND_IF exists.
# Without _FORTIFY_SOURCE, whose inline poll() Tests/SocketFaults.h can't replace.
EXTRA_DEFS=(-DSO_TIMESTAMP_MONOTONIC=-1 -DSCM_TIMESTAMP_MONOTONIC=-1 -DIP_RECVDSTADDR=-1
            -DIP_MULTICAST_IFINDEX=-1 -DIP_BOUND_IF=-1 "-Dsin_len=sin_zero[0]" -U_FORTIFY_SOURCE)
RTP_COMMON=(NetworkEngine/RTP/SimpleRTP.cpp NetworkEngine/RTP/RtpPacket.cpp
            NetworkEngine/Clock/TimestampedAudioBuffer.cpp NetworkEngine/NetworkInterfaceDetection.cpp
            NetworkEngine/StreamChannelMapper.cpp Driver/AudioThreadPriority.cpp
            Driver/SDPParser.cpp Shared/Types.cpp)
RTP_RECEIVE=(NetworkEngine/RTP/RTPReceiver.cpp NetworkEngine/RTP/RtpPlacement.cpp
             NetworkEngine/Clock/RecoveredClockSource.cpp "${RTP_COMMON[@]}")
run TestPcmCodes        Tests/TestPcmCodes.cpp NetworkEngine/RTP/SimpleRTP.cpp NetworkEngine/RTP/RtpPacket.cpp
run TestRTPReceiverPackets Tests/TestRTPReceiverPackets.cpp "${RTP_RECEIVE[@]}"
run TestRTPReceiver     Tests/TestRTPReceiver.cpp "${RTP_RECEIVE[@]}"
run TestClockRecovery   Tests/TestClockRecovery.cpp "${RTP_RECEIVE[@]}"
run TestRTPTransmitter  Tests/TestRTPTransmitter.cpp NetworkEngine/RTP/RTPTransmitter.cpp "${RTP_COMMON[@]}"
run TestStreamRecovery  Tests/TestStreamRecovery.cpp NetworkEngine/RTP/RTPTransmitter.cpp \
                        NetworkEngine/RTP/RtcpReporter.cpp NetworkEngine/RTP/RtcpSession.cpp \
                        NetworkEngine/RTP/RtcpPacket.cpp "${RTP_COMMON[@]}"
run TestTxMediaClock    Tests/TestTxMediaClock.cpp NetworkEngine/RTP/RTPTransmitter.cpp "${RTP_RECEIVE[@]}"
RTP_DEFS=("${EXTRA_DEFS[@]}")
EXTRA_DEFS+=(-DAES67_LOAD_TEST_HOOK)
run TestAudioThreadAllocations Tests/TestAudioThreadAllocations.cpp NetworkEngine/RTP/RTPTransmitter.cpp \
                        "${RTP_RECEIVE[@]}"
EXTRA_DEFS=("${RTP_DEFS[@]}")

# These send and receive in real time throughout
compile TestIntegrationAudioPath Tests/TestIntegrationAudioPath.cpp
compile TestSAPAnnouncer Tests/TestSAPAnnouncer.cpp
compile TestPtpTimeReceiver Tests/TestPtpTimeReceiver.cpp NetworkEngine/PTP/PtpSocket.cpp
compile TestPtpClockSource Tests/TestPtpClockSource.cpp NetworkEngine/Clock/PtpClockSource.cpp
# Its test, TestCriticalPathRegressions, needs Core Audio and libASPL
compile StreamManager   NetworkEngine/StreamManager.cpp NetworkEngine/StreamManagerReload.cpp \
                        NetworkEngine/StreamManagerChange.cpp \
                        NetworkEngine/RTP/RtcpReporter.cpp \
                        NetworkEngine/Discovery/SAPAnnouncer.cpp
EXTRA_DEFS=()

# Shell tests that stand in for every system command they would change
echo "::group::Installer configure-driver"
if ! bash "$ROOT/Tests/Installer/test-configure-driver.sh"; then
    echo "TEST FAILED: Installer configure-driver"
    failed+=("Installer configure-driver")
fi
echo "::endgroup::"

echo "::group::Installer preinstall"
if ! bash "$ROOT/Tests/Installer/test-preinstall.sh"; then
    echo "TEST FAILED: Installer preinstall"
    failed+=("Installer preinstall")
fi
echo "::endgroup::"

if ((${#skipped[@]})); then
    echo "Checks skipped in: ${skipped[*]}"
fi
if ((${#compiled[@]})); then
    echo "Compiled only, not run: ${compiled[*]}"
fi
if ((${#failed[@]})); then
    echo "Failed: ${failed[*]}"
    exit 1
fi
echo "No portable test failed"
