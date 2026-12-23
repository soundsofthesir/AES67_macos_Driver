/// @file GroupRejoin.h
/// @brief Receive streams join their multicast group again after a silence (#353).

#pragma once

#include "SimpleRTP.h"
#include "../PTP/PtpSilence.h"
#include "../../Driver/DebugLog.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace AES67 {

/// A switch or bridge can drop this Mac from a stream's group (see
/// Ptp::SilenceWatch, whose rule this uses). Leaving the group and joining it
/// again makes the kernel send a new membership report.
///
/// The kernel reports only when the last socket leaves a group on an interface
/// and when the first one joins it. So the streams of one group on one
/// interface leave together and join together, and only when none of them
/// hears anything: while one does, the network still sends the group.
///
/// A stream's RTCP socket is in its group too. Such sockets leave and join
/// together with the receive streams (OtherSockets), but what they hear doesn't
/// count.
///
/// Only the group membership changes. The sockets stay open and the receive
/// threads run on, so a stream whose packets return goes on as after any
/// silence.
///
/// A stream restarted because its interface changed leaves and joins at once.
/// The kernel reports nothing then if another socket is still in the group: an
/// RTCP socket, or a second stream, as they restart one by one. For a stream on
/// its own it often does report. So interfaceChanged() has a group that isn't
/// heard after the change left and joined again early. This is extra: the usual
/// rejoins come when they would have come without it.
///
/// A silence is logged once, and only if a stream of the group had received
/// packets since the last such line. A sender that is off is not logged here:
/// StreamManager logs a stream that never got a packet (FirstPacketWatch). That
/// a stream was already out of the group is logged once for a silence too.
///
/// Not thread-safe. Not for the receive or IO threads: it allocates and logs.
class GroupRejoin {
public:
    struct Times {
        uint64_t afterNs{10'000'000'000};  // nothing heard for this long: leave the group
        uint64_t everyNs{30'000'000'000};  // at least this long from joining again to the next leave
        uint64_t gapNs{1'000'000'000};     // from leaving to joining: a join too soon can cancel both reports
        uint64_t afterChangeNs{2'000'000'000};  // the early rejoin after a change of the interface
    };

    /// One running receive stream
    struct Member {
        RTP::RTPSocket* socket;
        uint64_t received;  // packets of the stream so far
        uint64_t unusable;  // packets to its group that it could not use
    };

    /// Sockets of this process, other than the members', that can be in the
    /// same groups
    class OtherSockets {
    public:
        virtual ~OtherSockets() = default;
        /// Leave `group` on the interface with every such socket, or join it
        /// again with those that left. Succeeds if there is nothing to do.
        /// @return false, with errno set, if one is still in it (leave) or
        ///         still out of it (join).
        virtual bool leaveGroup(unsigned interfaceIndex, in_addr group) = 0;
        virtual bool joinGroup(unsigned interfaceIndex, in_addr group) = 0;
    };

    GroupRejoin() = default;
    explicit GroupRejoin(const Times& times) : times_(times) {}

    /// Call about once a second with every running stream. The sockets are not
    /// used after it returns. A join that fails is tried again on each call.
    /// `others` may be null.
    void poll(const std::vector<Member>& members, uint64_t nowNs, OtherSockets* others = nullptr) {
        std::map<Key, Heard> current;
        for (const Member& member : members) {
            if (!member.socket->canRejoin()) continue;
            Heard& heard = current[{member.socket->interfaceIndex(), member.socket->group().s_addr}];
            heard.sockets.push_back(member.socket);
            heard.received += member.received;
            heard.unusable += member.unusable;
        }
        for (auto it = groups_.begin(); it != groups_.end();) {
            const bool isOver = current.count(it->first) == 0 && othersAreBack(it->first, it->second, nowNs, others);
            it = isOver ? groups_.erase(it) : std::next(it);
        }
        for (const auto& [key, heard] : current) {
            const auto [it, isNew] = groups_.try_emplace(key, times_);
            if (isNew) it->second.silence.begin(nowNs);
            update(key, it->second, heard, nowNs, others);
        }
    }

    /// The interface of this stream's group changed, and the stream was started
    /// again on it. The next poll() starts the wait for the early rejoin.
    void interfaceChanged(const RTP::RTPSocket& socket) {
        if (!socket.canRejoin()) return;
        const Key key{socket.interfaceIndex(), socket.group().s_addr};
        groups_.try_emplace(key, times_).first->second.interfaceChanged = true;
    }

    /// Times a group was left by all its sockets and joined again
    uint64_t rejoins() const { return rejoins_; }

private:
    using Key = std::pair<unsigned, in_addr_t>;  // interface index, group

    struct Heard {
        std::vector<RTP::RTPSocket*> sockets;
        uint64_t received{0};
        uint64_t unusable{0};
    };

    struct Group {
        explicit Group(const Times& times) : silence(times.afterNs, times.everyNs) {}
        Ptp::SilenceWatch silence;
        uint64_t received{0};  // at the last poll
        uint64_t unusable{0};
        std::optional<uint64_t> joinDueNs;  // out of the group until then
        bool interfaceChanged{false};       // since the last poll
        std::optional<uint64_t> changeCheckNs;  // leave then, if nothing is heard before
        bool isEarly{false};        // the last leave was for that, not for the silence
        bool allLeft{false};
        bool logSilence{false};     // packets came since the last silence logged
        bool failureLogged{false};  // since the last rejoin that worked
        bool lossLogged{false};     // a lost membership, since packets last came
    };

    /// For a group without members. If they went while it was left, the other
    /// sockets still have to join it again.
    static bool othersAreBack(const Key& key, Group& group, uint64_t nowNs, OtherSockets* others) {
        if (!group.joinDueNs || others == nullptr) return true;
        if (nowNs < *group.joinDueNs) return false;
        if (others->joinGroup(key.first, in_addr{key.second})) return true;
        logFailure(key, group, "join");
        return false;
    }

    void update(const Key& key, Group& group, const Heard& heard, uint64_t nowNs, OtherSockets* others) {
        // A counter that went down belongs to a stream that was opened again or
        // removed: the silence starts again then too
        const bool isHeard = heard.received != group.received || heard.unusable != group.unusable;
        if (isHeard || group.interfaceChanged) group.silence.heard(nowNs);
        if (group.interfaceChanged) {
            // The restart changed the counters: what comes from now on counts
            group.changeCheckNs = nowNs + times_.afterChangeNs;
            group.interfaceChanged = false;
        } else if (isHeard) {
            group.changeCheckNs.reset();
        }
        if (heard.received > group.received) {
            group.logSilence = true;
            group.lossLogged = false;
        }
        group.received = heard.received;
        group.unusable = heard.unusable;

        if (group.joinDueNs) {
            if (nowNs >= *group.joinDueNs) join(key, group, heard.sockets, nowNs, others);
        } else if (group.silence.rejoinDue(nowNs) || (group.changeCheckNs && nowNs >= *group.changeCheckNs)) {
            leave(key, group, heard.sockets, nowNs, others);
        }
    }

    void leave(const Key& key, Group& group, const std::vector<RTP::RTPSocket*>& sockets, uint64_t nowNs,
               OtherSockets* others) {
        if (group.logSilence) {
            AES67_NOTICEF("RTP: nothing from %s on '%s' for %llu s: joining it again, at most every %llu s until "
                          "packets come",
                          groupName(key).text, interfaceName(key).text,
                          static_cast<unsigned long long>((nowNs - group.silence.lastHeardNs()) / kSecondNs),
                          static_cast<unsigned long long>(times_.everyNs / kSecondNs));
            group.logSilence = false;
        }
        // An early rejoin doesn't put off the usual one: a switch port can start
        // to forward some seconds after its link is up, and miss the early report
        group.isEarly = !group.silence.rejoinDue(nowNs);
        if (!group.isEarly) group.silence.rejoining(nowNs);
        group.changeCheckNs.reset();
        group.joinDueNs = nowNs + times_.gapNs;
        group.allLeft = true;
        for (RTP::RTPSocket* socket : sockets) {
            if (!socket->leaveGroup()) {
                logFailure(key, group, "leave");
                group.allLeft = false;
            } else if (socket->lostMembership() && !group.lossLogged) {
                group.lossLogged = true;
                AES67_NOTICEF("RTP: already out of %s on '%s': macOS dropped it, or the interface is gone. Joining it "
                              "again",
                              groupName(key).text, interfaceName(key).text);
            }
        }
        if (others != nullptr && !others->leaveGroup(key.first, in_addr{key.second})) {
            logFailure(key, group, "leave");
            group.allLeft = false;
        }
    }

    void join(const Key& key, Group& group, const std::vector<RTP::RTPSocket*>& sockets, uint64_t nowNs,
              OtherSockets* others) {
        bool allJoined = true;
        for (RTP::RTPSocket* socket : sockets) {
            if (!socket->joinGroup()) {
                logFailure(key, group, "join");
                allJoined = false;
            }
        }
        if (others != nullptr && !others->joinGroup(key.first, in_addr{key.second})) {
            logFailure(key, group, "join");
            allJoined = false;
        }
        if (!allJoined) return;
        group.joinDueNs.reset();
        if (!group.isEarly) group.silence.rejoined(nowNs);
        if (!group.allLeft) return;  // one never left, so nothing was reported: the next rejoin tries again
        ++rejoins_;
        group.failureLogged = false;
    }

    /// Uses errno: call it right after the failure
    static void logFailure(const Key& key, Group& group, const char* what) {
        if (group.failureLogged) return;
        group.failureLogged = true;
        const int error = errno;
        AES67_NOTICEF("RTP: cannot %s %s on '%s' (%s), retrying", what, groupName(key).text, interfaceName(key).text,
                      std::strerror(error));
    }

    struct Name {
        char text[IF_NAMESIZE > INET_ADDRSTRLEN ? IF_NAMESIZE : INET_ADDRSTRLEN]{};
    };
    static Name groupName(const Key& key) {
        Name name;
        const in_addr address{key.second};
        inet_ntop(AF_INET, &address, name.text, sizeof(name.text));
        return name;
    }
    static Name interfaceName(const Key& key) {
        Name name;
        if (if_indextoname(key.first, name.text) == nullptr) name.text[0] = '?';
        return name;
    }

    static constexpr uint64_t kSecondNs = 1'000'000'000;

    Times times_;
    std::map<Key, Group> groups_;
    uint64_t rejoins_{0};
};

} // namespace AES67
