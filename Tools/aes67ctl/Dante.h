/// @file Dante.h
/// @brief The Dante devices that announce no AES67 stream, for browse (#385).
/// They are found over mDNS. Nothing is sent to the devices themselves.

#pragma once

#include "Mdns.h"
#include "../../NetworkEngine/Discovery/SAPListener.h"
#include <chrono>
#include <map>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// How long a device gets to announce a stream. They announce about every 30 s.
constexpr std::chrono::seconds kDanteWait{40};

/// Named as Dante Controller shows it
using DanteDevice = MdnsService;

/// Looks for Dante devices with macOS's mDNS on `interfaceName`. If that
/// fails it says so on stderr, and finds none.
MdnsFinder danteOn(const std::string& interfaceName);

/// Works out which Dante devices to print, without network access.
class SilentDante {
public:
    using Clock = std::chrono::steady_clock;

    /// What to print now: each of `devices` that none of `sessions` has come
    /// from for kDanteWait, once. When `ending`, those not waited for that
    /// long too, saying so. A device that goes away and comes back, as when
    /// it restarts, is new.
    std::string report(const std::vector<DanteDevice>& devices, const std::vector<DiscoveredSession>& sessions,
                       Clock::time_point now, bool ending = false);

    /// The same devices as they are, without those not waited for that long.
    /// Each is given once, by this or by report().
    std::vector<DanteDevice> take(const std::vector<DanteDevice>& devices,
                                  const std::vector<DiscoveredSession>& sessions, Clock::time_point now);

private:
    struct Watched {
        Clock::time_point since;  ///< first seen, or last seen with a stream
        bool printed{false};
    };
    struct Silent {
        DanteDevice device;
        std::chrono::seconds waited;
    };
    std::vector<Silent> find(const std::vector<DanteDevice>& devices, const std::vector<DiscoveredSession>& sessions,
                             Clock::time_point now, bool ending);
    std::map<std::string, Watched> watched_;
};

}  // namespace Ctl
}  // namespace AES67
