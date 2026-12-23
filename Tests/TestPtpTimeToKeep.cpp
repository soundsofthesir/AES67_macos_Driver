//
// TestPtpTimeToKeep.cpp
// AES67 macOS Driver
// Which time this Mac goes on with as the PTP grandmaster, after a restart of
// Core Audio and after a master it followed (#601), in simulated time.
//

#include "../NetworkEngine/PTP/PtpOwnTimeFile.h"
#include "../NetworkEngine/PTP/PtpTimeToKeep.h"
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace AES67::Ptp;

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

constexpr uint64_t kSecond = 1000000000ULL;
constexpr uint64_t kStart = 1000 * kSecond;           // host time when a test begins
constexpr uint64_t kWall = 1760000000ULL * kSecond;   // the system clock then
constexpr uint64_t kLockedFor = 64 * kSecond;
constexpr uint64_t kFullWait = 20 * kSecond;
constexpr int8_t kLogAnnounce = 1;
const std::string kBoot = "11111111-2222-3333-4444-555555555555";
const std::string kSelf = "AA-BB-CC-FF-FE-00-00-10";

uint64_t timeAt(const OwnMaster& own, uint64_t hostNs) { return own.timeAt(hostNs).totalNanoseconds(); }

/// A master's clock, which goes on while the Mac sleeps
struct Clock {
    uint64_t startNs;
    double rate;
    uint64_t at(uint64_t hostAndSleepNs) const {
        const auto elapsed = static_cast<double>(static_cast<int64_t>(hostAndSleepNs - kStart));
        return startNs + static_cast<uint64_t>(std::llround(rate * elapsed));
    }
};

/// The servo and the time to keep, as the receive thread runs them
struct Follower {
    static constexpr uint64_t kPathNs = 50000;
    Servo servo;
    TimeToKeep keep{kLockedFor};
    uint64_t nowNs{kStart};
    uint64_t asleepNs{0};

    Follower() { keep.listenAs(kSelf); }

    void pass() {
        servo.tick(nowNs);
        keep.asReceiver(servo.state(), servo.generation(), servo.estimate(), nowNs, asleepNs);
        nowNs += kSecond / 8;
    }
    void follow(const Clock& clock, uint64_t seconds) {
        for (uint64_t i = 0; i < 8 * seconds; ++i) {
            servo.onSync(nowNs, clock.at(nowNs + asleepNs - kPathNs), 0.0);
            if (i % 8 == 0) servo.onDelay(nowNs, clock.at(nowNs + asleepNs + kPathNs), 0.0);
            pass();
        }
    }
    /// The master is gone, until holdover has ended
    void silence() {
        servo.holdover(nowNs);
        for (int i = 0; i < 8 * 70; ++i) pass();
    }
    /// How far this Mac's time would be from `clock`, if it became the grandmaster now
    double errorNs(const Clock& clock) const {
        OwnMaster own(kLogAnnounce);
        if (!keep.beginWith(own, nowNs, asleepNs)) return INFINITY;
        return static_cast<double>(static_cast<int64_t>(timeAt(own, nowNs) - clock.at(nowNs + asleepNs)));
    }
};

constexpr double kCloseNs = 20000.0;
const Clock kDesk{5000 * kSecond, 1.00005};       // counts from power-on, 50 ppm fast
const Clock kOther{900000 * kSecond, 0.99997};

void testGoesOnFromAFollowedMaster() {
    std::cout << "A followed master goes: its time goes on, at its rate" << std::endl;
    Follower mac;
    mac.follow(kDesk, 200);
    CHECK(mac.servo.state() == Servo::State::Locked, "locked");
    mac.silence();
    CHECK(mac.servo.state() == Servo::State::Acquiring, "holdover has ended");
    CHECK(std::fabs(mac.errorNs(kDesk)) < kCloseNs, "no jump (" << mac.errorNs(kDesk) << " ns)");
    OwnMaster own(kLogAnnounce);
    CHECK(mac.keep.beginWith(own, mac.nowNs, 0) && std::fabs(own.clock().rate - kDesk.rate) < 1e-7, "at its rate");
    CHECK(!mac.keep.own(), "not a time of our own: nothing to save");
    mac.nowNs += 600 * kSecond;
    CHECK(std::fabs(mac.errorNs(kDesk)) < 5 * kCloseNs, "nor 10 minutes on (" << mac.errorNs(kDesk) << " ns)");
}

