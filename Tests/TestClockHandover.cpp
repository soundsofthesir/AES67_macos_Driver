//
// TestClockHandover.cpp
// AES67 macOS Driver
// The device clock passes between PTP and a received stream (#514). While PTP
// has the clock, the rate the stream's servo wants is refused. When PTP lets
// go, the stream starts from the rate the clock has, so the rate never steps.
// The real RecoveredClockSource and MediaClock run in virtual time, and the
// writer does what AES67Device::ApplyRecoveredRate does. Deterministic.
//

#include "../NetworkEngine/Clock/MediaClock.h"
#include "../NetworkEngine/Clock/RecoveredClockSource.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>

using namespace AES67;

namespace {

int checksPassed = 0;
int checksFailed = 0;

#define CHECK(condition, message)                                              \
    do {                                                                       \
        if (condition) {                                                       \
            ++checksPassed;                                                    \
        } else {                                                               \
            ++checksFailed;                                                    \
            std::cerr << "  FAIL: " << message << " (" << __FILE__ << ":"      \
                      << __LINE__ << ")" << std::endl;                         \
        }                                                                      \
    } while (0)

constexpr double kSampleRate = 48000.0;
constexpr double kPacketSeconds = 0.01;  // ten packets in each of the servo's windows
constexpr double kPtpPpm = 30.0;
constexpr uint32_t kDomain = 7;
constexpr double kNoStepPpm = 0.001;

class Device {
public:
    Device() { clock.reset(now_, 0, ticksAt(0.0)); }

    MediaClock clock;
    RecoveredClockSource source{ClockServo::Config{},
                                [this](uint64_t host, double from, double to) {
                                    return changeRate(clock, host, kSampleRate, from, to, !ptpActive);
                                },
                                HostTimebase::current()};
    bool ptpActive{false};
    double margin{384.0};

    double ppm() const { return (clock.snapshot().samplesPerTick / ticksAt(0.0) - 1.0) * 1e6; }

    void ptpWrites(double ppm) { clock.setRate(now_, ticksAt(ppm)); }
    void ptpTakes(double ppm) {
        ptpWrites(ppm);
        ptpActive = true;
    }
    // PTP writes its rate without the phase correction, then lets go (#508)
    void ptpLetsGo(double ppm) {
        ptpWrites(ppm);
        ptpActive = false;
    }

    // `stream` plays at a constant margin. Returns how far the clock's rate
    // got from the one at the start, in ppm.
    double play(const void* stream, double seconds) {
        return run(stream, seconds, [](double) { return 0.0; });
    }

    // `stream` comes from a sender this far from the Mac's clock: its margin
    // grows while the device clock is slower than the sender
    double playSender(const void* stream, double seconds, double senderPpm) {
        return run(stream, seconds,
                   [senderPpm](double clockPpm) { return kSampleRate * (senderPpm - clockPpm) * 1e-6 * kPacketSeconds; });
    }

private:
    double ticksAt(double ppm) const { return MediaClock::samplesPerTick(kSampleRate, 1.0 + ppm * 1e-6, timebase_); }

    template <typename MarginChange>
    double run(const void* stream, double seconds, MarginChange change) {
        const double start = ppm();
        double worst = 0.0;
        const auto packets = static_cast<int64_t>(std::llround(seconds / kPacketSeconds));
        for (int64_t i = 0; i < packets; ++i) {
            now_ += timebase_.nanosToTicks(static_cast<uint64_t>(kPacketSeconds * 1e9));
            margin += change(ppm());
            source.observe(stream, now_, margin, kDomain);
            worst = std::max(worst, std::fabs(ppm() - start));
        }
        return worst;
    }

