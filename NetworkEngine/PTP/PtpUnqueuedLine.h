/// @file PtpUnqueuedLine.h
/// @brief The line that the unqueued Syncs of a window lie on, where it can be told.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace AES67 {
namespace Ptp {

/// Finds the line the unqueued Syncs of a window lie on, and says which Syncs
/// above it came too early (#337).
///
/// The unqueued Syncs all lie on it, within the noise of their timestamps.
/// Queued ones lie below it, each by its own wait, and early timestamps above
/// it, each by its own error. So it is a line with many more Syncs on it than
/// just below it. A window with too few unqueued Syncs has no such line, and
/// then nothing is said.
///
/// Queued Syncs need not be spread out: a network may hold most of them for
/// about the same time. Then they have such a line of their own, and the
/// unqueued ones lie above it. Those are all at one height, and early
/// timestamps are not, so a line with enough Syncs at one height above it is
/// refused. While only one unqueued Sync has come, it can't be told from an
/// early timestamp, and the line of the queued ones passes.
///
/// Times are in ns since an origin of the caller's, oldest Sync first.
class UnqueuedLine {
public:
    struct Config {
        // A Sync this near the line is on it: the noise of a hardware
        // timestamp, and some for the line's own error
        double onLineNs{12000};
        // There must be at least this many more Syncs on the line than in the
        // fuller of the two bands of the same width just below it. Also at
        // least minExtraRoots times the square root of the two counts
        // together, because queued Syncs gather by chance too. Those are
        // spread over the whole band, while unqueued ones are near its middle.
        // So with fewer than tightShare of them in its middle half, it takes
        // looseExtraRoots
        double minExtra{7.0};
        double minExtraRoots{2.0};
        double tightShare{0.85};
        double looseExtraRoots{3.0};
        // At most this share of those extra Syncs may be above the line
        double maxAboveShare{0.5};
        // Nor may the Syncs over earlyNs above the line gather within onLineNs
        // of one height: those are the unqueued ones, and the Syncs on the
        // line were all held for about the same time. They gather when there
        // are at least this many together:
        // - groupSyncs.
        // - groupRoots times the square root of all that are over earlyNs
        //   above, or all of them: early timestamps gather by chance too.
        // - groupOnShare of the Syncs on the line, so that a few early ones
        //   close to each other don't hide a line with many on it.
        // While the window holds Syncs from before the first lock there are
        // few of any kind, and groupFirstSyncs replaces the first and the last
        size_t groupSyncs{3};
        double groupRoots{1.5};
        double groupOnShare{0.04};
        size_t groupFirstSyncs{2};
        // The search tries the lines through one of this many of the highest
        // Syncs in the first third of the window and one in the last third
        size_t searchSyncs{6};
        // A Sync further above the line than this is not from the unqueued
        // ones. hullLiftNs of the servo
        double aboveNs{25000};
        // And this far above, it came too early. The line may be a little off
        // where it has no Syncs, so earlySlopePpm of the time to the nearest
        // one on it is added. The servo's lockThresholdNs: a step up of less
        // leaves the servo within it
        double earlyNs{100000};
        double earlySlopePpm{2.0};
        // This many Syncs above the line, less one for each that came on it in
        // between, may be a change in the master's time or rate, and not early.
        // That is so at the newest end of the window, and for those that began
        // within oldEndNs of its oldest Sync. In between, Syncs were on the
        // line before and after them, so it held
        size_t changeSyncs{2};
        double oldEndNs{4e9};
    };
    struct Sync {
        double host;
        double master;
        bool repeated;  // not counted (#341)
    };
    struct Line {
        double slope;
        double intercept;
        double above(const Sync& s) const { return s.master - (intercept + slope * s.host); }
    };
    struct Early {
        std::vector<size_t> syncs;  // which ones, oldest first
        size_t waiting{0};  // the Syncs above the line since the last on it, as changeSyncs counts them
    };

    /// Syncs received within burstNs of each other count once: the network
    /// may have held them together. `first`: the window still holds Syncs from
    /// before the first lock.
    UnqueuedLine(const Config& config, const std::vector<Sync>& syncs, double burstNs, double maxRateErrorPpm, bool first)
        : config_(config), syncs_(syncs), burstNs_(burstNs), maxRateError_(maxRateErrorPpm * 1e-6), first_(first) {}

