//
// ControlProbe.h
// AES67 macOS Driver - issue #27, step 0 of Docs/ControlChannel-Plan.md
//
// Names and small helpers that the probe driver and its client share. Every
// name differs from the real driver's, so both can be installed together.
//

#pragma once

#include <CoreAudio/AudioHardwareBase.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <xpc/xpc.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace ControlProbe {

// The scripts, the driver's Info.plist and the LaunchDaemon's plist repeat
// some of these. Tests/test-control-probe-scripts.sh compares them.
constexpr const char* kDeviceUID = "com.aes67driver.controlprobe.device";
constexpr const char* kModelUID = "com.aes67driver.controlprobe.model";
constexpr const char* kDeviceName = "AES67 Control Probe";
constexpr const char* kServiceName = "com.aes67driver.controlprobe.service";

// install.sh makes both directories, owned by _coreaudiod. The driver writes
// a key file into each when Core Audio loads it.
constexpr const char* kRootKeyPath = "/Library/Application Support/AES67ControlProbe/root-only/key";
constexpr const char* kAdminKeyPath = "/Library/Application Support/AES67ControlProbe/admins/key";
// Not a secret: the probe checks who can read the files, not what they protect
constexpr const char* kKeyText = "control probe test key\n";

// Custom properties, all text, global scope, main element
constexpr AudioObjectPropertySelector kText = 'pbtx';     // read and write: gives back what was written
constexpr AudioObjectPropertySelector kRequest = 'pbrq';  // read and write: never gives back what was written
constexpr AudioObjectPropertySelector kState = 'pbst';    // read: what the driver saw, "key=value" lines
constexpr AudioObjectPropertySelector kTick = 'pbtk';     // read: whole seconds of uptime, never notified
constexpr AudioObjectPropertySelector kSlow = 'pbsl';     // read: takes kSlowSeconds

struct FixedText {
    AudioObjectPropertySelector selector;
    size_t bytes;
};
// Read only, so reading is tested even if writing doesn't work
constexpr std::array<FixedText, 3> kFixedTexts{{{'pb1k', 1024}, {'pb64', 64 * 1024}, {'pb1m', 1024 * 1024}}};
// For the 10,000 reads of item 5, as long as the text that item writes
constexpr FixedText kRepeatText{'pb4k', 4096};

// Requests that kRequest acts on. Any other text is counted, and notified.
constexpr const char* kRefuseRequest = "refuse";   // SetPropertyData returns kRefusedError
constexpr const char* kStatePrefix = "state ";     // the rest comes back as "nonce" in kState. Not counted
constexpr const char* kQuietPrefix = "quiet ";     // counted, but not notified
// What reading kRequest gives, followed by the number of counted requests
constexpr const char* kRequestsPrefix = "requests=";
constexpr OSStatus kRefusedError = 'pbno';

constexpr unsigned kSlowSeconds = 2;

/// `bytes` bytes of UTF-8 that differ for each seed. It starts with two
/// characters outside ASCII, as stream names can have them.
inline std::string makeText(size_t bytes, uint32_t seed) {
    std::string text = "\xC3\xA9\xE4\xB8\xAD";
    uint32_t value = seed;
    while (text.size() < bytes) {
        value = value * 1664525u + 1013904223u;
        text += static_cast<char>('a' + (value >> 16) % 26);
    }
    return text;
}

/// The caller releases the result. Null if `text` isn't UTF-8.
inline CFStringRef toCFString(const std::string& text) {
    return CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(text.data()),
                                   static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8, false);
}

inline std::string toString(CFStringRef text) {
    if (!text) return {};
    const CFRange all = CFRangeMake(0, CFStringGetLength(text));
    CFIndex bytes = 0;
    CFStringGetBytes(text, all, kCFStringEncodingUTF8, 0, false, nullptr, 0, &bytes);
    std::string result(static_cast<size_t>(bytes), '\0');
    CFStringGetBytes(text, all, kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(result.data()), bytes,
                     nullptr);
    return result;
}

/// Sends one message to the probe's Mach service and waits up to 5 seconds.
/// Returns "ok uid=<the user ID the service saw>", or what went wrong.
inline std::string pingService() {
    struct Answer {
        std::string text;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
    };
    constexpr uint64_t kPing = 41;
    auto answer = std::make_shared<Answer>();

    dispatch_queue_t queue = dispatch_queue_create("com.aes67driver.controlprobe.ping", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t connection =
        xpc_connection_create_mach_service(kServiceName, queue, XPC_CONNECTION_MACH_SERVICE_PRIVILEGED);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t) {
      // Errors also reach the reply handler below
    });
    xpc_connection_resume(connection);

    xpc_object_t message = xpc_dictionary_create(nullptr, nullptr, 0);
    xpc_dictionary_set_uint64(message, "ping", kPing);
    xpc_connection_send_message_with_reply(connection, message, queue, ^(xpc_object_t reply) {
      if (xpc_get_type(reply) == XPC_TYPE_DICTIONARY) {
          answer->text = xpc_dictionary_get_uint64(reply, "pong") == kPing + 1
                             ? "ok uid=" + std::to_string(xpc_dictionary_get_uint64(reply, "uid"))
                             : "wrong answer";
      } else {
          const char* description = xpc_dictionary_get_string(reply, XPC_ERROR_KEY_DESCRIPTION);
          answer->text = description ? description : "unknown XPC error";
      }
      dispatch_semaphore_signal(answer->done);
    });
    xpc_release(message);

    const bool answered =
        dispatch_semaphore_wait(answer->done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
    const std::string result = answered ? answer->text : "no answer in 5 seconds";
    // The semaphore and the queue are left to the process: after a timeout the
    // reply handler still runs, with an error, once the connection is cancelled
    xpc_connection_cancel(connection);
    xpc_release(connection);
    return result;
}

}  // namespace ControlProbe
