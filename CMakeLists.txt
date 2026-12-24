# CMakeLists.txt
# AES67 macOS Driver - Build #4
# Cross-platform build configuration

cmake_minimum_required(VERSION 3.20)

# Set before project(): CMake reads these when it initialises the compiler and
# linker flags. Set after project() they are silently ignored, which leaves the
# build host's deployment target in the bundle (a driver built on macOS 26 then
# refuses to load on macOS 13) and makes the "universal" default below inert.
if(APPLE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS version")
    set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "Build architectures")
endif()

# Read version from VERSION.txt
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION.txt" VERSION_STRING)
# Re-run CMake when the version changes, or an incremental build keeps the old one
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS VERSION.txt)
string(STRIP "${VERSION_STRING}" VERSION_STRING)
string(REGEX MATCH "([0-9]+)\\.([0-9]+)\\.([0-9]+)-build\\.([0-9]+)" _ "${VERSION_STRING}")
set(VERSION_MAJOR ${CMAKE_MATCH_1})
set(VERSION_MINOR ${CMAKE_MATCH_2})
set(VERSION_PATCH ${CMAKE_MATCH_3})
set(VERSION_BUILD ${CMAKE_MATCH_4})

project(AES67Driver
    VERSION ${VERSION_MAJOR}.${VERSION_MINOR}.${VERSION_PATCH}
    LANGUAGES CXX OBJCXX
    DESCRIPTION "AES67/RAVENNA/Dante Audio Driver for macOS"
)

message(STATUS "AES67 Driver Build #${VERSION_BUILD}")

# Version.h: the version, the git commit and the release tag, regenerated on every
# build so aes67ctl and the driver report the commit they were built from
set(AES67_VERSION_HEADER "${CMAKE_BINARY_DIR}/generated/Version.h")
set(AES67_VERSION_ARGS
    -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
    -DOUTPUT=${AES67_VERSION_HEADER}
    -DVERSION=${PROJECT_VERSION}
    -DBUILD=${VERSION_BUILD})
execute_process(COMMAND ${CMAKE_COMMAND} ${AES67_VERSION_ARGS} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateVersion.cmake)
add_custom_target(aes67_version ALL
    COMMAND ${CMAKE_COMMAND} ${AES67_VERSION_ARGS} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateVersion.cmake
    BYPRODUCTS ${AES67_VERSION_HEADER}
    COMMENT "Checking Version.h"
    VERBATIM)
include_directories(${CMAKE_BINARY_DIR}/generated)

# C++ Standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# macOS specific settings (deployment target and architectures are set above,
# before project(), where CMake reads them)
if(APPLE)
    # Enable Hardened Runtime for notarization
    set(CMAKE_XCODE_ATTRIBUTE_ENABLE_HARDENED_RUNTIME YES)

    # Code signing (set to "-" for ad-hoc signing during development)
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "-" CACHE STRING "Code signing identity")
    set(CMAKE_XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "" CACHE STRING "Development team ID")
endif()

# Compiler flags
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
    add_compile_options(
        -Wall -Wextra -Wpedantic
        -Wno-unused-parameter
        -Wno-missing-field-initializers
        # libASPL's parameter structs are built with designated initializers,
        # which clang accepts in C++17 as an extension. Its own headers list
        # some out of order; CMake can't mark /usr/local/include as a system
        # directory, so those warnings would otherwise show in every file.
        -Wno-c++20-designator
        -Wno-reorder-init-list
    )
    # Debug flags
    set(CMAKE_CXX_FLAGS_DEBUG "-g -O0")
    # Release flags
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
endif()

