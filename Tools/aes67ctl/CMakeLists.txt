# aes67ctl: sets up streams.json and ptp.json, has the driver read them, checks.
# Part of the product (the .pkg installs it), so not behind BUILD_TOOLS.

add_executable(aes67ctl
    main.cpp
    Args.cpp
    Browse.cpp
    BrowseJson.cpp
    Checks.cpp
    Dante.cpp
    HttpGet.cpp
    LocalNetwork.cpp
    Mdns.cpp
    Nmos.cpp
    Ravenna.cpp
    System.cpp
    PacketProbe.cpp
    PlayCheck.cpp
    RunCommand.cpp
    KeepAlive.cpp
    LiveStatus.cpp
    Reload.cpp
    DriverChange.cpp
    StatusReport.cpp
    SendSdp.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/Control/ControlKey.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/Control/ControlMessages.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/Control/ControlRequests.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/Control/ChangeRequests.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/SendDescription.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/StreamSetup.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/Discovery/SAPListener.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/Discovery/RTSPClient.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/StreamConfig.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/Json.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/PTP/PtpSettings.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/NetworkUtils.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/NetworkInterfaceDetection.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/ChannelAllocator.cpp
    ${CMAKE_SOURCE_DIR}/NetworkEngine/StreamChannelMapper.cpp
    ${CMAKE_SOURCE_DIR}/Driver/SDPParser.cpp
    ${CMAKE_SOURCE_DIR}/Shared/Types.cpp
)
add_dependencies(aes67ctl aes67_version)
target_include_directories(aes67ctl PRIVATE ${CMAKE_SOURCE_DIR})
target_compile_features(aes67ctl PRIVATE cxx_std_17)
target_link_libraries(aes67ctl PRIVATE "-framework CoreAudio" "-framework CoreFoundation" curl)
set_target_properties(aes67ctl PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

install(TARGETS aes67ctl RUNTIME DESTINATION "/usr/local/bin")
