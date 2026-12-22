//
// RtpPacket.cpp
// Reads received RTP packets. Apart from SimpleRTP.cpp, whose sockets need
// macOS, so that the fuzz target also builds on Linux.
//

#include "SimpleRTP.h"
#include <cstring>

namespace AES67 {
namespace RTP {

bool parsePacket(uint8_t* data, size_t length, RTPPacket& packet) {
    if (length < sizeof(RTPHeader)) {
        return false;
    }
    memcpy(&packet.header, data, sizeof(RTPHeader));
    packet.header.toHostOrder();

    size_t offset = sizeof(RTPHeader) + 4 * packet.header.cc;
    if (packet.header.extension) {
        // 16-bit profile, then the extension length in 32-bit words
        if (length < offset + 4) {
            return false;
        }
        const size_t words = (static_cast<size_t>(data[offset + 2]) << 8) | data[offset + 3];
        offset += 4 + 4 * words;
    }
    if (length < offset) {
        return false;
    }

    size_t end = length;
    if (packet.header.padding) {
        // The last byte counts the padding, itself included
        const size_t padding = data[length - 1];
        if (padding == 0 || padding > length - offset) {
            return false;
        }
        end -= padding;
    }

    packet.payload = data + offset;
    packet.payloadSize = end - offset;
    return true;
}

} // namespace RTP
} // namespace AES67