# Sanitizers, for CI and local debugging. Applies to every target, the driver
# bundle included, so don't install a sanitized driver into coreaudiod.
option(AES67_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(AES67_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# ThreadSanitizer, for the threads that share ring buffers, the jitter buffer
# and the clock latches. It can't be combined with AddressSanitizer.
option(AES67_SANITIZE_THREAD "Build with ThreadSanitizer" OFF)
if(AES67_SANITIZE_THREAD)
    if(AES67_SANITIZE)
        message(FATAL_ERROR "AES67_SANITIZE and AES67_SANITIZE_THREAD are mutually exclusive")
    endif()
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

# ============================================================================
# Dependencies
# ============================================================================

# Check if ASPL submodule exists
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/libASPL/aspl/Plugin.hpp")
    set(ASPL_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/libASPL")
    message(STATUS "Using ASPL from submodule: ${ASPL_INCLUDE_DIR}")

    # Add ASPL as a subdirectory if it has its own CMakeLists.txt
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/libASPL/CMakeLists.txt")
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/external/libASPL" ASPL)
        set(ASPL_LIBRARY ASPL::ASPL)
    else()
        # If ASPL doesn't have CMakeLists.txt, treat as header-only
        set(ASPL_LIBRARY "")
    endif()
else()
    # Find libASPL (header-only library) in system locations
    find_path(ASPL_INCLUDE_DIR aspl/Plugin.hpp
        PATHS
            /usr/local/include
            /opt/homebrew/include
            ${CMAKE_SOURCE_DIR}/external/libASPL/include
    )

    # Also find libASPL static library
    find_library(ASPL_LIBRARY ASPL
        PATHS
            /usr/local/lib
            /opt/homebrew/lib
    )

    if(NOT ASPL_INCLUDE_DIR)
        message(FATAL_ERROR "libASPL not found. Please install from https://github.com/gavv/libASPL or add as submodule in external/libASPL/")
    endif()

    message(STATUS "Found libASPL: ${ASPL_INCLUDE_DIR}")
endif()

# ============================================================================
# Shared Library
# ============================================================================

# Common source files for both driver and tests
set(SHARED_SOURCES
    Shared/Types.cpp
)

# Driver source files
set(DRIVER_SOURCES
    Driver/SDPParser.cpp
    Driver/AES67Device.cpp
    Driver/AES67IOHandler.cpp
    Driver/VolumeScale.cpp
    Driver/AudioThreadPriority.cpp
)

# Network Engine source files
set(NETWORK_SOURCES
    NetworkEngine/ChannelAllocator.cpp
    NetworkEngine/StreamChannelMapper.cpp
    NetworkEngine/StreamAnnouncer.cpp
    NetworkEngine/StreamManager.cpp
    NetworkEngine/StreamManagerReload.cpp
    NetworkEngine/StreamManagerChange.cpp
    NetworkEngine/NewStreams.cpp
    NetworkEngine/StreamSetup.cpp
    NetworkEngine/SendDescription.cpp
    NetworkEngine/StreamsFile.cpp
    NetworkEngine/StreamConfig.cpp
    NetworkEngine/Json.cpp
    NetworkEngine/Control/ControlKey.cpp
    NetworkEngine/Control/ControlMessages.cpp
    NetworkEngine/Control/ControlRequests.cpp
    NetworkEngine/Control/ChangeRequests.cpp
    NetworkEngine/RTP/SimpleRTP.cpp
    NetworkEngine/RTP/RtpPacket.cpp
    NetworkEngine/RTP/RTPReceiver.cpp
    NetworkEngine/RTP/RTPTransmitter.cpp
    NetworkEngine/RTP/RtpPlacement.cpp
    NetworkEngine/RTP/RtcpPacket.cpp
    NetworkEngine/RTP/RtcpSession.cpp
    NetworkEngine/RTP/RtcpReporter.cpp
    NetworkEngine/Clock/TimestampedAudioBuffer.cpp
    NetworkEngine/Clock/RecoveredClockSource.cpp
    NetworkEngine/Clock/PtpClockControl.cpp
    NetworkEngine/Clock/PtpClockSource.cpp
    NetworkEngine/PTP/PtpMessages.cpp
    NetworkEngine/PTP/PtpBestMaster.cpp
    NetworkEngine/PTP/PtpServo.cpp
    NetworkEngine/PTP/PtpSocket.cpp
    NetworkEngine/PTP/PtpTimeReceiver.cpp
    NetworkEngine/PTP/PtpOwnTimeFile.cpp
    NetworkEngine/PTP/PtpSettings.cpp
    NetworkEngine/NetworkUtils.cpp
    NetworkEngine/NetworkInterfaceDetection.cpp
    NetworkEngine/NetworkMonitor.cpp
    NetworkEngine/Discovery/SAPListener.cpp
    NetworkEngine/Discovery/SAPAnnouncer.cpp
    NetworkEngine/Discovery/RTSPClient.cpp
)

# Combine all C++ sources
set(ALL_CPP_SOURCES
    ${SHARED_SOURCES}
    ${DRIVER_SOURCES}
    ${NETWORK_SOURCES}
)

# ============================================================================
# AudioServerPlugIn Bundle (macOS only)
# ============================================================================

if(APPLE)
    # Create driver bundle
    add_library(AES67Driver MODULE
        ${ALL_CPP_SOURCES}
        Driver/PlugInMain.cpp  # AudioServerPlugIn entry point
    )
    add_dependencies(AES67Driver aes67_version)

    target_include_directories(AES67Driver PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${ASPL_INCLUDE_DIR}
    )

    target_link_libraries(AES67Driver PRIVATE
        ${ASPL_LIBRARY}
        "-framework CoreAudio"
        "-framework CoreFoundation"
        "-framework AudioToolbox"
    )

    # Bundle properties
    set_target_properties(AES67Driver PROPERTIES
        BUNDLE TRUE
        BUNDLE_EXTENSION "driver"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Driver/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "AES67"
        MACOSX_BUNDLE_BUNDLE_VERSION "${VERSION_BUILD}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.aes67driver.audiodevice"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "com.aes67driver.audiodevice"
        XCODE_ATTRIBUTE_MACOSX_DEPLOYMENT_TARGET "13.0"
        OSX_DEPLOYMENT_TARGET "13.0"
    )

    # Seal the whole bundle. The linker signs only the binary, ad hoc, which
    # leaves Info.plist outside the signature ("code has no resources but
    # signature indicates they must be present"), so the bundle does not pass
    # codesign --verify. Re-sign the bundle, still ad hoc, after every link.
    #
    # AES67 Manager runs the copy of aes67ctl in Contents/Helpers as root. Only
    # root can change it there, but Homebrew on Intel Macs gives /usr/local/bin
    # to a user. It is signed first, as the bundle's signature covers it. The
    # link depends on aes67ctl, so that a new one gets into the bundle too.
    set_property(TARGET AES67Driver APPEND PROPERTY LINK_DEPENDS "$<TARGET_FILE:aes67ctl>")
    add_dependencies(AES67Driver aes67ctl)
    set(AES67_HELPERS "$<TARGET_BUNDLE_DIR:AES67Driver>/Contents/Helpers")
    add_custom_command(TARGET AES67Driver POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${AES67_HELPERS}"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:aes67ctl>" "${AES67_HELPERS}/aes67ctl"
        COMMAND codesign --force --sign - "${AES67_HELPERS}/aes67ctl"
        COMMAND codesign --force --sign - "$<TARGET_BUNDLE_DIR:AES67Driver>"
        COMMENT "Ad-hoc signing AES67Driver.driver"
        VERBATIM
    )

    # Install to standard location
    install(TARGETS AES67Driver
        LIBRARY DESTINATION "/Library/Audio/Plug-Ins/HAL"
        BUNDLE DESTINATION "/Library/Audio/Plug-Ins/HAL"
    )
endif()

# ============================================================================
# Manager App (SwiftUI - macOS only)
# ============================================================================

option(BUILD_MANAGER_APP "Build and install the Manager app" ON)

if(APPLE)
    if(BUILD_MANAGER_APP)
        add_custom_target(ManagerApp ALL
            COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/ManagerApp/build.sh
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/ManagerApp
            COMMENT "Building AES67 Manager App (SwiftUI)"
            VERBATIM
        )

        # Install the Manager app to /Applications
        install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/ManagerApp/AES67Manager.app
            DESTINATION "/Applications"
            USE_SOURCE_PERMISSIONS
        )
    endif()

    # Installer target (explicit only — not part of ALL)
    add_custom_target(installer
        COMMAND ${CMAKE_COMMAND} -E env
            "DRIVER_BUILD_PATH=$<TARGET_BUNDLE_DIR:AES67Driver>"
            "CTL_BUILD_PATH=$<TARGET_FILE:aes67ctl>"
            ${CMAKE_CURRENT_SOURCE_DIR}/Installer/build-installer.sh
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/Installer
        COMMENT "Building .pkg installer"
        VERBATIM
    )
    add_dependencies(installer AES67Driver aes67ctl)
    if(TARGET ManagerApp)
        add_dependencies(installer ManagerApp)
    endif()

    # The .pkg installs both here too
    install(PROGRAMS Installer/uninstall.sh
        DESTINATION "/usr/local/bin"
        RENAME aes67driver-uninstall
    )
    install(PROGRAMS Tools/hardware-report.sh
        DESTINATION "/usr/local/bin"
        RENAME aes67driver-report
    )
endif()

# ============================================================================
# Tests
# ============================================================================

if(APPLE)
    add_subdirectory(Tools/aes67ctl)

    # Configure the installed driver as the .pkg does (#167). Skipped when
    # staging into DESTDIR: nothing is installed on this Mac then.
    # Declared after aes67ctl so it's installed before its LaunchDaemon starts.
    install(CODE "
        if(\"\$ENV{DESTDIR}\" STREQUAL \"\")
            execute_process(COMMAND \"${CMAKE_CURRENT_SOURCE_DIR}/Installer/scripts/configure-driver\"
                            RESULT_VARIABLE configureResult)
            if(NOT configureResult EQUAL 0)
                message(FATAL_ERROR \"Installer/scripts/configure-driver failed; run the install with sudo\")
            endif()
        endif()
    ")
endif()

option(BUILD_TESTS "Build unit tests" ON)

if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(Tests)
endif()

# ============================================================================
# Examples
# ============================================================================

option(BUILD_EXAMPLES "Build example programs" ON)

if(BUILD_EXAMPLES)
    add_subdirectory(Examples)
endif()

# ============================================================================
# Tools
# ============================================================================

option(BUILD_TOOLS "Build test and debugging tools" ON)

if(BUILD_TOOLS)
    add_subdirectory(Tools)
endif()

# ============================================================================
# Documentation
# ============================================================================

find_package(Doxygen QUIET)

if(DOXYGEN_FOUND)
    set(DOXYGEN_IN ${CMAKE_CURRENT_SOURCE_DIR}/Docs/Doxyfile.in)
    set(DOXYGEN_OUT ${CMAKE_CURRENT_BINARY_DIR}/Doxyfile)
    configure_file(${DOXYGEN_IN} ${DOXYGEN_OUT} @ONLY)

    add_custom_target(docs
        COMMAND ${DOXYGEN_EXECUTABLE} ${DOXYGEN_OUT}
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        COMMENT "Generating API documentation with Doxygen"
        VERBATIM
    )
else()
    message(STATUS "Doxygen not found — 'make docs' target will not be available")
endif()

# ============================================================================
# Installation
# ============================================================================

# Install README and documentation
install(FILES
    README.md
    VERSION.txt
    DESTINATION share/doc/AES67Driver
)

# Install example SDP files
install(DIRECTORY Docs/Examples/
    DESTINATION share/doc/AES67Driver/examples
    FILES_MATCHING PATTERN "*.sdp"
)

# ============================================================================
# Summary
# ============================================================================

message(STATUS "")
message(STATUS "AES67 Driver Configuration:")
message(STATUS "  Version: ${PROJECT_VERSION} (Build #${VERSION_BUILD})")
message(STATUS "  Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "  C++ compiler: ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
if(APPLE)
    message(STATUS "  macOS deployment target: ${CMAKE_OSX_DEPLOYMENT_TARGET}")
    message(STATUS "  Architectures: ${CMAKE_OSX_ARCHITECTURES}")
endif()
message(STATUS "  RTP: SimpleRTP (minimal implementation)")
message(STATUS "  libASPL: ${ASPL_INCLUDE_DIR}")
message(STATUS "  Manager App: ${BUILD_MANAGER_APP}")
message(STATUS "  Installer: make installer")
message(STATUS "  Tests: ${BUILD_TESTS}")
message(STATUS "  Examples: ${BUILD_EXAMPLES}")
message(STATUS "")
