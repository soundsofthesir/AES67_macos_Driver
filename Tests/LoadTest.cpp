//
// LoadTest.cpp
// AES67 macOS Driver
// Load test (#289): N send and N receive streams of 8 channels in one
// process, with a simulated Core Audio IO cycle on a real-time thread
// through AES67IOHandler, as the device runs them. Receive stream i plays
// send stream i. Prints the measurements and can write them as JSON.
//
// It measures and reports. It fails only on a hard error: a stream that does
// not start, a receive stream that gets no packets, or a group of stream
// threads that does not set its priority within 5 s.
//
// Usage: LoadTest [--streams N] [--seconds S] [--buffer FRAMES] [--warmup S]
//                 [--json PATH] [--interface NAME] [--ttl N]
//                 [--stream-priority time-constraint|precedence|send-precedence|receive-precedence]
//                 [--computation-us US] [--packet-us 125|250|1000]
//

#include "RxTestSupport.h"
#include "TestPorts.h"
#include "../Driver/AES67IOHandler.h"
#include "../Driver/AudioThreadPriority.h"
#include "../Driver/SDPParser.h"
#include "../NetworkEngine/RTP/RTPReceiver.h"
#include "../NetworkEngine/RTP/RTPTransmitter.h"
#include "../NetworkEngine/RTP/TxContext.h"
#include "../NetworkEngine/RTSafeStreamInterface.h"
#include "../Shared/Types.h"
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/route.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;

#ifndef AES67_LOAD_TEST_HOOK
#error "LoadTest needs RTPTransmitter's and RTPReceiver's test hooks (AES67_LOAD_TEST_HOOK)"
#endif

namespace {

constexpr uint16_t kStreamChannels = 8;
constexpr uint32_t kDeviceChannels = 128;
constexpr int kMaxStreams = static_cast<int>(kDeviceChannels / kStreamChannels);
constexpr int kFirstPort = 16000;  // this binary's row in Tests/TestPorts.h; stream i uses kFirstPort + 2i
constexpr double kSampleRate = 48000.0;

struct Options {
    int streams{16};
    double seconds{30.0};
    uint32_t bufferFrames{256};
    double warmupSeconds{5.0};
    std::string jsonPath;
    std::string interfaceName;
    int ttl{0};  // host-only unless asked
    // Which stream threads get the high-precedence fallback in place of
    // time-constraint: none, all, the send threads only or the receive
    // threads only (#300, #309)
    std::string streamPriority{"time-constraint"};
    long computationUs{0};  // time-constraint computation of the stream threads; 0: half the period (#309)
    long packetUs{1000};    // packet time of every stream; the stream threads wake once a packet (#540)

    uint32_t framesPerPacket() const { return static_cast<uint32_t>(kSampleRate * packetUs / 1e6); }
    bool sendPrecedence() const { return streamPriority == "precedence" || streamPriority == "send-precedence"; }
    bool receivePrecedence() const {
        return streamPriority == "precedence" || streamPriority == "receive-precedence";
    }
};

// A whole number from low to high, with nothing after it
bool parseInteger(const char* text, long low, long high, long& out) {
    errno = 0;
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno != 0 || value < low || value > high) return false;
    out = value;
    return true;
}

// A finite number: not empty, NaN or infinity
bool parseNumber(const char* text, double& out) {
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(text, &end);
    if (end == text || *end != '\0' || errno != 0 || !std::isfinite(value)) return false;
    out = value;
    return true;
}

bool parseOptions(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (i + 1 >= argc) {
            std::cerr << "missing value for " << arg << "\n";
            return false;
        }
        const char* value = argv[++i];
        long whole = 0;
        bool ok = true;
        if (arg == "--streams") {
            ok = parseInteger(value, 1, kMaxStreams, whole);
            options.streams = static_cast<int>(whole);
        } else if (arg == "--seconds") {
            ok = parseNumber(value, options.seconds) && options.seconds > 0.0;
        } else if (arg == "--buffer") {
            ok = parseInteger(value, 16, 4096, whole);
            options.bufferFrames = static_cast<uint32_t>(whole);
        } else if (arg == "--warmup") {
            ok = parseNumber(value, options.warmupSeconds) && options.warmupSeconds >= 0.0;
        } else if (arg == "--json") {
            options.jsonPath = value;
        } else if (arg == "--interface") {
            options.interfaceName = value;
        } else if (arg == "--stream-priority") {
            options.streamPriority = value;
            ok = options.streamPriority == "time-constraint" || options.streamPriority == "precedence" ||
                 options.streamPriority == "send-precedence" || options.streamPriority == "receive-precedence";
        } else if (arg == "--computation-us") {
            // Below the stream threads' period
            ok = parseInteger(value, 50, 999, whole);
            options.computationUs = whole;
        } else if (arg == "--packet-us") {
            // AES67's packet times that are a whole number of microseconds
            ok = parseInteger(value, 125, 1000, whole) && (whole == 125 || whole == 250 || whole == 1000);
            options.packetUs = whole;
        } else if (arg == "--ttl") {
            ok = parseInteger(value, 0, 255, whole);
            options.ttl = static_cast<int>(whole);
        } else {
            std::cerr << "unknown option " << arg << "\n";
            return false;
        }
        if (!ok) {
            std::cerr << "bad value for " << arg << ": '" << value
                      << "' (--streams 1 to " << kMaxStreams
                      << ", --buffer 16 to 4096, --seconds above 0, --warmup at least 0, --ttl 0 to 255,\n"
                      << "  --stream-priority time-constraint, precedence, send-precedence or receive-precedence,\n"
                      << "  --computation-us 50 to 999, --packet-us 125, 250 or 1000)\n";
            return false;
        }
    }
    if (options.computationUs >= options.packetUs) {
        std::cerr << "--computation-us must be below the packet time, " << options.packetUs << " us\n";
        return false;
    }
    if (options.computationUs > 0 && options.streamPriority == "precedence") {
        std::cerr << "--computation-us does nothing with --stream-priority precedence: no stream thread is "
                     "time-constraint\n";
        return false;
    }
    return true;
}

