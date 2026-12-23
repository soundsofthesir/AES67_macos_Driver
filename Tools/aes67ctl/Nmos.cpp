#include "Nmos.h"

#include "HttpGet.h"
#include "../../Driver/SDPParser.h"
#include "../../NetworkEngine/Json.h"
#include "../../NetworkEngine/LogText.h"
#include <algorithm>
#include <sstream>
#include <thread>
#include <utility>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxNameLength = 128;
constexpr size_t kMaxVersionLength = 64;
constexpr size_t kMaxHrefLength = 4096;  // longer than httpGet() accepts
/// A sender is about 1 KB of JSON, and a page asks for 100
constexpr size_t kMaxListBytes = 512u << 10;
constexpr size_t kMaxSdpBytes = 64u << 10;
constexpr int kMaxPages = 64;
constexpr auto kFinishPoll = std::chrono::milliseconds(10);

/// Senders registered with an older API version are left out unless asked
/// for. Pages in order of creation don't shift while they are read.
constexpr const char* kRegistryQuery = "?query.downgrade=v1.0&paging.order=create&paging.limit=100";

std::string text(const MdnsService& service, const std::string& key) {
    const auto found = service.txt.find(key);
    return found == service.txt.end() ? "" : found->second;
}

std::string member(const JsonValue& object, const char* key) {
    const JsonValue* value = object.find(key);
    const std::string* string = value ? value->asString() : nullptr;
    return string ? *string : "";
}

/// "<seconds>:<nanoseconds>", to send back to the registry
bool isPagingTime(const std::string& time) {
    const size_t colon = time.find(':');
    return colon != std::string::npos && colon > 0 && colon + 1 < time.size() && time.size() <= kMaxVersionLength &&
           time.find_first_not_of("0123456789:") == std::string::npos && time.find(':', colon + 1) == std::string::npos;
}

/// Adds the RTP senders in `body` that have an SDP. Returns how many
/// senders of any kind it lists, or nullopt if it is no list.
std::optional<size_t> parseSenders(const std::string& body, std::vector<NmosSender>& senders) {
    static const std::string kRtp = "urn:x-nmos:transport:rtp";  // and .mcast, .ucast
    const auto json = JsonValue::parse(body);
    const JsonValue::Array* list = json ? json->asArray() : nullptr;
    if (!list) return std::nullopt;
    for (const JsonValue& item : *list) {
        const std::string href = member(item, "manifest_href");
        if (href.empty() || member(item, "transport").rfind(kRtp, 0) != 0) continue;
        const JsonValue* subscription = item.find("subscription");
        const JsonValue* active = subscription ? subscription->find("active") : nullptr;
        senders.push_back({forLog(member(item, "label"), kMaxNameLength),
                           member(item, "version").substr(0, kMaxVersionLength), href.substr(0, kMaxHrefLength),
                           !active || active->asBool().value_or(true)});
    }
    return list->size();
}

}  // namespace

std::string nmosApiVersion(const std::string& listed) {
    if (listed.empty()) return "v1.0";
    for (const char* known : {"v1.3", "v1.2", "v1.1", "v1.0"}) {
        std::istringstream versions(listed);
        for (std::string version; std::getline(versions, version, ',');) {
            version.erase(std::remove(version.begin(), version.end(), ' '), version.end());
            if (version == known) return known;
        }
    }
    return "";
}

NmosStreams::NmosStreams(NmosFinders finders, std::string interfaceAddress, std::chrono::milliseconds timeout)
    : finders_(std::move(finders)), interfaceAddress_(std::move(interfaceAddress)), timeout_(timeout) {}

NmosStreams::Found NmosStreams::take(Clock::time_point now) {
    const Services found = services();
    Found result;
    collectLists(found, now, result);
    collectStreams(result);
    // Streams first, or devices that never answer would keep them waiting
    askStreams();
    askApis(found, now, false);
    return result;
}

NmosStreams::Found NmosStreams::finish(std::chrono::milliseconds asking) {
    const Services found = services();
    const auto end = Clock::now() + asking;
    Found result;
    for (;;) {
        const auto now = Clock::now();
        collectLists(found, now, result);
        collectStreams(result);
        if (now < end) {
            askStreams();
            askApis(found, now, true);
        }
        if (!waiting()) break;  // nothing left to ask, or no time
        std::this_thread::sleep_for(kFinishPoll);
    }
    for (const auto& [name, service] : found) {
        const auto known = apis_.find(name);
        if (known != apis_.end() &&
            (known->second.answered || known->second.failures >= service.mdns.addresses.size())) {
            continue;
        }
        result.failures += apiLine(service, service.mdns.addresses.front(),
                                   "not read before browse ended: browse for longer");
    }
    const auto unread = std::count_if(streams_.begin(), streams_.end(), [](const auto& item) {
        return item.second.state == Stream::State::Waiting;
    });
    if (unread > 0) {
        result.failures += "NMOS streams\n    " + std::to_string(unread) +
                           " not read before browse ended: browse for longer\n";
    }
    return result;
}