void testARateThatNoGoodClockHas() {
    std::cout << "A followed master more than 200 ppm off goes: its time goes on, but not its rate" << std::endl;
    for (const double ppm : {150.0, -150.0, 300.0, -300.0}) {
        const Clock clock{kDesk.startNs, 1.0 + ppm * 1e-6};
        Follower mac;
        mac.follow(clock, 200);
        CHECK(mac.servo.state() == Servo::State::Locked, "locked at " << ppm << " ppm");
        mac.silence();
        CHECK(std::fabs(mac.errorNs(clock)) < kCloseNs, "no jump at " << ppm << " ppm (" << mac.errorNs(clock) << " ns)");
        OwnMaster own(kLogAnnounce);
        const bool began = mac.keep.beginWith(own, mac.nowNs, 0);
        const double expected = std::fabs(ppm) < 200.0 ? clock.rate : 1.0;
        CHECK(began && std::fabs(own.clock().rate - expected) < 1e-7,
              "then at the rate " << expected << " (" << own.clock().rate << ")");
    }

    Follower slept;
    const Clock fast{kDesk.startNs, 1.0003};
    slept.follow(fast, 200);
    slept.asleepNs += 30 * kSecond;
    slept.silence();
    // The sleep is in our time at rate 1, and the master is 300 ppm faster
    CHECK(std::fabs(slept.errorNs(fast)) < kCloseNs + 30e9 * 3e-4,
          "with a sleep in it too (" << slept.errorNs(fast) << " ns)");
}

void testAMasterMustHaveBeenLockedForLong() {
    std::cout << "Only a line that was locked for long is kept" << std::endl;
    Follower never;
    never.follow(kDesk, 4);
    never.silence();
    CHECK(std::isinf(never.errorNs(kDesk)), "never locked: no time to go on with");

    Follower brief;
    brief.follow(kDesk, 40);
    CHECK(brief.servo.state() == Servo::State::Locked, "locked for a short time");
    brief.silence();
    CHECK(std::isinf(brief.errorNs(kDesk)), "nor then: holdover doesn't count");

    Follower mac;
    mac.follow(kDesk, 200);
    mac.servo.reset();  // another grandmaster, as TimeReceiver::newTimeline() does
    mac.follow(kOther, 40);
    CHECK(mac.servo.state() == Servo::State::Locked, "locked to another for 40 s");
    mac.silence();
    CHECK(std::fabs(mac.errorNs(kDesk)) < kCloseNs, "the time from before it (" << mac.errorNs(kDesk) << " ns)");
    mac.follow(kOther, 200);
    mac.silence();
    CHECK(std::fabs(mac.errorNs(kOther)) < kCloseNs, "its own after a longer time (" << mac.errorNs(kOther) << " ns)");
}

void testAJumpJustBeforeTheMasterGoes() {
    std::cout << "A master's time that has just jumped is not taken" << std::endl;
    Follower mac;
    mac.follow(kDesk, 200);
    const uint32_t generation = mac.servo.generation();
    mac.follow(Clock{kDesk.startNs + 37 * kSecond, kDesk.rate}, 40);
    CHECK(mac.servo.generation() != generation, "the servo follows the jump");
    mac.silence();
    CHECK(std::fabs(mac.errorNs(kDesk)) < kCloseNs, "the time from before it (" << mac.errorNs(kDesk) << " ns)");
}

void testSleepWhileFollowing() {
    std::cout << "The Mac sleeps while it follows a master" << std::endl;
    Follower mac;
    mac.follow(kDesk, 200);
    mac.asleepNs += 30 * kSecond;
    mac.pass();
    CHECK(mac.servo.state() == Servo::State::Locked, "still locked to the line from before");
    mac.silence();
    // The time moves on by the sleep at rate 1, and the desk is 50 ppm faster
    const double allowed = kCloseNs + 30e9 * 5e-5;
    CHECK(std::fabs(mac.errorNs(kDesk)) < allowed,
          "gone after it: the sleep is in our time (" << mac.errorNs(kDesk) << " ns)");

    Follower back;
    back.follow(kDesk, 200);
    back.asleepNs += 30 * kSecond;
    back.follow(kDesk, 200);
    back.silence();
    CHECK(std::fabs(back.errorNs(kDesk)) < kCloseNs,
          "still there after it: the new line (" << back.errorNs(kDesk) << " ns)");
}

