# Tests CMakeLists.txt
# AES67 macOS Driver - Build #4
# Test suite compilation

cmake_minimum_required(VERSION 3.15)

# Tests keep assert() in every build type. Release defines NDEBUG, which would
# compile the assert-based suites' checks away; -UNDEBUG comes after the
# configuration flags on the command line, so it wins.
add_compile_options(-UNDEBUG)

# Test: SDP Parser
add_executable(TestSDPParser
    TestSDPParser.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestSDPParser PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestSDPParser PRIVATE cxx_std_17)

# Test: Channel Mapper
add_executable(TestChannelMapper
    TestChannelMapper.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestChannelMapper PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestChannelMapper PRIVATE cxx_std_17)

# Test: RTPReceiver's packet path, one packet at a time without a socket (#248)
add_executable(TestRTPReceiverPackets
    TestRTPReceiverPackets.cpp
    ../NetworkEngine/RTP/RTPReceiver.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestRTPReceiverPackets PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestRTPReceiverPackets PRIVATE cxx_std_17)

# Test: RTP Receiver
add_executable(TestRTPReceiver
    TestRTPReceiver.cpp
    ../NetworkEngine/RTP/RTPReceiver.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestRTPReceiver PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestRTPReceiver PRIVATE cxx_std_17)

# Test: the receiver's RTP timestamp check, rule by rule (#243)
add_executable(TestTimestampContinuity
    TestTimestampContinuity.cpp
)

target_include_directories(TestTimestampContinuity PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestTimestampContinuity PRIVATE cxx_std_17)

# Test: volume and mute changes ramp (#596)
add_executable(TestLevelRamp
    TestLevelRamp.cpp
)

target_include_directories(TestLevelRamp PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestLevelRamp PRIVATE cxx_std_17)

# Test: RTP Transmitter
add_executable(TestRTPTransmitter
    TestRTPTransmitter.cpp
    ../NetworkEngine/RTP/RTPTransmitter.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestRTPTransmitter PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestRTPTransmitter PRIVATE cxx_std_17)

# Test: generated stream IDs
add_executable(TestGeneratedStreamID
    TestGeneratedStreamID.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestGeneratedStreamID PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestGeneratedStreamID PRIVATE cxx_std_17)

# Test: L16 and L24 encoding against decoding, code by code (#136)
add_executable(TestPcmCodes
    TestPcmCodes.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
)

target_include_directories(TestPcmCodes PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPcmCodes PRIVATE cxx_std_17)

# Test: JSON reader/writer and streams.json save/load
add_executable(TestStreamConfig
    TestStreamConfig.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestStreamConfig PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestStreamConfig PRIVATE cxx_std_17)

# Test: what StreamManager knows about streams.json between loads and saves (#141)
add_executable(TestStreamsFile
    TestStreamsFile.cpp
    ../NetworkEngine/StreamsFile.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestStreamsFile PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestStreamsFile PRIVATE cxx_std_17)

# Test: which channels running and saved streams hold (#141)
add_executable(TestChannelAllocator
    TestChannelAllocator.cpp
    ../NetworkEngine/ChannelAllocator.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestChannelAllocator PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestChannelAllocator PRIVATE cxx_std_17)

# Test: how one stream starts, stops and is tried again (#141)
add_executable(TestStreamLifecycle
    TestStreamLifecycle.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestStreamLifecycle PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestStreamLifecycle PRIVATE cxx_std_17)

# Test: what a send stream announces, and with which version (#141). It sends nothing
add_executable(TestStreamAnnouncer
    TestStreamAnnouncer.cpp
    ../NetworkEngine/StreamAnnouncer.cpp
    ../NetworkEngine/SendDescription.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../NetworkEngine/Discovery/SAPAnnouncer.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestStreamAnnouncer PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestStreamAnnouncer PRIVATE cxx_std_17)
target_compile_definitions(TestStreamAnnouncer PRIVATE AES67_STREAM_MANAGER_TEST_HOOK)

# Test: the driver's messages to the apps as JSON (#27)
add_executable(TestControlMessages
    TestControlMessages.cpp
    ../NetworkEngine/Control/ControlMessages.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestControlMessages PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestControlMessages PRIVATE cxx_std_17)

target_compile_definitions(TestControlMessages PRIVATE
    "AES67_CONTROL_MESSAGES_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/ControlMessages\"")

# Test: streams.json entries built by aes67ctl setup
add_executable(TestStreamSetup
    TestStreamSetup.cpp
    ../NetworkEngine/StreamSetup.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/PTP/PtpSettings.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestStreamSetup PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestStreamSetup PRIVATE cxx_std_17)

# Test: aes67ctl's checks and packet parsing
add_executable(TestAes67ctl
    TestAes67ctl.cpp
    ../Tools/aes67ctl/Args.cpp
    ../Tools/aes67ctl/Browse.cpp
    ../Tools/aes67ctl/BrowseJson.cpp
    ../Tools/aes67ctl/Checks.cpp
    ../Tools/aes67ctl/Dante.cpp
    ../Tools/aes67ctl/HttpGet.cpp
    ../Tools/aes67ctl/LocalNetwork.cpp
    ../Tools/aes67ctl/Nmos.cpp
    ../Tools/aes67ctl/PacketProbe.cpp
    ../Tools/aes67ctl/PlayCheck.cpp
    ../Tools/aes67ctl/Ravenna.cpp
    ../Tools/aes67ctl/RunCommand.cpp
    ../Tools/aes67ctl/SendSdp.cpp
    ../NetworkEngine/Control/ControlMessages.cpp
    ../NetworkEngine/ChannelAllocator.cpp
    ../NetworkEngine/SendDescription.cpp
    ../NetworkEngine/Discovery/SAPListener.cpp
    ../NetworkEngine/Discovery/RTSPClient.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../NetworkEngine/StreamSetup.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/PTP/PtpMessages.cpp
    ../NetworkEngine/PTP/PtpSettings.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestAes67ctl PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestAes67ctl PRIVATE cxx_std_17)

