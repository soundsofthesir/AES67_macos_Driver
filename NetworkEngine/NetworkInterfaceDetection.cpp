#include "NetworkInterfaceDetection.h"
#include <sys/socket.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <arpa/inet.h>
#include <string.h>
#include <unistd.h>
#include <cstdio>

namespace AES67 {

namespace {

// inet_ntoa writes one static buffer, so monitors resolving interfaces on
// several threads could read each other's addresses
std::string ipv4String(const struct sockaddr* address) {
    char text[INET_ADDRSTRLEN] = {};
    const auto* ipv4 = reinterpret_cast<const struct sockaddr_in*>(address);
    return inet_ntop(AF_INET, &ipv4->sin_addr, text, sizeof(text)) ? std::string(text) : std::string();
}

} // namespace

std::string NetworkInterfaceDetection::getPrimaryEthernetInterface() {
    struct ifaddrs *ifaddrs_ptr, *ifa;
    std::string primaryInterface;
    
    if (getifaddrs(&ifaddrs_ptr) == 0) {
        for (ifa = ifaddrs_ptr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == nullptr) continue;
            
            // Check if it's an active ethernet interface
            if ((ifa->ifa_flags & IFF_UP) && (ifa->ifa_flags & IFF_RUNNING) && 
                (ifa->ifa_flags & IFF_LOOPBACK) == 0) {
                
                // Check if it's an ethernet interface (AF_LINK indicates data link layer info)
                if (ifa->ifa_addr->sa_family == AF_INET) {  // IPv4 interfaces
                    std::string name(ifa->ifa_name);
                    
                    // Look for ethernet interfaces (typically named en0, en1, etc.)
                    // But also check for other common names
                    if (name.substr(0, 2) == "en" ||  // Ethernet
                        name.substr(0, 4) == "eth" || // Alternative naming
                        name.substr(0, 4) == "thun" || // Thunderbolt Ethernet
                        name.substr(0, 3) == "usb") { // USB Ethernet
                    
                        // Prefer interfaces with actual IP addresses (not link-local)
                        std::string ip = ipv4String(ifa->ifa_addr);
                        
                        // Skip link-local addresses (169.254.x.x)
                        if (ip.substr(0, 7) != "169.254") {
                            primaryInterface = name;
                            break;  // Return first active ethernet interface with valid IP
                        }
                    }
                }
            }
        }
        freeifaddrs(ifaddrs_ptr);
    }
    
    return primaryInterface;
}

std::string NetworkInterfaceDetection::getInterfaceIPAddress(const std::string& interfaceName) {
    struct ifaddrs *ifaddrs_ptr, *ifa;
    std::string ipAddress;

    if (getifaddrs(&ifaddrs_ptr) == 0) {
        for (ifa = ifaddrs_ptr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_name != nullptr && interfaceName == ifa->ifa_name) {
                if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET) {
                    ipAddress = ipv4String(ifa->ifa_addr);
                    break;
                }
            }
        }
        freeifaddrs(ifaddrs_ptr);
    }

    return ipAddress;
}

std::string NetworkInterfaceDetection::getInterfaceForIPAddress(const std::string& ipAddress) {
    struct ifaddrs *ifaddrs_ptr, *ifa;
    std::string name;

    if (getifaddrs(&ifaddrs_ptr) == 0) {
        for (ifa = ifaddrs_ptr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (ifa->ifa_name && ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET &&
                ipAddress == ipv4String(ifa->ifa_addr)) {
                name = ifa->ifa_name;
                break;
            }
        }
        freeifaddrs(ifaddrs_ptr);
    }

    return name;
}

std::optional<bool> NetworkInterfaceDetection::hasAddress(const std::string& ipAddress) {
    struct ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return std::nullopt;
    }
    const auto is = [&](const struct sockaddr* address) {
        return address && address->sa_family == AF_INET && ipAddress == ipv4String(address);
    };
    bool found = false;
    for (const struct ifaddrs* ifa = list; ifa != nullptr && !found; ifa = ifa->ifa_next) {
        found = is(ifa->ifa_addr) || ((ifa->ifa_flags & IFF_BROADCAST) && is(ifa->ifa_broadaddr));
    }
    freeifaddrs(list);
    return found;
}

std::string NetworkInterfaceDetection::getInterfaceMACAddress(const std::string& interfaceName) {
    struct ifaddrs *ifaddrs_ptr, *ifa;
    std::string mac;

    if (getifaddrs(&ifaddrs_ptr) == 0) {
        for (ifa = ifaddrs_ptr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || interfaceName != ifa->ifa_name || !ifa->ifa_addr ||
                ifa->ifa_addr->sa_family != AF_LINK) {
                continue;
            }
            const auto* link = reinterpret_cast<const struct sockaddr_dl*>(ifa->ifa_addr);
            if (link->sdl_alen != 6) {
                break;  // no hardware address (e.g. loopback)
            }
            const auto* bytes = reinterpret_cast<const unsigned char*>(LLADDR(link));
            char text[18];
            snprintf(text, sizeof(text), "%02X-%02X-%02X-%02X-%02X-%02X", bytes[0], bytes[1], bytes[2], bytes[3],
                     bytes[4], bytes[5]);
            mac = text;
            break;
        }
        freeifaddrs(ifaddrs_ptr);
    }

    return mac;
}

