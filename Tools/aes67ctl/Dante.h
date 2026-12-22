/// @file Dante.h
/// @brief The Dante devices that announce no AES67 stream, for browse (#385).
/// They are found over mDNS. Nothing is sent to the devices themselves.

#pragma once

#include "../../NetworkEngine/Discovery/SAPListener.h"
#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// How long a device gets to announce a stream. They announce about every 30 s.
constexpr std::chrono::seconds kDanteWait{40};

struct DanteDevice {
    std::string name;                    ///< as Dante Controller shows it
    std::vector<std::string> addresses;  ///< IPv4, at least one
};

/// The Dante devices on the network now. Tests pass their own.
using DanteFinder = std::function<std::vector<DanteDevice>()>;

/// Looks for Dante devices with macOS's mDNS on `interfaceName`. If that
/// fails it says so on stderr, and finds none.
DanteFinder danteOn(const std::string& interfaceName);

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

private:
    struct Watched {
        Clock::time_point since;  ///< first seen, or last seen with a stream
        bool printed{false};
    };
    std::map<std::string, Watched> watched_;
};

}  // namespace Ctl
}  // namespace AES67