target_compile_definitions(TestAes67ctl PRIVATE
    "AES67_CONTROL_MESSAGES_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/ControlMessages\"")

target_link_libraries(TestAes67ctl PRIVATE curl)

# Test: aes67ctl status with the driver's own messages (#27)
add_executable(TestAes67ctlStatus
    TestAes67ctlStatus.cpp
    ../Tools/aes67ctl/Args.cpp
    ../Tools/aes67ctl/Checks.cpp
    ../Tools/aes67ctl/LiveStatus.cpp
    ../Tools/aes67ctl/PacketProbe.cpp
    ../Tools/aes67ctl/PlayCheck.cpp
    ../Tools/aes67ctl/StatusReport.cpp
    ../NetworkEngine/ChannelAllocator.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../NetworkEngine/StreamSetup.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/PTP/PtpSettings.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestAes67ctlStatus PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestAes67ctlStatus PRIVATE cxx_std_17)

target_compile_definitions(TestAes67ctlStatus PRIVATE
    "AES67_CONTROL_MESSAGES_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/ControlMessages\"")

# Test: how aes67ctl asks the driver for a reload and other changes (#27)
add_executable(TestAes67ctlReload
    TestAes67ctlReload.cpp
    ../Tools/aes67ctl/DriverChange.cpp
    ../Tools/aes67ctl/LiveStatus.cpp
    ../Tools/aes67ctl/Reload.cpp
    ../NetworkEngine/ChannelAllocator.cpp
    ../NetworkEngine/Control/ChangeRequests.cpp
    ../NetworkEngine/Control/ControlMessages.cpp
    ../NetworkEngine/Control/ControlRequests.cpp
    ../NetworkEngine/StreamSetup.cpp
    ../NetworkEngine/Json.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/PTP/PtpSettings.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestAes67ctlReload PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestAes67ctlReload PRIVATE cxx_std_17)

# Test: the test tools' option checks, packet sizing and pacing (#134, #168)
add_executable(TestToolChecks
    TestToolChecks.cpp
)

target_include_directories(TestToolChecks PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestToolChecks PRIVATE cxx_std_17)

# Benchmark: I/O Handler Performance
add_executable(BenchmarkIOHandler
    BenchmarkIOHandler.cpp
    ../Driver/AES67IOHandler.cpp
    ../Driver/VolumeScale.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../Shared/Types.cpp
)

