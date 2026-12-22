/// @file DanteMdns.cpp
/// @brief danteOn(): Dante devices found with macOS's mDNS (dns_sd.h).

#include "Dante.h"

#include <arpa/inet.h>
#include <dns_sd.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>

namespace AES67 {
namespace Ctl {

namespace {

/// The service of a Dante device's routing control. Not in Audinate's public
/// documentation. The name is from github.com/chris-ritsen/network-audio-controller
/// and the captures in github.com/jsharkey/wycliffe (protonotes), and has not
/// been tried on a real device here. Devices advertise _netaudio-cmc._udp as
/// well, but so does a computer that only runs Dante Controller.
constexpr const char* kDanteService = "_netaudio-arc._udp";
/// So a flood of made-up devices can't grow memory
constexpr size_t kMaxDevices = 256;

/// Browses for the service, then resolves each instance to its host and that
/// to its IPv4 addresses. Every request shares one connection to
/// mDNSResponder, and the callbacks run inside devices().
class MdnsBrowser {
public:
    explicit MdnsBrowser(const std::string& interfaceName) {
        const uint32_t index = if_nametoindex(interfaceName.c_str());
        error_ = index == 0 ? static_cast<DNSServiceErrorType>(kDNSServiceErr_BadInterfaceIndex)
                            : DNSServiceCreateConnection(&connection_);
        if (error_ == kDNSServiceErr_NoError) {
            DNSServiceRef browse = connection_;  // freed with the connection
            error_ = DNSServiceBrowse(&browse, kDNSServiceFlagsShareConnection, index, kDanteService, "local.",
                                      onInstance, this);
        }
        stopOnError();
    }

    ~MdnsBrowser() { close(); }

    MdnsBrowser(const MdnsBrowser&) = delete;
    MdnsBrowser& operator=(const MdnsBrowser&) = delete;

    std::vector<DanteDevice> devices() {
        while (connection_ && error_ == kDNSServiceErr_NoError && hasReply()) {
            const DNSServiceErrorType error = DNSServiceProcessResult(connection_);
            if (error != kDNSServiceErr_NoError) error_ = error;
        }
        stopOnError();
        std::vector<DanteDevice> found;
        for (const auto& [name, instance] : instances_) {
            if (!instance.addresses.empty()) found.push_back({name, instance.addresses});
        }
        return found;
    }

private:
    struct Instance {
        DNSServiceRef connection{nullptr};
        DNSServiceRef request{nullptr};  ///< the resolve, then the address query
        std::vector<std::string> addresses;
    };

    bool hasReply() const {
        pollfd waiting{DNSServiceRefSockFD(connection_), POLLIN, 0};
        return ::poll(&waiting, 1, 0) > 0;
    }

    void stopOnError() {
        if (error_ == kDNSServiceErr_NoError || stopped_) return;
        stopped_ = true;
        std::cerr << "can't look for Dante devices: mDNS error " << error_ << std::endl;
        close();
    }

    void close() {
        if (connection_) DNSServiceRefDeallocate(connection_);  // frees every request on it
        connection_ = nullptr;
        instances_.clear();
    }

    static void DNSSD_API onInstance(DNSServiceRef, DNSServiceFlags flags, uint32_t index, DNSServiceErrorType error,
                                     const char* name, const char* type, const char* domain, void* context) {
        auto* self = static_cast<MdnsBrowser*>(context);
        if (error != kDNSServiceErr_NoError) {
            self->error_ = error;
            return;
        }
        const auto known = self->instances_.find(name);
        if (!(flags & kDNSServiceFlagsAdd)) {
            if (known == self->instances_.end()) return;
            if (known->second.request) DNSServiceRefDeallocate(known->second.request);
            self->instances_.erase(known);
            return;
        }
        if (known != self->instances_.end() || self->instances_.size() >= kMaxDevices) return;
        Instance& instance = self->instances_[name];  // a map entry stays where it is
        instance.connection = self->connection_;
        instance.request = self->connection_;
        if (DNSServiceResolve(&instance.request, kDNSServiceFlagsShareConnection, index, name, type, domain, onHost,
                              &instance) != kDNSServiceErr_NoError) {
            self->instances_.erase(name);
        }
    }

    static void DNSSD_API onHost(DNSServiceRef, DNSServiceFlags, uint32_t index, DNSServiceErrorType error,
                                 const char*, const char* host, uint16_t, uint16_t, const unsigned char*,
                                 void* context) {
        if (error != kDNSServiceErr_NoError) return;
        auto* instance = static_cast<Instance*>(context);
        const std::string target = host;
        DNSServiceRefDeallocate(instance->request);
        instance->request = instance->connection;
        if (DNSServiceGetAddrInfo(&instance->request, kDNSServiceFlagsShareConnection, index,
                                  kDNSServiceProtocol_IPv4, target.c_str(), onAddress,
                                  instance) != kDNSServiceErr_NoError) {
            instance->request = nullptr;
        }
    }

    static void DNSSD_API onAddress(DNSServiceRef, DNSServiceFlags flags, uint32_t, DNSServiceErrorType error,
                                    const char*, const sockaddr* address, uint32_t, void* context) {
        if (error != kDNSServiceErr_NoError || !address || address->sa_family != AF_INET) return;
        char text[INET_ADDRSTRLEN] = {};
        if (!inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(address)->sin_addr, text, sizeof(text))) return;
        auto& addresses = static_cast<Instance*>(context)->addresses;
        addresses.erase(std::remove(addresses.begin(), addresses.end(), text), addresses.end());
        if (flags & kDNSServiceFlagsAdd) addresses.emplace_back(text);
    }

    DNSServiceRef connection_{nullptr};
    DNSServiceErrorType error_{kDNSServiceErr_NoError};
    bool stopped_{false};
    std::map<std::string, Instance> instances_;
};

}  // namespace

DanteFinder danteOn(const std::string& interfaceName) {
    auto browser = std::make_shared<MdnsBrowser>(interfaceName);
    return [browser] { return browser->devices(); };
}

}  // namespace Ctl
}  // namespace AES67
