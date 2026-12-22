/// @file PtpBestMaster.h
/// @brief Which PTP master to follow (IEEE 1588-2008 clause 9.3).

#pragma once

#include "PtpMessages.h"
#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <vector>

namespace AES67 {
namespace Ptp {

/// A master as its latest Announce describes it.
struct Candidate {
    PortIdentity sender;
    AnnounceBody announce;
    int8_t logAnnounceInterval{1};
};

/// The best master algorithm for an ordinary clock, among the other clocks:
/// whether this Mac should be the grandmaster instead is for the TimeReceiver
/// to decide (OwnMaster). Tracks the masters announcing on our domain,
/// qualifies each once it has announced often enough (so one stray Announce
/// cannot take over), compares their datasets in the standard's order, and
/// drops a master that falls silent for announceReceiptTimeout of its own
/// announce intervals. Announces with an interval outside 1/8 s to 16 s are
/// ignored.
///
/// With Config::expectedGrandmasters set, a master that names any other
/// grandmaster is not tracked. One that was, such as a boundary clock that now
/// forwards another grandmaster, is dropped at its first such Announce: its
/// Syncs already carry the other one's time.
///
/// Time is passed in, in seconds, so it is deterministic. Not thread-safe.
class BestMaster {
public:
    struct Config {
        uint8_t domain{0};
        ClockIdentity self;                 // our identity: our own Announces are ignored
        uint8_t announceReceiptTimeout{3};  // intervals of silence before a master is dropped
        int foreignMasterThreshold{2};      // announces needed within the window to qualify
        int foreignMasterWindow{4};         // the window, in the master's announce intervals
        std::size_t maxForeignMasters{16};  // masters tracked at once: more are ignored, not evicted
        std::vector<ClockIdentity> expectedGrandmasters;  // the only ones to follow (#150); empty: any
    };

    BestMaster() : BestMaster(Config{}) {}
    explicit BestMaster(Config config);

    /// Whether a message is an Announce that could count for a master: under
    /// 255 steps removed, and an interval from 1/8 s to 16 s. Any domain.
    static bool usable(const Message& message);

    /// Feed a received message (non-Announces are ignored).
    /// @return true if the selected master changed.
    bool onAnnounce(const Message& message, double now);

    /// Drop masters that have gone silent. Call regularly.
    /// @return true if the selected master changed.
    bool tick(double now);

    std::optional<Candidate> selected() const;

    /// Whether a grandmaster may be followed: any, unless Config::expectedGrandmasters names some.
    bool expects(const ClockIdentity& grandmaster) const;

    /// Whether a master being tracked, and not silent, names this grandmaster.
    bool announced(const ClockIdentity& grandmaster, double now) const;

    /// How many masters are being tracked (at most maxForeignMasters).
    std::size_t masterCount() const { return masters_.size(); }

    /// Whether `master` is one of the masters being tracked.
    bool tracks(const PortIdentity& master) const { return masters_.count(master) != 0; }

    /// Dataset comparison (clause 9.3.4): negative if `a` is the better master.
    static int compare(const Candidate& a, const Candidate& b);

private:
    struct Record {
        Candidate latest;
        std::deque<double> arrivals;  // the latest, within the qualification window
        double lastSeen{0.0};
    };

    static double intervalOf(const Candidate& candidate);
    bool qualified(const Record& record, double now) const;
    bool alive(const Record& record, double now) const;
    bool reselect(double now);

    const Config config_;
    std::map<PortIdentity, Record> masters_;
    std::optional<PortIdentity> selected_;
};

} // namespace Ptp
} // namespace AES67