SDPSession streamSdp(int index, uint16_t port, const Options& options) {
    SDPSession sdp;
    sdp.sessionName = "Load " + std::to_string(index + 1);
    sdp.connectionAddress = "239.69.95." + std::to_string(index + 1);
    sdp.port = port;
    sdp.encoding = "L24";
    sdp.sampleRate = 48000;
    sdp.numChannels = kStreamChannels;
    sdp.payloadType = RTP::PT_AES67_L24;
    sdp.ptime = static_cast<double>(options.packetUs) / 1000.0;
    sdp.framecount = options.framesPerPacket();
    sdp.originAddress = "127.0.0.1";
    sdp.ptpDomain = 0;
    sdp.ttl = static_cast<uint8_t>(options.ttl);
    return sdp;
}

ChannelMapping streamMapping(const std::string& name, int index) {
    ChannelMapping mapping;
    mapping.streamID = StreamID::generate();
    mapping.streamName = name;
    mapping.streamChannelCount = kStreamChannels;
    mapping.deviceChannelStart = static_cast<size_t>(index) * kStreamChannels;
    mapping.deviceChannelCount = kStreamChannels;
    return mapping;
}

// A latency histogram, filled on one thread and read after it stops: 1 us
// buckets to 100 ms, as the wake lateness had from #299, then 1 ms buckets
// to 2 s, since packets at 16 streams arrived up to 472 ms late (#300). The
// last bucket holds everything from 2 s.
class Histogram {
public:
    static constexpr uint64_t kFineUs = 100000;
    static constexpr uint64_t kCoarseUs = 1000;
    static constexpr uint64_t kTopUs = 2000000;
    static constexpr size_t kBuckets = kFineUs + (kTopUs - kFineUs) / kCoarseUs + 1;

    void record(uint64_t us) {
        ++buckets_[bucketOf(us)];
        maxUs_ = std::max(maxUs_, us);
    }

    static size_t bucketOf(uint64_t us) {
        if (us < kFineUs) return static_cast<size_t>(us);
        return static_cast<size_t>(kFineUs + (std::min(us, kTopUs) - kFineUs) / kCoarseUs);
    }
    // The smallest value a bucket holds
    static uint64_t lowestUs(size_t bucket) {
        return bucket < kFineUs ? bucket : kFineUs + (bucket - kFineUs) * kCoarseUs;
    }

    const std::vector<uint32_t>& buckets() const { return buckets_; }
    uint64_t maxUs() const { return maxUs_; }

private:
    std::vector<uint32_t> buckets_ = std::vector<uint32_t>(kBuckets, 0);
    uint64_t maxUs_{0};
};

struct Spread {
    uint64_t p99Us{0};
    uint64_t maxUs{0};
    uint64_t count{0};
    uint64_t atLeastLinkOffset{0};  // values of one link offset or more
};

struct ReanchorEvent {
    double seconds{0};          // since measuring started
    int stream{0};              // 1-based
    bool shared{false};         // moved the shared mapping, not only this stream's
    int64_t arrivalLateUs{0};   // the re-anchoring packet's arrival after its due time
};

// Everything the load test measures about one send stream and the receive
// stream that plays it, through RTPTransmitter's and RTPReceiver's test
// hooks (#300). The transmit thread writes the send side, the receive thread
// the receive side; both are read after the threads stop.
struct StreamProbe {
    StreamProbe(int index, const std::atomic<bool>& measuring, const std::atomic<uint64_t>& startHost,
                const NetworkTimeMapping& mapping, const Options& options)
        : index_(index), measuring_(measuring), startHost_(startHost), mapping_(mapping),
          frames_(options.framesPerPacket()), slots_(static_cast<size_t>(kSlotsUs / options.packetUs)) {
        events.reserve(kMaxEvents);
    }

    static constexpr size_t kMaxEvents = 64;
    static constexpr long kSlotsUs = 1024000;  // how far the receive side can look back: 1024 packets of 1 ms

    // Transmit thread
    Histogram wake;     // woke for the packet, after its due time
    Histogram sent;     // sendto() returned, after its due time
    // Receive thread
    Histogram arrival;  // kernel arrival timestamp, after its due time
    Histogram transit;  // kernel arrival timestamp, after sendto() returned
    Histogram handled;  // the receive thread placed it, after its arrival
    uint64_t lateInTransit{0};    // late verdicts for packets that arrived a link offset or more after due
    uint64_t lateByMapping{0};    // late verdicts for packets that arrived in time
    // Early drops of packets that arrived a link offset or more after due: a
    // private re-anchor onto a late run moved this stream's mapping forward,
    // so its later packets land too far ahead of the read point
    uint64_t earlyInTransit{0};
    uint64_t sharedReanchors{0};  // re-anchors that moved the shared mapping
    uint64_t privateReanchors{0}; // re-anchors of this stream alone
    uint64_t unmatched{0};        // received packets the send side has no record of
    uint64_t beforeSendReturned{0};  // judged before their sendto returned
    std::vector<ReanchorEvent> events;

    static void onWake(void* context, uint64_t lateTicks) {
        auto* self = static_cast<StreamProbe*>(context);
        if (self->measuring_.load(std::memory_order_relaxed)) self->wake.record(toUs(lateTicks));
    }