/// This Mac as the grandmaster from kStart on, which slept for 5 s before that
struct Master {
    OwnMaster own{kLogAnnounce};
    TimeToKeep keep{kLockedFor};
    uint64_t asleepNs{5 * kSecond};
    Master() {
        keep.listenAs(kSelf);
        own.begin(kStart, kWall, asleepNs);
        pass(kStart);
    }
    void pass(uint64_t nowNs) {
        own.addSleep(asleepNs);
        keep.asMaster(own, nowNs, asleepNs);
    }
};

void testTheWait() {
    std::cout << "The shorter wait: only when this Mac was the grandmaster a moment ago" << std::endl;
    TimeToKeep fresh(kLockedFor);
    fresh.listenAs(kSelf);
    CHECK(fresh.waitNs(kFullWait, kLogAnnounce, kStart, 0) == kFullWait, "never before: the full wait");
    OwnMaster none(kLogAnnounce);
    CHECK(!fresh.beginWith(none, kStart, 0) && !none.active() && !fresh.own(), "and no time to go on with");

    Master mac;
    const auto wait = [&](uint64_t secondsLater, uint64_t sleptSeconds = 0) {
        return mac.keep.waitNs(kFullWait, kLogAnnounce, kStart + secondsLater * kSecond,
                               mac.asleepNs + sleptSeconds * kSecond);
    };
    CHECK(wait(1) == 6 * kSecond && wait(90) == 6 * kSecond, "three Announce intervals");
    CHECK(wait(91) == kFullWait && wait(1, 90) == kFullWait, "but not later, also when the Mac slept");
    CHECK(mac.keep.waitNs(kSecond, kLogAnnounce, kStart, mac.asleepNs) == kSecond, "never longer than the full one");
    mac.keep.announceHeard();
    CHECK(wait(1) == kFullWait, "another master was heard: the full wait");
    CHECK(mac.keep.own() && !mac.keep.own()->masterAtNs, "with our time still, until another's replaces it");
    mac.pass(kStart + kSecond);
    CHECK(wait(1) == 6 * kSecond, "still the grandmaster after it: a worse one");
    mac.keep.listenAs("AA-BB-CC-FF-FE-00-00-11");
    CHECK(wait(1) == kFullWait && !mac.keep.own(), "another interface: nothing is kept");
}

struct TempDir {
    std::string path;
    TempDir() {
        const char* base = std::getenv("TMPDIR");
        std::string name = std::string(base && *base ? base : "/tmp") + "/aes67-ptp-time-XXXXXX";
        if (const char* made = ::mkdtemp(name.data())) path = made;
        CHECK(!path.empty(), "makes a directory");
    }
    ~TempDir() {
        for (const char* name : {"/ptp-time", "/other"}) ::unlink((path + name).c_str());
        ::rmdir((path + "/ptp-time.new").c_str());
        ::rmdir(path.c_str());
    }
};

