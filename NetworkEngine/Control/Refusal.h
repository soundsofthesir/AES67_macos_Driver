//
// Refusal.h
// AES67 macOS Driver
// Why the driver doesn't do what a request asks (Docs/ControlChannel-Plan.md, "Changing streams").
//

#pragma once

#include <string>

namespace AES67::Control {

/// For a program: `code` is one of those below, and stays the same when the
/// words of `reason` change. For the user: `reason`.
struct Refusal {
    std::string code;
    std::string reason;
};

namespace RefusalCode {
inline constexpr const char* kRequest = "request";          ///< a field is missing, unknown or out of range
inline constexpr const char* kListChanged = "listChanged";  ///< "aesl" has another revision than the request
inline constexpr const char* kFileBusy = "fileBusy";        ///< another program is changing streams.json
inline constexpr const char* kFileChanged = "fileChanged";  ///< streams.json was edited since the driver read it
inline constexpr const char* kFileNotReplaceable = "fileNotReplaceable";  ///< streams.json must stay as it is
inline constexpr const char* kInterface = "interface";      ///< the interface isn't there or has no IPv4 address
inline constexpr const char* kRate = "rate";                ///< the stream is at another rate than the device
inline constexpr const char* kChannels = "channels";        ///< the channels are in use, or too few are free
inline constexpr const char* kExists = "exists";            ///< a stream has that address and port already
inline constexpr const char* kStream = "stream";            ///< the driver can't send or receive such a stream
inline constexpr const char* kNotStarted = "notStarted";    ///< the stream was tried, and didn't start
inline constexpr const char* kNotFound = "notFound";        ///< there is no stream with that ID
} // namespace RefusalCode

} // namespace AES67::Control