    // Before sendto: the receiver can judge a packet before sendto returns
    static void onSending(void* context, uint32_t timestamp, uint64_t dueHost) {
        auto* self = static_cast<StreamProbe*>(context);
        // A seqlock: the key is cleared while the slot is rewritten
        Slot& slot = self->slots_[self->slotOf(timestamp)];
        slot.key.store(0, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        slot.dueHost.store(dueHost, std::memory_order_relaxed);
        slot.sentHost.store(0, std::memory_order_relaxed);
        slot.key.store(keyOf(timestamp), std::memory_order_release);
    }

    static void onSent(void* context, uint32_t timestamp, uint64_t sentHost) {
        auto* self = static_cast<StreamProbe*>(context);
        Slot& slot = self->slots_[self->slotOf(timestamp)];
        slot.sentHost.store(sentHost, std::memory_order_release);
        const uint64_t dueHost = slot.dueHost.load(std::memory_order_relaxed);  // this thread wrote it
        if (self->measuring_.load(std::memory_order_relaxed)) self->sent.record(toUs(sentHost - dueHost));
    }

    static void onPlaced(void* context, uint32_t timestamp, uint64_t arrivalHost, RtpPlacement::Verdict verdict,
                         bool reanchored) {
        auto* self = static_cast<StreamProbe*>(context);
        const uint64_t handledHost = hostTimeNow();
        const int64_t sharedOffset = self->mapping_.offset();
        const bool sharedMoved = sharedOffset != self->lastSharedOffset_;
        self->lastSharedOffset_ = sharedOffset;
        if (!self->measuring_.load(std::memory_order_relaxed)) return;

        self->handled.record(toUs(handledHost > arrivalHost ? handledHost - arrivalHost : 0));
        const Slot& slot = self->slots_[self->slotOf(timestamp)];
        const bool keyBefore = slot.key.load(std::memory_order_acquire) == keyOf(timestamp);
        const uint64_t dueHost = slot.dueHost.load(std::memory_order_relaxed);
        const uint64_t sentHost = slot.sentHost.load(std::memory_order_acquire);
        // The transmit thread may have rewritten the slot meanwhile: the key must still match
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!keyBefore || slot.key.load(std::memory_order_relaxed) != keyOf(timestamp)) {
            ++self->unmatched;
            return;
        }
        const int64_t arrivalLateUs = signedUs(arrivalHost, dueHost);
        self->arrival.record(static_cast<uint64_t>(std::max<int64_t>(arrivalLateUs, 0)));
        if (sentHost == 0) {
            ++self->beforeSendReturned;  // judged before sendto returned: no transit time
        } else {
            self->transit.record(static_cast<uint64_t>(std::max<int64_t>(signedUs(arrivalHost, sentHost), 0)));
        }
        const bool arrivedLate = arrivalLateUs >= self->linkOffsetUs;
        if (verdict == RtpPlacement::Verdict::Late) ++(arrivedLate ? self->lateInTransit : self->lateByMapping);
        if (verdict == RtpPlacement::Verdict::Early && arrivedLate) ++self->earlyInTransit;
        if (reanchored) {
            ++(sharedMoved ? self->sharedReanchors : self->privateReanchors);
            if (self->events.size() < kMaxEvents) {
                const double seconds =
                    static_cast<double>(signedUs(arrivalHost, self->startHost_.load(std::memory_order_relaxed))) / 1e6;
                self->events.push_back({seconds, self->index_ + 1, sharedMoved, arrivalLateUs});
            }
        }
    }

    int64_t linkOffsetUs{8000};

private:
    struct Slot {
        std::atomic<uint64_t> key{0};  // keyOf(timestamp) once written
        std::atomic<uint64_t> dueHost{0};
        std::atomic<uint64_t> sentHost{0};
    };

    static uint64_t toUs(uint64_t ticks) { return HostTimebase::current().ticksToNanos(ticks) / 1000; }
    static int64_t signedUs(uint64_t later, uint64_t earlier) {
        return later >= earlier ? static_cast<int64_t>(toUs(later - earlier))
                                : -static_cast<int64_t>(toUs(earlier - later));
    }
    // Consecutive packets step by a packet's frames, so each gets its own slot
    size_t slotOf(uint32_t timestamp) const { return (timestamp / frames_) % slots_.size(); }
    static uint64_t keyOf(uint32_t timestamp) { return (uint64_t{1} << 32) | timestamp; }

    const int index_;
    const std::atomic<bool>& measuring_;
    const std::atomic<uint64_t>& startHost_;
    const NetworkTimeMapping& mapping_;
    int64_t lastSharedOffset_{NetworkTimeMapping::kUnset};
    const uint32_t frames_;  // in a packet
    std::vector<Slot> slots_;
};

// The streams' histograms merged
template <typename Get>
Spread spreadOf(const std::vector<std::unique_ptr<StreamProbe>>& probes, Get get, uint64_t linkOffsetUs) {
    std::vector<uint64_t> merged(Histogram::kBuckets, 0);
    Spread spread;
    for (const auto& probe : probes) {
        const Histogram& one = get(*probe);
        for (size_t b = 0; b < merged.size(); ++b) merged[b] += one.buckets()[b];
        spread.maxUs = std::max(spread.maxUs, one.maxUs());
    }
    for (size_t b = 0; b < merged.size(); ++b) {
        spread.count += merged[b];
        if (b >= Histogram::bucketOf(linkOffsetUs)) spread.atLeastLinkOffset += merged[b];
    }
    if (spread.count == 0) return spread;
    const uint64_t rank = (spread.count * 99 + 99) / 100;  // ceiling
    uint64_t seen = 0;
    for (size_t b = 0; b < merged.size(); ++b) {
        seen += merged[b];
        if (seen >= rank) {
            spread.p99Us = Histogram::lowestUs(b);  // Histogram::kTopUs: at least that
            break;
        }
    }
    return spread;
}

// Plays Core Audio's IO cycle: every buffer, read the input of every receive
// stream and write one buffer of output ahead for every send stream, through
// AES67IOHandler, on a real-time thread.
class IoCycle {
public:
    IoCycle(AES67IOHandler& handler, const MediaClock& clock, uint32_t bufferFrames)
        : handler_(handler), clock_(clock), frames_(bufferFrames) {}

