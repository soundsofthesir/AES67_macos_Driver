#ifndef AUDIO_THREAD_PRIORITY_H
#define AUDIO_THREAD_PRIORITY_H

#include <pthread.h>
#include <chrono>
#ifdef AES67_LOAD_TEST_HOOK
#include <atomic>
#include <cstdint>
#endif

namespace AES67 {

/**
 * Real-time scheduling for the threads that send and receive audio packets.
 *
 * Only ever changes the calling thread: never the process, which inside
 * coreaudiod is the whole audio server.
 */
class AudioThreadPriority {
public:
    /// How often a thread wakes when its caller gives no period.
    static constexpr std::chrono::nanoseconds kDefaultPeriod = std::chrono::milliseconds(1);

    /**
     * Give the current thread the time-constraint (real-time) policy for a
     * thread that wakes every `period`, using up to half of it. Timeshare
     * threads, even at the highest precedence, wake about 115 us after their
     * deadline (#62); time-constraint threads wake within a few.
     *
     * If the kernel refuses it, the thread falls back to leaving timeshare at
     * the highest precedence.
     * @return true if the time-constraint policy was applied
     */
    static bool configureForRealTime(std::chrono::nanoseconds period = kDefaultPeriod);

    /**
     * Configure a specific thread; see configureForRealTime().
     */
    static bool configureThreadForRealTime(pthread_t thread, std::chrono::nanoseconds period = kDefaultPeriod);

    /**
     * Return the current thread to the standard (timeshare) policy.
     */
    static void restoreNormalPriority();

#ifdef AES67_LOAD_TEST_HOOK
    /// Load test only (Tests/LoadTest.cpp), not compiled into the driver
    /// (#300): while set, threads get the high-precedence fallback instead
    /// of the time-constraint policy, and configureThreadForRealTime()
    /// returns true, since that is what was asked for.
    static inline std::atomic<bool> timeConstraintDisabledForTesting{false};
    /// Load test only (#309): while above 0, the time-constraint computation
    /// in nanoseconds in place of half the period.
    static inline std::atomic<int64_t> computationNsForTesting{0};
    /// Load test only (#309): threads configured so far, so the load test
    /// can wait for one group of threads before it changes the settings
    /// above for the next.
    static inline std::atomic<int> configuredForTesting{0};
#endif
};

} // namespace AES67

#endif // AUDIO_THREAD_PRIORITY_H
