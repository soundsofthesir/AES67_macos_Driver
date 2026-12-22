#ifndef NETWORK_UTILS_H
#define NETWORK_UTILS_H

#include <string>
#include <vector>

namespace AES67 {

/**
 * Utility functions for network configuration specific to AES67
 */
class NetworkUtils {
public:
    /**
     * Join a multicast group on a specific interface
     * @param sockfd Socket file descriptor
     * @param multicastAddr Multicast address to join
     * @param interfaceName Name of the network interface (e.g., "en0")
     * @return True on success, false on failure
     */
    static bool joinMulticastGroup(int sockfd, const std::string& multicastAddr, 
                                   const std::string& interfaceName);
    
    /**
     * Leave a multicast group
     * @param sockfd Socket file descriptor
     * @param multicastAddr Multicast address to leave
     * @param interfaceName Name of the network interface
     * @return True on success, false on failure
     */
    static bool leaveMulticastGroup(int sockfd, const std::string& multicastAddr, 
                                    const std::string& interfaceName);
    
    /**
     * Bind socket to a specific network interface
     * @param sockfd Socket file descriptor
     * @param interfaceName Name of the network interface
     * @return True on success, false on failure
     */
    static bool bindToInterface(int sockfd, const std::string& interfaceName);
    
    /**
     * Get available network interfaces
     * @return Vector of interface names
     */
    static std::vector<std::string> getNetworkInterfaces();
    
    /**
     * Validate multicast address
     * @param addr IP address string
     * @return True if valid multicast address, false otherwise
     */
    static bool isValidMulticastAddress(const std::string& addr);

    /**
     * Get all interface info (name and IP) for interfaces that are up
     * @return Vector of pairs (name, IP)
     */
    static std::vector<std::pair<std::string, std::string>> getActiveInterfacesWithIPs();
};

} // namespace AES67

#endif // NETWORK_UTILS_H