/// @file BrowseJson.h
/// @brief What browse --json prints, for a program such as AES67 Manager (#38):
/// a JSON object on each line, as soon as it is found.
///
///   {"stream": {"name": "Stage Box", "address": "239.69.12.1", "port": 5004, "channels": 8, "sampleRate": 48000,
///               "sender": "10.46.70.20", "problem": "...", "sdp": "v=0..."}}
///       A stream. A later line with the same address, port and sender replaces it. "sdp" is what the
///       driver takes to add it. "problem" is there only if the driver could never receive it. A
///       description that isn't valid UTF-8 has a "problem" and no "sdp".
///   {"unreadable": {"name": "Odd", "sender": "10.46.70.21", "problem": "..."}}
///       A stream whose description can't be read.
///   {"silent": {"name": "FOH-Console", "addresses": ["10.46.70.22"]}}
///       A Dante device that has announced no AES67 stream for kDanteWait.
///   {"denied": true}
///       macOS doesn't let the program that runs aes67ctl use the local network. Browse ends after it.
///
/// A program must ignore lines and fields that it doesn't know. The texts come
/// from the network, so they can have any characters in them. In a name, what isn't valid UTF-8 is replaced.

#pragma once

#include "Dante.h"
#include "Ravenna.h"
#include <functional>
#include <string>

namespace AES67 {
namespace Ctl {

/// What browse() needs to print JSON in place of text.
struct JsonOutput {
    std::string networkInterface;
    std::function<bool()> isDenied;  ///< LocalNetwork.h and Mdns.h say it. Tests pass their own
};

// Each with the line break
std::string streamLine(const DiscoveredSession& session, const std::string& networkInterface);
/// `name` is the one in its description, or ""
std::string unreadableLine(const std::string& name, const UnreadableStream& stream);
std::string silentLine(const DanteDevice& device);
std::string deniedLine();

}  // namespace Ctl
}  // namespace AES67
