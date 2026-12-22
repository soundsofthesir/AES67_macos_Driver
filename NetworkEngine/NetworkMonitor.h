/// @file NetworkMonitor.h
/// @brief Reports when an interface that streams use changes.

#pragma once

#include "NetworkInterfaceDetection.h"
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace AES67 {

/// Watches interface settings ("en0", an IPv4 address, or "" for auto, the
/// interface that routes a destination) and calls the handler when one's state changes: a new address
/// (DHCP), link down or up (Wi-Fi roam, cable), a new interface index (an
/// adapter replugged), or a different interface behind "" (auto). Polling
/// getifaddrs once a second needs no notification API inside the sandboxed
/// driver host and costs next to nothing.
class NetworkMonitor {
public:
    using StateProvider =
        std::function<std::optional<NetworkInterfaceDetection::InterfaceState>(const std::string& setting,
                                                                               const std::string& destination)>;
    /// `destination` is empty for a named interface
    using ChangeHandler = std::function<void(const std::string& setting, const std::string& destination)>;
    using PollHandler = std::function<void()>;

    struct Config {
        std::chrono::milliseconds interval{1000};
        StateProvider provider;  // empty: NetworkInterfaceDetection::currentState
    };

    /// The handler runs on the monitor's thread, without the monitor's lock
    /// held, so it may call back into code that calls watch(). If it throws,
    /// the change is logged and reported again on the next poll. `onPoll`, if
    /// set, runs the same way after every poll, once its changes are handled.
    NetworkMonitor(Config config, ChangeHandler handler, PollHandler onPoll = {});
    ~NetworkMonitor();

    /// Ends the monitor's thread, and waits for a handler still running on it.
    /// The other calls still work, but nothing is reported any more.
    void stop();

    NetworkMonitor(const NetworkMonitor&) = delete;
    NetworkMonitor& operator=(const NetworkMonitor&) = delete;

    /// Start watching `setting`, from its current state. For auto that is the
    /// interface that routes `destination` (a stream's group), and each
    /// destination is watched and reported on its own. Watching the same again
    /// reports nothing twice.
    void watch(const std::string& setting, const std::string& destination = {});
    /// Undo one watch() of the same; the last one stops the watching.
    void unwatch(const std::string& setting, const std::string& destination = {});

private:
    using Key = std::pair<std::string, std::string>;  // setting, destination (empty for a named interface)
    struct Watched {
        std::optional<NetworkInterfaceDetection::InterfaceState> state;
        size_t watchers{0};
    };

    void run();
    static Key keyOf(const std::string& setting, const std::string& destination);
    std::optional<NetworkInterfaceDetection::InterfaceState> stateOf(const Key& key) const;

    const Config config_;
    const ChangeHandler handler_;
    const PollHandler onPoll_;

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_{false};
    std::map<Key, Watched> watched_;
    std::thread thread_;
};

} // namespace AES67
