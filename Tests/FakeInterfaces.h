//
// FakeInterfaces.h
// AES67 macOS Driver
// Gives this machine other IPv4 addresses, for the code linked into the test
// binary. The definitions of getifaddrs() and freeifaddrs() here take the
// place of the system's. Include in one source file per binary.
//

#pragma once

#include <arpa/inet.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <string>
#include <vector>

namespace AES67 {
namespace TestSupport {

inline std::atomic<bool> usesFakeAddresses{false};
inline std::atomic<ifaddrs*> fakeAddresses{nullptr};
inline std::atomic<bool> addressLookupFails{false};

/// While it is in scope, the system doesn't list any addresses.
struct FailAddressLookup {
    FailAddressLookup() { addressLookupFails = true; }
    ~FailAddressLookup() { addressLookupFails = false; }
};

/// While it is in scope, the loopback interface has these addresses, in this
/// order, all with this broadcast address if one is given, and no other
/// interface has any. One at a time, and only while no
/// other thread looks up addresses.
class FakeAddresses {
public:
    explicit FakeAddresses(const std::vector<std::string>& addresses, const char* broadcast = nullptr)
        : name_(if_nametoindex("lo0") != 0 ? "lo0" : "lo"), sockets_(addresses.size()), entries_(addresses.size()) {
        if (broadcast) {
            broadcast_.sin_family = AF_INET;
            inet_pton(AF_INET, broadcast, &broadcast_.sin_addr);
        }
        for (std::size_t i = 0; i < addresses.size(); ++i) {
            sockets_[i].sin_family = AF_INET;
            inet_pton(AF_INET, addresses[i].c_str(), &sockets_[i].sin_addr);
            entries_[i].ifa_name = name_.data();
            entries_[i].ifa_flags = IFF_UP | IFF_RUNNING | IFF_LOOPBACK;
            entries_[i].ifa_addr = reinterpret_cast<sockaddr*>(&sockets_[i]);
            if (broadcast) {
                entries_[i].ifa_flags |= IFF_BROADCAST;
                entries_[i].ifa_broadaddr = reinterpret_cast<sockaddr*>(&broadcast_);
            }
            entries_[i].ifa_next = i + 1 < addresses.size() ? &entries_[i + 1] : nullptr;
        }
        fakeAddresses = entries_.empty() ? nullptr : entries_.data();
        usesFakeAddresses = true;
    }
    ~FakeAddresses() {
        usesFakeAddresses = false;
        fakeAddresses = nullptr;
    }
    FakeAddresses(const FakeAddresses&) = delete;
    FakeAddresses& operator=(const FakeAddresses&) = delete;

    const std::string& interfaceName() const { return name_; }

private:
    std::string name_;
    sockaddr_in broadcast_{};
    std::vector<sockaddr_in> sockets_;
    std::vector<ifaddrs> entries_;
};

} // namespace TestSupport
} // namespace AES67

extern "C" int getifaddrs(struct ifaddrs** list) {
    using namespace AES67::TestSupport;
    if (addressLookupFails) {
        errno = ENOMEM;
        return -1;
    }
    if (usesFakeAddresses) {
        *list = fakeAddresses;
        return 0;
    }
    static const auto real = reinterpret_cast<int (*)(struct ifaddrs**)>(dlsym(RTLD_NEXT, "getifaddrs"));
    return real(list);
}

extern "C" void freeifaddrs(struct ifaddrs* list) {
    if (AES67::TestSupport::usesFakeAddresses) return;
    static const auto real = reinterpret_cast<void (*)(struct ifaddrs*)>(dlsym(RTLD_NEXT, "freeifaddrs"));
    real(list);
}
