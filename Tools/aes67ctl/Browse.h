/// @file Browse.h
/// @brief aes67ctl browse: the streams other devices offer, and finding one by
/// name for add receive --session (#376, #580). Only listens, apart from the mDNS
/// queries for Dante devices (#385), RAVENNA streams, whose SDP it asks
/// their devices for (#379), and NMOS registries and devices, which it asks
/// for their senders (#384).

#pragma once

#include "BrowseJson.h"
#include "Dante.h"
#include "Nmos.h"
#include "PlayCheck.h"
#include "Ravenna.h"
#include "../../NetworkEngine/Discovery/SAPListener.h"
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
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

/// How long findSession() listens at least when it has the group. The
/// descriptions found on the group by then are compared. If there are none, it
/// takes the first that comes. One that differs and comes later isn't seen, for
/// example over SAP, where a device announces about every 30 s.
constexpr std::chrono::seconds kOtherWaysWait{3};

/// How long findSession() can take after it has listened, to read the
/// descriptions already found over RTSP and NMOS.
constexpr std::chrono::seconds kReadingTime =
    kFinishAsking + std::chrono::duration_cast<std::chrono::seconds>(kDescribeTimeout);

/// `problems` (see playProblems()) as indented lines to print under a
/// session's, or "will play here" if there are none.
std::string playText(const std::vector<std::string>& problems);

/// The lines for a stream announced over SAP whose description can't be
/// read, and why: "SAP stream  10.46.70.20  Stage Box 1-8" and the reason.
std::string unreadableStream(const SAPAnnouncement& packet, const std::string& problem);

/// Keeps a stream found in several ways from being listed more than once.
class ListedStreams {
public:
    enum class Over { Sap, Rtsp, Nmos };

    /// Whether to list `session`, just heard `over` one of these. The same
    /// stream has the same address and port, and either the same o= line or
    /// the same sender. After it is listed, the first time it comes another
    /// way is taken for the same news, unless its session version is newer.
    /// After that a change is listed whichever way it comes. SAPListener
    /// reports only new and changed sessions. A session read over RTSP or
    /// NMOS again has changed if its SDP is another one.
    bool isNews(const DiscoveredSession& session, Over over);

private:
    struct Stream {
        std::string identity;  ///< sapSessionIdentity(), or ""
        std::string sender;
        std::string group;
        uint16_t port{0};
        std::string version;  ///< sessionVersionDigits()
        /// By Over: the hash of the SDP last heard so since it was listed
        std::array<std::optional<size_t>, 3> sdps;
    };
    std::vector<Stream> streams_;  ///< oldest first
};

/// Keeps a stream whose description can't be read from being printed more
/// than once for each reason, and knows who announces one now.
class ListedUnreadable {
public:
    using Clock = std::chrono::steady_clock;

    /// Printed in all, and senders remembered, so a flood can't grow memory
    static constexpr size_t kMax = 1024;

    /// What to print for `stream`, found `over` one of these: its text, or ""
    /// if it was printed before. The same stream has the same name, address
    /// and port, and either the same o= line or the same sender. The first
    /// time it comes another way is no news. Says once that kMax is reached.
    std::string add(const UnreadableStream& stream, ListedStreams::Over over, Clock::time_point now);

    /// A session for each sender heard over SAP within the time that
    /// SAPSessionTable keeps a session. Only the sender is set.
    std::vector<DiscoveredSession> senders(Clock::time_point now);

private:
    struct Stream {
        size_t outline{0};  ///< the hash of its name, address and port
        std::string sender;
        std::optional<size_t> identity;  ///< the hash of sapSessionIdentity()
        std::set<size_t> problems;       ///< hashes
        std::array<bool, 3> ways{};      ///< by Over: whether it was found so
    };
    std::vector<Stream> streams_;
    size_t printed_{0};
    bool full_{false};
    std::map<std::string, Clock::time_point> senders_;  ///< when last heard
};

/// Print each session as it is first heard or changes, with what would stop
/// it from playing here, for `duration`, or until interrupted when
/// `duration` is zero. `look` reads this Mac's side, again when that is a
/// minute old. The devices `dante` finds that announce no stream are printed
/// too, and the streams `ravenna` and `nmos` find are listed with the
/// announced ones. A stream whose description can't be read is printed once,
/// with the reason.
/// Those found and not read yet when `duration` is over are still read,
/// which may take some seconds (their finish()). With `json` it prints the
/// lines of BrowseJson.h instead: it calls neither `look` nor counts packets,
/// so each stream comes at once. Returns an exit code.
int browse(const std::string& interfaceAddress, std::chrono::seconds duration, const std::function<ThisMac()>& look,
           const MdnsFinder& dante, const MdnsFinder& ravenna, const NmosFinders& nmos,
           const std::optional<JsonOutput>& json = std::nullopt);

/// A stream's description, and the way it was found.
struct Offer {
    DiscoveredSession session;
    ListedStreams::Over over{ListedStreams::Over::Sap};
};

/// The longest description pickOffer() takes: what SAPListener reads in one
/// packet. Those read over RTSP and NMOS can be longer.
constexpr size_t kMaxOfferBytes = 4096;

/// "SAP", "RTSP" or "NMOS"
const char* overText(ListedStreams::Over over);

/// The one stream that `offers`, all named `name`, describe. A description is
/// left out if there is a newer version of it from the same sender, who also
/// names the same source address. The same stream found in more than one way
/// counts once if the driver would play it alike from each description, and
/// the first of those that isn't too long is returned. nullopt with `error` set
/// if there is no offer, more than one stream or description is left, the one
/// that is left is too long, or more than SAPSessionTable::kMaxSessions came
/// over RTSP and NMOS, as findSession() keeps no more than one above that.
std::optional<Offer> pickOffer(const std::vector<Offer>& offers, const std::string& name, std::string* error);

/// The stream named `name` on `interfaceAddress`, announced over SAP or among
/// those `ravenna` and `nmos` find. With `group`, it stops at the first one
/// found on it, within `timeout` but not before kOtherWaysWait. Without, all
/// found in the whole of `timeout` are compared, since another device may
/// announce the same name later. Those found and not read yet by then are
/// still read, as in browse(). nullopt with `error` set if none is found, or
/// pickOffer() can't tell which.
/// If only one that can't be read is found, `error` says why. If SAPListener
/// had to drop a stream, `error` says so and nothing is returned: a flood may
/// have pushed out the real description and left another. `notRead` gets
/// the lines for the devices that gave no description, whatever is returned.
std::optional<Offer> findSession(const std::string& name, const std::string& group,
                                 const std::string& interfaceAddress, std::chrono::seconds timeout,
                                 const MdnsFinder& ravenna, const NmosFinders& nmos, std::string* error,
                                 std::string* notRead = nullptr);

}  // namespace Ctl
}  // namespace AES67