    void start() {
        thread_ = std::thread([this] { run(); });
    }

    void stop() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }

    bool gotTimeConstraint() const { return timeConstraint_.load(); }
    bool configured() const { return configured_.load(); }
    uint64_t cycles() const { return cycles_.load(); }
    uint64_t lateCycles() const { return lateCycles_.load(); }
    mach_port_t machThread() const { return machThread_.load(); }

private:
    void run() {
        machThread_ = pthread_mach_thread_np(pthread_self());
        const size_t samples = static_cast<size_t>(frames_) * kDeviceChannels;
        std::vector<float> input(samples, 0.0f);
        std::vector<float> output(samples);
        // Every device channel carries its own level, so a stream is never silent
        for (size_t f = 0; f < frames_; ++f) {
            for (size_t c = 0; c < kDeviceChannels; ++c) {
                output[f * kDeviceChannels + c] = 0.001f * static_cast<float>(c + 1);
            }
        }
        const auto bytes = static_cast<UInt32>(samples * sizeof(float));
        // Real-time only once the buffers exist, as on Core Audio's IO thread
        const auto period = std::chrono::nanoseconds(static_cast<int64_t>(frames_ * 1e9 / kSampleRate));
        timeConstraint_ = AudioThreadPriority::configureForRealTime(period);
        configured_ = true;
        const int64_t frames = frames_;

        MediaClock::Snapshot clock = clock_.snapshot();
        int64_t cycleStart = (clock.sampleAt(hostTimeNow()) - clock.origin) / frames * frames;
        while (running_) {
            clock = clock_.snapshot();
            mach_wait_until(clock.hostAt(clock.origin + cycleStart + frames));
            const int64_t now = clock.sampleAt(hostTimeNow()) - clock.origin;
            if (now >= cycleStart + 2 * frames) {
                // A buffer or more behind: carry on from the cycle in progress
                lateCycles_.fetch_add(1, std::memory_order_relaxed);
                cycleStart = now / frames * frames - frames;
            }
            handler_.OnReadClientInput({}, {}, 0.0, static_cast<Float64>(cycleStart), input.data(), bytes);
            handler_.OnWriteMixedOutput({}, 0.0, static_cast<Float64>(cycleStart + 2 * frames), output.data(), bytes);
            cycles_.fetch_add(1, std::memory_order_relaxed);
            cycleStart += frames;
        }
    }

    AES67IOHandler& handler_;
    const MediaClock& clock_;
    const uint32_t frames_;
    std::thread thread_;
    std::atomic<bool> running_{true};
    std::atomic<bool> timeConstraint_{false};
    std::atomic<bool> configured_{false};
    std::atomic<uint64_t> cycles_{0};
    std::atomic<uint64_t> lateCycles_{0};
    std::atomic<mach_port_t> machThread_{MACH_PORT_NULL};
};

// Threads of this process that run under the time-constraint policy,
// leaving out `except`
int countTimeConstraintThreads(mach_port_t except) {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return -1;
    int found = 0;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        thread_time_constraint_policy_data_t policy{};
        mach_msg_type_number_t policyCount = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
        boolean_t isDefault = FALSE;  // in: ask for the thread's own policy; out: TRUE if it has none
        if (threads[i] != except &&
            thread_policy_get(threads[i], THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                              &policyCount, &isDefault) == KERN_SUCCESS &&
            !isDefault) {
            ++found;
        }
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_act_t));
    return found;
}

// "N datagrams dropped due to full socket buffers" from netstat -s -p udp,
// or -1 if netstat could not be read
long long kernelUdpDrops() {
    FILE* pipe = popen("/usr/sbin/netstat -s -p udp 2>/dev/null", "r");
    if (pipe == nullptr) return -1;
    long long drops = -1;
    char line[512];
    while (std::fgets(line, sizeof(line), pipe) != nullptr) {
        if (std::strstr(line, "dropped due to full socket buffers") != nullptr) {
            drops = std::strtoll(line, nullptr, 10);
        }
    }
    pclose(pipe);
    return drops;
}

// Packets the kernel dropped from the loopback interface's input queue,
// before UDP saw them, since boot. When that queue passes
// net.link.generic.system.rcvq_burst_limit packets, the kernel drops the
// oldest until rcvq_trim_pct percent of the limit is left (#309).
// kernelUdpDrops() does not include them. Multicast that this Mac sends to
// itself comes back through lo0 whatever the interface. Empty if the counter
// could not be read. Needs no root.
std::optional<uint64_t> loopbackQueueDrops() {
    const unsigned int index = if_nametoindex("lo0");
    if (index == 0) return std::nullopt;
    int mib[] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, static_cast<int>(index)};
    size_t size = 0;
    if (sysctl(mib, 6, nullptr, &size, nullptr, 0) != 0) return std::nullopt;
    std::vector<char> buffer(size);
    if (sysctl(mib, 6, buffer.data(), &size, nullptr, 0) != 0) return std::nullopt;
    // Every message starts with its length, version and type
    if_msghdr2 message{};
    for (size_t at = 0; at + offsetof(if_msghdr2, ifm_addrs) <= size; at += message.ifm_msglen) {
        std::memcpy(&message, buffer.data() + at, std::min(sizeof(message), size - at));
        if (message.ifm_msglen == 0) return std::nullopt;
        if (message.ifm_type == RTM_IFINFO2 && message.ifm_index == index && at + sizeof(message) <= size) {
            const uint64_t drops = message.ifm_data.ifi_iqdrops;  // copied: the struct is packed to 4 bytes
            return drops;
        }
    }
    return std::nullopt;
}

std::optional<int> sysctlInt(const char* name) {
    int value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname(name, &value, &size, nullptr, 0) != 0 || size != sizeof(value)) return std::nullopt;
    return value;
}

