//
// StreamAnnouncer.h
// AES67 macOS Driver
// What each send stream announces over SAP, and with which version
//

#pragma once

#include "Discovery/SAPAnnouncer.h"
#include "../Driver/SDPParser.h"
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>

namespace AES67 {

/// Announces the send streams of a StreamManager, which says which of them
/// run. SAPAnnouncer sends the packets and repeats them.
///
/// It has no lock of its own: StreamManager's streamsMutex_ is held in every
/// call, because an announcement goes with a start, a stop or a change of the
/// stream. Calls take SAPAnnouncer's lock inside that one. SAPAnnouncer's
/// thread never takes streamsMutex_, and nothing here calls StreamManager.
/// Looks up addresses and sends packets, so not for the audio or packet threads.
class StreamAnnouncer {
public:
    explicit StreamAnnouncer(SAPAnnouncer::Config config) : sap_(std::move(config)) {}

    /// Announce a stream that runs, as it is now. A description that differs
    /// from the stream's last one gets a higher o= version (RFC 8866), which
    /// is stored in `saved`. The stream is withdrawn instead if its interface
    /// has no address or its description is too long. Does nothing for a
    /// unicast stream, which goes to one receiver.
    /// @param saved The stream as it is in streams.json.
    /// @param networkInterface The stream's interface setting.
    /// @param grandmaster The one the device clock follows, or nullopt for none.
    /// @param interfaceChanged Send from a new socket.
    void announce(const StreamID& id, SDPSession& saved, const std::string& networkInterface,
                  const std::optional<SdpPtpClock>& grandmaster, bool interfaceChanged = false);

    /// The stream doesn't run now. Its version stays if it is announced again
    /// unchanged.
    void withdraw(const StreamID& id);

    /// The description the stream is announced with now, or nullopt if it isn't.
    std::optional<std::string> description(const StreamID& id) const;

    /// The stream is gone: withdraw it and forget its description.
    void remove(const StreamID& id);

#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    /// Tests only, not compiled into the driver: replace the interface address
    /// lookup (empty: no address) and the NTP clock the versions use.
    void setAddressForTesting(std::function<std::string(const std::string&)> resolve) {
        addressForTesting_ = std::move(resolve);
    }
    void setNtpSecondsForTesting(std::function<uint64_t()> now) { ntpSecondsForTesting_ = std::move(now); }
#endif

private:
#ifdef AES67_STREAM_MANAGER_TEST_HOOK
    std::function<std::string(const std::string&)> addressForTesting_;
    std::function<uint64_t()> ntpSecondsForTesting_;
#endif
    SAPAnnouncer sap_;
    std::map<StreamID, std::string> lastDescriptions_;  // each stream's last one, without its version
    std::map<StreamID, std::string> announced_;         // the whole one, while it is announced
};

} // namespace AES67
