#include "Dante.h"

#include "../../NetworkEngine/LogText.h"
#include <algorithm>
#include <cstddef>
#include <utility>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxNameLength = 128;

bool announces(const DanteDevice& device, const std::vector<DiscoveredSession>& sessions) {
    return std::any_of(sessions.begin(), sessions.end(), [&device](const DiscoveredSession& session) {
        return std::find(device.addresses.begin(), device.addresses.end(), session.sourceAddress) !=
               device.addresses.end();
    });
}

}  // namespace

std::vector<SilentDante::Silent> SilentDante::find(const std::vector<DanteDevice>& devices,
                                                   const std::vector<DiscoveredSession>& sessions,
                                                   Clock::time_point now, bool ending) {
    std::vector<Silent> silent;
    std::map<std::string, Watched> present;  // leaves out the devices that have gone
    for (const auto& device : devices) {
        if (device.addresses.empty()) continue;
        const auto known = watched_.find(device.name);
        Watched watched = known == watched_.end() ? Watched{now} : known->second;
        if (announces(device, sessions)) {
            watched = Watched{now};
        } else if (!watched.printed && (ending || now - watched.since >= kDanteWait)) {
            silent.push_back({device, std::chrono::duration_cast<std::chrono::seconds>(now - watched.since)});
            watched.printed = true;
        }
        present[device.name] = watched;
    }
    watched_ = std::move(present);
    return silent;
}

std::vector<DanteDevice> SilentDante::take(const std::vector<DanteDevice>& devices,
                                           const std::vector<DiscoveredSession>& sessions, Clock::time_point now) {
    std::vector<DanteDevice> silent;
    for (auto& found : find(devices, sessions, now, false)) silent.push_back(std::move(found.device));
    return silent;
}

std::string SilentDante::report(const std::vector<DanteDevice>& devices, const std::vector<DiscoveredSession>& sessions,
                                Clock::time_point now, bool ending) {
    std::string text;
    for (const auto& [device, waited] : find(devices, sessions, now, ending)) {
        text += "Dante device  " + device.addresses.front() + "  " + forLog(device.name, kMaxNameLength) + "\n    ";
        text += waited >= kDanteWait
                    ? "announces no AES67 streams: in Dante Controller, turn on its AES67 mode and add a "
                      "multicast flow with AES67 on\n"
                    : "no AES67 streams announced in " + std::to_string(waited.count()) + " s: browse for " +
                          std::to_string(kDanteWait.count() + 5) + " s or more to be sure\n";
    }
    return text;
}

}  // namespace Ctl
}  // namespace AES67