std::string NmosStreams::apiLine(const Service& service, const std::string& address, const std::string& why) {
    return std::string(service.registry ? "NMOS registry  " : "NMOS device  ") + address + "  " +
           forLog(service.mdns.name, kMaxNameLength) + "\n    " + why + "\n";
}

NmosStreams::Services NmosStreams::services() const {
    Services all;
    const auto addAll = [&all](const MdnsFinder& finder, bool registry) {
        for (auto& service : finder()) {
            if (service.addresses.empty() || service.port == 0) continue;
            const std::string key = (registry ? "registry " : "device ") + service.name;
            all[key] = {service, registry};
        }
    };
    addAll(finders_.registries, true);
    addAll(finders_.nodes, false);
    return all;
}

NmosStreams::List NmosStreams::readSenders(const Service& service, const std::string& address,
                                           const std::string& interfaceAddress, Clock::time_point deadline) {
    List list;
    const std::string version = nmosApiVersion(text(service.mdns, "api_ver"));
    if (text(service.mdns, "api_proto") == "https") list.problem = "it uses https, which browse doesn't read";
    if (text(service.mdns, "api_auth") == "true") list.problem = "it asks for a login, which browse doesn't have";
    if (version.empty()) list.problem = "it has none of the IS-04 versions v1.0 to v1.3";
    if (!list.problem.empty()) return list;

    const std::string url = "http://" + address + ":" + std::to_string(service.mdns.port) + "/x-nmos/" +
                            (service.registry ? "query/" : "node/") + version + "/senders";
    // v1.0 has neither pages nor downgrades
    std::string query = service.registry && version != "v1.0" ? kRegistryQuery : "";
    std::string until;
    for (int page = 0; page < kMaxPages; ++page) {
        const std::string from = until.empty() ? "" : (query.empty() ? "?" : "&") + ("paging.until=" + until);
        HttpReply reply = httpGet(url + query + from, interfaceAddress, kMaxListBytes, deadline);
        if (until.empty() && !query.empty() && (reply.status == 501 || reply.status == 400)) {
            query.clear();  // the registry doesn't support them
            reply = httpGet(url, interfaceAddress, kMaxListBytes, deadline);
        }
        const auto count = reply.problem.empty() ? parseSenders(reply.body, list.senders) : std::nullopt;
        if (!count) {
            list.problem = reply.problem.empty() ? "the answer is no list of senders" : reply.problem;
            return list;
        }
        // Newest first. The next page ends where this one starts.
        const std::string& since = reply.pagingSince;
        if (!service.registry || *count == 0 || !isPagingTime(since) || since == until || since == "0:0") return list;
        if (list.senders.size() >= kMaxSenders) break;
        until = since;
    }
    list.problem = "it lists too many senders to read them all";
    return list;
}

NmosStreams::Description NmosStreams::describe(const std::string& href, const std::string& interfaceAddress,
                                               Clock::time_point deadline) {
    const HttpReply reply = httpGet(href, interfaceAddress, kMaxSdpBytes, deadline);
    if (!reply.problem.empty()) return {std::nullopt, "no stream description: " + reply.problem};
    // Video and data senders look the same until here
    if (isSdpWithoutAudio(reply.body)) return {};
    std::string problem;
    const auto sdp = SDPParser::parseString(reply.body, &problem);
    if (!sdp && reply.body.rfind("v=0", 0) == 0) {
        return {std::nullopt, unreadableText(problem), UnreadableStream{reply.body, reply.peer, problem, ""}};
    }
    if (!sdp) return {std::nullopt, "no stream description: the answer is no SDP"};
    return {DiscoveredSession{*sdp, reply.body, reply.peer, Clock::now()}, ""};
}

void NmosStreams::collectLists(const Services& services, Clock::time_point now, Found& found) {
    for (auto& [name, api] : apis_) {
        if (!api.reply.valid() || api.reply.wait_for(std::chrono::seconds(0)) != std::future_status::ready) continue;
        const List list = api.reply.get();
        api.at = now;
        add(list.senders, found);
        const bool failed = !list.problem.empty() && list.senders.empty();
        api.failures = failed ? api.failures + 1 : 0;
        api.answered = api.answered || !failed;
        const auto service = services.find(name);
        if (list.problem.empty() || api.printed || service == services.end()) continue;
        // Its other addresses come first
        if (failed && api.failures < service->second.mdns.addresses.size()) continue;
        found.failures += apiLine(service->second, api.address,
                                  (failed ? "senders not read: " : "not all senders read: ") + list.problem);
        api.printed = true;
    }
}

