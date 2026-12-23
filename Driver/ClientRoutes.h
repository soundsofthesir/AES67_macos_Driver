//
// ClientRoutes.h
// AES67 macOS Driver
// Which output channels each app's audio goes to (#142)
//

#pragma once

#include "../Shared/Types.h"
#include "HalExceptionGuard.h"
#include "LevelRamp.h"
#include <aspl/Client.hpp>
#include <aspl/ControlRequestHandler.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace AES67 {

// Moves an app's first `channels` channels to the device channels from
// `firstChannel` on, and silences the rest, so that nothing of it lands on
// another app's channels. The default takes every channel to itself: the
// route of an app that picks its own channels. Zero channels is silence.
struct ChannelRoute {
    uint16_t firstChannel{0};
    uint16_t channels{DeviceConfig::kMaxChannels};

    bool fitsDevice() const noexcept { return firstChannel + channels <= static_cast<int>(DeviceConfig::kMaxChannels); }

    // `frames` holds frameCount interleaved frames of kMaxChannels samples.
    // RT-SAFE: works in place
    void apply(float* frames, uint32_t frameCount) const noexcept {
        constexpr size_t kChannels = DeviceConfig::kMaxChannels;
        if (channels == kChannels) {
            return;  // fits the device only at channel 0, so nothing moves
        }
        const size_t end = size_t{firstChannel} + channels;
        for (uint32_t f = 0; f < frameCount; ++f) {
            float* const frame = frames + f * kChannels;
            std::memmove(frame + firstChannel, frame, channels * sizeof(float));
            std::fill(frame, frame + firstChannel, 0.0f);
            std::fill(frame + end, frame + kChannels, 0.0f);
        }
    }
};

// Where an app without a route of its own goes once any app has one. This is
// the only place that decides it. Unchanged for now; ChannelRoute{0, 0} would
// not send such apps at all.
inline constexpr ChannelRoute kRouteOfUnroutedApps{};

// The device's client, with the route its app has at the moment and the input
// gain it last had. Both go when the HAL removes the client, and an app that
// comes back is a new client.
class RoutedClient : public aspl::Client {
public:
    RoutedClient(const aspl::ClientInfo& info, ChannelRoute route) : aspl::Client(info), route_(route) {}

    // RT-SAFE: one atomic load, so a caller never sees half of a change
    ChannelRoute route() const noexcept { return route_.load(std::memory_order_relaxed); }
    void setRoute(ChannelRoute route) noexcept { route_.store(route, std::memory_order_relaxed); }

    // For the IO thread only
    LevelRamp& inputRamp() noexcept { return inputRamp_; }

private:
    LevelRamp inputRamp_;
    std::atomic<ChannelRoute> route_;
    static_assert(std::atomic<ChannelRoute>::is_always_lock_free);
};

//
// The routes by bundle ID, and the clients they apply to.
//
// libASPL already gives the IO thread the client whose audio it handles, so
// each client carries its own route and the IO thread has no table to search
// and no bundle ID to compare. This class is the device's control handler, as
// that is what libASPL asks to make each client. It works out a client's route
// when the client is added and when the routes change, never on the IO thread.
//
// A change reaches clients one at a time: for one IO cycle, some may be on
// their new channels and others still on their old ones.
//
class ClientRoutes : public aspl::ControlRequestHandler {
public:
    using Routes = std::map<std::string, ChannelRoute>;  // by bundle ID

    // Replace all routes. Not for the IO thread: locks and may allocate.
    // Two apps may share channels; Core Audio then mixes them there.
    // @return false, with nothing changed, if a bundle ID is empty or a route
    //         does not fit the device
    bool set(Routes routes) {
        for (const auto& [bundleID, route] : routes) {
            if (bundleID.empty() || !route.fitsDevice()) {
                return false;
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        routes_ = std::move(routes);
        any_.store(!routes_.empty(), std::memory_order_relaxed);
        for (const auto& [id, client] : clients_) {
            client->setRoute(routeFor(client->GetBundleID()));
        }
        return true;
    }

    // Whether any app has a route
    bool any() const noexcept { return any_.load(std::memory_order_relaxed); }

    // libASPL refuses the client if this returns null
    std::shared_ptr<aspl::Client> OnAddClient(const aspl::ClientInfo& info) override {
        std::shared_ptr<aspl::Client> added;
        RunHalCallback("AddClient", [&]() -> OSStatus {
            std::lock_guard<std::mutex> lock(mutex_);
            auto client = std::make_shared<RoutedClient>(info, routeFor(info.BundleID));
            clients_[info.ClientID] = client;
            added = std::move(client);
            return kAudioHardwareNoError;
        });
        return added;
    }

    void OnRemoveClient(std::shared_ptr<aspl::Client> client) override {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_.erase(client->GetClientID());
        clientsWithIO_.erase(client->GetClientID());
    }

    // Call when IO has started or stopped for a client. Not for the IO thread.
    // A client removed while its start still ran isn't noted: a later one may get its ID
    void noteIO(UInt32 clientID, bool runs) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (runs && clients_.count(clientID) != 0) {
            clientsWithIO_.insert(clientID);
        } else {
            clientsWithIO_.erase(clientID);
        }
    }

    // The processes with a client that runs IO, each once. Core Audio doesn't
    // say whether a client records or plays before the IO thread handles its audio
    std::vector<int32_t> processesWithIO() const {
        std::set<int32_t> processes;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const UInt32 id : clientsWithIO_) {
            const auto client = clients_.find(id);
            if (client != clients_.end() && client->second->GetProcessID() > 0) {
                processes.insert(client->second->GetProcessID());
            }
        }
        return {processes.begin(), processes.end()};
    }

private:
    ChannelRoute routeFor(const std::string& bundleID) const {
        const auto found = routes_.find(bundleID);
        return found != routes_.end() ? found->second : kRouteOfUnroutedApps;
    }

    mutable std::mutex mutex_;  // guards all but any_; never taken by the IO thread
    Routes routes_;
    std::map<UInt32, std::shared_ptr<RoutedClient>> clients_;
    std::set<UInt32> clientsWithIO_;
    std::atomic<bool> any_{false};
};

} // namespace AES67