// A value for the printout or, with "null" as the text for a missing one, for the JSON
template <typename T>
std::string textOr(const std::optional<T>& value, const char* missing) {
    return value ? std::to_string(*value) : missing;
}

double unixSeconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

double cpuSeconds() {
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    const auto seconds = [](const timeval& t) { return static_cast<double>(t.tv_sec) + t.tv_usec / 1e6; };
    return seconds(usage.ru_utime) + seconds(usage.ru_stime);
}

struct TxCounts {
    uint64_t sent{0};
    uint64_t skipped{0};
    uint64_t restarts{0};
};

struct RxCounts {
    uint64_t received{0};
    uint64_t lost{0};
    uint64_t late{0};
    uint64_t missedPlayout{0};
    uint64_t malformed{0};
    uint64_t earlyDrops{0};
    uint64_t foreignDrops{0};
    uint64_t reanchors{0};
    uint64_t timestampResyncs{0};
    uint64_t fewestReceived{0};  // by any one receive stream
};

TxCounts txCounts(const std::vector<std::unique_ptr<RTPTransmitter>>& transmitters) {
    TxCounts counts;
    for (const auto& tx : transmitters) {
        const auto stats = tx->getTransmitStatistics();
        counts.sent += stats.packetsSent;
        counts.skipped += stats.packetsSkipped;
        counts.restarts += stats.timelineRestarts;
    }
    return counts;
}

std::vector<RxCounts> rxCountsEach(const std::vector<std::unique_ptr<RTPReceiver>>& receivers) {
    std::vector<RxCounts> each;
    for (const auto& rx : receivers) {
        const auto stats = rx->getStatistics();
        const auto placement = rx->getPlacementStatistics();
        RxCounts counts;
        counts.received = stats.packetsReceived;
        counts.lost = stats.packetsLost;
        counts.malformed = stats.malformedPackets;
        counts.late = placement.lateDrops;
        counts.missedPlayout = placement.missedPlayout;
        counts.earlyDrops = placement.earlyDrops;
        counts.foreignDrops = placement.foreignDrops;
        counts.reanchors = placement.reanchors;
        counts.timestampResyncs = placement.timestampResyncs;
        each.push_back(counts);
    }
    return each;
}

// Totals of what changed between two readings, and the fewest any one
// stream received. The lost count goes down when a late packet fills a gap,
// so it is summed signed and the total kept at zero or above.
RxCounts rxDelta(const std::vector<RxCounts>& before, const std::vector<RxCounts>& after) {
    const auto grew = [](uint64_t from, uint64_t to) { return to > from ? to - from : 0; };
    RxCounts total;
    total.fewestReceived = UINT64_MAX;
    int64_t lost = 0;
    for (size_t i = 0; i < after.size(); ++i) {
        const uint64_t received = grew(before[i].received, after[i].received);
        total.received += received;
        lost += static_cast<int64_t>(after[i].lost) - static_cast<int64_t>(before[i].lost);
        total.late += grew(before[i].late, after[i].late);
        total.missedPlayout += grew(before[i].missedPlayout, after[i].missedPlayout);
        total.malformed += grew(before[i].malformed, after[i].malformed);
        total.earlyDrops += grew(before[i].earlyDrops, after[i].earlyDrops);
        total.foreignDrops += grew(before[i].foreignDrops, after[i].foreignDrops);
        total.reanchors += grew(before[i].reanchors, after[i].reanchors);
        total.timestampResyncs += grew(before[i].timestampResyncs, after[i].timestampResyncs);
        total.fewestReceived = std::min(total.fewestReceived, received);
    }
    total.lost = static_cast<uint64_t>(std::max<int64_t>(lost, 0));
    return total;
}

struct Result {
    Options options;
    double wallSeconds{0};
    double cpuPercent{0};
    TxCounts tx;
    RxCounts rx;
    uint64_t ioCycles{0};
    uint64_t ioLateCycles{0};
    uint64_t ioUnderruns{0};
    bool ioTimeConstraint{false};
    std::optional<long long> kernelDrops;
    std::optional<uint64_t> loopbackQueueDrops;
    std::optional<int> rcvqBurstLimit;  // as sysctl reports them
    std::optional<int> rcvqTrimPct;
    double startedUnix{0};  // when measuring started and ended, to find the kernel's log messages
    double endedUnix{0};
    int timeConstraintThreads{-1};
    Spread wake;     // send: woke for a due packet, after its due time
    Spread sent;     // send: sendto() returned, after the packet's due time
    Spread arrival;  // receive: kernel arrival timestamp, after the packet's due time
    Spread transit;  // receive: kernel arrival timestamp, after sendto() returned
    Spread handled;  // receive: placed by the receive thread, after its arrival
    uint64_t lateInTransit{0};
    uint64_t lateByMapping{0};
    uint64_t earlyInTransit{0};
    uint64_t sharedReanchors{0};
    uint64_t privateReanchors{0};
    uint64_t unmatched{0};
    uint64_t beforeSendReturned{0};
    std::vector<ReanchorEvent> reanchorEvents;  // the first few of each stream, in time order
    std::vector<std::string> errors;
};

std::string jsonEscape(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out;
}