void NmosStreams::add(const std::vector<NmosSender>& senders, Found& found) {
    for (const NmosSender& sender : senders) {
        const auto known = streams_.find(sender.href);
        if (known == streams_.end()) {
            if (streams_.size() >= kMaxSenders) {
                if (!full_) {
                    found.failures += "NMOS streams\n    more than " + std::to_string(kMaxSenders) +
                                      " found: the others are not read\n";
                }
                full_ = true;
                return;
            }
            Stream& stream = streams_[sender.href];
            stream.sender = sender;
            stream.host = httpHost(sender.href).value_or("-");
            continue;
        }
        Stream& stream = known->second;
        const bool again = stream.state == Stream::State::Failed ||
                           (stream.state == Stream::State::Read && stream.sender.version != sender.version);
        if (!again) continue;
        stream.sender = sender;
        stream.state = Stream::State::Waiting;
    }
}

void NmosStreams::collectStreams(Found& found) {
    for (auto& [href, stream] : streams_) {
        if (!stream.reply.valid() || stream.reply.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            continue;
        }
        const Description description = stream.reply.get();
        stream.state = description.problem.empty() ? Stream::State::Read : Stream::State::Failed;
        if (description.session) found.sessions.push_back(*description.session);
        // A sender that is off may have no SDP until it is turned on
        if (description.problem.empty() || !stream.sender.active || stream.printed) continue;
        const std::string text =
            "NMOS stream  " + stream.host + "  " + stream.sender.label + "\n    " + description.problem + "\n";
        if (description.unreadable) {
            found.unreadable.push_back(*description.unreadable);
            found.unreadable.back().text = text;
        } else {
            found.failures += text;
        }
        stream.printed = true;
    }
}

size_t NmosStreams::running(const std::string& address) const {
    const auto apis = std::count_if(apis_.begin(), apis_.end(), [&address](const auto& item) {
        return item.second.reply.valid() && (address.empty() || item.second.address == address);
    });
    const auto streams = std::count_if(streams_.begin(), streams_.end(), [&address](const auto& item) {
        return item.second.reply.valid() && (address.empty() || item.second.host == address);
    });
    return static_cast<size_t>(apis + streams);
}

void NmosStreams::askStreams() {
    size_t all = running();
    std::map<std::string, size_t> perHost;  // counted once each: there may be 1024 streams
    for (auto& [href, stream] : streams_) {
        if (stream.state != Stream::State::Waiting) continue;
        if (all >= kAskedAtOnce) return;
        auto host = perHost.find(stream.host);
        if (host == perHost.end()) host = perHost.emplace(stream.host, running(stream.host)).first;
        if (host->second >= kAskedAtOncePerAddress) continue;
        ++host->second;
        ++all;
        stream.reply = std::async(std::launch::async, describe, href, interfaceAddress_, Clock::now() + timeout_);
        stream.state = Stream::State::Asked;
    }
}

void NmosStreams::askApis(const Services& services, Clock::time_point now, bool finishing) {
    // Forget those that have gone, once their answer has come
    for (auto it = apis_.begin(); it != apis_.end();) {
        const bool keep = services.count(it->first) != 0 || it->second.reply.valid();
        it = keep ? std::next(it) : apis_.erase(it);
    }
    for (const auto& [name, service] : services) {
        if (running() >= kAskedAtOnce) return;
        const auto& addresses = service.mdns.addresses;
        const auto known = apis_.find(name);
        const size_t failures = known == apis_.end() ? 0 : known->second.failures;
        const std::string address = addresses[failures % addresses.size()];
        if (known != apis_.end()) {
            const Api& api = known->second;
            const bool done = failures == 0 && !service.registry;
            // After an answer, or once every address has failed
            const bool rest = failures % addresses.size() == 0 && (finishing || now - api.at < kRegistryAgainAfter);
            if (api.reply.valid() || done || rest) continue;
        }
        if (running(address) >= kAskedAtOncePerAddress) continue;
        Api& api = apis_[name];
        api.address = address;
        api.reply = std::async(std::launch::async, readSenders, service, address, interfaceAddress_,
                               Clock::now() + timeout_);
    }
}

}  // namespace Ctl
}  // namespace AES67
