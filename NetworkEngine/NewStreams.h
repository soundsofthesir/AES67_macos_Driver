//
// NewStreams.h
// AES67 macOS Driver
// Turns the request "add" (#27) into the streams to add, and checks "remap"
//

#pragma once

#include "Control/ChangeRequests.h"
#include "StreamConfig.h"
#include "StreamSetup.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace AES67 {

/// What planStreams() has to know of the Mac.
struct AddSite {
    uint32_t deviceRate{48000};
    /// The IPv4 address of the interface `setting` for a stream to `destination`,
    /// "" without one. Only for "auto" does it depend on the destination
    std::function<std::string(const std::string& setting, const std::string& destination)> addressFor;
    /// Its name, for a stream that replaces another. Without it the source filter can stay too often
    Setup::InterfaceOf interfaceOf{};
};

/// The streams that `request` adds beside `existing`, all streams that run or
/// are saved, or why it can't: one receive stream as its sender describes it,
/// or the parts of a send stream (Setup::sendParts()). It touches nothing.
///
/// Streams that aren't loaded hold their channels, address and port too, as
/// for aes67ctl: the driver never puts a new stream in the place of one that
/// is there. Where the request leaves it to the driver, the stream goes on the
/// first free channels in a row. A send stream goes to addresses that no
/// stream here has, on any port or in either direction.
///
/// A receive stream that replaces another (NewReceive::replaced) has that one's
/// ID and all that the user chose for it, and its place if the channels fit
/// there. Put the loaded streams first in `existing`, as for whyNotMove().
std::variant<std::vector<PersistedStreamConfig>, Control::Refusal> planStreams(
    const Control::AddRequest& request, const std::vector<SavedStreamEntry>& existing, const AddSite& site);

/// The entry with `id` in `existing`, null if there is none. Of two it is the first.
const SavedStreamEntry* entryWith(const std::vector<SavedStreamEntry>& existing, const StreamID& id);

/// What a request gets that names a stream which isn't there.
Control::Refusal noStreamWith(const StreamID& id);

/// Why `moved`, one of `existing`, can't have the device channels from
/// `firstDeviceChannel` on, or nullopt if it can. It may overlap the channels
/// it holds now. Put the loaded streams first in `existing`: where two list a
/// channel, the first one holds it.
std::optional<Control::Refusal> whyNotMove(const std::vector<SavedStreamEntry>& existing, const SavedStreamEntry& moved,
                                           uint16_t firstDeviceChannel);

/// The first of `count` multicast addresses in a row that no stream in
/// `existing` has, "" if there are none. They are in 239.69.0.0/16, the only
/// range that Dante devices take AES67 streams from unless they are set to
/// another. The third number is the last of `interfaceAddress`, so that Macs
/// on one network start in different places. What other devices send isn't known here.
std::string freeSendGroup(const std::vector<SavedStreamEntry>& existing, uint32_t count,
                          const std::string& interfaceAddress);

} // namespace AES67
