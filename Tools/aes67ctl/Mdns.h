/// @file Mdns.h
/// @brief A service found over mDNS, for browse. Mdns.cpp looks for them with
/// macOS's dns_sd.h (danteOn(), ravennaOn() and nmosOn()).

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

struct MdnsService {
    std::string name;                    ///< the instance name, as its device wrote it
    std::vector<std::string> addresses;  ///< IPv4, at least one
    uint16_t port{0};
    std::map<std::string, std::string> txt{};  ///< the TXT records NMOS needs, when it was found
};

/// The services on the network now. Tests pass their own.
using MdnsFinder = std::function<std::vector<MdnsService>()>;

/// Whether macOS refused a finder of danteOn(), ravennaOn() or nmosOn() the
/// local network (System Settings > Privacy & Security > Local Network). It
/// also does while its question to the user is open. macOS 27.3 refuses without
/// an error here, which LocalNetwork.h finds. The permission is that of the app
/// that runs aes67ctl, and Terminal needs none.
bool localNetworkDenied();

}  // namespace Ctl
}  // namespace AES67