std::string toJson(const Result& r) {
    std::ostringstream out;
    out << "{\n"
        << "  \"streams\": " << r.options.streams << ",\n"
        << "  \"seconds\": " << r.wallSeconds << ",\n"
        << "  \"packetUs\": " << r.options.packetUs << ",\n"
        << "  \"bufferFrames\": " << r.options.bufferFrames << ",\n"
        << "  \"cpuPercent\": " << r.cpuPercent << ",\n"
        << "  \"txSent\": " << r.tx.sent << ",\n"
        << "  \"txSkipped\": " << r.tx.skipped << ",\n"
        << "  \"txTimelineRestarts\": " << r.tx.restarts << ",\n"
        << "  \"rxReceived\": " << r.rx.received << ",\n"
        << "  \"rxFewestReceivedByOneStream\": " << r.rx.fewestReceived << ",\n"
        << "  \"rxLost\": " << r.rx.lost << ",\n"
        << "  \"rxLate\": " << r.rx.late << ",\n"
        << "  \"rxMissedPlayout\": " << r.rx.missedPlayout << ",\n"
        << "  \"rxMalformed\": " << r.rx.malformed << ",\n"
        << "  \"rxEarlyDrops\": " << r.rx.earlyDrops << ",\n"
        << "  \"rxForeignDrops\": " << r.rx.foreignDrops << ",\n"
        << "  \"rxReanchors\": " << r.rx.reanchors << ",\n"
        << "  \"rxTimestampResyncs\": " << r.rx.timestampResyncs << ",\n"
        << "  \"ioCycles\": " << r.ioCycles << ",\n"
        << "  \"ioLateCycles\": " << r.ioLateCycles << ",\n"
        << "  \"ioUnderruns\": " << r.ioUnderruns << ",\n"
        << "  \"ioTimeConstraint\": " << (r.ioTimeConstraint ? "true" : "false") << ",\n"
        << "  \"kernelDrops\": " << textOr(r.kernelDrops, "null") << ",\n"
        << "  \"loopbackQueueDrops\": " << textOr(r.loopbackQueueDrops, "null") << ",\n"
        << "  \"rcvqBurstLimit\": " << textOr(r.rcvqBurstLimit, "null") << ",\n"
        << "  \"rcvqTrimPct\": " << textOr(r.rcvqTrimPct, "null") << ",\n"
        << "  \"startedUnix\": " << std::fixed << r.startedUnix << ",\n"
        << "  \"endedUnix\": " << r.endedUnix << std::defaultfloat << ",\n"
        << "  \"timeConstraintStreamThreads\": " << r.timeConstraintThreads << ",\n"
        << "  \"streamThreads\": " << 2 * r.options.streams << ",\n"
        << "  \"streamPriority\": \"" << r.options.streamPriority << "\",\n"
        << "  \"streamComputationUs\": " << r.options.computationUs << ",\n"
        << "  \"txWakeLateP99Us\": " << r.wake.p99Us << ",\n"
        << "  \"txWakeLateMaxUs\": " << r.wake.maxUs << ",\n"
        << "  \"txSentLateP99Us\": " << r.sent.p99Us << ",\n"
        << "  \"txSentLateMaxUs\": " << r.sent.maxUs << ",\n"
        << "  \"txSentLateLinkOffset\": " << r.sent.atLeastLinkOffset << ",\n"
        << "  \"rxArrivalLateP99Us\": " << r.arrival.p99Us << ",\n"
        << "  \"rxArrivalLateMaxUs\": " << r.arrival.maxUs << ",\n"
        << "  \"rxArrivalLateLinkOffset\": " << r.arrival.atLeastLinkOffset << ",\n"
        << "  \"rxTransitP99Us\": " << r.transit.p99Us << ",\n"
        << "  \"rxTransitMaxUs\": " << r.transit.maxUs << ",\n"
        << "  \"rxTransitLinkOffset\": " << r.transit.atLeastLinkOffset << ",\n"
        << "  \"rxHandledLateP99Us\": " << r.handled.p99Us << ",\n"
        << "  \"rxHandledLateMaxUs\": " << r.handled.maxUs << ",\n"
        << "  \"rxJudged\": " << r.arrival.count << ",\n"
        << "  \"rxUnmatched\": " << r.unmatched << ",\n"
        << "  \"rxBeforeSendReturned\": " << r.beforeSendReturned << ",\n"
        << "  \"rxLateInTransit\": " << r.lateInTransit << ",\n"
        << "  \"rxLateByMapping\": " << r.lateByMapping << ",\n"
        << "  \"rxEarlyInTransit\": " << r.earlyInTransit << ",\n"
        << "  \"rxSharedReanchors\": " << r.sharedReanchors << ",\n"
        << "  \"rxPrivateReanchors\": " << r.privateReanchors << ",\n"
        << "  \"rxReanchorEvents\": [";
    for (size_t i = 0; i < r.reanchorEvents.size(); ++i) {
        const ReanchorEvent& e = r.reanchorEvents[i];
        out << (i ? "," : "") << "\n    {\"seconds\": " << e.seconds << ", \"stream\": " << e.stream
            << ", \"shared\": " << (e.shared ? "true" : "false") << ", \"arrivalLateUs\": " << e.arrivalLateUs
            << "}";
    }
    out << "\n  ],\n"
        << "  \"errors\": [";
    for (size_t i = 0; i < r.errors.size(); ++i) {
        out << (i ? ", " : "") << "\"" << jsonEscape(r.errors[i]) << "\"";
    }
    out << "]\n}\n";
    return out.str();
}

