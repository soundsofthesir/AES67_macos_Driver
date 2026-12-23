#ifndef NETWORK_INTERFACE_DETECTION_H
#define NETWORK_INTERFACE_DETECTION_H

#include <netinet/in.h>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {

/**
 * Utility class for detecting network interfaces
 * 
 * Critical for proper AES67 operation since hardcoded interface names don't work reliably
 */
class NetworkInterfaceDetection {
public:
    /// An interface as a stream uses it. Comparing two snapshots tells
    /// whether a stream's multicast memberships and sends need renewing.
    struct InterfaceState {
        std::string name;    // "en0"
        unsigned index{0};   // if_nametoindex: what sockets join and send by
        std::string ipv4;    // current address (empty if none yet)
        bool running{false}; // IFF_UP and IFF_RUNNING (link up)

        bool operator==(const InterfaceState& other) const {
            return name == other.name && index == other.index && ipv4 == other.ipv4 && running == other.running;
        }
        bool operator!=(const InterfaceState& other) const { return !(*this == other); }
    };

    /**
     * Current state of the interface a stream's setting names: an interface
     * name ("en0"), an IPv4 address (the interface holding it), or "" / "auto".
     * Auto is the interface the routing table sends `destination` by, or the
     * primary ethernet interface if there is no route to it. Everything that
     * needs to know what auto means asks here, so joins, sends, announcements
     * and the monitor agree (#119). Resolved afresh on every call, so a new
     * address, link state, interface index or route is always seen.
     * @param destination The stream's IPv4 address or the PTP group. Only used
     *        for auto; empty stands for 239.255.255.255
     * @return The interface's state, or nullopt if no interface matches
     */
    static std::optional<InterfaceState> currentState(const std::string& setting,
                                                      const std::string& destination = {});

    /// Whether a setting leaves the interface to us: "" or "auto"
    static bool isAuto(const std::string& setting) { return setting.empty() || setting == "auto"; }

    /**
     * Interface index a socket should join or send on for a stream's setting:
     * that of currentState(). It is 0 (the kernel's choice) for auto if no
     * interface is found or `destination` is unicast, which follows the
     * routing table. Resolved when a stream starts, never cached.
     * @param description Set to the interface used, for logs
     * @param name Set to its name alone, or to "" where `index` is 0
     * @return false if the setting names an interface that does not exist now
     */
    static bool socketInterfaceIndex(const std::string& setting, const std::string& destination, unsigned& index,
                                     std::string& description, std::string* name = nullptr);

    /**
     * The interface the routing table sends an IPv4 address by now. For a
     * multicast group it is the one the kernel joins on when no interface is
     * given. Without a route to the group the kernel can fall back to another
     * interface, which this does not find.
     * Looked up by connecting a UDP socket, which sends nothing.
     * @return The interface's state, with our address on that route as ipv4,
     *         or nullopt if there is no route
     */
    static std::optional<InterfaceState> routedInterface(const std::string& destination);

    /**
     * Get the primary ethernet interface
     * @return Name of the primary ethernet interface (e.g., "en0", "en1"), or empty string if not found
     */
    static std::string getPrimaryEthernetInterface();
    
    /**
     * Get the IP address of an interface
     * @param interfaceName Name of the interface
     * @return IP address as string, or empty string if not found
     */
    static std::string getInterfaceIPAddress(const std::string& interfaceName);

    /**
     * Name of the interface holding an IPv4 address
     * @return Interface name, or empty string if no interface has it
     */
    static std::string getInterfaceForIPAddress(const std::string& ipAddress);

    /**
     * Whether packets to an IPv4 address are for this Mac: one of its
     * interfaces has it, or has it as its broadcast address
     * @return nullopt if the system didn't list the addresses
     */
    static std::optional<bool> hasAddress(const std::string& ipAddress);

    /**
     * Hardware (MAC) address of an interface, dash-separated upper-case hex
     * as SDP's ts-refclk:localmac= expects (e.g. "00-1D-C1-D1-7B-F3")
     * @return MAC address, or empty string if the interface has none
     */
    static std::string getInterfaceMACAddress(const std::string& interfaceName);

    /**
     * Hardware address, as above, of the interface holding an IPv4 address,
     * also if that isn't the interface's first
     * @return MAC address, or empty string if no interface has the address or
     * its interface has none
     */
    static std::string getMACAddressForIPAddress(const std::string& ipAddress);

    /**
     * IPv4 address for an interface setting as streams store it: an
     * interface name ("en0"), an IPv4 address, or auto (see currentState).
     * An IPv4 address gives itself, also if it isn't its interface's first
     * @return IPv4 address, or empty string if it cannot be resolved
     */
    static std::string resolveIPv4Address(const std::string& interfaceSetting,
                                          const std::string& destination = {});

    /**
     * The address a stream's packets must be sent from: the setting itself if
     * it is an IPv4 address (#603). 0.0.0.0 for a name or auto, where the
     * kernel picks one
     */
    static in_addr sendAddress(const std::string& interfaceSetting);
};

} // namespace AES67

#endif // NETWORK_INTERFACE_DETECTION_H