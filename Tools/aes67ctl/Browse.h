/// @file Browse.h
/// @brief aes67ctl browse: the streams announced over SAP, and finding one by
/// name for add receive --session (#376). Only listens, apart from the mDNS
/// queries for Dante devices (#385) and RAVENNA streams, whose SDP it asks
/// their devices for (#379).

#pragma once

#include "Dante.h"
#include "PlayCheck.h"
#include "Ravenna.h"
#include "../../NetworkEngine/Discovery/SAPListener.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace AES67 {
namespace Ctl {

/// How long add receive --session listens. Our own announcer repeats every
/// 20 to 40 s, and AES67 devices about every 30 s.
constexpr std::chrono::seconds kSessionWait{45};

/// One line of browse output, in the style of list:
/// "239.69.12.1:5004  8 ch  L24  48 kHz  1 ms  10.46.70.20  Stage Box 1-8".
/// The name comes from the network, so control characters print as '?'.
std::string sessionLine(const DiscoveredSession& session);

/// The sessions named exactly `name`, and on `group` unless it is empty.
std::vector<DiscoveredSession> sessionsNamed(const std::vector<DiscoveredSession>& sessions, const std::string& name,
                                             const std::string& group = "");

/// `problems` (see playProblems()) as indented lines to print under a
/// session's, or "will play here" if there are none.
std::string playText(const std::vector<std::string>& problems);

/// Keeps a stream found both over SAP and over RTSP from being listed twice.
class ListedStreams {
public:
    enum class Over { Sap, Rtsp };

    /// Whether to list `session`, just heard `over` one of the two. The same
    /// stream has the same address and port, and either the same o= line or
    /// the same sender. After it is listed, the first time it comes the other
    /// way is taken for the same news, unless its session version is newer.
    /// After that a change is listed whichever way it comes. SAPListener
    /// reports only new and changed sessions. A session read over RTSP again
    /// has changed if its SDP is another one.
    bool isNews(const DiscoveredSession& session, Over over);

private:
    struct Stream {
        std::string identity;  ///< sapSessionIdentity(), or ""
        std::string sender;
        std::string group;
        uint16_t port{0};
        uint64_t version{0};
        bool overSap{false};   ///< heard so since it was last listed
        bool overRtsp{false};
        size_t rtspSdp{0};     ///< hash of the SDP last read over RTSP
    };
    std::vector<Stream> streams_;  ///< oldest first
};

/// Print each session as it is first heard or changes, with what would stop
/// it from playing here, for `duration`, or until interrupted when
/// `duration` is zero. `look` reads this Mac's side, again when that is a
/// minute old. The devices `dante` finds that announce no stream are printed
/// too, and the streams `ravenna` finds are listed with the announced ones.
/// Those found and not read yet when `duration` is over are still read,
/// which may take some seconds (RavennaStreams::finish()). Returns an exit
/// code.
int browse(const std::string& interfaceAddress, std::chrono::seconds duration, const std::function<ThisMac()>& look,
           const MdnsFinder& dante, const MdnsFinder& ravenna);

/// The session named `name` on `interfaceAddress`. With `group`, the first
/// one heard on it, within `timeout`. Without, the one heard in the whole
/// of `timeout`, since another device may announce the same name later.
/// nullopt with `error` set if none is heard, or more than one matches.
std::optional<DiscoveredSession> findSession(const std::string& name, const std::string& group,
                                             const std::string& interfaceAddress, std::chrono::seconds timeout,
                                             std::string* error);

}  // namespace Ctl
}  // namespace AES67
