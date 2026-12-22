/// @file HttpGet.h
/// @brief A bounded HTTP GET for addresses that come from the network, with
/// macOS's libcurl. For the NMOS part of browse (#384).

#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

namespace AES67 {
namespace Ctl {

struct HttpReply {
    int status{0};
    std::string body;
    std::string pagingSince;  ///< the X-Paging-Since header (IS-04 pagination)
    std::string peer;         ///< the IPv4 address that answered
    std::string problem;      ///< why there is no usable body, or ""
};

/// The host in `url`, or nullopt if it is not one httpGet() will ask for:
/// "http://host[:port][/path][?query]" in printable ASCII, without a user
/// name or an IPv6 address.
std::optional<std::string> httpHost(const std::string& url);

/// Reads `url`, by `deadline` and with at most `maxBody` bytes. It connects
/// over the interface with `interfaceAddress` only, and never to this Mac's
/// loopback (unless that is the interface) or a multicast address, whatever
/// a name resolves to. A redirect is checked the same way. It sends no
/// credentials or cookies and uses no proxy.
HttpReply httpGet(const std::string& url, const std::string& interfaceAddress, size_t maxBody,
                  std::chrono::steady_clock::time_point deadline);

}  // namespace Ctl
}  // namespace AES67