target_include_directories(BenchmarkIOHandler PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(BenchmarkIOHandler PRIVATE cxx_std_17)

# Link libASPL for benchmark
if(ASPL_LIBRARY)
    # libASPL calls CoreFoundation; an optimized build drops those objects,
    # a Debug or sanitizer build doesn't
    target_link_libraries(BenchmarkIOHandler PRIVATE ${ASPL_LIBRARY} "-framework CoreFoundation")
endif()

# Integration Test: Full Audio Path
add_executable(TestIntegrationAudioPath
    TestIntegrationAudioPath.cpp
    ../NetworkEngine/RTP/RTPReceiver.cpp
    ../NetworkEngine/RTP/RTPTransmitter.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestIntegrationAudioPath PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestIntegrationAudioPath PRIVATE cxx_std_17)

# Load test (#289): N send and N receive streams with a simulated IO cycle.
# Not a ctest test; .github/workflows/load-test.yml runs it nightly.
add_executable(LoadTest
    LoadTest.cpp
    ../Driver/AES67IOHandler.cpp
    ../Driver/VolumeScale.cpp
    ../NetworkEngine/RTP/RTPReceiver.cpp
    ../NetworkEngine/RTP/RTPTransmitter.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Shared/Types.cpp
)

target_include_directories(LoadTest PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(LoadTest PRIVATE cxx_std_17)
# RTPTransmitter's and RTPReceiver's measurement hooks, compiled into tests only
target_compile_definitions(LoadTest PRIVATE AES67_LOAD_TEST_HOOK)

if(ASPL_LIBRARY)
    target_link_libraries(LoadTest PRIVATE ${ASPL_LIBRARY} "-framework CoreFoundation")
endif()

# Regression Test: Critical path defects (links the full driver)
set(DRIVER_TEST_SOURCES ${ALL_CPP_SOURCES})
list(TRANSFORM DRIVER_TEST_SOURCES PREPEND "${CMAKE_SOURCE_DIR}/")

add_executable(TestCriticalPathRegressions
    TestCriticalPathRegressions.cpp
    ${DRIVER_TEST_SOURCES}
)

target_include_directories(TestCriticalPathRegressions PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(TestCriticalPathRegressions PRIVATE cxx_std_17)

target_link_libraries(TestCriticalPathRegressions PRIVATE
    ${ASPL_LIBRARY}
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)

# Test: no exception leaves a HAL callback (#147). Its own binary: it replaces
# the global operator new to fail chosen allocations. Also the device's start,
# stop and teardown order and the plug-in factory (#123).
add_executable(TestHalExceptions
    TestHalExceptions.cpp
    ../Driver/PlugInMain.cpp
    ${DRIVER_TEST_SOURCES}
)

target_include_directories(TestHalExceptions PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(TestHalExceptions PRIVATE cxx_std_17)

target_link_libraries(TestHalExceptions PRIVATE
    ${ASPL_LIBRARY}
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)

# Test: each app's output on its own channels (#142), through the calls the HAL
# makes on the device
add_executable(TestClientRoutes
    TestClientRoutes.cpp
    ${DRIVER_TEST_SOURCES}
)

target_include_directories(TestClientRoutes PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(TestClientRoutes PRIVATE cxx_std_17)

target_link_libraries(TestClientRoutes PRIVATE
    ${ASPL_LIBRARY}
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)

# Test: what apps read from the driver, and the thread that makes it (#27)
add_executable(TestControlChannel
    TestControlChannel.cpp
    ${DRIVER_TEST_SOURCES}
)

target_include_directories(TestControlChannel PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(TestControlChannel PRIVATE cxx_std_17)

# To hold the streams lock while the test reads
target_compile_definitions(TestControlChannel PRIVATE AES67_STREAM_MANAGER_TEST_HOOK)

target_link_libraries(TestControlChannel PRIVATE
    ${ASPL_LIBRARY}
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)

# Test: requests to a running device, and the reload of streams.json (#27)
add_executable(TestReload
    TestReload.cpp
    ${DRIVER_TEST_SOURCES}
)

target_include_directories(TestReload PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(TestReload PRIVATE cxx_std_17)

# To hold the streams lock while the test writes
target_compile_definitions(TestReload PRIVATE AES67_STREAM_MANAGER_TEST_HOOK)

target_link_libraries(TestReload PRIVATE
    ${ASPL_LIBRARY}
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)

# Test: streams that a request adds to a running device or removes (#27)
add_executable(TestChanges
    TestChanges.cpp
    ${DRIVER_TEST_SOURCES}
)

target_include_directories(TestChanges PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(TestChanges PRIVATE cxx_std_17)

# To hold the streams lock while the test writes, and to fail a start
target_compile_definitions(TestChanges PRIVATE
    AES67_STREAM_MANAGER_TEST_HOOK
    "AES67_CONTROL_MESSAGES_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/ControlMessages\"")

target_link_libraries(TestChanges PRIVATE
    ${ASPL_LIBRARY}
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)

# What ControlRequests.cpp needs
set(CONTROL_REQUEST_SOURCES
    ../NetworkEngine/Control/ControlRequests.cpp
    ../NetworkEngine/Control/ControlMessages.cpp
    ../NetworkEngine/Json.cpp
    ../Shared/Types.cpp
)

# Test: which requests the driver takes, and their results (#27)
add_executable(TestControlRequests
    TestControlRequests.cpp
    ${CONTROL_REQUEST_SOURCES}
)

target_include_directories(TestControlRequests PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestControlRequests PRIVATE cxx_std_17)

# Test: the text of "add" and "remove", and of their results (#27)
add_executable(TestChangeRequests
    TestChangeRequests.cpp
    ../NetworkEngine/Control/ChangeRequests.cpp
    ${CONTROL_REQUEST_SOURCES}
)

target_include_directories(TestChangeRequests PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestChangeRequests PRIVATE cxx_std_17)

target_compile_definitions(TestChangeRequests PRIVATE
    "AES67_CONTROL_MESSAGES_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/ControlMessages\"")

# Test: the streams that "add" makes, and why it can't (#27)
add_executable(TestNewStreams
    TestNewStreams.cpp
    ../NetworkEngine/NewStreams.cpp
    ../NetworkEngine/ChannelAllocator.cpp
    ../NetworkEngine/StreamSetup.cpp
    ../NetworkEngine/StreamConfig.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/PTP/PtpSettings.cpp
    ../NetworkEngine/Json.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestNewStreams PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestNewStreams PRIVATE cxx_std_17)

# Test: the key file and the directories that get none (#27)
add_executable(TestControlKey
    TestControlKey.cpp
    ../NetworkEngine/Control/ControlKey.cpp
    ${CONTROL_REQUEST_SOURCES}
)

target_include_directories(TestControlKey PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestControlKey PRIVATE cxx_std_17)

# Test: the driver's process ends when launchd asks it to (#667). Runs itself
# again as that process, with the plug-in made by its factory.
add_executable(TestExitWithCoreAudio
    TestExitWithCoreAudio.cpp
    ../Driver/PlugInMain.cpp
    ${DRIVER_TEST_SOURCES}
)

target_include_directories(TestExitWithCoreAudio PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${ASPL_INCLUDE_DIR}
)

target_compile_features(TestExitWithCoreAudio PRIVATE cxx_std_17)

target_link_libraries(TestExitWithCoreAudio PRIVATE
    ${ASPL_LIBRARY}
    "-framework CoreAudio"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)

# Test: Core Audio is told of changes from a thread of its own (#529)
add_executable(TestHalNotifier
    TestHalNotifier.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
)

target_include_directories(TestHalNotifier PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestHalNotifier PRIVATE cxx_std_17)

# Test: Step 2 clock foundations (HostTime, MediaClock, TimestampedAudioBuffer)
add_executable(TestClockFoundations
    TestClockFoundations.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
)

target_include_directories(TestClockFoundations PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestClockFoundations PRIVATE cxx_std_17)

# Test: Step 2 RX placement by timestamp and IO routing
add_executable(TestRxTimestamp
    TestRxTimestamp.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
)

target_include_directories(TestRxTimestamp PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestRxTimestamp PRIVATE cxx_std_17)
target_compile_definitions(TestRxTimestamp PRIVATE AES67_NETWORK_TIME_MAPPING_TEST_HOOK)

# Test: Step 2 phase 3 clock recovery from a received stream
add_executable(TestClockRecovery
    TestClockRecovery.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/RTP/RTPReceiver.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestClockRecovery PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestClockRecovery PRIVATE cxx_std_17)
# When the receive thread took up each packet (#364)
target_compile_definitions(TestClockRecovery PRIVATE AES67_LOAD_TEST_HOOK)

# Test: the device clock passes between PTP and a received stream (#514)
add_executable(TestClockHandover
    TestClockHandover.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
)

target_include_directories(TestClockHandover PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestClockHandover PRIVATE cxx_std_17)

# Test: SAP announcement parsing (RFC 2974)
add_executable(TestSAPListener
    TestSAPListener.cpp
    ../NetworkEngine/Discovery/SAPListener.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestSAPListener PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestSAPListener PRIVATE cxx_std_17)

# Test: RTSP responses from the server (untrusted input)
add_executable(TestRtspClient
    TestRtspClient.cpp
    ../NetworkEngine/Discovery/RTSPClient.cpp
    ../NetworkEngine/NetworkUtils.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestRtspClient PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestRtspClient PRIVATE cxx_std_17)

# Test: Transmit on the media clock (step 2 phase 5 core)
add_executable(TestTxMediaClock
    TestTxMediaClock.cpp
    ../NetworkEngine/RTP/RTPTransmitter.cpp
    ../NetworkEngine/RTP/RTPReceiver.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestTxMediaClock PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestTxMediaClock PRIVATE cxx_std_17)

# Test: the send and receive threads allocate nothing per packet (#536). Its own
# binary: it replaces the global operator new
add_executable(TestAudioThreadAllocations
    TestAudioThreadAllocations.cpp
    ../NetworkEngine/RTP/RTPTransmitter.cpp
    ../NetworkEngine/RTP/RTPReceiver.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../NetworkEngine/RTP/RtpPlacement.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/Clock/RecoveredClockSource.cpp
    ../Driver/SDPParser.cpp
    ../Driver/AudioThreadPriority.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestAudioThreadAllocations PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestAudioThreadAllocations PRIVATE cxx_std_17)
target_compile_definitions(TestAudioThreadAllocations PRIVATE AES67_LOAD_TEST_HOOK)

# Test: RTCP packets, timing and sessions, without sockets
add_executable(TestRtcp
    TestRtcp.cpp
    ../NetworkEngine/RTP/RtcpPacket.cpp
    ../NetworkEngine/RTP/RtcpSession.cpp
)

target_include_directories(TestRtcp PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestRtcp PRIVATE cxx_std_17)

# Test: streams whose socket was cut off without a visible change (#562)
add_executable(TestStreamRecovery
    TestStreamRecovery.cpp
    ../NetworkEngine/RTP/RTPTransmitter.cpp
    ../NetworkEngine/RTP/RtcpPacket.cpp
    ../NetworkEngine/RTP/RtcpReporter.cpp
    ../NetworkEngine/RTP/RtcpSession.cpp
    ../NetworkEngine/RTP/SimpleRTP.cpp
    ../NetworkEngine/RTP/RtpPacket.cpp
    ../NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../NetworkEngine/StreamChannelMapper.cpp
    ../Driver/AudioThreadPriority.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestStreamRecovery PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestStreamRecovery PRIVATE cxx_std_17)

# Test: SAP announcements (RFC 2974)
add_executable(TestSAPAnnouncer
    TestSAPAnnouncer.cpp
    ../NetworkEngine/Discovery/SAPAnnouncer.cpp
    ../NetworkEngine/Discovery/SAPListener.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestSAPAnnouncer PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestSAPAnnouncer PRIVATE cxx_std_17)

# Test: when the announcer opens its socket again. It sends nothing
add_executable(TestSAPAnnouncerSockets
    TestSAPAnnouncerSockets.cpp
    ../NetworkEngine/Discovery/SAPAnnouncer.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestSAPAnnouncerSockets PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestSAPAnnouncerSockets PRIVATE cxx_std_17)

# Test: network interface state and change monitoring
add_executable(TestNetworkMonitor
    TestNetworkMonitor.cpp
    ../NetworkEngine/NetworkMonitor.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
)

target_include_directories(TestNetworkMonitor PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestNetworkMonitor PRIVATE cxx_std_17)

# Test: PTP message parsing and building (step 2 phase 4)
add_executable(TestPtpMessages
    TestPtpMessages.cpp
    ../NetworkEngine/PTP/PtpMessages.cpp
)

target_include_directories(TestPtpMessages PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpMessages PRIVATE cxx_std_17)

# Test: choosing the PTP master (best master algorithm)
add_executable(TestPtpBestMaster
    TestPtpBestMaster.cpp
    ../NetworkEngine/PTP/PtpBestMaster.cpp
    ../NetworkEngine/PTP/PtpMessages.cpp
)

target_include_directories(TestPtpBestMaster PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpBestMaster PRIVATE cxx_std_17)

# Test: pairing a two-step master's Syncs with their Follow_Ups
add_executable(TestPtpSyncPairer
    TestPtpSyncPairer.cpp
)

target_include_directories(TestPtpSyncPairer PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpSyncPairer PRIVATE cxx_std_17)

# Test: the Delay_Req send time (t3), from its looped-back kernel stamp
add_executable(TestPtpDelayReqTimes
    TestPtpDelayReqTimes.cpp
)

target_include_directories(TestPtpDelayReqTimes PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpDelayReqTimes PRIVATE cxx_std_17)

# Test: whether the path delay is being measured, and why not (#173)
add_executable(TestPtpPathDelayMonitor
    TestPtpPathDelayMonitor.cpp
)

target_include_directories(TestPtpPathDelayMonitor PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpPathDelayMonitor PRIVATE cxx_std_17)

# Test: peer-to-peer delay (#349)
add_executable(TestPtpPeerDelay
    TestPtpPeerDelay.cpp
    ../NetworkEngine/PTP/PtpMessages.cpp
)

target_include_directories(TestPtpPeerDelay PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpPeerDelay PRIVATE cxx_std_17)

# Test: when the PTP group is joined again after a silence (#197)
add_executable(TestPtpSilence
    TestPtpSilence.cpp
)

target_include_directories(TestPtpSilence PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpSilence PRIVATE cxx_std_17)

# Test: naming another PTP domain when ours has no master (#321)
add_executable(TestPtpOtherDomains
    TestPtpOtherDomains.cpp
    ../NetworkEngine/PTP/PtpMessages.cpp
)

target_include_directories(TestPtpOtherDomains PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpOtherDomains PRIVATE cxx_std_17)

# Test: what this Mac sends as the PTP grandmaster
add_executable(TestPtpOwnSends
    TestPtpOwnSends.cpp
)

target_include_directories(TestPtpOwnSends PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpOwnSends PRIVATE cxx_std_17)

# Test: which time this Mac goes on with as the PTP grandmaster (#601)
add_executable(TestPtpTimeToKeep
    TestPtpTimeToKeep.cpp
    ../NetworkEngine/PTP/PtpOwnTimeFile.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpTimeToKeep PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpTimeToKeep PRIVATE cxx_std_17)

# Test: the PTP servo, in simulation
add_executable(TestPtpServo
    TestPtpServo.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpServo PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpServo PRIVATE cxx_std_17)

# Test: whether the last packets confirm the servo's time
add_executable(TestPtpTimeCheck
    TestPtpTimeCheck.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpTimeCheck PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpTimeCheck PRIVATE cxx_std_17)

add_executable(TestPtpServoGaps
    TestPtpServoGaps.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpServoGaps PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpServoGaps PRIVATE cxx_std_17)

add_executable(TestPtpServoEarlySyncs
    TestPtpServoEarlySyncs.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpServoEarlySyncs PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpServoEarlySyncs PRIVATE cxx_std_17)

add_executable(TestPtpServoHeldSyncs
    TestPtpServoHeldSyncs.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpServoHeldSyncs PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpServoHeldSyncs PRIVATE cxx_std_17)

add_executable(TestPtpServoPathDelay
    TestPtpServoPathDelay.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpServoPathDelay PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpServoPathDelay PRIVATE cxx_std_17)

add_executable(TestPtpServoScenarios
    TestPtpServoScenarios.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpServoScenarios PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpServoScenarios PRIVATE cxx_std_17)

# At -O0 the sanitizers make the servo simulations the slowest tests of the
# suite. They use one thread, so ThreadSanitizer has no race to find in them.
# AddressSanitizer can miss a bad read that -O1 removes because nothing uses
# its value; TestPtpClockControl, TestPtpTimeReceiver and TestPtpClockSource
# still run PtpServo.cpp at -O0. The other build types keep their own level.
if(AES67_SANITIZE OR AES67_SANITIZE_THREAD)
    foreach(test TestPtpServo TestPtpTimeCheck TestPtpServoGaps TestPtpServoEarlySyncs TestPtpServoHeldSyncs TestPtpServoPathDelay TestPtpServoScenarios)
        target_compile_options(${test} PRIVATE -O1)
    endforeach()
endif()

add_executable(TestPtpTimeReceiver
    TestPtpTimeReceiver.cpp
    ../NetworkEngine/PTP/PtpTimeReceiver.cpp
    ../NetworkEngine/PTP/PtpSocket.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
    ../NetworkEngine/PTP/PtpBestMaster.cpp
    ../NetworkEngine/PTP/PtpMessages.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
)

target_include_directories(TestPtpTimeReceiver PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpTimeReceiver PRIVATE cxx_std_17)

add_executable(TestPtpClockControl
    TestPtpClockControl.cpp
    ../NetworkEngine/Clock/PtpClockControl.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
)

target_include_directories(TestPtpClockControl PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpClockControl PRIVATE cxx_std_17)

add_executable(TestPtpSettings
    TestPtpSettings.cpp
    ../NetworkEngine/PTP/PtpSettings.cpp
    ../NetworkEngine/Json.cpp
)

target_include_directories(TestPtpSettings PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpSettings PRIVATE cxx_std_17)

add_executable(TestPtpClockSource
    TestPtpClockSource.cpp
    ../NetworkEngine/Clock/PtpClockSource.cpp
    ../NetworkEngine/PTP/PtpOwnTimeFile.cpp
    ../NetworkEngine/NetworkMonitor.cpp
    ../NetworkEngine/Clock/PtpClockControl.cpp
    ../NetworkEngine/PTP/PtpTimeReceiver.cpp
    ../NetworkEngine/PTP/PtpSocket.cpp
    ../NetworkEngine/PTP/PtpServo.cpp
    ../NetworkEngine/PTP/PtpBestMaster.cpp
    ../NetworkEngine/PTP/PtpMessages.cpp
    ../NetworkEngine/NetworkInterfaceDetection.cpp
    ../NetworkEngine/SendDescription.cpp
    ../Driver/SDPParser.cpp
    ../Shared/Types.cpp
)

target_include_directories(TestPtpClockSource PRIVATE
    ${CMAKE_SOURCE_DIR}
)

target_compile_features(TestPtpClockSource PRIVATE cxx_std_17)

# PTP test ports on lo0, one pair per binary so ctest -j can run them side by
# side (Tests/PtpTestMaster.h). The device under test takes the pair from
# AES67_PTP_EVENT_PORT, which the test sets (Ptp::Settings::eventPortOverride).
target_compile_definitions(TestPtpTimeReceiver PRIVATE AES67_PTP_TEST_EVENT_PORT=31319)
target_compile_definitions(TestPtpClockSource PRIVATE AES67_PTP_TEST_EVENT_PORT=31329)
# Lanes of its own, so two copies can run beside two of TestPtpClockSource
target_compile_definitions(TestPtpTimeReceiver PRIVATE AES67_TEST_LANE_LOCK_PORT=32763)
target_compile_definitions(TestCriticalPathRegressions PRIVATE AES67_PTP_TEST_EVENT_PORT=31339)

# SAP test ports, one per binary that announces (Tests/SapTestSupport.h)
target_compile_definitions(TestCriticalPathRegressions PRIVATE AES67_SAP_TEST_PORT=19875)
# StreamManager's test hooks (#148): announce address and transmitter access
target_compile_definitions(TestCriticalPathRegressions PRIVATE AES67_STREAM_MANAGER_TEST_HOOK)
# AES67Device's: holds PTP's thread while the device is destroyed (#58)
target_compile_definitions(TestCriticalPathRegressions PRIVATE AES67_DEVICE_TEST_HOOK)
target_compile_definitions(TestSAPAnnouncer PRIVATE AES67_SAP_TEST_PORT=19885)

# Add tests to CTest
enable_testing()
add_test(NAME ClockRecovery COMMAND TestClockRecovery)
add_test(NAME ClockHandover COMMAND TestClockHandover)
add_test(NAME RxTimestamp COMMAND TestRxTimestamp)
add_test(NAME ClockFoundations COMMAND TestClockFoundations)
add_test(NAME CriticalPathRegressions COMMAND TestCriticalPathRegressions)
add_test(NAME HalExceptions COMMAND TestHalExceptions)
add_test(NAME ExitWithCoreAudio COMMAND TestExitWithCoreAudio)
add_test(NAME HalNotifier COMMAND TestHalNotifier)
add_test(NAME ClientRoutes COMMAND TestClientRoutes)
add_test(NAME ControlChannel COMMAND TestControlChannel)
add_test(NAME ControlKey COMMAND TestControlKey)
add_test(NAME ControlRequests COMMAND TestControlRequests)
add_test(NAME Reload COMMAND TestReload)
add_test(NAME Changes COMMAND TestChanges)
add_test(NAME ChangeRequests COMMAND TestChangeRequests)
add_test(NAME NewStreams COMMAND TestNewStreams)
add_test(NAME SDPParser COMMAND TestSDPParser)
add_test(NAME ChannelMapper COMMAND TestChannelMapper)
add_test(NAME RTPReceiverPackets COMMAND TestRTPReceiverPackets)
add_test(NAME RTPReceiver COMMAND TestRTPReceiver)
add_test(NAME TimestampContinuity COMMAND TestTimestampContinuity)
add_test(NAME LevelRamp COMMAND TestLevelRamp)
add_test(NAME RTPTransmitter COMMAND TestRTPTransmitter)
add_test(NAME StreamRecovery COMMAND TestStreamRecovery)
add_test(NAME GeneratedStreamID COMMAND TestGeneratedStreamID)
add_test(NAME PcmCodes COMMAND TestPcmCodes)
add_test(NAME StreamConfig COMMAND TestStreamConfig)
add_test(NAME StreamsFile COMMAND TestStreamsFile)
add_test(NAME ChannelAllocator COMMAND TestChannelAllocator)
add_test(NAME StreamLifecycle COMMAND TestStreamLifecycle)
add_test(NAME StreamAnnouncer COMMAND TestStreamAnnouncer)
add_test(NAME ControlMessages COMMAND TestControlMessages)
add_test(NAME StreamSetup COMMAND TestStreamSetup)
add_test(NAME Aes67ctl COMMAND TestAes67ctl)
add_test(NAME Aes67ctlReload COMMAND TestAes67ctlReload)
add_test(NAME Aes67ctlStatus COMMAND TestAes67ctlStatus)
add_test(NAME ToolChecks COMMAND TestToolChecks)
if(TARGET aes67ctl)
    add_test(NAME Aes67ctlCli COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/aes67ctl-cli-test.sh $<TARGET_FILE:aes67ctl>)
endif()
add_test(NAME VersionText COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test-version-text.sh ${CMAKE_COMMAND})
add_test(NAME InstallerConfigureDriver COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/Installer/test-configure-driver.sh)
add_test(NAME InstallerPreinstall COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/Installer/test-preinstall.sh)
add_test(NAME IntegrationAudioPath COMMAND TestIntegrationAudioPath)
add_test(NAME SAPListener COMMAND TestSAPListener)
add_test(NAME SAPAnnouncer COMMAND TestSAPAnnouncer)
add_test(NAME SAPAnnouncerSockets COMMAND TestSAPAnnouncerSockets)
add_test(NAME RtspClient COMMAND TestRtspClient)
add_test(NAME NetworkMonitor COMMAND TestNetworkMonitor)
add_test(NAME PtpMessages COMMAND TestPtpMessages)
add_test(NAME PtpBestMaster COMMAND TestPtpBestMaster)
add_test(NAME PtpSyncPairer COMMAND TestPtpSyncPairer)
add_test(NAME PtpDelayReqTimes COMMAND TestPtpDelayReqTimes)
add_test(NAME PtpPathDelayMonitor COMMAND TestPtpPathDelayMonitor)
add_test(NAME PtpPeerDelay COMMAND TestPtpPeerDelay)
add_test(NAME PtpSilence COMMAND TestPtpSilence)
add_test(NAME PtpOtherDomains COMMAND TestPtpOtherDomains)
add_test(NAME PtpOwnSends COMMAND TestPtpOwnSends)
add_test(NAME PtpTimeToKeep COMMAND TestPtpTimeToKeep)
add_test(NAME PtpTimeCheck COMMAND TestPtpTimeCheck)
add_test(NAME PtpServo COMMAND TestPtpServo)
add_test(NAME PtpServoGaps COMMAND TestPtpServoGaps)
add_test(NAME PtpServoEarlySyncs COMMAND TestPtpServoEarlySyncs)
add_test(NAME PtpServoHeldSyncs COMMAND TestPtpServoHeldSyncs)
add_test(NAME PtpServoPathDelay COMMAND TestPtpServoPathDelay)
add_test(NAME PtpServoScenarios COMMAND TestPtpServoScenarios)
add_test(NAME PtpTimeReceiver COMMAND TestPtpTimeReceiver)
add_test(NAME PtpClockControl COMMAND TestPtpClockControl)
add_test(NAME PtpSettings COMMAND TestPtpSettings)
add_test(NAME PtpClockSource COMMAND TestPtpClockSource)
add_test(NAME TxMediaClock COMMAND TestTxMediaClock)
add_test(NAME AudioThreadAllocations COMMAND TestAudioThreadAllocations)
add_test(NAME Rtcp COMMAND TestRtcp)

# The driver bundle must carry a valid signature over its resources: Core
# Audio loads plug-ins from /Library/Audio/Plug-Ins/HAL, and the linker's
# ad-hoc signature alone leaves Info.plist unsealed
if(TARGET AES67Driver)
    add_test(NAME DriverBundleSignature
             COMMAND codesign --verify --deep --strict $<TARGET_BUNDLE_DIR:AES67Driver>)
endif()

# Multicast groups and UDP ports, one range per test binary (#132). A new
# test takes addresses from its binary's row; a new binary takes a new row.
#
# Every port is below 32768. macOS hands out 49152-65535 (Linux 32768-60999)
# to sockets that don't ask for a port, without SO_REUSEPORT: a test port in
# that range is now and then already taken by some other socket on the
# machine, and the test's bind() fails with "Address already in use".
#
# None may use 239.1.1.1:5004, where drivers up to 0.1.0-alpha.5 saved a
# test stream and AES67TestSender sends by default: an installed driver
# would hear the test. (TestCriticalPathRegressions listens once on
# 239.1.1.2:5004 to show that the driver sends nothing there.)
#
# TestRtspClient, TestRTPTransmitter and TestAudioThreadAllocations are not in
# the table: they talk TCP and UDP on 127.0.0.1 to a port the system picks.
#
#   Binary                       Groups                      RTP ports     PTP     SAP
#   TestCriticalPathRegressions  239.69.99.x, 239.69.110.x   25000-26999   31339   19875
#   TestTxMediaClock             239.69.98.x                 24000-24299
#   TestHalExceptions            239.69.97.x                 23000-23299           9875 (lo0)
#   TestClockRecovery            239.69.96.x                 22000-22299
#   TestIntegrationAudioPath     239.69.69.x                 15000-15299
#   LoadTest                     239.69.95.x                 16000-16299
#   TestStreamRecovery           239.69.94.x                 17000-17299
#   TestControlChannel           239.69.93.x                 18000-18299           9875 (lo0)
#   TestReload                   239.69.92.x                 14000-14299           9875 (lo0)
#   TestChanges                  239.69.91.x, 239.69.1.x     13000-13299           9875 (lo0)
#   TestPtpTimeReceiver                                                    31319
#   TestPtpClockSource                                                     31329
#   TestSAPAnnouncer                                                               19885
#
# TestHalExceptions, TestControlChannel, TestReload and TestChanges run the whole device,
# which announces its send streams over SAP on the real port, 9875. They do so on lo0 only, so no
# other host hears it.
#
# Two copies of one binary can run at once, from two ctest runs in two
# checkouts. Each process claims a lane (Tests/TestPorts.h, #254) by holding
# UDP 127.0.0.1:32760-32762 (32763-32765 for TestPtpTimeReceiver), and lane k
# moves the binary's ports up by k strides: RTP 2000 for
# TestCriticalPathRegressions (lanes 1 and 2 are 27000-30999), RTP 300 for the
# other rows (lanes 1 and 2 of 24000-24299, say, are 24300-24899, below the
# next row), PTP 30, SAP 20. Lane 0 is the table above.
# The rows and strides are in Tests/TestPorts.h (kPortRows). A new test port
# goes through its binary's testPort() helper (or the PTP and SAP helpers),
# which stops the test if the port is outside its row, and
# TestCriticalPathRegressions checks that no two rows' lanes overlap. Temp
# files go through laneTempPath() so two copies don't share them.
#
# Tests that open sockets or join multicast groups. The
# resource lock serialises them when ctest runs with -j, and PROCESSORS 4
# keeps the rest of the suite off the machine while one runs: their pacing and
# PTP limits are measured in wall-clock time. Everything else runs in parallel.
#
# PtpTimeReceiver and PtpClockSource, the two longest, are the exception: they
# run beside each other, and beside nothing else. Both wait for most of their
# time, and they have their own ports and lanes. Each holds one of the two
# locks, and every other network test holds both. The tests that pace audio
# packets stay alone: a packet held up for a few ms misses its playout.
set(AES67_NETWORK_TESTS
    CriticalPathRegressions
    ClockRecovery
    RTPReceiver
    RTPTransmitter
    StreamRecovery
    TxMediaClock
    AudioThreadAllocations
    IntegrationAudioPath
    HalExceptions
    ControlChannel
    Reload
    Changes
    SAPAnnouncer
    Aes67ctl
    PtpTimeReceiver
    PtpClockSource
)
set_tests_properties(${AES67_NETWORK_TESTS} PROPERTIES
    RESOURCE_LOCK "multicast;multicast-second"
    LABELS network
    PROCESSORS 4
)
set_tests_properties(PtpTimeReceiver PROPERTIES RESOURCE_LOCK multicast PROCESSORS 2)
set_tests_properties(PtpClockSource PROPERTIES RESOURCE_LOCK multicast-second PROCESSORS 2)

# These leave out checks this machine can't make (Tests/TestSkip.h). ctest then
# lists the whole binary as skipped, though its other checks ran and passed.
set_tests_properties(
    ClockFoundations CriticalPathRegressions NetworkMonitor PtpTimeReceiver SAPAnnouncer StreamConfig
    PROPERTIES SKIP_RETURN_CODE 77
)

message(STATUS "Tests configured:")
message(STATUS "  - TestSDPParser")
message(STATUS "  - TestChannelMapper")
message(STATUS "  - TestRTPReceiver")
message(STATUS "  - TestRTPTransmitter")
message(STATUS "  - TestStreamConfig")
message(STATUS "  - TestStreamSetup")
message(STATUS "  - TestIntegrationAudioPath (Integration)")
message(STATUS "")
message(STATUS "Benchmarks configured:")
message(STATUS "  - BenchmarkIOHandler")
message(STATUS "")
message(STATUS "Run tests with: ctest or make test")
message(STATUS "Run benchmarks manually: ./BenchmarkIOHandler")

# ManagerApp helpers that build without SwiftUI (#270)
if(APPLE)
    find_program(SWIFTC_EXECUTABLE swiftc REQUIRED)
    set(MANAGER_APP_DIR ${CMAKE_SOURCE_DIR}/ManagerApp)
    set(MANAGER_APP_SOURCES
        ${MANAGER_APP_DIR}/Models/Localization.swift
        ${MANAGER_APP_DIR}/Models/AppSettings.swift
        ${MANAGER_APP_DIR}/Models/DeviceChannels.swift
        ${MANAGER_APP_DIR}/Models/DriverMessages.swift
        ${MANAGER_APP_DIR}/Models/StreamReading.swift
        ${MANAGER_APP_DIR}/Models/StreamText.swift
        ${MANAGER_APP_DIR}/Models/DriverSession.swift
        ${MANAGER_APP_DIR}/Models/CoreAudioDriverSource.swift
        ${MANAGER_APP_DIR}/Models/DriverMonitor.swift
        ${MANAGER_APP_DIR}/Models/ClockText.swift
        ${MANAGER_APP_DIR}/Models/FaultHistory.swift
        ${MANAGER_APP_DIR}/Models/ClockHistory.swift
        ${MANAGER_APP_DIR}/Models/Stats.swift
        ${MANAGER_APP_DIR}/Models/DriverProblem.swift
        ${MANAGER_APP_DIR}/Models/DeviceUsers.swift
        ${MANAGER_APP_DIR}/Models/AppNames.swift
        ${MANAGER_APP_DIR}/Models/ManagerModel.swift
        ${MANAGER_APP_DIR}/Models/SystemChecks.swift
        ${MANAGER_APP_DIR}/Models/DriverRequests.swift
        ${MANAGER_APP_DIR}/Models/DriverChanger.swift
        ${MANAGER_APP_DIR}/Models/ReceiveChoices.swift
        ${MANAGER_APP_DIR}/Models/DriverSettings.swift
        ${MANAGER_APP_DIR}/Models/SettingsChange.swift
        ${MANAGER_APP_DIR}/Models/SetupCommand.swift
        ${MANAGER_APP_DIR}/Models/Networks.swift
        ${MANAGER_APP_DIR}/Models/DriverSetup.swift
        ${MANAGER_APP_DIR}/Models/FoundStream.swift
        ${MANAGER_APP_DIR}/Models/MacSound.swift
        ${MANAGER_APP_DIR}/Models/NetworkSearch.swift
        ${MANAGER_APP_DIR}/Models/OldStreams.swift
        ${MANAGER_APP_DIR}/Models/SendChoices.swift
        ${MANAGER_APP_DIR}/Models/StreamChanges.swift
        ${MANAGER_APP_DIR}/Tests/Situations.swift
        ${MANAGER_APP_DIR}/Tests/WindowTests.swift
        ${MANAGER_APP_DIR}/Tests/HistoryTests.swift
        ${MANAGER_APP_DIR}/Tests/ModelTests.swift
        ${MANAGER_APP_DIR}/Tests/DriverTests.swift
        ${MANAGER_APP_DIR}/Tests/ChangeTests.swift
        ${MANAGER_APP_DIR}/Tests/SendTests.swift
        ${MANAGER_APP_DIR}/Tests/SearchTests.swift
        ${MANAGER_APP_DIR}/Tests/SettingsTests.swift
        ${MANAGER_APP_DIR}/Tests/SetupTests.swift
        ${MANAGER_APP_DIR}/Tests/main.swift)
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/TestManagerAppHelpers
        COMMAND ${SWIFTC_EXECUTABLE} -warnings-as-errors
            -module-cache-path ${CMAKE_CURRENT_BINARY_DIR}/swift-module-cache
            -o ${CMAKE_CURRENT_BINARY_DIR}/TestManagerAppHelpers
            ${MANAGER_APP_SOURCES}
        DEPENDS ${MANAGER_APP_SOURCES}
        COMMENT "Building ManagerApp helper tests"
        VERBATIM
    )
    add_custom_target(TestManagerAppHelpersBuild ALL
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/TestManagerAppHelpers)
    add_test(NAME ManagerAppHelpers
        COMMAND ${CMAKE_CURRENT_BINARY_DIR}/TestManagerAppHelpers ${MANAGER_APP_DIR}/Resources
            ${CMAKE_CURRENT_SOURCE_DIR}/ControlMessages)
endif()

# The two PTP tests leave processors free for ctest to fill. Starting them after
# every test without a network keeps the busy ones, such as the servo
# simulations, away from them. DEPENDS only sets the order: they also run when
# one of those tests fails or isn't selected. Keep this after the last add_test.
get_property(AES67_OTHER_TESTS DIRECTORY PROPERTY TESTS)
list(REMOVE_ITEM AES67_OTHER_TESTS ${AES67_NETWORK_TESTS})
set_tests_properties(PtpTimeReceiver PtpClockSource PROPERTIES DEPENDS "${AES67_OTHER_TESTS}")
