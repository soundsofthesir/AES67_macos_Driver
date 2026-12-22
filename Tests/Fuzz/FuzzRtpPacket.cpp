// Fuzzes RTP::parsePacket with RTP datagrams from the network. The payload of
// whatever it accepts must be the bytes between the header, with its CSRCs and
// extension, and the padding.

#include "../../NetworkEngine/RTP/SimpleRTP.h"
#include "FuzzCheck.h"

#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    // parsePacket takes a writable buffer, and libFuzzer's input is const
    std::vector<uint8_t> datagram(data, data + size);
    AES67::RTP::RTPPacket packet;
    if (!AES67::RTP::parsePacket(datagram.data(), datagram.size(), packet)) {
        return 0;
    }
    FUZZ_CHECK(size >= sizeof(AES67::RTP::RTPHeader), "accepted less than a header");

    size_t headerSize = sizeof(AES67::RTP::RTPHeader) + 4 * packet.header.cc;
    if (packet.header.extension) {
        FUZZ_CHECK(size >= headerSize + 4, "accepted a cut extension header");
        headerSize += 4 + 4 * (size_t{data[headerSize + 2]} * 256 + data[headerSize + 3]);
    }
    const size_t padding = packet.header.padding ? data[size - 1] : 0;
    FUZZ_CHECK(!packet.header.padding || padding != 0, "accepted a padding count of 0");
    FUZZ_CHECK(headerSize + padding <= size, "header and padding are longer than the packet");
    FUZZ_CHECK(packet.payload == datagram.data() + headerSize, "payload does not start after the header");
    FUZZ_CHECK(packet.payloadSize == size - headerSize - padding, "payload size is wrong");
    return 0;
}