    /// Tries the lines given, in order, then those through the highest Syncs.
    std::optional<Line> find(const std::vector<Line>& likely, bool search) const {
        if (syncs_.size() < 3) return std::nullopt;
        for (const Line& line : likely) {
            if (const std::optional<Line> found = checked(line)) return found;
        }
        if (!search) return std::nullopt;
        const std::optional<Line> highest = throughHighest();
        return highest ? checked(*highest) : std::nullopt;
    }

    /// The Syncs that came too early, by a line that find() gave. Repeats and
    /// the later ones of a burst are not counted as Syncs above the line or on
    /// it, but can be early themselves.
    Early early(const Line& line) const {
        Early result;
        size_t start = 0;      // the first of the Syncs waiting
        size_t earlyThen = 0;  // how many were early before it
        bool change = false;
        double lastAbove = kNone, lastOn = kNone;  // the last counted of each
        double onBefore = kNone;                   // the last Sync on the line so far
        size_t onAfter = 0;                        // the next one, as of the last Sync above it
        for (size_t i = 0; i < syncs_.size(); ++i) {
            const Sync& s = syncs_[i];
            const double above = line.above(s);
            if (above > config_.aboveNs) {
                if (!s.repeated && s.host - lastAbove >= burstNs_) {
                    lastAbove = s.host;
                    if (result.waiting++ == 0) {
                        start = i;
                        earlyThen = result.syncs.size();
                    }
                    change = change || result.waiting >= config_.changeSyncs;
                }
                if (above <= config_.earlyNs) continue;
                onAfter = std::max(onAfter, i + 1);
                while (onAfter < syncs_.size() && !isOn(line, syncs_[onAfter])) ++onAfter;
                double toNearest = s.host - onBefore;
                if (onAfter < syncs_.size()) toNearest = std::min(toNearest, syncs_[onAfter].host - s.host);
                if (above > config_.earlyNs + config_.earlySlopePpm * 1e-6 * toNearest) result.syncs.push_back(i);
            } else if (isOn(line, s)) {
                onBefore = s.host;
                if (s.repeated || s.host - lastOn < burstNs_) continue;
                lastOn = s.host;
                if (result.waiting == 0 || --result.waiting > 0) continue;
                if (change && syncs_[start].host - syncs_.front().host <= config_.oldEndNs) result.syncs.resize(earlyThen);
                change = false;
            }
        }
        if (result.waiting >= config_.changeSyncs) result.syncs.resize(earlyThen);
        return result;
    }

private:
    static constexpr double kNone = -std::numeric_limits<double>::infinity();

    bool isOn(const Line& line, const Sync& s) const { return std::fabs(line.above(s)) <= config_.onLineNs; }

    struct Count {
        size_t on{0};
        size_t below{0};  // in the fuller of the two bands below
        size_t above{0};
        size_t middle{0};  // of those on it: in the middle half of the band
        size_t older{0};   // from the older half of the window
        size_t newest{0};  // from its newest third
        double extra() const { return static_cast<double>(on) - static_cast<double>(below); }
    };

    Count count(const Line& line) const {
        // One Sync of a burst counts in each band
        Count c;
        size_t near = 0, further = 0;
        double lastOn = kNone, lastNear = kNone, lastFurther = kNone;
        const double band = config_.onLineNs;
        const double newest = syncs_.back().host;
        const double span = newest - syncs_.front().host;
        for (const Sync& s : syncs_) {
            const double above = s.master - (line.intercept + line.slope * s.host);
            if (above < -5.0 * band || s.repeated) continue;
            if (above < -3.0 * band) {
                if (s.host - lastFurther < burstNs_) continue;
                lastFurther = s.host;
                ++further;
            } else if (above < -band) {
                if (s.host - lastNear < burstNs_) continue;
                lastNear = s.host;
                ++near;
            } else if (above > band) {
                ++c.above;
            } else {
                if (s.host - lastOn < burstNs_) continue;
                lastOn = s.host;
                ++c.on;
                if (above >= -band / 2.0 && above <= band / 2.0) ++c.middle;
                if (newest - s.host >= span / 2.0) ++c.older;
                if (newest - s.host <= span / 3.0) ++c.newest;
            }
        }
        c.below = std::max(near, further);
        return c;
    }

    bool holds(const Count& c, double extraRoots) const {
        return c.extra() >= config_.minExtra && c.extra() >= extraRoots * std::sqrt(static_cast<double>(c.on + c.below)) &&
               static_cast<double>(c.above) <= config_.maxAboveShare * c.extra() && c.older >= 2 && c.newest >= 1;
    }

