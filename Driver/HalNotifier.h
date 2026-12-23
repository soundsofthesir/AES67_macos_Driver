/// @file HalNotifier.h
/// @brief Tells Core Audio about changes from a thread of its own (#529).

#pragma once

#include "../NetworkEngine/ThreadGuard.h"
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace AES67 {

/// Apple doesn't say whether Core Audio makes a property-change notice wait
/// while it is inside StartIO or StopIO. StopIO joins the receive threads, so
/// a notice sent from one of them, or with a lock that StopIO needs, could
/// make both wait forever. Here any thread marks a notice, and one thread that
/// nothing but the device's destructor joins makes the call, with no lock held.
///
/// Notices are numbered from 0. Core Audio reads the current value when it is
/// told, so marking a notice again before its call has started adds no call.
/// A change made before post() is always followed by a call.
class HalNotifier {
public:
    /// @param call Makes the call for one notice, on the notifier's thread. If
    ///        it throws, that is logged and the call is made again later.
    HalNotifier(std::size_t notices, std::function<void(std::size_t notice)> call)
        : call_(std::move(call)), marked_(notices), thread_([this] { run(); }) {}
    ~HalNotifier() { stop(); }
    HalNotifier(const HalNotifier&) = delete;
    HalNotifier& operator=(const HalNotifier&) = delete;

    /// From any thread but the IO thread, also with locks held: allocates
    /// nothing, and its lock is only ever held to read or set a few flags.
    void post(std::size_t notice) {
        // Marked already: its call hasn't started, so it will see this change
        if (marked_[notice].exchange(true, std::memory_order_acq_rel)) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_ = true;
        }
        wake_.notify_one();
    }

    /// Waits for a call that is being made, and makes none after that: what is
    /// still marked is dropped, and so is anything posted later. Hold no lock
    /// that Core Audio may need. Not from the call itself.
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        if (thread_.joinable()) thread_.join();
    }

    /// Every call for what this thread has posted has returned. For tests.
    bool idle() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return !pending_ && !calling_;
    }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            wake_.wait(lock, [this] { return pending_ || stopping_; });
            if (stopping_) return;
            pending_ = false;
            calling_ = true;
            lock.unlock();
            const bool allMade = makeCalls();
            lock.lock();
            calling_ = false;
            if (!allMade) {
                pending_ = true;
                wake_.wait_for(lock, kThreadFaultBackoff, [this] { return stopping_.load(); });
            }
        }
    }

    bool makeCalls() {
        bool allMade = true;
        for (std::size_t notice = 0; notice < marked_.size() && !stopping_; ++notice) {
            // Cleared before the call, so a change during it gets another call
            if (!marked_[notice].exchange(false, std::memory_order_acq_rel)) continue;
            if (!runGuarded("HAL notifier", [&] { call_(notice); })) {
                marked_[notice].store(true, std::memory_order_release);
                allMade = false;
            }
        }
        return allMade;
    }

    const std::function<void(std::size_t)> call_;
    std::vector<std::atomic<bool>> marked_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool pending_{false};              // something was marked since the last look
    bool calling_{false};
    std::atomic<bool> stopping_{false};  // set with mutex_ held
    std::thread thread_;               // last: it uses the rest
};

} // namespace AES67
