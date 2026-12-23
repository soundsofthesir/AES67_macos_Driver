/// @file PtpBestMaster.cpp

#include "PtpBestMaster.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace AES67 {
namespace Ptp {

namespace {

// Announce intervals we follow: 1/8 s (SMPTE ST 2059-2's fastest) to 16 s
// (the slowest in the default and AES67 media profiles). Outside this, the
// receipt timeout and qualification window are meaningless.
constexpr int8_t kMinLogAnnounceInterval = -3;
constexpr int8_t kMaxLogAnnounceInterval = 4;

} // namespace

BestMaster::BestMaster(Config config) : config_(std::move(config)) {}

double BestMaster::intervalOf(const Candidate& candidate) {
    return std::ldexp(1.0, candidate.logAnnounceInterval);  // 2^logMessageInterval seconds
}

bool BestMaster::qualified(const Record& record, double now) const {
    const double window = config_.foreignMasterWindow * intervalOf(record.latest);
    int recent = 0;
    for (double arrival : record.arrivals) {
        if (now - arrival <= window) ++recent;
    }
    return recent >= config_.foreignMasterThreshold;
}

bool BestMaster::alive(const Record& record, double now) const {
    return now - record.lastSeen <= config_.announceReceiptTimeout * intervalOf(record.latest);
}

int BestMaster::compare(const Candidate& a, const Candidate& b) {
    const AnnounceBody& x = a.announce;
    const AnnounceBody& y = b.announce;
    auto order = [](auto p, auto q) { return p < q ? -1 : (q < p ? 1 : 0); };

    if (x.grandmasterIdentity != y.grandmasterIdentity) {
        // Different grandmasters: the better clock, in the standard's order
        if (int c = order(x.grandmasterPriority1, y.grandmasterPriority1)) return c;
        if (int c = order(x.grandmasterClockClass, y.grandmasterClockClass)) return c;
        if (int c = order(x.grandmasterClockAccuracy, y.grandmasterClockAccuracy)) return c;
        if (int c = order(x.grandmasterOffsetScaledLogVariance, y.grandmasterOffsetScaledLogVariance)) return c;
        if (int c = order(x.grandmasterPriority2, y.grandmasterPriority2)) return c;
        return order(x.grandmasterIdentity, y.grandmasterIdentity);
    }
    // The same grandmaster by different paths: the shorter path, then the
    // lower sender identity
    if (int c = order(x.stepsRemoved, y.stepsRemoved)) return c;
    return order(a.sender, b.sender);
}

bool BestMaster::usable(const Message& message) {
    return message.header.type == MessageType::Announce && message.announce && message.announce->stepsRemoved < 255 &&
           message.header.logMessageInterval >= kMinLogAnnounceInterval &&
           message.header.logMessageInterval <= kMaxLogAnnounceInterval;
}

bool BestMaster::expects(const ClockIdentity& grandmaster) const {
    const auto& expected = config_.expectedGrandmasters;
    return expected.empty() || std::find(expected.begin(), expected.end(), grandmaster) != expected.end();
}

bool BestMaster::announced(const ClockIdentity& grandmaster, double now) const {
    return std::any_of(masters_.begin(), masters_.end(), [&](const auto& entry) {
        return entry.second.latest.announce.grandmasterIdentity == grandmaster && alive(entry.second, now);
    });
}

bool BestMaster::onAnnounce(const Message& message, double now) {
    if (!usable(message) || message.header.domain != config_.domain || message.header.source.clock == config_.self) {
        return false;
    }
    if (!expects(message.announce->grandmasterIdentity)) {
        masters_.erase(message.header.source);
        return reselect(now);
    }

    const PortIdentity& source = message.header.source;
    const auto known = masters_.find(source);
    Record record;
    if (known != masters_.end()) {
        record = known->second;
    } else {
        record.arrivals.push_back(turnedAway_.lastHeard(source));  // dropped below if too old, or never
    }
    record.latest = Candidate{source, *message.announce, message.header.logMessageInterval};
    record.lastSeen = now;
    record.arrivals.push_back(now);
    const double window = config_.foreignMasterWindow * intervalOf(record.latest);
    while (!record.arrivals.empty() && now - record.arrivals.front() > window) {
        record.arrivals.pop_front();
    }
    // Qualifying needs only the latest threshold arrivals, so a sender that
    // announces far faster than its interval cannot grow the history.
    while (record.arrivals.size() > static_cast<std::size_t>(std::max(config_.foreignMasterThreshold, 1))) {
        record.arrivals.pop_front();
    }
    if (known == masters_.end() && masters_.size() >= config_.maxForeignMasters && !makeRoomFor(record, now)) {
        turnedAway_.heard(source, now);
        return false;
    }
    masters_[source] = std::move(record);
    return reselect(now);
}

bool BestMaster::makeRoomFor(const Record& newcomer, double now) {
    for (auto it = masters_.begin(); it != masters_.end();) {
        const bool keep = alive(it->second, now) || it->first == selected_;
        it = keep ? std::next(it) : masters_.erase(it);
    }
    if (masters_.size() < config_.maxForeignMasters) return true;
    wasFull_ = true;
    if (!qualified(newcomer, now)) return false;

    // One that hasn't qualified goes before any that has, then the worst
    const auto goesBefore = [&](const Record& a, const Record& b) {
        const bool aQualified = qualified(a, now);
        if (aQualified != qualified(b, now)) return !aQualified;
        return compare(a.latest, b.latest) > 0;
    };
    auto first = masters_.end();
    for (auto it = masters_.begin(); it != masters_.end(); ++it) {
        if (it->first == selected_) continue;
        if (first == masters_.end() || goesBefore(it->second, first->second)) first = it;
    }
    if (first == masters_.end() || !goesBefore(first->second, newcomer)) return false;
    turnedAway_.heard(first->first, first->second.lastSeen);
    masters_.erase(first);
    return true;
}

std::array<std::size_t, 4> BestMaster::TurnedAway::cellsOf(const PortIdentity& master) {
    // FNV-1a, then mixed so that every bit of the identity reaches all four parts
    uint64_t hash = 14695981039346656037ULL;
    const auto add = [&hash](uint8_t byte) { hash = (hash ^ byte) * 1099511628211ULL; };
    for (const uint8_t byte : master.clock.bytes) add(byte);
    add(static_cast<uint8_t>(master.port >> 8));
    add(static_cast<uint8_t>(master.port & 0xFF));
    hash ^= hash >> 33;
    hash *= 0xFF51AFD7ED558CCDULL;
    hash ^= hash >> 33;
    return {static_cast<std::size_t>(hash & 0xFFFF), static_cast<std::size_t>((hash >> 16) & 0xFFFF),
            static_cast<std::size_t>((hash >> 32) & 0xFFFF), static_cast<std::size_t>(hash >> 48)};
}

void BestMaster::TurnedAway::heard(const PortIdentity& master, double when) {
    if (cells_.empty()) cells_.assign(kCells, std::numeric_limits<double>::lowest());
    for (const std::size_t cell : cellsOf(master)) cells_[cell] = std::max(cells_[cell], when);
}

double BestMaster::TurnedAway::lastHeard(const PortIdentity& master) const {
    if (cells_.empty()) return std::numeric_limits<double>::lowest();
    double when = std::numeric_limits<double>::max();
    for (const std::size_t cell : cellsOf(master)) when = std::min(when, cells_[cell]);
    return when;
}

bool BestMaster::tick(double now) {
    for (auto it = masters_.begin(); it != masters_.end();) {
        it = alive(it->second, now) ? std::next(it) : masters_.erase(it);
    }
    return reselect(now);
}

bool BestMaster::reselect(double now) {
    const Record* best = nullptr;
    for (const auto& entry : masters_) {
        const Record& record = entry.second;
        if (!alive(record, now) || !qualified(record, now)) {
            continue;
        }
        if (best == nullptr || compare(record.latest, best->latest) < 0) {
            best = &record;
        }
    }
    std::optional<PortIdentity> choice;
    if (best != nullptr) {
        choice = best->latest.sender;
    }
    if (choice == selected_) {
        return false;
    }
    selected_ = choice;
    return true;
}

std::optional<Candidate> BestMaster::selected() const {
    if (!selected_) {
        return std::nullopt;
    }
    auto it = masters_.find(*selected_);
    return it == masters_.end() ? std::nullopt : std::optional<Candidate>(it->second.latest);
}

} // namespace Ptp
} // namespace AES67