void printResult(const Result& r) {
    std::cout << "Load test: " << r.options.streams << " send and " << r.options.streams << " receive streams of "
              << kStreamChannels << " channels, " << r.options.packetUs << " us packets, "
              << r.options.bufferFrames << "-frame IO buffer, " << r.wallSeconds << " s measured\n"
              << "  CPU                 " << r.cpuPercent << " % of one core\n"
              << "  Sent                " << r.tx.sent << " (skipped " << r.tx.skipped << ", timeline restarts "
              << r.tx.restarts << ")\n"
              << "  Received            " << r.rx.received << " (fewest by one stream " << r.rx.fewestReceived
              << ")\n"
              << "  Lost, late, malformed " << r.rx.lost << ", " << r.rx.late << ", " << r.rx.malformed
              << " (missed playout " << r.rx.missedPlayout << ")\n"
              << "  Early, foreign      " << r.rx.earlyDrops << ", " << r.rx.foreignDrops << "\n"
              << "  Re-anchors, resyncs " << r.rx.reanchors << ", " << r.rx.timestampResyncs << "\n"
              << "  IO cycles           " << r.ioCycles << " (late " << r.ioLateCycles << ", underruns "
              << r.ioUnderruns << ", time-constraint " << (r.ioTimeConstraint ? "yes" : "no") << ")\n"
              << "  Kernel UDP drops    " << textOr(r.kernelDrops, "unknown") << "\n"
              << "  Loopback queue drops " << textOr(r.loopbackQueueDrops, "unknown") << " (sysctl rcvq_burst_limit "
              << textOr(r.rcvqBurstLimit, "unknown") << ", rcvq_trim_pct " << textOr(r.rcvqTrimPct, "unknown") << ")\n"
              << "  Stream threads      " << r.options.streamPriority << ", computation "
              << (r.options.computationUs > 0 ? std::to_string(r.options.computationUs) + " us" : "half the period")
              << "\n"
              << "  Time-constraint     " << r.timeConstraintThreads << " of " << 2 * r.options.streams
              << " stream threads\n"
              << "  TX wake lateness    p99 " << r.wake.p99Us << " us, max " << r.wake.maxUs << " us\n"
              << "  TX after sendto     p99 " << r.sent.p99Us << " us, max " << r.sent.maxUs << " us, "
              << r.sent.atLeastLinkOffset << " a link offset or more\n"
              << "  RX arrival lateness p99 " << r.arrival.p99Us << " us, max " << r.arrival.maxUs << " us, "
              << r.arrival.atLeastLinkOffset << " of " << r.arrival.count << " a link offset or more (unmatched "
              << r.unmatched << ", before sendto returned " << r.beforeSendReturned << ")\n"
              << "  Sendto to arrival   p99 " << r.transit.p99Us << " us, max " << r.transit.maxUs << " us, "
              << r.transit.atLeastLinkOffset << " a link offset or more\n"
              << "  RX thread after arrival p99 " << r.handled.p99Us << " us, max " << r.handled.maxUs << " us\n"
              << "  Late in transit, by mapping " << r.lateInTransit << ", " << r.lateByMapping
              << " (early drops that arrived late " << r.earlyInTransit << ")\n"
              << "  Re-anchors shared, private " << r.sharedReanchors << ", " << r.privateReanchors << "\n";
    // The first few; the JSON has up to 64 a stream
    for (size_t i = 0; i < std::min<size_t>(r.reanchorEvents.size(), 20); ++i) {
        const ReanchorEvent& e = r.reanchorEvents[i];
        std::cout << "    re-anchor at " << e.seconds << " s, stream " << e.stream << (e.shared ? ", shared" : ", private")
                  << ", arrived " << e.arrivalLateUs << " us after due\n";
    }
    for (const auto& error : r.errors) std::cout << "ERROR: " << error << "\n";
}

