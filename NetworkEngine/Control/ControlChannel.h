/// @file ControlChannel.h
/// @brief What "aesi", "aess", "aesl", "aesd" and "aesq" hold, and the thread that makes it (#27).

#pragma once

#include "ControlMessages.h"
#include "ControlRequests.h"
#include "../ThreadGuard.h"
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

namespace AES67::Control {

struct ControlChannelTimes {
    std::chrono::milliseconds refresh{1000};  ///< between two texts while someone reads
    std::chrono::milliseconds keepOn{10000};  ///< how long it goes on after the last read
};

/// Core Audio calls the property getters, and a slow one holds up every other
/// call to the device. Making a text needs streamsMutex_, which is held while
/// streams start and stop. So one thread makes the texts, and a getter only
/// copies the last one.
///
/// The thread sleeps until someone reads the status, the list or the
/// descriptions, or what is in the list or the descriptions may have changed.
/// After a read it makes the three texts again every Times::refresh until
/// Times::keepOn after the last read. It runs the requests from "aesq" too, one
/// at a time.
///
/// mutex_ is held only to copy or swap a text or to set a flag, and nothing
/// else is locked meanwhile. So any thread but an audio thread may call in
/// here, with any lock held.
class ControlChannel {
public:
    /// All run on the control thread with no lock held, and all but listChanged
    /// also in start(). They may wait for locks. They must not take one
    /// that an audio thread takes: this thread has a low priority.
    struct Sources {
        std::function<DriverStatus()> status;
        std::function<std::vector<ListedStream>()> streams;
        std::function<void()> listChanged;  ///< streamsText() has another list than before
        std::function<StreamDescriptions()> descriptions{[] { return StreamDescriptions{}; }};
    };

    struct Commands {
        std::string key;                 ///< that requests must have, and none runs without one
        std::vector<std::string> names;  ///< for "aesi"
        /// Runs a request, given its JSON and the revision of the list as it is
        /// now, on the control thread with no lock held. It may take long and
        /// wait for locks, as Sources may.
        std::function<CommandResult(const std::string& json, uint64_t revision)> run;
        std::function<void()> resultsChanged;  ///< from the control thread and from request()
    };

    ControlChannel(std::string loadID, Sources sources, ControlChannelTimes times = ControlChannelTimes{})
        : sources_(std::move(sources)), times_(times), loadID_(std::move(loadID)), infoText_(makeInfoText({})) {}
    ~ControlChannel() { stop(); }
    ControlChannel(const ControlChannel&) = delete;
    ControlChannel& operator=(const ControlChannel&) = delete;

    /// Lets requests in. Without this call all are refused. Before start(),
    /// and before anything reads or writes here.
    void takeRequests(Commands commands) {
        infoText_ = makeInfoText(commands.names);
        requests_.setKey(commands.key);
        commands.key.clear();
        commands_ = std::move(commands);
    }

    /// Makes the first texts before it returns, then starts the thread.
    void start() {
        if (thread_.joinable()) return;
        if (!refresh(false)) listMayHaveChanged();  // the thread tries again
        thread_ = std::thread([this] { run(); });
    }

    /// Waits for a text that is being made. After that the texts stay as they
    /// are and can still be read. A request that runs is finished, and those
    /// that wait are refused. Hold no lock that the sources or a request take.
    void stop() {
        requests_.close();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        if (thread_.joinable()) thread_.join();
    }

    /// "aesi". It never changes after start(), so reading it doesn't wake the thread.
    const std::string& infoText() const { return infoText_; }
    /// "aess". Before start() it has the time 0 and no streams.
    std::string statusText() { return read(statusText_); }
    /// "aesl". Before start() it has the revision 0 and no streams.
    std::string streamsText() { return read(streamsText_); }
    /// "aesd". Before start() it has no descriptions.
    std::string descriptionsText() { return read(descriptionsText_); }

    /// "aesq": the last results.
    std::string resultsText() const { return requests_.resultsText(); }

    /// A write to "aesq". It returns at once: the thread runs the request.
    RequestQueue::Answer request(std::string_view text) {
        const RequestQueue::Answer answer = requests_.submit(text);
        if (answer == RequestQueue::Answer::Queued) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                requestDue_ = true;
            }
            wake_.notify_one();
        } else if (answer == RequestQueue::Answer::Answered && commands_.resultsChanged) {
            commands_.resultsChanged();
        }
        return answer;
    }

    /// Call after a change to what Sources::streams or Sources::descriptions gives.
    void listMayHaveChanged() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            listDue_ = true;
        }
        wake_.notify_one();
    }

    /// The thread waits, without a time limit, for a read or a change. For tests.
    bool sleeping() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return sleeping_ && !listDue_ && !requestDue_ && !hasReaders();
    }

