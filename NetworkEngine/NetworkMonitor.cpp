/// @file NetworkMonitor.cpp

#include "NetworkMonitor.h"
#include "ThreadGuard.h"
#include "../Driver/DebugLog.h"
#include <algorithm>
#include <exception>
#include <utility>
#include <vector>

namespace AES67 {

NetworkMonitor::NetworkMonitor(Config config, ChangeHandler handler, PollHandler onPoll)
    : config_(std::move(config))
    , handler_(std::move(handler))
    , onPoll_(std::move(onPoll))
    , thread_([this] { run(); })
{
}

NetworkMonitor::~NetworkMonitor() {
    stop();
}

void NetworkMonitor::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

std::optional<NetworkInterfaceDetection::InterfaceState> NetworkMonitor::stateOf(const Key& key) const {
    return config_.provider ? config_.provider(key.first, key.second)
                            : NetworkInterfaceDetection::currentState(key.first, key.second);
}

NetworkMonitor::Key NetworkMonitor::keyOf(const std::string& setting, const std::string& destination) {
    return {setting, NetworkInterfaceDetection::isAuto(setting) ? destination : std::string{}};
}

void NetworkMonitor::watch(const std::string& setting, const std::string& destination) {
    const Key key = keyOf(setting, destination);
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = watched_.find(key);
    if (it == watched_.end()) {
        it = watched_.emplace(key, Watched{stateOf(key), 0}).first;
    }
    ++it->second.watchers;
}

void NetworkMonitor::unwatch(const std::string& setting, const std::string& destination) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = watched_.find(keyOf(setting, destination));
    if (it != watched_.end() && --it->second.watchers == 0) {
        watched_.erase(it);
    }
}

void NetworkMonitor::run() {
    std::vector<Key> failed;  // changes whose handler threw, reported again
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        wake_.wait_for(lock, config_.interval, [this] { return stopping_; });
        if (stopping_) {
            break;
        }
        // A pass that throws (the provider, or bad_alloc) is tried again at
        // the next interval; escaping would terminate the driver host (#113)
        const bool passed = runGuarded("NetworkMonitor", [&] {
            // Look up states without the lock (getifaddrs), then record changes
            std::vector<Key> keys;
            for (const auto& entry : watched_) {
                keys.push_back(entry.first);
            }
            lock.unlock();
            std::vector<std::pair<Key, std::optional<NetworkInterfaceDetection::InterfaceState>>> current;
            for (const auto& key : keys) {
                current.emplace_back(key, stateOf(key));
            }
            lock.lock();

            std::vector<Key> changed = std::move(failed);
            failed.clear();
            for (auto& [key, state] : current) {
                auto it = watched_.find(key);
                if (it != watched_.end() && it->second.state != state) {
                    it->second.state = std::move(state);
                    if (std::find(changed.begin(), changed.end(), key) == changed.end()) {
                        changed.push_back(key);
                    }
                }
            }

            // Report without the lock: the handler may call watch(). An exception
            // escaping this thread would terminate the driver host (#71)
            lock.unlock();
            for (const auto& key : changed) {
                try {
                    handler_(key.first, key.second);
                } catch (const std::exception& e) {
                    AES67_LOGF("NetworkMonitor: handling a change of '%s' failed (%s); retrying", key.first.c_str(), e.what());
                    failed.push_back(key);
                } catch (...) {
                    AES67_LOGF("NetworkMonitor: handling a change of '%s' failed; retrying", key.first.c_str());
                    failed.push_back(key);
                }
            }
            if (onPoll_) {
                onPoll_();
            }
            lock.lock();
        });
        if (!passed && !lock.owns_lock()) {
            lock.lock();
        }
    }
}

} // namespace AES67