std::string readAll(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool exists(const std::string& path) {
    struct stat info {};
    return ::lstat(path.c_str(), &info) == 0;
}

void testARestartGoesOn() {
    std::cout << "A restart of Core Audio goes on with the same time, also over a sleep" << std::endl;
    const TempDir dir;
    const std::string path = dir.path + "/ptp-time";
    Master mac;
    {
        OwnTimeFile file(path, kBoot, 0);
        CHECK(!file.load(kStart, mac.asleepNs), "no file at first");
        file.keep(kSelf, mac.keep.own(), kStart);
    }
    for (const uint64_t sleepNs : {uint64_t{0}, 30 * kSecond}) {
        // The first time after the file was written, and the last before the restart
        const uint64_t endNs = kStart + 40 * kSecond;
        mac.asleepNs += sleepNs;
        mac.pass(endNs);
        const uint64_t last = timeAt(mac.own, endNs);

        OwnTimeFile file(path, kBoot, 0);
        const auto saved = file.load(endNs, mac.asleepNs);
        CHECK(saved.has_value(), "the file is there");
        if (!saved) return;
        TimeToKeep keep(kLockedFor);
        keep.resume(saved->identity, saved->time);
        keep.listenAs(kSelf);
        OwnMaster own(kLogAnnounce);
        CHECK(keep.beginWith(own, endNs, mac.asleepNs) && timeAt(own, endNs) == last, "to the nanosecond");
        CHECK(timeAt(own, endNs + kSecond) == last + kSecond, "and at the same rate");
        CHECK(keep.own() && keep.own()->sameTimeAs(*mac.keep.own()), "the same time as before");
        // With 30 s asleep, 70 s have passed since the file said that we were the grandmaster
        CHECK(keep.waitNs(kFullWait, kLogAnnounce, endNs, mac.asleepNs) == 6 * kSecond, "after the shorter wait");

        TimeToKeep other(kLockedFor);
        other.resume(saved->identity, saved->time);
        other.listenAs("AA-BB-CC-FF-FE-00-00-11");
        CHECK(!other.own() && other.waitNs(kFullWait, kLogAnnounce, endNs, mac.asleepNs) == kFullWait,
              "with another identity as without a file");
    }
}

void testAFollowedRateSurvivesTheFile() {
    std::cout << "A rate taken over from a master comes back exactly" << std::endl;
    const SavedTime saved{kBoot, 127, kSelf, OwnTime{{kStart, kWall + 1, 1.0 + 1.0 / 30011.0}, 7, std::nullopt}};
    const auto read = SavedTime::parse(saved.toText());
    CHECK(read && read->time.sameTimeAs(saved.time) && read->time.asleepNs == 7 && !read->time.masterAtNs &&
              read->domain == 127 && read->identity == kSelf && read->bootSession == kBoot,
          "all of it");
}

void testWhichFilesAreRefused() {
    std::cout << "A file that is damaged, or from elsewhere, is as none" << std::endl;
    const SavedTime good{kBoot, 0, kSelf, OwnTime{{kStart, kWall, 1.0}, 5 * kSecond, kStart + 5 * kSecond}};
    const auto check = [](const SavedTime& saved, const std::string& expected, const std::string& bootNow = kBoot,
                          uint8_t domain = 0, uint64_t nowNs = kStart, uint64_t asleepNs = 5 * kSecond) {
        const std::string problem = saved.problem(bootNow, domain, nowNs, asleepNs);
        CHECK(problem == expected, "expected <" << expected << ">, got <" << problem << ">");
    };
    const std::string kOldBoot = "it is from before the Mac last started";
    const std::string kFuture = "it is from the future";
    check(good, "");
    check(good, kOldBoot, "another");
    check(good, kOldBoot, "");
    check(good, "it is for domain 0, not 1", kBoot, 1);
    check(good, kFuture, kBoot, 0, kStart - 1, 6 * kSecond);
    check(good, kFuture, kBoot, 0, kStart, 4 * kSecond);  // more sleep than there was
    SavedTime bad = good;
    bad.time.line.rate = 1.002;
    check(bad, "its rate is one that no clock has");
    bad = good;
    bad.time.masterAtNs = kStart + 6 * kSecond;
    check(bad, kFuture);
    bad = good;
    bad.time.line.masterAnchorNs = UINT64_MAX - 1;
    check(bad, "its time is after the year 2262");

    const std::string text = good.toText();
    CHECK(SavedTime::parse(text).has_value(), "the text of the good one");
    size_t taken = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        std::string damaged = text;
        damaged[i] = static_cast<char>(damaged[i] ^ 1);
        if (SavedTime::parse(damaged)) ++taken;
        if (SavedTime::parse(text.substr(0, i))) ++taken;
    }
    CHECK(taken == 0, "one bit changed, or cut short, anywhere (" << taken << " taken)");
    CHECK(!SavedTime::parse(text + text), "or twice");

    const TempDir dir;
    const std::string path = dir.path + "/ptp-time";
    std::ofstream(dir.path + "/other") << text;
    CHECK(::symlink((dir.path + "/other").c_str(), path.c_str()) == 0, "makes a link");
    CHECK(!OwnTimeFile(path, kBoot, 0).load(kStart, 5 * kSecond), "a link");
    ::unlink(path.c_str());
    std::ofstream(path) << std::string(100000, 'x');
    CHECK(!OwnTimeFile(path, kBoot, 0).load(kStart, 5 * kSecond), "a big file");
    std::ofstream(path) << text;
    CHECK(OwnTimeFile(path, kBoot, 0).load(kStart, 5 * kSecond).has_value(), "but not the good one");
}