private:
    using Clock = std::chrono::steady_clock;

    std::string makeInfoText(std::vector<std::string> commands) const {
        DriverInfo info;
        info.commands = std::move(commands);
        info.loadID = loadID_;
        return toText(info);
    }

    std::string read(const std::string& text) {
        std::unique_lock<std::mutex> lock(mutex_);
        lastRead_ = Clock::now();
        std::string copy = text;
        const bool wake = sleeping_;
        lock.unlock();
        if (wake) wake_.notify_one();
        return copy;
    }

    /// With mutex_ held.
    bool hasReaders() const { return lastRead_ && Clock::now() - *lastRead_ < times_.keepOn; }

    void run() {
#ifdef __APPLE__
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
        Clock::time_point refreshAt = Clock::now() + times_.refresh;  // start() has just made the texts
        const auto urgent = [this] { return stopping_ || listDue_ || requestDue_; };
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            if (hasReaders()) {
                wake_.wait_until(lock, refreshAt, urgent);
            } else {
                sleeping_ = true;
                wake_.wait(lock, [&] { return urgent() || hasReaders(); });
                sleeping_ = false;
            }
            if (stopping_) return;
            if (requestDue_) {
                requestDue_ = false;
                lock.unlock();
                runRequests();
                lock.lock();
                continue;
            }
            if (!listDue_ && !(hasReaders() && Clock::now() >= refreshAt)) continue;

            listDue_ = false;  // before the list is read, so a change meanwhile gets another pass
            lock.unlock();
            const bool made = refresh(true);
            lock.lock();
            refreshAt = Clock::now() + times_.refresh;
            if (!made) {
                wake_.wait_for(lock, kThreadFaultBackoff, [this] { return stopping_; });
                listDue_ = true;
            }
        }
    }

    void runRequests() {
        while (const auto request = requests_.next()) {
            CommandResult result = CommandResult::refused("The driver failed, and may have done only a part of this");
            // The list may have changed since the last text, and the request goes by its revision
            if (refresh(true)) {
                runGuarded("Control channel request", [&] { result = commands_.run(request->json, revision_); });
            } else {
                runGuarded("Control channel request", [&] {
                    result = CommandResult::refused("The driver can't read its streams now. Try again");
                });
            }
            // First the texts, so that who sees the result finds its changes in them
            if (!refresh(true)) listMayHaveChanged();
            runGuarded("Control channel request", [&] { requests_.finish(request->id, result); });
            runGuarded("Control channel request", [&] { commands_.resultsChanged(); });
        }
    }

    /// Makes the three texts, and reports another list if `report` is set.
    /// @return false if that threw. The old texts stay then.
    bool refresh(bool report) {
        return runGuarded("Control channel", [&] {
            std::string status = toText(sources_.status());
            std::string descriptions = toText(sources_.descriptions());
            StreamList list{revision_, sources_.streams()};
            std::string streams = toText(list);
            // Only this thread writes the texts, so it may read them without the lock
            const bool changed = streams != streamsText_;
            if (changed) {
                ++list.revision;
                streams = toText(list);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                statusText_.swap(status);
                descriptionsText_.swap(descriptions);
                if (changed) streamsText_.swap(streams);
            }
            if (!changed) return;
            revision_ = list.revision;
            if (report) sources_.listChanged();
        });
    }

    const Sources sources_;
    const ControlChannelTimes times_;
    const std::string loadID_;
    std::string infoText_;
    Commands commands_;
    RequestQueue requests_;  // has its own lock, never taken together with mutex_
    uint64_t revision_{0};  // of streamsText_. start()'s, then the thread's own

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::string statusText_{toText(DriverStatus{})};
    std::string streamsText_{toText(StreamList{})};
    std::string descriptionsText_{toText(StreamDescriptions{})};
    std::optional<Clock::time_point> lastRead_;
    bool listDue_{false};
    bool requestDue_{false};
    bool sleeping_{false};
    bool stopping_{false};
    std::thread thread_;
};

} // namespace AES67::Control