    // The line through the Syncs on this one, if there are enough
    std::optional<Line> checked(const Line& line) const {
        if (!holds(count(line), config_.minExtraRoots)) return std::nullopt;
        const Line through = leastSquares([this, &line](const Sync& s) {
                                 return !s.repeated && isOn(line, s);
                             }).value_or(line);
        const Count c = count(through);
        const bool tight = static_cast<double>(c.middle) >= config_.tightShare * static_cast<double>(c.on);
        if (!holds(c, tight ? config_.minExtraRoots : config_.looseExtraRoots)) return std::nullopt;
        if (othersGather(through, c.on)) return std::nullopt;
        return through;
    }

    // Whether the Syncs above the line gather at one height, see groupSyncs
    bool othersGather(const Line& line, size_t on) const {
        std::vector<double> heights;
        double last = kNone;
        for (const Sync& s : syncs_) {
            const double above = line.above(s);
            if (above <= config_.earlyNs || s.repeated || s.host - last < burstNs_) continue;
            last = s.host;
            heights.push_back(above);
        }
        std::sort(heights.begin(), heights.end());
        size_t most = 0;
        for (size_t from = 0, to = 0; to < heights.size(); ++to) {
            while (heights[to] - heights[from] > 2.0 * config_.onLineNs) ++from;
            most = std::max(most, to - from + 1);
        }
        const auto together = static_cast<double>(most);
        const auto all = static_cast<double>(heights.size());
        if (together < std::min(all, config_.groupRoots * std::sqrt(all))) return false;
        if (first_) return most >= config_.groupFirstSyncs;
        return most >= config_.groupSyncs && together >= config_.groupOnShare * static_cast<double>(on);
    }

    // Least squares through the Syncs that within() accepts. Empty for fewer
    // than three, or all at one time
    template <typename Within>
    std::optional<Line> leastSquares(const Within& within) const {
        // About the middle of the window, and as a difference from rate 1:
        // sums of whole times would lose the ns
        const double middle = (syncs_.front().host + syncs_.back().host) / 2.0;
        double n = 0.0, sumX = 0.0, sumY = 0.0, sumXX = 0.0, sumXY = 0.0;
        for (const Sync& s : syncs_) {
            if (!within(s)) continue;
            const double x = s.host - middle;
            const double y = s.master - s.host;
            n += 1.0;
            sumX += x;
            sumY += y;
            sumXX += x * x;
            sumXY += x * y;
        }
        const double spread = n * sumXX - sumX * sumX;
        if (n < 3.0 || spread <= 0.0) return std::nullopt;
        const double slope = (n * sumXY - sumX * sumY) / spread;
        return Line{1.0 + slope, (sumY - slope * sumX) / n - slope * middle};
    }

    std::optional<Line> throughHighest() const {
        // "Highest" needs a rate. The one through all Syncs is near enough
        // over a third of the window
        const double rate = leastSquares([](const Sync& s) { return !s.repeated; }).value_or(Line{1.0, 0.0}).slope;
        const double oldest = syncs_.front().host;
        const double third = (syncs_.back().host - oldest) / 3.0;
        using Candidate = std::pair<double, const Sync*>;
        std::vector<Candidate> first, last;
        for (const Sync& s : syncs_) {
            if (s.repeated) continue;
            const double height = s.master - rate * s.host;
            if (s.host - oldest <= third) first.emplace_back(height, &s);
            else if (s.host - oldest >= 2.0 * third) last.emplace_back(height, &s);
        }
        for (std::vector<Candidate>* syncs : {&first, &last}) {
            const size_t kept = std::min(config_.searchSyncs, syncs->size());
            std::partial_sort(syncs->begin(), syncs->begin() + static_cast<std::ptrdiff_t>(kept), syncs->end(),
                              [](const Candidate& a, const Candidate& b) { return a.first > b.first; });
            syncs->resize(kept);
        }
        std::optional<Line> best;
        double bestExtra = 0.0;
        for (const Candidate& a : first) {
            for (const Candidate& b : last) {
                const double slope = (b.second->master - a.second->master) / (b.second->host - a.second->host);
                if (!(std::fabs(slope - 1.0) <= maxRateError_)) continue;
                const Line line{slope, a.second->master - slope * a.second->host};
                const Count c = count(line);
                if (c.extra() > bestExtra && holds(c, config_.minExtraRoots) && !othersGather(line, c.on)) {
                    best = line;
                    bestExtra = c.extra();
                }
            }
        }
        return best;
    }

    const Config& config_;
    const std::vector<Sync>& syncs_;
    const double burstNs_;
    const double maxRateError_;
    const bool first_;
};

}  // namespace Ptp
}  // namespace AES67