void testWhenTheFileIsWritten() {
    std::cout << "The file is written seldom, and goes with the time" << std::endl;
    const TempDir dir;
    const std::string path = dir.path + "/ptp-time";
    Master mac;
    OwnTimeFile file(path, kBoot, 0);
    const auto writesAt = [&](uint64_t nowNs) {
        ::unlink(path.c_str());
        file.keep(kSelf, mac.keep.own(), nowNs);
        return exists(path);
    };
    file.keep(kSelf, std::nullopt, kStart);
    CHECK(!exists(path), "never the grandmaster: no file");
    CHECK(writesAt(kStart), "at the start");
    int writes = 0;
    for (uint64_t second = 1; second <= 600; ++second) {
        mac.pass(kStart + second * kSecond);
        if (writesAt(kStart + second * kSecond)) ++writes;
    }
    CHECK(writes == 10, "then once a minute (" << writes << " in 10 minutes)");

    uint64_t nowNs = kStart + 601 * kSecond;
    mac.keep.announceHeard();
    CHECK(writesAt(nowNs), "another master is heard: at once");
    const auto saved = SavedTime::parse(readAll(path));
    CHECK(saved && !saved->time.masterAtNs, "so that a restart waits in full");
    CHECK(!writesAt(nowNs + 300 * kSecond), "and then no more");

    mac.pass(nowNs);
    CHECK(writesAt(nowNs), "the grandmaster again");
    file.keep(kSelf, std::nullopt, nowNs);
    CHECK(!exists(path), "removed once a followed master's time has replaced it");

    OwnTimeFile unknownBoot(path, "", 0);
    unknownBoot.keep(kSelf, mac.keep.own(), nowNs);
    CHECK(!exists(path) && !unknownBoot.load(nowNs, mac.asleepNs), "not used if the boot isn't known");
}

void testAFileThatCannotBeWritten() {
    std::cout << "A file that can't be written leaves no wrong time behind" << std::endl;
    const TempDir dir;
    const std::string path = dir.path + "/ptp-time";
    Master mac;
    OwnTimeFile file(path, kBoot, 0);
    file.keep(kSelf, mac.keep.own(), kStart);
    const std::string first = readAll(path);
    CHECK(::mkdir((path + ".new").c_str(), 0700) == 0, "from now on no new file can be made");

    mac.asleepNs += 30 * kSecond;
    mac.pass(kStart + 100 * kSecond);
    file.keep(kSelf, mac.keep.own(), kStart + 100 * kSecond);
    CHECK(readAll(path) == first && !first.empty(), "the same time: the old file stays, as it is still right");

    mac.own.end();
    mac.own.begin(kStart + 200 * kSecond, kWall, mac.asleepNs);
    mac.pass(kStart + 200 * kSecond);
    file.keep(kSelf, mac.keep.own(), kStart + 200 * kSecond);
    CHECK(!exists(path), "another time: the old file goes");

    ::rmdir((path + ".new").c_str());
    file.keep(kSelf, mac.keep.own(), kStart + 201 * kSecond);
    CHECK(!exists(path), "not tried again at once");
    file.keep(kSelf, mac.keep.own(), kStart + 260 * kSecond);
    CHECK(exists(path), "but after a minute");
}

} // namespace

int main() {
    testGoesOnFromAFollowedMaster();
    testARateThatNoGoodClockHas();
    testAMasterMustHaveBeenLockedForLong();
    testAJumpJustBeforeTheMasterGoes();
    testSleepWhileFollowing();
    testTheWait();
    testARestartGoesOn();
    testAFollowedRateSurvivesTheFile();
    testWhichFilesAreRefused();
    testWhenTheFileIsWritten();
    testAFileThatCannotBeWritten();

    std::cout << "\nPTP time to keep: " << checksPassed << " passed, " << checksFailed << " failed" << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