std::string NetworkInterfaceDetection::getMACAddressForIPAddress(const std::string& ipAddress) {
    const std::string name = getInterfaceForIPAddress(ipAddress);
    return name.empty() ? std::string{} : getInterfaceMACAddress(name);
}

std::optional<NetworkInterfaceDetection::InterfaceState> NetworkInterfaceDetection::currentState(
    const std::string& setting, const std::string& destination) {
    std::string name;
    struct in_addr probe {};
    if (isAuto(setting)) {
        const std::string to = destination.empty() ? "239.255.255.255" : destination;
        if (auto routed = routedInterface(to)) {
            return routed;
        }
        if (inet_pton(AF_INET, to.c_str(), &probe) != 1) {
            return std::nullopt;
        }
        name = getPrimaryEthernetInterface();
    } else if (inet_pton(AF_INET, setting.c_str(), &probe) == 1) {
        name = getInterfaceForIPAddress(setting);
    } else {
        name = setting;
    }
    if (name.empty()) {
        return std::nullopt;
    }

    InterfaceState state;
    state.name = name;
    state.index = if_nametoindex(name.c_str());
    if (state.index == 0) {
        return std::nullopt;
    }

    struct ifaddrs *ifaddrs_ptr, *ifa;
    if (getifaddrs(&ifaddrs_ptr) == 0) {
        for (ifa = ifaddrs_ptr; ifa != nullptr; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || name != ifa->ifa_name) {
                continue;
            }
            state.running = state.running || ((ifa->ifa_flags & IFF_UP) && (ifa->ifa_flags & IFF_RUNNING));
            if (state.ipv4.empty() && ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET) {
                state.ipv4 = ipv4String(ifa->ifa_addr);
            }
        }
        freeifaddrs(ifaddrs_ptr);
    }
    return state;
}

bool NetworkInterfaceDetection::socketInterfaceIndex(const std::string& setting, const std::string& destination,
                                                     unsigned& index, std::string& description,
                                                     std::string* name) {
    index = 0;
    if (name) name->clear();
    struct in_addr address {};
    const bool isMulticast = inet_pton(AF_INET, destination.c_str(), &address) == 1 &&
                             IN_MULTICAST(ntohl(address.s_addr));
    const auto state = isAuto(setting) && !isMulticast ? std::nullopt : currentState(setting, destination);
    if (!state && isAuto(setting)) {
        description = "default route";
        return true;
    }
    if (!state) {
        description = setting + " (not present)";
        return false;
    }
    index = state->index;
    if (name) *name = state->name;
    const std::string ipv4 = sendAddress(setting).s_addr != 0 ? setting : state->ipv4;
    description = state->name + (ipv4.empty() ? "" : " " + ipv4);
    return true;
}

std::optional<NetworkInterfaceDetection::InterfaceState> NetworkInterfaceDetection::routedInterface(
    const std::string& destination) {
    constexpr uint16_t kAnyPort = 9;  // connect() refuses port 0; nothing is sent to it
    struct sockaddr_in remote {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(kAnyPort);
    if (inet_pton(AF_INET, destination.c_str(), &remote.sin_addr) != 1) {
        return std::nullopt;
    }
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return std::nullopt;
    }
    // connect() picks the route, and with it our address on its interface
    struct sockaddr_in local {};
    socklen_t length = sizeof(local);
    const bool found = connect(fd, reinterpret_cast<const struct sockaddr*>(&remote), sizeof(remote)) == 0 &&
                       getsockname(fd, reinterpret_cast<struct sockaddr*>(&local), &length) == 0 &&
                       local.sin_addr.s_addr != htonl(INADDR_ANY);
    close(fd);
    if (!found) {
        return std::nullopt;
    }
    const std::string address = ipv4String(reinterpret_cast<const struct sockaddr*>(&local));
    auto state = currentState(address);
    if (state) {
        state->ipv4 = address;  // the interface may have others
    }
    return state;
}

std::string NetworkInterfaceDetection::resolveIPv4Address(const std::string& interfaceSetting,
                                                          const std::string& destination) {
    const auto state = currentState(interfaceSetting, destination);
    if (!state) {
        return {};
    }
    // The interface may have others, and currentState() gives its first
    return sendAddress(interfaceSetting).s_addr != 0 ? interfaceSetting : state->ipv4;
}

in_addr NetworkInterfaceDetection::sendAddress(const std::string& interfaceSetting) {
    in_addr address{};
    return inet_pton(AF_INET, interfaceSetting.c_str(), &address) == 1 ? address : in_addr{};
}

} // namespace AES67
