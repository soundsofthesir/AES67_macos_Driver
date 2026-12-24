//
// ChangeRequests.h
// AES67 macOS Driver
// What the commands "add", "remove" and "remap" of "aesq" ask for (Docs/ControlChannel-Plan.md).
//

#pragma once

#include "Refusal.h"
#include "../../Shared/Types.h"
#include "../Json.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace AES67::Control {

/// Adds a receive stream, or a send stream in as many parts as it needs.
inline constexpr const char* kAddCommand = "add";
/// Removes streams by their IDs.
inline constexpr const char* kRemoveCommand = "remove";
/// Moves one stream to other device channels while it plays on.
inline constexpr const char* kRemapCommand = "remap";

// The limits of a request's fields, in bytes of UTF-8. A longer field refuses the request.
inline constexpr size_t kMaxNewNameBytes = 64;
/// Far more than an announcement can carry (SAPAnnouncer::kMaxSdpBytes): one
/// from RTSP or a file can be longer. What the parser doesn't know of it is
/// saved in streams.json.
inline constexpr size_t kMaxNewSdpBytes = 8u << 10;
inline constexpr size_t kMaxInterfaceBytes = 15;  ///< macOS has no longer name (IFNAMSIZ less the 0)
/// As many streams as the device has channels, each way.
inline constexpr size_t kMaxRemovedStreams = 256;

struct NewReceive {
    std::string sdp;  ///< as the sender describes it
    /// The receive stream that this is a corrected description of. The new one
    /// takes its place, with its ID and what the user chose for it.
    std::optional<StreamID> replaced{};
};

struct NewSend {
    std::string name;
    uint16_t channels{2};              ///< more than 8 make a stream for each 8
    std::optional<std::string> group;  ///< the first part's. Without it the driver picks free ones
    uint16_t port{5004};
    std::optional<double> packetTimeMs;    ///< AES67's 1 ms without it
    std::optional<uint32_t> sampleRate;    ///< the device's without it
    uint8_t ttl{32};
};

struct AddRequest {
    uint64_t revision{0};  ///< of the "aesl" that the asker decided by
    /// Its name, or "auto" as in streams.json: the one the routing table gives.
    /// "" only for a stream that replaces another: the other's setting stays
    std::string networkInterface;
    /// The first device channel, from 0 as in "aesl". Without it the driver picks
    /// free ones, first of all those of the stream that is replaced.
    std::optional<uint16_t> firstDeviceChannel;
    std::variant<NewReceive, NewSend> stream;
};

struct RemoveRequest {
    uint64_t revision{0};
    std::vector<StreamID> streams;
};

struct RemapRequest {
    uint64_t revision{0};
    StreamID stream;
    uint16_t firstDeviceChannel{0};  ///< where it goes, from 0 as in "aesl"
};

/// The JSON of a request, for makeRequest().
JsonValue toJSON(const AddRequest& request);
JsonValue toJSON(const RemoveRequest& request);
JsonValue toJSON(const RemapRequest& request);

/// The request in `json`, or why it can't be used. A field that this driver
/// doesn't know refuses it: ignoring it could do something else than was asked.
/// So do control characters, marks in a name that hide or reorder text, text that isn't UTF-8, and a number that isn't
/// one or doesn't fit. The reasons quote at most a part of a field's name.
std::variant<AddRequest, Refusal> parseAdd(std::string_view json);
std::variant<RemoveRequest, Refusal> parseRemove(std::string_view json);
std::variant<RemapRequest, Refusal> parseRemap(std::string_view json);

} // namespace AES67::Control
