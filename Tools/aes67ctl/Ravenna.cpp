#include "Ravenna.h"

#include "../../NetworkEngine/Discovery/RTSPClient.h"
#include "../../NetworkEngine/LogText.h"
#include <algorithm>
#include <thread>
#include <utility>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxNameLength = 128;
constexpr size_t kMaxProblemLength = 200;
constexpr auto kFinishPoll = std::chrono::milliseconds(10);

std::string notRead(const std::string& address, const std::string& name, const std::string& why) {
    return "RAVENNA stream  " + address + "  " + forLog(name, kMaxNameLength) + "\n    " + why + "\n";
}

}  // namespace

std::string unreadableText(const std::string& problem) {
    return "its description can't be read: " + forLog(problem, kMaxProblemLength);
}

bool isSdpWithoutAudio(const std::string& text) {
    return text.rfind("v=0", 0) == 0 && text.find("\nm=audio") == std::string::npos;
}

RavennaStreams::Reply RavennaStreams::describe(const std::string& url, const std::string& address,
                                               const std::string& interfaceAddress,
                                               std::chrono::milliseconds timeout) {
    RTSPClient client(url);
    client.setInterfaceAddress(interfaceAddress);
    client.setTimeout(static_cast<int>(timeout.count()));
    const auto sdp = client.describe();
    const RTSPResponse& response = client.getLastResponse();
    Reply reply;
    if (sdp) {
        reply.session = DiscoveredSession{*sdp, response.body, address, std::chrono::steady_clock::now()};
        return reply;
    }
    // Without "v=0" at its start, what the device sent is no description
    if (!response.isSuccess() || response.body.rfind("v=0", 0) != 0) return reply;
    reply.withoutAudio = isSdpWithoutAudio(response.body);
    reply.sdpText = response.body;
    SDPParser::parseString(response.body, &reply.problem);
    return reply;
}

std::string ravennaUrl(const std::string& address, uint16_t port, const std::string& name) {
    static const std::string kUnreserved = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    static const char* const kHex = "0123456789ABCDEF";
    std::string url = "rtsp://" + address + ":" + std::to_string(port) + "/by-name/";
    for (const char c : name) {
        if (kUnreserved.find(c) != std::string::npos) {
            url += c;
            continue;
        }
        const auto byte = static_cast<unsigned char>(c);
        url += '%';
        url += kHex[byte >> 4];
        url += kHex[byte & 0x0f];
    }
    return url;
}

RavennaStreams::RavennaStreams(MdnsFinder finder, std::string interfaceAddress, std::chrono::milliseconds timeout)
    : finder_(std::move(finder)), interfaceAddress_(std::move(interfaceAddress)), timeout_(timeout) {}

RavennaStreams::Found RavennaStreams::take(Clock::time_point now) {
    const auto services = finder_();
    Found found;
    collect(services, now, found);
    ask(services, now, false);
    return found;
}

RavennaStreams::Found RavennaStreams::finish(std::chrono::milliseconds asking, bool stoppedEarly) {
    const auto services = finder_();
    const auto end = Clock::now() + asking;
    Found found;
    for (;;) {
        const auto now = Clock::now();
        collect(services, now, found);
        if (now < end) ask(services, now, true);
        if (!waiting()) break;  // nothing left to ask, or no time
        std::this_thread::sleep_for(kFinishPoll);
    }
    for (const auto& service : services) {
        if (service.addresses.empty() || service.port == 0) continue;
        const auto known = asked_.find(service.name);
        if (known != asked_.end() &&
            (known->second.answered || known->second.failures >= service.addresses.size())) {
            continue;
        }
        found.failures += notRead(service.addresses.front(), service.name,
                                  "not read over RTSP " + outOfTime(stoppedEarly));
    }
    return found;
}

void RavennaStreams::collect(const std::vector<MdnsService>& services, Clock::time_point now, Found& found) {
    for (auto& [name, asked] : asked_) {
        if (!asked.reply.valid() || asked.reply.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            continue;
        }
        const Reply reply = asked.reply.get();
        asked.at = now;
        if (reply.session || reply.withoutAudio) {
            asked.answered = true;
            if (reply.session) found.sessions.push_back(*reply.session);
            continue;
        }
        ++asked.failures;
        if (!reply.problem.empty()) {
            asked.unreadable = UnreadableStream{reply.sdpText, asked.address, reply.problem,
                                                notRead(asked.address, name, unreadableText(reply.problem))};
        }
        const auto service = std::find_if(services.begin(), services.end(),
                                          [&name = name](const MdnsService& s) { return s.name == name; });
        // Its other addresses come first
        const bool triedAll = service == services.end() || asked.failures >= service->addresses.size();
        if (triedAll && !asked.printed) {
            if (asked.unreadable) {
                found.unreadable.push_back(*asked.unreadable);
            } else {
                found.failures += notRead(asked.address, name, "no stream description over RTSP");
            }
            asked.printed = true;
        }
    }
}

bool RavennaStreams::waiting() const { return running() > 0; }

size_t RavennaStreams::running(const std::string& address) const {
    return static_cast<size_t>(std::count_if(asked_.begin(), asked_.end(), [&address](const auto& item) {
        return item.second.reply.valid() && (address.empty() || item.second.address == address);
    }));
}

void RavennaStreams::ask(const std::vector<MdnsService>& services, Clock::time_point now, bool finishing) {
    // Forget the sessions that have gone. One still being asked stays until
    // its answer comes, because dropping it would wait for its thread.
    for (auto it = asked_.begin(); it != asked_.end();) {
        const bool listed = std::any_of(services.begin(), services.end(),
                                        [&it](const MdnsService& s) { return s.name == it->first; });
        it = listed || it->second.reply.valid() ? std::next(it) : asked_.erase(it);
    }
    for (const auto& service : services) {
        if (service.addresses.empty() || service.port == 0) continue;
        if (running() >= kAskedAtOnce) return;
        const auto known = asked_.find(service.name);
        const size_t failures = known == asked_.end() ? 0 : known->second.failures;
        const std::string address = service.addresses[failures % service.addresses.size()];
        if (known != asked_.end()) {
            const Asked& asked = known->second;
            const bool triedAll = failures % service.addresses.size() == 0;
            // When finishing, those that failed don't take the others' time
            const bool leave = triedAll && (finishing || now - asked.at < kDescribeAgainAfter);
            if (asked.reply.valid() || asked.answered || leave) continue;
        }
        if (running(address) >= kAskedAtOncePerAddress) continue;
        Asked& asked = asked_[service.name];
        asked.address = address;
        asked.reply = std::async(std::launch::async, describe, ravennaUrl(address, service.port, service.name),
                                 address, interfaceAddress_, timeout_);
    }
}

}  // namespace Ctl
}  // namespace AES67
