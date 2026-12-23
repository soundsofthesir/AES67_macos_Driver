//
// ArtistSdp.h
// AES67 macOS Driver
// A description of the form a Riedel Artist exports: an o= line whose session
// ID (37 digits) and version (39 digits) are above 64 bits, c= after m=, and
// no a=recvonly. Every name, number and address in it is made up.
//

#pragma once

#include <string>

namespace AES67::TestSupport {

inline const std::string kArtistID = "1357913579135791357913579135791357913";
inline const std::string kArtistVersion = "246802468024680246802468024680246802468";

struct ArtistStream {
    std::string id{kArtistID};
    std::string version{kArtistVersion};
    std::string group{"239.192.144.71"};
    std::string source{"192.0.2.120"};
    std::string port{"5004"};
};

inline std::string artistSdp(const ArtistStream& stream = {}) {
    return "v=0\r\n"
           "o=TEST_AES67 " + stream.id + " " + stream.version + " IN IP4 " + stream.source + "\r\n"
           "s=TEST2.4-Out3-17_DEMO_2048_\r\n"
           "t=0 0\r\n"
           "m=audio " + stream.port + " RTP/AVP 96\r\n"
           "c=IN IP4 " + stream.group + "/10\r\n"
           "a=source-filter: incl IN IP4 " + stream.group + " " + stream.source + "\r\n"
           "a=rtpmap:96 L24/48000/8\r\n"
           "a=ts-refclk:ptp=IEEE1588-2008:02-00-5E-FF-FE-10-20-30:0\r\n"
           "a=mediaclk:direct=0\r\n"
           "a=ptime:1.000\r\n";
}

} // namespace AES67::TestSupport
