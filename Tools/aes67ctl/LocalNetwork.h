/// @file LocalNetwork.h
/// @brief Whether macOS keeps a program off the local network (System Settings
/// > Privacy & Security > Local Network). macOS 27.3 gives mDNS no error then,
/// it only finds nothing. A send fails with EHOSTUNREACH.

#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string>

namespace AES67 {
namespace Ctl {

/// The errno of a multicast send on this interface, 0 if macOS allows it. The
/// packet has a TTL of 0, so it never leaves the Mac.
int trySend(const std::string& interfaceAddress);

class LocalNetworkCheck {
public:
    using Clock = std::chrono::steady_clock;
    /// A send can also fail for a moment, while the network changes. The Manager
    /// app expects the refusal within 3 seconds (NetworkSearch.swift).
    static constexpr std::chrono::seconds kRefusedFor{1};

    /// `send` is trySend(). Tests pass their own.
    explicit LocalNetworkCheck(std::function<int()> send) : send_(std::move(send)) {}

    bool isDenied(Clock::time_point now);

private:
    std::function<int()> send_;
    std::optional<Clock::time_point> refusedSince_;
};

}  // namespace Ctl
}  // namespace AES67
