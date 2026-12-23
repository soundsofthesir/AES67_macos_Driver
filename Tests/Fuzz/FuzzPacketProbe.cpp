// Fuzzes how aes67ctl's packet probe reads a packet from a stream's group. It
// has an RTP reader of its own, which must find the same audio as the
// driver's in every packet that the driver takes (#556).

#include "../../NetworkEngine/RTP/SimpleRTP.h"
#include "../../Tools/aes67ctl/PacketProbe.h"
#include "FuzzCheck.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::vector<uint8_t> packet(data, data + size);
    const std::pair<size_t, size_t> range = AES67::Ctl::rtpPayload(packet);
    FUZZ_CHECK(range.first <= range.second && range.second <= size, "audio outside the packet");

    std::vector<uint8_t> copy(packet);  // parsePacket() takes a buffer it may write to
    AES67::RTP::RTPPacket parsed;
    if (AES67::RTP::parsePacket(copy.data(), copy.size(), parsed) && parsed.header.version == 2) {
        FUZZ_CHECK(range.first == static_cast<size_t>(parsed.payload - copy.data()) &&
                       range.second - range.first == parsed.payloadSize,
                   "the probe and the driver find different audio");
    }

    // A buffer of its own, so that ASan sees a read past the audio
    const std::vector<uint8_t> audio(data + range.first, data + range.second);
    FUZZ_CHECK(AES67::Ctl::peakL24(audio.data(), audio.size()) <= 8388608u, "a peak above full scale");
    return 0;
}