    const HostTimebase timebase_{HostTimebase::current()};
    uint64_t now_{timebase_.nanosToTicks(1000000000ULL)};
};

void testAnHourOfConstantError() {
    std::cout << "#514: an hour of constant margin error under PTP, and the rate doesn't step" << std::endl;
    Device device;
    const int stream = 0;
    device.ptpTakes(kPtpPpm);
    device.play(&stream, 1.0);
    device.margin -= 0.48;  // 10 us
    CHECK(device.play(&stream, 3600.0) == 0.0, "PTP's rate is left alone");
    // The last rates PTP sets have a phase correction in them, which it takes
    // out when it lets go. The stream must not bring it back
    device.ptpWrites(kPtpPpm + 100.0);
    device.play(&stream, 1.0);
    device.ptpLetsGo(kPtpPpm);
    const double moved = device.play(&stream, 60.0);
    CHECK(moved < kNoStepPpm, "the rate must not step when PTP lets go (moved " << moved << " ppm)");
}

void testAnHourOfDrift() {
    std::cout << "#514: a sender 20 ppm from PTP's rate, followed smoothly once PTP lets go" << std::endl;
    Device device;
    const int stream = 0;
    device.ptpTakes(kPtpPpm);
    device.playSender(&stream, 3600.0, kPtpPpm + 20.0);
    device.ptpLetsGo(kPtpPpm);
    const double early = device.playSender(&stream, 0.5, kPtpPpm + 20.0);
    CHECK(early < 5.0, "it starts from the clock's rate (moved " << early << " ppm in half a second)");
    const double moved = device.playSender(&stream, 300.0, kPtpPpm + 20.0);
    CHECK(moved < 25.0, "and goes no further than the sender's rate needs (moved " << moved << " ppm)");
    CHECK(std::fabs(device.ppm() - kPtpPpm - 20.0) < 0.5, "the sender's rate in the end (" << device.ppm() << " ppm)");
}

void testASenderFarFromPtpsRate() {
    std::cout << "#514: a sender 600 ppm from PTP's rate is still followed once PTP lets go" << std::endl;
    for (const double away : {600.0, -600.0}) {
        Device device;
        const int stream = 0;
        const double senderPpm = kPtpPpm + away;
        device.ptpTakes(kPtpPpm);
        device.playSender(&stream, 60.0, senderPpm);
        device.ptpLetsGo(kPtpPpm);
        const double early = device.playSender(&stream, 0.5, senderPpm);
        CHECK(early < 50.0, away << " ppm: it starts from the clock's rate (moved " << early << " ppm in half a second)");
        const double moved = device.playSender(&stream, 300.0, senderPpm);
        CHECK(moved < 700.0, away << " ppm: and goes little further than the sender's rate (moved " << moved << " ppm)");
        CHECK(std::fabs(device.ppm() - senderPpm) < 0.5,
              away << " ppm: the sender's rate in the end (" << device.ppm() << " ppm)");
    }
}

void testStreamThatReportedNothingMeanwhile() {
    std::cout << "#514: a stream that wasn't heard while PTP had the clock starts from the clock's rate" << std::endl;
    const int stream = 0;
    {
        Device device;
        device.ptpTakes(kPtpPpm);
        device.ptpLetsGo(kPtpPpm);
        const double moved = device.play(&stream, 60.0);
        CHECK(moved < kNoStepPpm, "a stream's first packets don't set the nominal rate (moved " << moved << " ppm)");
    }
    {
        Device device;
        device.playSender(&stream, 300.0, 80.0);
        device.source.streamSilent(&stream);
        device.ptpTakes(kPtpPpm);
        device.ptpLetsGo(kPtpPpm);
        const double moved = device.play(&stream, 60.0);
        CHECK(moved < kNoStepPpm, "a stream back from a silence doesn't set its old rate (moved " << moved << " ppm)");
    }
}

void testPtpTakesTheClockBack() {
    std::cout << "#514: PTP takes the clock from a settled stream, and gives it back" << std::endl;
    Device device;
    const int stream = 0;
    device.playSender(&stream, 300.0, 80.0);
    CHECK(std::fabs(device.ppm() - 80.0) < 0.5 && device.source.stable() && device.source.clockDomain() == kDomain,
          "without PTP the stream steers the clock, settled, in its sender's domain (" << device.ppm() << " ppm)");

    // PTP writes its first rate just before active() turns true
    device.ptpWrites(kPtpPpm);
    CHECK(device.play(&stream, 0.3) < kNoStepPpm, "a rate the stream didn't set isn't overwritten");
    device.ptpTakes(kPtpPpm);
    CHECK(device.play(&stream, 60.0) == 0.0, "PTP's rate is left alone");
    CHECK(!device.source.stable() && device.source.clockDomain() == 0,
          "a refused rate is not settled, however steady the margin, and the clock isn't in the sender's domain");

    device.ptpLetsGo(kPtpPpm);
    CHECK(device.play(&stream, 5.0) < kNoStepPpm && !device.source.stable(), "PTP lets go: not settled yet");
    CHECK(device.play(&stream, 10.0) < kNoStepPpm && device.source.stable() && device.source.clockDomain() == kDomain,
          "then settled on its own rate again, in the sender's domain");
}

void testReferenceChangesUnderPtp() {
    std::cout << "#514: a re-anchor, another reference and a restart while PTP has the clock" << std::endl;
    Device device;
    const int first = 0;
    const int second = 0;
    device.playSender(&first, 100.0, 80.0);
    device.ptpTakes(kPtpPpm);
    device.playSender(&first, 60.0, 80.0);
    device.source.streamReanchored(&first);
    device.margin = 384.0;
    device.playSender(&first, 60.0, 80.0);
    device.margin = 100.0;
    device.playSender(&second, 60.0, -50.0);
    CHECK(device.source.reference() == &second, "the second stream took over");
    device.ptpLetsGo(kPtpPpm);
    // Its sender is 80 ppm slower than the clock, so the rate starts to follow at once
    double moved = device.playSender(&second, 0.5, -50.0);
    CHECK(moved < 5.0, "it starts from the clock's rate (moved " << moved << " ppm in half a second)");
    device.playSender(&second, 300.0, -50.0);
    CHECK(std::fabs(device.ppm() + 50.0) < 0.5, "the second sender's rate in the end (" << device.ppm() << " ppm)");

    // A timeline restart that keeps PTP's time keeps its rate too (#103)
    device.ptpTakes(kPtpPpm);
    device.source.reset(kSampleRate);
    device.play(&second, 1.0);
    device.ptpLetsGo(kPtpPpm);
    moved = device.play(&second, 60.0);
    CHECK(moved < kNoStepPpm, "no step after a timeline restart under PTP (moved " << moved << " ppm)");
}

} // namespace

int main() {
    testAnHourOfConstantError();
    testAnHourOfDrift();
    testASenderFarFromPtpsRate();
    testStreamThatReportedNothingMeanwhile();
    testPtpTakesTheClockBack();
    testReferenceChangesUnderPtp();

    std::cout << "\nClock handover: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