Result run(const Options& options) {
    Result result;
    result.options = options;

    TestSupport::RxHarness harness;
    TxRouting txRouting;
    std::atomic<uint64_t> inputUnderruns{0};
    RTSafeStreamInterface rtInterface(harness.routing, harness.clock, harness.linkOffsetFrames, txRouting,
                                      inputUnderruns);
    AES67IOHandler handler(rtInterface);

    std::vector<std::unique_ptr<RTPTransmitter>> transmitters;
    std::vector<std::unique_ptr<RTPReceiver>> receivers;
    std::vector<std::unique_ptr<StreamProbe>> probes;
    std::atomic<bool> measuring{false};
    std::atomic<uint64_t> measureStartHost{0};
    const auto linkOffsetUs = static_cast<int64_t>(harness.linkOffsetFrames.load() * 1000000 / 48000);

    // The IO thread first, so it gets time-constraint whatever the stream threads get
    IoCycle io(handler, harness.clock, options.bufferFrames);
    io.start();
    while (!io.configured()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    AudioThreadPriority::computationNsForTesting = options.computationUs * 1000;

    // Every receive stream, then every send stream, so each group's threads
    // can get their own policy (#309)
    const auto waitForThreads = [&result](int threads, const char* group) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (AudioThreadPriority::configuredForTesting.load() < threads) {
            if (std::chrono::steady_clock::now() > deadline) {
                result.errors.push_back(std::string(group) + " threads did not set their priority");
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    int expectedThreads = AudioThreadPriority::configuredForTesting.load();
    AudioThreadPriority::timeConstraintDisabledForTesting = options.receivePrecedence();
    for (int i = 0; i < options.streams; ++i) {
        const uint16_t port =
            TestSupport::rowPort(TestSupport::kLoadTestRtpRow, kFirstPort + 2 * i);
        const SDPSession sdp = streamSdp(i, port, options);

        auto probe = std::make_unique<StreamProbe>(i, measuring, measureStartHost, harness.networkTime, options);
        probe->linkOffsetUs = linkOffsetUs;
        auto rx = std::make_unique<RTPReceiver>(sdp, streamMapping(sdp.sessionName + " RX", i), harness.context(),
                                                options.interfaceName);
        rx->placementObserverForTesting = &StreamProbe::onPlaced;
        rx->placementContextForTesting = probe.get();
        if (rx->start()) {
            ++expectedThreads;
        } else {
            result.errors.push_back("receive stream " + std::to_string(i + 1) + " did not start");
        }
        receivers.push_back(std::move(rx));
        probes.push_back(std::move(probe));
    }
    waitForThreads(expectedThreads, "receive");

    AudioThreadPriority::timeConstraintDisabledForTesting = options.sendPrecedence();
    for (int i = 0; i < options.streams; ++i) {
        const uint16_t port =
            TestSupport::rowPort(TestSupport::kLoadTestRtpRow, kFirstPort + 2 * i);
        const SDPSession sdp = streamSdp(i, port, options);
        auto tx = std::make_unique<RTPTransmitter>(sdp, streamMapping(sdp.sessionName + " TX", i),
                                                   TxContext{harness.clock, txRouting}, options.interfaceName);
        tx->sendLatenessObserverForTesting = &StreamProbe::onWake;
        tx->sendingObserverForTesting = &StreamProbe::onSending;
        tx->sentObserverForTesting = &StreamProbe::onSent;
        tx->sendLatenessContextForTesting = probes[static_cast<size_t>(i)].get();
        if (tx->start()) {
            ++expectedThreads;
        } else {
            result.errors.push_back("send stream " + std::to_string(i + 1) + " did not start");
        }
        transmitters.push_back(std::move(tx));
    }
    waitForThreads(expectedThreads, "send");

    std::this_thread::sleep_for(std::chrono::duration<double>(options.warmupSeconds));

    // Measure
    const TxCounts txBefore = txCounts(transmitters);
    const auto rxBefore = rxCountsEach(receivers);
    const auto queueDropsBefore = loopbackQueueDrops();
    result.startedUnix = unixSeconds();
    const uint64_t underrunsBefore = inputUnderruns.load();
    const uint64_t cyclesBefore = io.cycles();
    const uint64_t lateCyclesBefore = io.lateCycles();
    const long long dropsBefore = kernelUdpDrops();
    measureStartHost = hostTimeNow();
    measuring = true;
    const double cpuBefore = cpuSeconds();
    const auto wallBefore = std::chrono::steady_clock::now();

    std::this_thread::sleep_for(std::chrono::duration<double>(options.seconds));

    const auto wallAfter = std::chrono::steady_clock::now();
    const double cpuAfter = cpuSeconds();
    measuring = false;
    const TxCounts txAfter = txCounts(transmitters);
    const auto rxAfter = rxCountsEach(receivers);
    result.ioUnderruns = inputUnderruns.load() - underrunsBefore;
    result.ioCycles = io.cycles() - cyclesBefore;
    result.ioLateCycles = io.lateCycles() - lateCyclesBefore;
    // After the IO counts, so that reading it doesn't add to their time
    const auto queueDropsAfter = loopbackQueueDrops();
    result.endedUnix = unixSeconds();
    const long long dropsAfter = kernelUdpDrops();
    // Counted while every stream thread runs
    result.timeConstraintThreads = countTimeConstraintThreads(io.machThread());
    result.ioTimeConstraint = io.gotTimeConstraint();

    io.stop();
    for (auto& tx : transmitters) tx->stop();
    for (auto& rx : receivers) rx->stop();

    result.wallSeconds = std::chrono::duration<double>(wallAfter - wallBefore).count();
    result.cpuPercent = 100.0 * (cpuAfter - cpuBefore) / result.wallSeconds;
    result.tx = {txAfter.sent - txBefore.sent, txAfter.skipped - txBefore.skipped,
                 txAfter.restarts - txBefore.restarts};
    result.rx = rxDelta(rxBefore, rxAfter);
    if (dropsBefore >= 0 && dropsAfter >= dropsBefore) result.kernelDrops = dropsAfter - dropsBefore;
    if (queueDropsBefore && queueDropsAfter && *queueDropsAfter >= *queueDropsBefore) {
        result.loopbackQueueDrops = *queueDropsAfter - *queueDropsBefore;
    }
    result.rcvqBurstLimit = sysctlInt("net.link.generic.system.rcvq_burst_limit");
    result.rcvqTrimPct = sysctlInt("net.link.generic.system.rcvq_trim_pct");
    const auto offsetUs = static_cast<uint64_t>(linkOffsetUs);
    result.wake = spreadOf(probes, [](const StreamProbe& p) -> const Histogram& { return p.wake; }, offsetUs);
    result.sent = spreadOf(probes, [](const StreamProbe& p) -> const Histogram& { return p.sent; }, offsetUs);
    result.arrival = spreadOf(probes, [](const StreamProbe& p) -> const Histogram& { return p.arrival; }, offsetUs);
    result.transit = spreadOf(probes, [](const StreamProbe& p) -> const Histogram& { return p.transit; }, offsetUs);
    result.handled = spreadOf(probes, [](const StreamProbe& p) -> const Histogram& { return p.handled; }, offsetUs);
    for (const auto& probe : probes) {
        result.lateInTransit += probe->lateInTransit;
        result.lateByMapping += probe->lateByMapping;
        result.earlyInTransit += probe->earlyInTransit;
        result.sharedReanchors += probe->sharedReanchors;
        result.privateReanchors += probe->privateReanchors;
        result.unmatched += probe->unmatched;
        result.beforeSendReturned += probe->beforeSendReturned;
        result.reanchorEvents.insert(result.reanchorEvents.end(), probe->events.begin(), probe->events.end());
    }
    std::sort(result.reanchorEvents.begin(), result.reanchorEvents.end(),
              [](const ReanchorEvent& a, const ReanchorEvent& b) { return a.seconds < b.seconds; });

    for (size_t i = 0; i < rxAfter.size(); ++i) {
        if (rxAfter[i].received == rxBefore[i].received) {
            result.errors.push_back("receive stream " + std::to_string(i + 1) + " got no packets");
        }
    }
    return result;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!parseOptions(argc, argv, options)) {
        std::cerr << "usage: LoadTest [--streams N] [--seconds S] [--buffer FRAMES] [--warmup S] [--json PATH] "
                     "[--interface NAME] [--ttl N]\n"
                     "       [--stream-priority time-constraint|precedence|send-precedence|receive-precedence] "
                     "[--computation-us US] [--packet-us 125|250|1000]\n";
        return 2;
    }

    const Result result = run(options);
    printResult(result);
    if (!options.jsonPath.empty()) {
        std::ofstream file(options.jsonPath);
        file << toJson(result);
        if (!file) {
            std::cerr << "could not write " << options.jsonPath << "\n";
            return 1;
        }
    }
    return result.errors.empty() ? 0 : 1;
}
