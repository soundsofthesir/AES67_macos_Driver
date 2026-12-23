//
// StreamLifecycle.h
// AES67 macOS Driver
// Starts, stops and retries one stream, and knows why it isn't running
//

#pragma once

#include "RTP/SendFailureWatch.h"
#include "RTP/StartFailure.h"
#include "StreamChannelMapper.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace AES67 {

/// The receiver or transmitter of one stream, and how its last start went.
/// Receivers run only while Core Audio IO does, transmitters always. A start
/// that failed is due again 1 s later, then after twice as long each time, up
/// to 30 s.
///
/// It doesn't lock, log or report: StreamManager does, with the streams it
/// keeps these in. streamsMutex_ guards it, because a start or stop goes with
/// a change to the stream's channels, announcement and RTCP reports. Not for
/// the audio or packet threads.
///
/// A template so that its test needs no sockets. StreamManager uses
/// RTPReceiver and RTPTransmitter.
template <typename Receiver, typename Transmitter>
class StreamLifecycle {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kFirstStartRetry{1000};
    static constexpr std::chrono::milliseconds kMaxStartRetry{30000};

    StreamLifecycle() = default;
    explicit StreamLifecycle(std::unique_ptr<Receiver> receiver) : receiver_(std::move(receiver)) {}
    explicit StreamLifecycle(std::unique_ptr<Transmitter> transmitter) : transmitter_(std::move(transmitter)) {}

    /// The one this stream has; the other is null. A caller may read its state
    /// and statistics, also those that a read starts anew (takeMargins()), and
    /// use its socket. start(), stop() and updateMapping() are for this class
    /// alone, which would otherwise not know why the stream isn't running. Only
    /// StreamManager's test hooks go around it, to make a transmitter fail.
    Receiver* receiver() const { return receiver_.get(); }
    Transmitter* transmitter() const { return transmitter_.get(); }

    /// Whether the stream should run now: a receiver waits for IO.
    bool runsWith(bool ioActive) const { return transmitter_ || ioActive; }

    /// True unless the last start failed. It stays true for a receiver that
    /// is stopped because IO is, or that was added while IO was stopped.
    bool isActive() const { return startFailure_.empty(); }

    /// Why the last start failed; empty while isActive().
    const std::string& startFailure() const { return startFailure_; }

    /// Why the stream isn't running, or nullopt if it is or only waits for
    /// IO. Nothing tries a receiver's start again without IO, so an earlier
    /// failure may no longer hold.
    std::optional<std::string> notRunningReason(bool ioActive) const {
        if (isActive() || !runsWith(ioActive)) return std::nullopt;
        return startFailure_;
    }

    /// False if the start failed. Then the next try is due after a wait.
    bool start() {
        return noteStart(receiver_ ? receiver_->start() : transmitter_ && transmitter_->start());
    }

    /// The first start of a new stream. True too for a receiver that waits for IO.
    bool startNew(bool ioActive) { return !runsWith(ioActive) || start(); }

    void stop() {
        if (receiver_) receiver_->stop();
        if (transmitter_) transmitter_->stop();
    }

    /// The same receiver or transmitter again, with a new socket.
    bool restart() {
        stop();
        return start();
    }

    /// restart() for a transmitter whose sends all fail (shouldReopenSender()).
    bool reopenSender() {
        stop();
        return noteStart(transmitter_ && transmitter_->start(true));
    }

    /// Whether to restart() now because the last start failed.
    bool retryDue(Clock::time_point now, bool ioActive) const {
        return !isActive() && now >= retryAt_ && runsWith(ioActive);
    }

    /// The wait before the next try after a failed start; zero while isActive().
    std::chrono::milliseconds retryDelay() const { return retryDelay_; }

    /// The time until the next try, zero if it is due. nullopt if none will
    /// come: the last start worked, or a receiver has no IO.
    std::optional<std::chrono::milliseconds> nextTryIn(Clock::time_point now, bool ioActive) const {
        if (isActive() || !runsWith(ioActive)) return std::nullopt;
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::max(retryAt_ - now, Clock::duration::zero()));
    }

    /// Whether to call reopenSender() now because all sends fail (see
    /// SendFailureWatch). Call it about once a second.
    bool shouldReopenSender(Clock::time_point now) {
        if (!transmitter_ || !isActive()) return false;
        const auto stats = transmitter_->getStatistics();
        return sendFailures_.shouldReopen(stats.packetsSent, stats.sendErrors, now);
    }

    bool isRunning() const { return receiver_ ? receiver_->isRunning() : transmitter_ && transmitter_->isRunning(); }

    /// The time since the last start, of any kind; nullopt if it isn't running.
    std::optional<std::chrono::milliseconds> runningFor(Clock::time_point now) const {
        if (!isRunning()) return std::nullopt;
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::max(now - startedAt_, Clock::duration::zero()));
    }

    /// Puts the stream on other channels, running again afterwards if it ran
    /// before (`wasRunning`). A failure isn't noted: the caller tries the old
    /// channels next, and calls noteFailedMove() if those fail too. The stream
    /// must have a receiver or a transmitter: this doesn't check for an empty
    /// lifecycle, as the other calls do.
    bool routeTo(const ChannelMapping& mapping, bool wasRunning) {
        sendFailures_.restarted();
        const auto route = [&](auto& endpoint) {
            return endpoint.updateMapping(mapping) && (!wasRunning || endpoint.isRunning() || endpoint.start());
        };
        const bool moved = receiver_ ? route(*receiver_) : route(*transmitter_);
        if (moved && wasRunning) startedAt_ = Clock::now();
        return moved;
    }

    /// The stream could not restart on its old channels either.
    void noteFailedMove() { noteStart(false); }

    /// The stream was moved away from `previous`. If it isn't started on its
    /// new channels yet, a reason naming the old ones no longer holds. Any
    /// other reason (no interface, say) still does.
    void noteMoved(const ChannelMapping& previous, uint16_t numChannels) {
        if (startFailure_ ==
            StartFailure::noRoute(transmitter_ ? "output" : "input", previous.deviceChannelStart, numChannels)) {
            startFailure_ = "The stream was moved to other channels and hasn't been started on them yet";
        }
    }

private:
    bool noteStart(bool started) {
        if (started) {
            startedAt_ = Clock::now();
            sendFailures_.restarted();
            retryDelay_ = std::chrono::milliseconds(0);
            startFailure_.clear();
            return true;
        }
        startFailure_ = receiver_ ? receiver_->startFailure() : transmitter_ ? transmitter_->startFailure() : "";
        if (startFailure_.empty()) startFailure_ = "The driver couldn't start the stream";
        // A transient failure (a busy port, no free route, an interface not up
        // yet) must not stop the stream for good, and one that keeps failing
        // must not be tried every second
        retryDelay_ = retryDelay_.count() == 0 ? kFirstStartRetry : std::min(retryDelay_ * 2, kMaxStartRetry);
        retryAt_ = Clock::now() + retryDelay_;
        return false;
    }

    std::unique_ptr<Receiver> receiver_;
    std::unique_ptr<Transmitter> transmitter_;
    std::string startFailure_;  // never empty after a failed start: isActive() goes by it
    Clock::time_point startedAt_{};
    Clock::time_point retryAt_{};
    std::chrono::milliseconds retryDelay_{0};
    SendFailureWatch sendFailures_;  // transmitters only
};

} // namespace AES67
